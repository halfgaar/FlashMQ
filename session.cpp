/*
This file is part of FlashMQ (https://www.flashmq.org)
Copyright (C) 2021-2023 Wiebe Cazemier

FlashMQ is free software: you can redistribute it and/or modify
it under the terms of The Open Software License 3.0 (OSL-3.0).

See LICENSE for license details.
*/

#include <cassert>

#include "session.h"
#include "client.h"
#include "threadglobals.h"
#include "threaddata.h"
#include "exceptions.h"
#include "plugin.h"
#include "settings.h"

Session::Session(const std::string &clientid, const std::string &username, const std::optional<std::string> &fmq_client_group_id) :
    client_id(clientid),
    username(username),
    fmq_client_group_id(fmq_client_group_id),

    // Sessions also get defaults from the handleConnect() method, but when you create sessions elsewhere, we do need some sensible defaults.
    qos(ThreadGlobals::getSettings()->maxQosMsgPendingPerClient)
{
    this->sessionExpiryInterval = ThreadGlobals::getSettings()->expireSessionsAfterSeconds;
}

/**
 * @brief Return quota for a packet ID whose QoS flow has ended. Acks for IDs that aren't in use (which a client
 * can send at will) are ignored, so the quota can never get ahead of the IDs actually in flight.
 */
void Session::QoSData::increaseFlowControlQuota(const uint16_t packet_id)
{
    if (!packetIdInUse(packet_id))
        return;

    usedIds.erase(packet_id);
    flowControlQuota++;
    flowControlQuota = std::min<int>(flowControlQuota, flowControlCealing);
}

bool Session::QoSData::packetIdInUse(const uint16_t packet_id) const
{
    return packet_id > 0 && usedIds.contains(packet_id);
}

/**
 * @brief For loading sessions from disk: marks IDs of queued and in-flight messages as used.
 */
void Session::QoSData::loadUsedPacketId(const uint16_t packet_id)
{
    if (packet_id == 0)
        return;

    usedIds.insert(packet_id);
}

void Session::QoSData::resetFlowControlCounters(const uint16_t receive_max)
{
    this->flowControlCealing = receive_max;
    this->flowControlQuota = receive_max;
}

bool Session::QoSData::flowControlExhausted() const
{
    return this->flowControlQuota <= 0;
}

size_t Session::QoSData::getQueuedByteSize() const
{
    return qosPacketQueue.getByteSize();
}

size_t Session::QoSData::getQueuedCount() const
{
    return qosPacketQueue.size();
}

bool Session::QoSData::eraseQueuedPublish(const uint16_t packet_id)
{
    // Don't erase the used ID here, because in QoS2, merely removing the cleared message, does not yield the ID.

    return qosPacketQueue.erase(packet_id);
}

void Session::QoSData::dropInFlightQueuedPublish(const uint16_t packet_id)
{
    increaseFlowControlQuota(packet_id);
    eraseQueuedPublish(packet_id);
}

void Session::QoSData::dropPreFlightQueuedPublish(const uint16_t packet_id)
{
    eraseQueuedPublish(packet_id);
    releasePacketId(packet_id);
}

std::shared_ptr<QueuedPublish> Session::QoSData::getQoSQueueTail()
{
    return qosPacketQueue.getTail();
}

void Session::QoSData::markQoSLogPrinted()
{
    this->QoSLogPrintedAtId = nextPacketId;
}

bool Session::QoSData::currentPackedIdLogPrinted() const
{
    return this->QoSLogPrintedAtId == nextPacketId;
}

void Session::QoSData::loadNextPacketId(const uint16_t id)
{
    if (this->nextPacketId > 0)
        throw std::runtime_error("Setting the next packet ID is only for initial state loading");

    this->nextPacketId = id;
}

void Session::QoSData::clearExpiredMessagesFromQueue()
{
    const auto now = std::chrono::steady_clock::now();
    if (lastExpiredMessagesAt + std::chrono::seconds(1) > now)
        return;

    lastExpiredMessagesAt = now;

    std::vector<uint16_t> removed_ids = qosPacketQueue.clearExpiredMessages();

    for (auto id : removed_ids)
    {
        assert(usedIds.contains(id));
        increaseFlowControlQuota(id);
    }
}

/**
 * @brief On reconnect, take quota again for a packet ID that is still in flight. Can make the quota negative, when
 * the client reconnected with a lower receive maximum than what is in flight.
 */
void Session::QoSData::decreaseFlowControlQuotaAgain(const uint16_t packet_id)
{
    if (!packetIdInUse(packet_id))
        return;

    this->flowControlQuota--;
}

/**
 * @brief Claim next unused packet ID.
 *
 * It's the caller's responsibility to not abandon it: it must be used in such a way that the remote side will
 * acknowledge it, otherwise it will remain used.
 */
std::optional<uint16_t> Session::QoSData::getNextPacketId()
{
    if (flowControlExhausted())
        return {};

    const uint16_t end = nextPacketId;
    for(;;)
    {
        nextPacketId++;

        if (nextPacketId == end)
            return {};

        if (nextPacketId == 0)
            continue;

        if (usedIds.contains(nextPacketId))
            continue;

        break;
    }

    flowControlQuota--;
    usedIds.insert(nextPacketId);
    return nextPacketId;
}

uint16_t Session::QoSData::getInternalNextPacketId() const
{
    return this->nextPacketId;
}

void Session::QoSData::releasePacketId(const uint16_t id)
{
    assert(usedIds.contains(id));
    usedIds.erase(id);
}

Session::~Session()
{
    logger->log(LOG_DEBUG) << "Session destructor of session with client ID '" << this->client_id << "'.";
}

/**
 * @brief Session::makeSharedClient get the client of the session, or a null when it has no active current client.
 * @return Returns shared_ptr<Client>, which can contain null when the client has disconnected.
 *
 * The lock() operation is atomic and therefore is the only way to get the current active client without race condition, because
 * typically, this method is called from other client's threads to perform writes, so you have to check validity after
 * obtaining the shared pointer.
 */
std::shared_ptr<Client> Session::makeSharedClient()
{
    return client.lock();
}

std::weak_ptr<Client> Session::getWeakClient()
{
    return this->client.get_weak();
}

void Session::assignActiveConnection(const std::shared_ptr<Client> &client)
{
    this->client = client;
    this->willPublish = client->getWill();
    this->removalQueued = false;
}

void Session::assignActiveConnection(const std::shared_ptr<Session> &thisSession, const std::shared_ptr<Client> &client,
                                     uint16_t clientReceiveMax, uint32_t sessionExpiryInterval, bool clean_start)
{
    assert(this == thisSession.get());

    std::lock_guard<std::mutex> locker(this->clientSwitchMutex);

    if (username != client->getUsername())
        throw ProtocolError("Cannot take over session with different username", ReasonCodes::NotAuthorized);

    thisSession->assignActiveConnection(client);
    client->assignSession(thisSession);
    thisSession->setSessionProperties(clientReceiveMax, sessionExpiryInterval, clean_start, client->getProtocolVersion());
}

/**
 * @brief Session::writePacket is the main way to give a client a packet -> it goes through the session.
 * @param packet is not const. We set the qos and packet id for each publish. This should be safe, because the packet
 *        with original packet id and qos is not saved. This saves unnecessary copying.
 * @param max_qos
 * @param retain. Keep MQTT-3.3.1-9 in mind: existing subscribers don't get retain=1 on packets.
 * @param count. Reference value is updated. It's for statistics.
 */
PacketDropReason Session::writePacket(PublishCopyFactory &copyFactory, const uint8_t max_qos, bool retainAsPublished, const uint32_t subscriptionIdentifier)
{
    /*
     * We want to do as little as possible before the ACL check, because it's code that's called
     * exponentially for subscribers that don't have access to topics, like wildcard subscribers.
     */

    assert(max_qos <= 2);

    retainAsPublished = retainAsPublished || clientType == ClientType::Mqtt3DefactoBridge;
    AclReadCheckResult readCheckResult = copyFactory.aclReadCheck(client_id, username, max_qos, retainAsPublished);

    if (readCheckResult.auth_result != AuthResult::success)
    {
        return PacketDropReason::AuthDenied;
    }

    const std::shared_ptr<Client> c = makeSharedClient();

    std::optional<std::string> topic_override;

    {
        // The size check is to prevent making "local/haha/" into "" when the local_prefix is "local/haha/"
        if (local_prefix && startsWith(copyFactory.getTopic(), *local_prefix) && copyFactory.getTopic().size() > local_prefix->size())
        {
            topic_override = copyFactory.getTopic();
            topic_override->erase(0, local_prefix->length());
        }

        if (remote_prefix)
        {
            const std::string &to_append = topic_override.value_or(copyFactory.getTopic());
            topic_override = *remote_prefix + to_append;
        }
    }

    std::optional<uint16_t> pack_id;

    if (__builtin_expect(readCheckResult.effective_qos > 0, 0))
    {
        const Settings *settings = ThreadGlobals::getSettings();
        MutexLocked<QoSData> qos_locked = qos.lock();

        // We don't clear expired messages for online clients. It would slow down the 'happy flow' and those packets are already in the output
        // buffer, so we can't clear them anyway.
        if (!c)
        {
            qos_locked->clearExpiredMessagesFromQueue();
        }

        if (qos_locked->getQueuedByteSize() < settings->maxQosBytesPendingPerClient || qos_locked->getQueuedCount() == 0)
        {
            pack_id = qos_locked->getNextPacketId();
        }

        if (!pack_id)
        {
            if (qos_locked->currentPackedIdLogPrinted())
                return PacketDropReason::QoSTODOSomethingSomething;

            if (c)
            {
                logger->log(LOG_WARNING)
                    << "Dropping QoS message(s) for on-line client '" << client_id << "', because it hasn't seen "
                    << "enough PUBACK/PUBCOMP/PUBRECs to release places "
                    << "or it exceeded the queue size. You could increase 'max_qos_msg_pending_per_client' "
                    << "or 'max_qos_bytes_pending_per_client' (but this is also subject the client's 'receive max').";
            }
            else
            {
                logger->log(LOG_WARNING)
                    << "Dropping QoS message(s) for off-line client '" << client_id << "', because the limit has been reached. "
                    << "The limit is influenced by the client's 'receive max', and the server's 'max_qos_msg_pending_per_client' "
                    << "and/or 'max_qos_bytes_pending_per_client'.";
            }

            qos_locked->markQoSLogPrinted();
            return PacketDropReason::QoSTODOSomethingSomething;
        }

        if (!destroyOnDisconnect)
        {
            qos_locked->queuePublish(
                copyFactory, pack_id.value(), readCheckResult.effective_qos, readCheckResult.effective_retain, subscriptionIdentifier, topic_override);
        }
    }

    if (!c)
        return PacketDropReason::ClientOffline;

    if (!c->isRetainedAvailable())
        readCheckResult.effective_retain = false;

    const PacketDropReason drop_result = c->writeMqttPacketAndBlameThisClient(
        copyFactory, readCheckResult.effective_qos, pack_id.value_or(0), readCheckResult.effective_retain, subscriptionIdentifier, topic_override);

    if (pack_id.has_value() && drop_result == PacketDropReason::BiggerThanPacketLimit)
    {
        MutexLocked<QoSData> qos_locked = qos.lock();
        qos_locked->dropInFlightQueuedPublish(pack_id.value());
    }

    return drop_result;
}

/**
 * @brief Session::clearQosMessage clears a QOS message from the queue. Note that in QoS 2, that doesn't complete the handshake.
 * @param packet_id
 * @param qosHandshakeEnds can be set to true when you know the QoS handshake ends, (like) when PUBREC contains an error.
 * @return whether the packet_id in question was found.
 */
bool Session::clearQosMessage(uint16_t packet_id, bool qosHandshakeEnds)
{
    bool result = false;

    MutexLocked<QoSData> qos_locked = qos.lock();

    if (logger->wouldLog(LOG_PUBLISH))
    {
        logger->log(LOG_PUBLISH)
            << "Clearing QoS message for '" << client_id << "', packet id '" << packet_id << "'. Left in queue: " << qos_locked->getQueuedCount();
    }

    // Sessions destroyed on disconnect don't queue QoS messages, but the packet ID is still marked used while in flight.
    if (!destroyOnDisconnect)
        result = qos_locked->eraseQueuedPublish(packet_id);
    else
        result = qos_locked->packetIdInUse(packet_id);

    if (qosHandshakeEnds && result)
    {
        qos_locked->increaseFlowControlQuota(packet_id);
    }

    return result;
}

/**
 * @brief Session::sendAllPendingQosData sends pending publishes and QoS2 control packets.
 *
 * [MQTT-4.4.0-1] (about MQTT 3.1.1): "When a Client reconnects with CleanSession set to 0, both the Client and Server MUST
 * re-send any unacknowledged PUBLISH Packets (where QoS > 0) and PUBREL Packets using their original Packet Identifiers. This
 * is the only circumstance where a Client or Server is REQUIRED to redeliver messages."
 *
 * Only MQTT 3.1 requires retransmission. MQTT 3.1.1 and MQTT 5 only send on reconnect. At time of writing this comment,
 * FlashMQ doesn't have a retransmission system. I don't think I want to implement one for the sake of 3.1 compliance,
 * because it's just not that great an idea in terms of server load and quality of modern TCP. However, receiving clients
 * can still decide to drop packets, like when their buffers are full. The clients from where the packet originates will
 * never know that, because IT will have received the PUBACK from FlashMQ. The QoS system is not between publisher
 * and subscriber. Users are required to implement something themselves.
 */
void Session::sendAllPendingQosData()
{
    Authentication &authentication = ThreadGlobals::getThreadData()->authentication;

    std::shared_ptr<Client> c = makeSharedClient();
    if (c)
    {
        std::vector<std::tuple<Publish, std::optional<std::string>, uint16_t>> copiedPublishes;
        std::vector<uint16_t> copiedQoS2Ids;

        {
            MutexLocked<QoSData> qos_locked = qos.lock();

            std::shared_ptr<QueuedPublish> qp_ = qos_locked->getQoSQueueTail();
            while (qp_)
            {
                std::shared_ptr<QueuedPublish> qp = qp_;
                qp_ = qp_->next.lock();

                Publish &pub = qp->getPublish();
                bool abandon_queued_publish = false;

                if (pub.hasExpired() || (authentication.aclWriteCheck(pub, pub.payload) != AuthResult::success))
                    abandon_queued_publish = true;
                else if (qos_locked->flowControlExhausted())
                {
                    abandon_queued_publish = true;
                    logger->logf(LOG_WARNING, "Dropping QoS message(s) for client '%s', because it exceeds its receive maximum.", client_id.c_str());
                }

                if (abandon_queued_publish)
                {
                    qos_locked->dropPreFlightQueuedPublish(qp->getPacketId());
                    continue;
                }

                qos_locked->decreaseFlowControlQuotaAgain(qp->getPacketId());

                copiedPublishes.emplace_back(pub, qp->getTopicOverride(), qp->getPacketId());
            }

            // Messages awaiting PUBCOMP still count towards the client's receive maximum [MQTT-4.9.0-2].
            for (const uint16_t packet_id : qos_locked->outgoingQoS2MessageIds)
            {
                qos_locked->decreaseFlowControlQuotaAgain(packet_id);
                copiedQoS2Ids.push_back(packet_id);
            }
        }

        for(std::tuple<Publish, std::optional<std::string>, uint16_t> &p : copiedPublishes)
        {
            Publish &pub = std::get<Publish>(p);
            const uint16_t packet_id { std::get<uint16_t>(p) };
            PublishCopyFactory fac(&pub);

            /*
             * Max QoS and retain-as-published are just dummy, meaning the values required to get the original attributes of
             * the queued messages, because the Publish object was already queued with those properties corrected.
             */
            const AclReadCheckResult acl_result = fac.aclReadCheck(c->getClientId(), c->getUsername(), 2, true);

            PacketDropReason drop_result = PacketDropReason::Success;

            if (acl_result.auth_result == AuthResult::success)
            {
                const bool retain = !c->isRetainedAvailable() ? false : acl_result.effective_retain;
                drop_result = c->writeMqttPacketAndBlameThisClient(
                    fac, acl_result.effective_qos, packet_id, retain, pub.subscriptionIdentifier, std::get<std::optional<std::string>>(p));
            }

            if (acl_result.auth_result != AuthResult::success || drop_result == PacketDropReason::BiggerThanPacketLimit)
            {
                MutexLocked<QoSData> qos_locked = qos.lock();
                qos_locked->dropInFlightQueuedPublish(packet_id);
            }
        }

        for(uint16_t id : copiedQoS2Ids)
        {
            PubResponse pubRel(c->getProtocolVersion(), PacketType::PUBREL, ReasonCodes::Success, id);
            MqttPacket packet(pubRel);
            c->writeMqttPacketAndBlameThisClient(packet);
        }
    }
}

bool Session::hasActiveClient()
{
    return !client.expired();
}

void Session::clearWill()
{
    this->willPublish.reset();
}

std::shared_ptr<WillPublish> Session::getWill()
{
    return this->willPublish.getCopy();
}

void Session::setWill(WillPublish &&pub)
{
    this->willPublish = std::make_shared<WillPublish>(std::move(pub));
}

void Session::setClientType(ClientType val)
{
    this->clientType = val;
}

void Session::addIncomingQoS2MessageId(uint16_t packet_id)
{
    assert(packet_id > 0);

    MutexLocked<QoSData> qos_locked = qos.lock();
    qos_locked->incomingQoS2MessageIds.insert(packet_id);
}

bool Session::incomingQoS2MessageIdInTransit(uint16_t packet_id)
{
    assert(packet_id > 0);

    MutexLocked<QoSData> qos_locked = qos.lock();
    const auto it = qos_locked->incomingQoS2MessageIds.find(packet_id);
    return it != qos_locked->incomingQoS2MessageIds.end();
}

bool Session::removeIncomingQoS2MessageId(u_int16_t packet_id)
{
    assert(packet_id > 0);

    MutexLocked<QoSData> qos_locked = qos.lock();

    if (logger->wouldLog(LOG_PUBLISH))
    {
        logger->log(LOG_PUBLISH)
            << "As QoS 2 receiver: publish released (PUBREL) for '" << client_id << "', packet id '" << packet_id << "'. Left in queue: "
            << qos_locked->incomingQoS2MessageIds.size();
    }

    bool result = false;

    const auto it = qos_locked->incomingQoS2MessageIds.find(packet_id);
    if (it != qos_locked->incomingQoS2MessageIds.end())
    {
        qos_locked->incomingQoS2MessageIds.erase(it);
        result = true;
    }

    return result;
}

void Session::addOutgoingQoS2MessageId(uint16_t packet_id)
{
    MutexLocked<QoSData> qos_locked = qos.lock();
    qos_locked->outgoingQoS2MessageIds.insert(packet_id);
}

void Session::removeOutgoingQoS2MessageId(u_int16_t packet_id)
{
    MutexLocked<QoSData> qos_locked = qos.lock();

    if (logger->wouldLog(LOG_PUBLISH))
    {
        logger->log(LOG_PUBLISH)
            << "As QoS 2 sender: publish complete (PUBCOMP) for '" << client_id << "', packet id '" << packet_id << "'. Left in queue: "
            << qos_locked->outgoingQoS2MessageIds.size();
    }

    const auto it = qos_locked->outgoingQoS2MessageIds.find(packet_id);
    if (it != qos_locked->outgoingQoS2MessageIds.end())
    {
        qos_locked->outgoingQoS2MessageIds.erase(it);
        qos_locked->increaseFlowControlQuota(packet_id);
    }
}

void Session::increaseFlowControlQuotaLocked(const uint16_t packet_id)
{
    MutexLocked<QoSData> qos_locked = qos.lock();
    qos_locked->increaseFlowControlQuota(packet_id);
}

std::optional<uint16_t> Session::getNextPacketIdLocked()
{
    MutexLocked<QoSData> qos_locked = qos.lock();
    return qos_locked->getNextPacketId();
}

void Session::resetQoSData()
{
    MutexLocked<QoSData> qos_locked = qos.lock();
    QoSData &q = *qos_locked;
    QoSData new_q(ThreadGlobals::getSettings()->maxQosMsgPendingPerClient);
    q = std::move(new_q);
}

/**
 * @brief Session::getDestroyOnDisconnect
 * @return
 *
 * MQTT5: Setting Clean Start to 1 and a Session Expiry Interval of 0, is equivalent to setting CleanSession to 1 in the MQTT Specification Version 3.1.1.
 */
bool Session::getDestroyOnDisconnect()
{
    return destroyOnDisconnect || expireNow();
}

void Session::setSessionProperties(uint16_t clientReceiveMax, uint32_t sessionExpiryInterval, bool clean_start, ProtocolVersion protocol_version)
{
    MutexLocked<QoSData> qos_locked = qos.lock();

    // Flow control is not part of the session state, so/but/and because we call this function every time a client connects, we reset it properly.
    qos_locked->resetFlowControlCounters(clientReceiveMax);

    this->sessionExpiryInterval = sessionExpiryInterval;

    if (protocol_version <= ProtocolVersion::Mqtt311)
        destroyOnDisconnect = clean_start;
    else
        destroyOnDisconnect = sessionExpiryInterval == 0;
}

void Session::setSessionExpiryInterval(uint32_t newVal)
{
    // This is only the case on disconnect, but there's no other place where this method is called (so far...)
    if (this->sessionExpiryInterval == 0 && newVal > 0)
    {
        throw ProtocolError("Setting a non-zero session expiry after it was 0 initially is a protocol error.", ReasonCodes::ProtocolError);
    }

    this->sessionExpiryInterval = newVal;
    this->destroyOnDisconnect = this->sessionExpiryInterval == 0;
}

void Session::setQueuedRemovalAt()
{
    this->removalQueuedAt = std::chrono::steady_clock::now();
    this->removalQueued = true;
}

uint32_t Session::getSessionExpiryInterval() const
{
    return this->sessionExpiryInterval;
}

uint32_t Session::getCurrentSessionExpiryInterval()
{
    if (!this->removalQueued || hasActiveClient())
        return this->sessionExpiryInterval;

    const std::chrono::seconds age = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - this->removalQueuedAt);
    const uint32_t ageInSeconds = age.count();
    const uint32_t result = ageInSeconds <= this->sessionExpiryInterval ? this->sessionExpiryInterval - age.count() : 0;
    return result;
}

bool Session::expireNow()
{
    return getCurrentSessionExpiryInterval() == 0;
}

void Session::setLocalPrefix(const std::optional<std::string> &s)
{
    // A work-around for prefixes of session being accessed cross-thread. The std::optional sets the 'engaged' flag last, so this works.
    if (this->local_prefix)
        return;

    this->local_prefix = s;
}

void Session::setRemotePrefix(const std::optional<std::string> &s)
{
    // A work-around for prefixes of session being accessed cross-thread. The std::optional sets the 'engaged' flag last, so this works.
    if (this->remote_prefix)
        return;

    this->remote_prefix = s;
}

