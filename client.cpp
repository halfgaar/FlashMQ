/*
This file is part of FlashMQ (https://www.flashmq.org)
Copyright (C) 2021-2023 Wiebe Cazemier

FlashMQ is free software: you can redistribute it and/or modify
it under the terms of The Open Software License 3.0 (OSL-3.0).

See LICENSE for license details.
*/

#include "client.h"

#include <cstring>
#include <sstream>
#include <iostream>
#include <cassert>
#include <chrono>
#include <netinet/tcp.h>

#include "constants.h"
#include "logger.h"
#include "utils.h"
#include "threadglobals.h"
#include "subscriptionstore.h"
#include "exceptions.h"
#include "settings.h"
#include "threaddata.h"
#include "globals.h"
#include "http.h"

StowedClientRegistrationData::StowedClientRegistrationData(bool clean_start, uint16_t clientReceiveMax, uint32_t sessionExpiryInterval) :
    clean_start(clean_start),
    clientReceiveMax(clientReceiveMax),
    sessionExpiryInterval(sessionExpiryInterval)
{

}

AsyncAuthResult::AsyncAuthResult(AuthResult result, const std::string authMethod, const std::string &authData) :
    result(result),
    authMethod(authMethod),
    authData(authData)
{

}

Client::WriteBuf::WriteBuf(size_t size, uint32_t maxOutgoingPacketSize) :
    buf(size),
    maxOutgoingPacketSize(maxOutgoingPacketSize)
{

}

void Client::WriteBuf::checkPressure(Client *client)
{
    const size_t limit = getMaxBufSize();
    checkPressure(limit, client);
}

void Client::WriteBuf::checkPressure(const size_t limit, Client *client)
{
    if (buf.getCapacity() > std::min<size_t>(limit * 100, 1073741824))
    {
        if (!pressuredAt)
        {
            client->logFormatStringQueued(LOG_WARNING,
                "Client '", std::placeholders::_1, "' write buffer size of ", buf.getCapacity(), " is more than 100 times allowed buffer size of ",
                limit, ". If this persists, client will be disconnected.");
            pressuredAt = std::chrono::steady_clock::now();
        }
        else if (pressuredAt.value() + std::chrono::minutes(3) < std::chrono::steady_clock::now())
        {
            const std::string err("Client exceeding 100 times max buf size of " + std::to_string(limit) + " for more than 3 minutes.");
            throw BadClientException(err);
        }
    }
    else
    {
        pressuredAt.reset();
    }
}

void Client::WriteBuf::forceResetUnderPressureWhenEmpty()
{
    if (!pressuredAt)
        return;

    if (buf.usedBytes() > 0)
        return;

    buf.resetCapacity(ThreadGlobals::getSettings()->clientInitialBufferSize);
    pressuredAt.reset();
}

uint32_t Client::WriteBuf::getMaxBufSize() const
{
    const Settings *settings = ThreadGlobals::getSettings();
    return maxBufSizeOverride.value_or(settings->clientMaxWriteBufferSize);
}

void Client::WriteBuf::updatePeakSize()
{
    this->peakSize = std::max<size_t>(this->peakSize, buf.usedBytes());
}

size_t Client::WriteBuf::getPeakSize()
{
    const size_t x = this->peakSize;
    this->peakSize = 0;
    return x;
}

size_t Client::WriteBuf::getFlushRemainderPeakSize()
{
    const size_t x = this->flushRemainderPeakSize;
    this->flushRemainderPeakSize = 0;
    return x;
}

void Client::WriteBuf::updateFlushRemainderPeakSize()
{
    this->flushRemainderPeakSize = std::max<size_t>(this->flushRemainderPeakSize, buf.usedBytes());
}

/**
 * @brief Client::Client
 * @param fd
 * @param threadData
 * @param ssl
 * @param websocket
 * @param haproxy
 * @param addr
 * @param settings The client is constructed in the main thread, so we need to use its settings copy
 * @param fuzzMode
 */
Client::Client(
        ClientType type, int fd, std::shared_ptr<ThreadData> threadData, FmqSsl &&ssl, ConnectionProtocol connectionProtocol,
        HaProxyMode haProxyMode, const struct sockaddr *addr, const Settings &settings, bool fuzzMode) :
    fd(fd),
    fuzzMode(fuzzMode),
    maxIncomingPacketSize(settings.maxPacketSize),
    maxQos(settings.maxQos),
    mqtt3QoSExceedAction(settings.mqtt3QoSExceedAction),
    maxIncomingTopicAliasValue(settings.maxIncomingTopicAliasValue), // Retaining snapshot of current setting, to not confuse clients when the setting changes.
    ioWrapper(std::move(ssl), connectionProtocol, settings.clientInitialBufferSize, this),
    readbuf(settings.clientInitialBufferSize),
    writebuf(settings.clientInitialBufferSize, settings.maxPacketSize),
    clientType(type),
    mHaProxyMode(haProxyMode),
    threadData(threadData),
    addr(addr)
{
    assert(fd == -1 || fd > 2);

    if (haProxyMode > HaProxyMode::Off)
        ioWrapper.setHaProxy();

    if (fd > -1)
    {
        int flags = fcntl(fd, F_GETFL);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    std::string haproxy_s;

    if (haProxyMode == HaProxyMode::On)
        haproxy_s = "/HAProxy";
    else if (haProxyMode >= HaProxyMode::HaProxyClientVerification)
        haproxy_s = "/HAProxySslClientVerification";

    const std::string ssl_s = this->ioWrapper.isSsl() ? "/SSL" : "/Non-SSL";
    const std::string websocket_s = connectionProtocol == ConnectionProtocol::WebsocketMqtt ? "/Websocket" : "";

    transportStr = formatString("TCP%s%s%s", haproxy_s.c_str(), websocket_s.c_str(), ssl_s.c_str());

    // Avoid giving this log line for dummy clients.
    if (addr && clientType != ClientType::LocalBridge)
    {
        logger->log(LOG_NOTICE) << "Accepting connection from: " << repr_endpoint();
    }
}

Client::~Client()
{
    // Dummy clients, that I sometimes need just because the interface demands it but there's not actually a client, have no thread.
    if (this->epoll_fd < 0)
        return;

    if (disconnectReason.empty())
        disconnectReason = "not specified";

    logger->logf(disconnectReasonLogLevel, "Removing client '%s'. Reason(s): %s", repr().c_str(), disconnectReason.c_str());

    std::shared_ptr<ThreadData> td = this->threadData.lock();

    if (td)
    {
        td->queueClientDisconnectActions(
                    authenticated, this->getClientId(), std::move(willPublish), std::move(session),
                    std::move(bridgeState), disconnectReason);
    }

    assert(!session);
    assert(!willPublish);

    if (fd.get() > 0) // this check is essentially for testing, when working with a dummy fd.
    {
        if (epoll_ctl(this->epoll_fd, EPOLL_CTL_DEL, fd.get(), NULL) != 0)
            logger->logf(LOG_ERR, "Removing fd %d of client '%s' from epoll produced error: %s", fd.get(), repr().c_str(), strerror(errno));
        this->epoll_fd = -1;
    }
}

void Client::addToEpoll(uint32_t events)
{
    if (this->epoll_fd > -1)
        return;

    auto owner_thread = threadData.lock();

    if (!owner_thread)
        return;

    struct epoll_event ev{};
    ev.data.fd = fd.get();
    ev.events = events;
    check<std::runtime_error>(epoll_ctl(owner_thread->getEpollFd(), EPOLL_CTL_ADD, fd.get(), &ev));

    this->epoll_fd = owner_thread->getEpollFd();
}

bool Client::isSslAccepted() const
{
    return ioWrapper.isSslAccepted();
}

bool Client::isSsl() const
{
    return ioWrapper.isSsl();
}

HaProxyStage Client::readHaProxyData()
{
    assert(this->ioWrapper.getHaProxyStage() != HaProxyStage::DoneOrNotNeeded);

    if (this->ioWrapper.getHaProxyStage() == HaProxyStage::HeaderPending)
    {
        const std::optional<FMQSockaddr> new_sock_addr = this->ioWrapper.readHaProxyHeader(this->fd.get());

        if (new_sock_addr)
            addr = new_sock_addr.value();
    }

    if (this->ioWrapper.getHaProxyStage() == HaProxyStage::AdditionalBytesPending)
    {
        this->ioWrapper.readHaProxyAdditionalData(this->fd.get());
    }

    return this->getHaProxyStage();
}

bool Client::getSslReadWantsWrite() const
{
    return ioWrapper.getSslReadWantsWrite();
}

bool Client::getSslWriteWantsRead() const
{
    return ioWrapper.getSslWriteWantsRead();
}

ProtocolVersion Client::getProtocolVersion() const
{
    return protocolVersion;
}

void Client::setProtocolVersion(ProtocolVersion version)
{
    this->protocolVersion = version;
}

void Client::connectToBridgeTarget(FMQSockaddr addr)
{
    this->lastActivity = std::chrono::steady_clock::now();

    std::shared_ptr<BridgeState> bridge = this->bridgeState.lock();

    if(!bridge)
        return;

    this->outgoingConnection = true;

    if (bridge->c.tcpNoDelay)
    {
        int tcp_nodelay_optval = 1;
        check<std::runtime_error>(setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &tcp_nodelay_optval, sizeof(tcp_nodelay_optval)));
    }

    addr.setPort(bridge->c.port);
    int rc = connect(fd.get(), addr.getSockaddr(), addr.getSize());

    if (rc < 0)
    {
        if (errno != EINPROGRESS)
           logger->logf(LOG_WARNING, "Client connect error: %s", strerror(errno));
        return;
    }
    assert(rc == 0);

    setBridgeConnected();
}

void Client::setMaxBufSizeOverride(uint32_t val)
{
    this->maxReadBufSizeOverride = val;

    auto locked = writebuf.lock();
    locked->maxBufSizeOverride = val;
}

void Client::startOrContinueSslHandshake()
{
    const bool acceptedBefore = isSslAccepted();

    ioWrapper.startOrContinueSslHandshake();

    if (!acceptedBefore && isSslAccepted())
    {
        ssl_version = ioWrapper.getSslVersion();

        if (this->outgoingConnection)
        {
            writeLoginPacket();
        }
    }
}

void Client::setDisconnectStage(DisconnectStage val)
{
    if (val <= this->disconnectStage)
        return;

    this->disconnectStage = val;
}

DisconnectStage Client::readFdIntoBuffer()
{
    if (this->disconnectStage == DisconnectStage::Now)
        return DisconnectStage::Now;

    IoWrapResult error = IoWrapResult::Success;
    int n = 0;
    while (readbuf.freeSpace() > 0 && (n = ioWrapper.readWebsocketAndOrSsl(fd.get(), readbuf.headPtr(), readbuf.maxWriteSize(), &error)) != 0)
    {
        if (n > 0)
        {
            readbuf.advanceHead(n);
        }

        if (error == IoWrapResult::Interrupted)
            continue;
        if (error == IoWrapResult::Wouldblock || error == IoWrapResult::Disconnected)
            break;

        // Make sure we either always have enough space for a next call of this method, or stop reading the fd.
        if (readbuf.freeSpace() == 0)
        {
            const Settings *settings = ThreadGlobals::getSettings();
            // I guess I should have just made a 'max buffer size' option, and not distinguish between read/write?
            const uint32_t maxBufSize = this->maxReadBufSizeOverride.value_or(settings->clientMaxWriteBufferSize);

            // We always grow for another iteration when there are still decoded websocket/SSL bytes, because epoll doesn't tell us that buffer has data.
            // Capacity is 1 bigger than max free space, so grow until a max-size packet fits, or a full buffer with a partial packet never drains.
            const auto bufcap = readbuf.getCapacity();
            if (bufcap * 2 <= maxBufSize || bufcap <= this->maxIncomingPacketSize || error == IoWrapResult::WantRead || ioWrapper.hasProcessedBufferedBytesToRead())
            {
                readbuf.doubleCapacity();
            }
            else
            {
                setReadyForReading(false);
                break;
            }
        }
    }

    if (error == IoWrapResult::Disconnected)
        return DisconnectStage::Now;

    lastActivity = std::chrono::steady_clock::now();
    return this->disconnectStage;
}

void Client::writeText(const std::string &text)
{
    assert(ioWrapper.getConnectionProtocol() == ConnectionProtocol::WebsocketMqtt || !authenticated );
    assert(ioWrapper.getWebsocketState() == WebsocketState::NotUpgraded);

    auto write_buf_locked = writebuf.lock();
    write_buf_locked->checkPressure(this);
    write_buf_locked->buf.writerange(text.begin(), text.end());
    setReadyForWriting(true, write_buf_locked);
}

void Client::writePing()
{
    auto write_buf_locked = writebuf.lock();
    write_buf_locked->checkPressure(this);
    write_buf_locked->buf.write(0b11000000, 0);
    setReadyForWriting(true, write_buf_locked);
}

PacketDropReason Client::writeMqttPacket(const MqttPacket &packet)
{
    // Warning: this method is called from all threads.

    assert(packet.packetType != PacketType::Reserved);

    const size_t packetSize = packet.getSizeIncludingNonPresentHeader();

    auto write_buf_locked = writebuf.lock();

    // "Where a Packet is too large to send, the Server MUST discard it without sending it and then behave as if it had completed
    // sending that Application Message [MQTT-3.1.2-25]." Note: application messages are separate from control packets.
    if (packet.packetType == PacketType::PUBLISH && packetSize > write_buf_locked->maxOutgoingPacketSize)
    {
        return PacketDropReason::BiggerThanPacketLimit;
    }

    // After introducing the client_max_write_buffer_size with low default, this makes it somewhat backwards compatible with the default big packet size.
    const uint32_t maxBufSize { write_buf_locked->getMaxBufSize() };
    const uint32_t growBufMaxTo = std::max<uint32_t>(maxBufSize, packetSize * 2);

    // Grow as far as we can. We have to make room for one MQTT packet.
    write_buf_locked->buf.ensureFreeSpace(packetSize, growBufMaxTo);

    // And drop a publish when it doesn't fit, even after resizing. This means we do allow pings and acks. And
    // QoS packet are queued and limited elsewhere.
    if (packet.packetType == PacketType::PUBLISH && packet.getQos() == 0 && packetSize > write_buf_locked->buf.freeSpace())
    {
        return PacketDropReason::BufferFull;
    }

    write_buf_locked->checkPressure(maxBufSize, this);
    packet.readIntoBuf(write_buf_locked->buf);
    write_buf_locked->updatePeakSize();

    if (packet.packetType == PacketType::PUBLISH)
    {
        ThreadGlobals::getThreadData()->sentMessageCounter.inc();
    }
    else if (packet.packetType == PacketType::DISCONNECT)
        setDisconnectStage(DisconnectStage::SendPendingAppData);

    setReadyForWriting(true, write_buf_locked);

    return PacketDropReason::Success;
}

PacketDropReason Client::writeMqttPacketAndBlameThisClient(
    PublishCopyFactory &copyFactory, uint8_t max_qos, uint16_t packet_id, bool retain, uint32_t subscriptionIdentifier,
    const std::optional<std::string> &topic_override)
{
    assert(max_qos == 0 || packet_id > 0);

    uint16_t topic_alias = 0;
    uint16_t topic_alias_next = 0;
    bool skip_topic = false;

    /*
     * Required for two reasons:
     *
     * 1) Upon first use of an alias, we need to hold the lock until we know the packet is actually not dropped.
     * 2) Upon first use of an alias, we need to make sure another sender using the same topic won't get
     *    their packet sent first.
     *
     * I'm not fully happy that by doing this, we'll be holding two mutexes at the same time: this one and the buffer
     * write mutex, but it's OK for now. They are never locked in opposite order, so deadlocks shouldn't happen.
     */
    MutexLocked<Client::OutgoingTopicAliases> locked_aliases_extended;

    const std::string &topic = topic_override.value_or(copyFactory.getTopic());

    if (protocolVersion >= ProtocolVersion::Mqtt5 && this->maxOutgoingTopicAliasValue > 0)
    {
        MutexLocked<Client::OutgoingTopicAliases> locked_aliases = outgoingTopicAliases.lock();

        auto alias_pos = locked_aliases->aliases.find(topic);

        if (alias_pos != locked_aliases->aliases.end())
        {
            topic_alias = alias_pos->second;
            skip_topic = true;
        }
        else if (locked_aliases->cur_alias < this->maxOutgoingTopicAliasValue)
        {
            topic_alias_next = locked_aliases->cur_alias + 1;
            topic_alias = topic_alias_next;

            locked_aliases_extended = std::move(locked_aliases);
        }
    }

    MqttPacket *p = copyFactory.getOptimumPacket(max_qos, this->protocolVersion, topic_alias, skip_topic, subscriptionIdentifier, topic_override);

    assert(static_cast<bool>(p->getQos()) == static_cast<bool>(max_qos));
    assert(PublishCopyFactory::getPublishLayoutCompareKey(this->protocolVersion, p->getQos()) ==
           PublishCopyFactory::getPublishLayoutCompareKey(p->getProtocolVersion(), p->getQos()));

    if (p->getQos() > 0)
    {
        // This may change the packet ID and QoS of the incoming packet for each subscriber, but because we don't store that packet anywhere,
        // that should be fine.
        p->setPacketId(packet_id);
        p->setQos(copyFactory.getEffectiveQos(max_qos));
    }

    p->setRetain(retain);

    PacketDropReason dropReason = writeMqttPacketAndBlameThisClient(*p);

    if (dropReason == PacketDropReason::Success && topic_alias_next > 0)
    {
        locked_aliases_extended->aliases[topic] = topic_alias_next;
        locked_aliases_extended->cur_alias = topic_alias_next;
    }

    return dropReason;
}

// Helper method to avoid the exception ending up at the sender of messages, which would then get disconnected.
PacketDropReason Client::writeMqttPacketAndBlameThisClient(const MqttPacket &packet)
{
    try
    {
        return this->writeMqttPacket(packet);
    }
    catch (std::exception &ex)
    {
        std::shared_ptr<ThreadData> td = this->threadData.lock();
        if (td)
        {
            const std::string err(ex.what());
            td->removeClientQueued(fd.get(), this, err);
        }

        return PacketDropReason::ClientError;
    }
}

// Ping responses are always the same, so hardcoding it for optimization.
void Client::writePingResp()
{
    auto write_buf_locked = writebuf.lock();
    write_buf_locked->checkPressure(this);
    write_buf_locked->buf.write(0b11010000, 0);
    setReadyForWriting(true, write_buf_locked);
}

void Client::writeLoginPacket()
{
    std::shared_ptr<BridgeState> config = this->bridgeState.lock();

    if (!config)
        throw std::runtime_error("No bridge config in bridge?");

    Connect connectInfo(protocolVersion, clientid);
    connectInfo.username = config->c.remote_username;
    connectInfo.password = config->c.remote_password;
    connectInfo.clean_start = config->c.remoteCleanStart;
    connectInfo.keepalive = config->c.keepalive;
    connectInfo.sessionExpiryInterval = config->c.remoteSessionExpiryInterval;
    connectInfo.maxIncomingTopicAliasValue = config->c.maxIncomingTopicAliases;
    connectInfo.bridgeProtocolBit = config->c.bridgeProtocolBit;
    connectInfo.fmq_client_group_id = config->c.getFmqClientGroupId();
    connectInfo.clientid_prefix = config->c.clientidPrefix;

    MqttPacket pack(connectInfo);
    writeMqttPacket(pack);
}

void Client::writeBufIntoFd()
{
    auto write_buf_locked = writebuf.lock(std::try_to_lock);
    if (!write_buf_locked.get_lock().owns_lock())
        return;

    // We can abort the write; the client is about to be removed anyway.
    if (this->disconnectStage == DisconnectStage::Now)
        return;

    IoWrapResult error = IoWrapResult::Success;
    int n;
    while (write_buf_locked->buf.usedBytes() > 0 || ioWrapper.hasPendingWrite())
    {
        n = ioWrapper.writeWebsocketAndOrSsl(fd.get(), write_buf_locked->buf.tailPtr(), write_buf_locked->buf.maxReadSize(), &error);

        if (n > 0)
            write_buf_locked->buf.advanceTail(n);

        if (error == IoWrapResult::Interrupted)
            continue;
        if (error == IoWrapResult::Wouldblock)
            break;
    }

    write_buf_locked->forceResetUnderPressureWhenEmpty();

    const bool data_pending = write_buf_locked->buf.usedBytes() > 0 || ioWrapper.hasPendingWrite() || error == IoWrapResult::Wouldblock;
    write_buf_locked->updateFlushRemainderPeakSize();

    if (this->disconnectStage == DisconnectStage::SendPendingAppData && !data_pending)
    {
        this->disconnectStage = DisconnectStage::Now;
    }

    setReadyForWriting(data_pending, write_buf_locked);
}

const FMQSockaddr &Client::getAddr() const
{
    return this->addr;
}

std::string Client::keepaliveText() const
{
    const std::string val = this->keepalive.has_value() ? std::to_string(this->keepalive.value()) + "s" : "none";
    return val;
}

std::string Client::repr()
{
    std::string transport(this->transportStr);

    if (!ssl_version.empty())
    {
        transport = transport + " (" + ssl_version + ")";
    }

    if (this->protocolVersion == ProtocolVersion::None)
    {
        std::ostringstream oss;
        oss << "[fd=" << fd.get() << ", transport='" << transport << "', address='" << this->addr.getText() << "']";
        return oss.str();
    }

    std::string bridge;

    if (clientType == ClientType::Mqtt3DefactoBridge)
        bridge = "Mqtt3Bridge ";
    else if (clientType == ClientType::LocalBridge)
        bridge = "LocalBridge ";

    std::string fmq_client_group_id_part;

    if (this->fmq_client_group_id)
    {
        fmq_client_group_id_part.append("fmq_client_group_id='");
        fmq_client_group_id_part.append(redact_right(this->fmq_client_group_id.value()));
        fmq_client_group_id_part.append("', ");
    }

    std::string s = formatString(
        "[%sClientID='%s', %susername='%s', fd=%d, keepalive=%s, transport='%s', address='%s', prot=%s, clean=%d]",
        bridge.c_str(), clientid.c_str(), fmq_client_group_id_part.c_str(), username.c_str(), fd.get(), keepaliveText().c_str(),
        transport.c_str(), this->addr.getText().c_str(), protocolVersionString(protocolVersion).c_str(), this->clean_start);

    return s;
}

std::string Client::repr_endpoint()
{
    std::string s = formatString("address='%s', transport='%s', fd=%d",
                                 this->addr.getText().c_str(), this->transportStr.c_str(), fd.get());
    return s;
}

/**
 * @brief Returns whether this connection has expired or not. Logic depends on whether it's authenticated or not.
 * @return
 *
 * Before a client is authenticated, the keep-alive value is either absent or not yet trusted. Therefore in
 * the pre-auth stage, there is other logic.
 *
 * [MQTT-3.1.2-24]: "If the Keep Alive value is non-zero and the Server does not receive a Control Packet from the
 * Client within one and a half times the Keep Alive time period, it MUST disconnect the Network Connection to
 * the Client as if the network had failed."
 */
bool Client::connectionExpired() const
{
    if (mAuthPendingSince)
        return mAuthPendingSince.value() + AUTHENTICATION_TIMEOUT < std::chrono::steady_clock::now();

    auto timeout = getKeepAliveTimeout();

    if (!timeout.has_value())
        return false;

    const std::chrono::time_point<std::chrono::steady_clock> now = std::chrono::steady_clock::now();
    bool result = (lastActivity + timeout.value()) < now;
    return result;
}

std::optional<std::chrono::seconds> Client::getKeepAliveTimeout() const
{
    if (!keepalive.has_value())
        return {};

    std::chrono::seconds timeout { keepalive.value() + keepalive.value()/2 };
    return timeout;
}

void Client::resetBuffersIfEligible()
{
    const Settings *settings = ThreadGlobals::getSettings();
    const size_t initialBufferSize = settings->clientInitialBufferSize;

    readbuf.resetCapacityIfEligable(initialBufferSize);
    ioWrapper.resetBuffersIfEligible();

    auto write_buf_locked = writebuf.lock();
    write_buf_locked->buf.resetCapacityIfEligable(initialBufferSize);
}

size_t Client::getWriteBufPeakSize()
{
    auto l = writebuf.lock();
    return l->getPeakSize();
}

size_t Client::getWriteBufFlushRemainderPeakSize()
{
    auto l = writebuf.lock();
    return l->getFlushRemainderPeakSize();
}

void Client::setTopicAlias(const uint16_t alias_id, const std::string &topic)
{
    if (alias_id == 0)
        throw ProtocolError("Client tried to set topic alias 0, which is a protocol error.", ReasonCodes::ProtocolError);

    if (topic.empty())
        return;

    // The specs actually say "The Client MUST NOT send a Topic Alias [...] to the Server greater than this value [Topic Alias Maximum]". So, it's not about count.
    if (alias_id > this->maxIncomingTopicAliasValue)
        throw ProtocolError(formatString("Client tried to set more topic aliases than the server max of %d per client", this->maxIncomingTopicAliasValue),
                            ReasonCodes::TopicAliasInvalid);

    this->incomingTopicAliases[alias_id] = topic;
}

const std::string &Client::getTopicAlias(const uint16_t id) const
{
    auto pos = this->incomingTopicAliases.find(id);

    if (pos == this->incomingTopicAliases.end())
        throw ProtocolError("Requesting topic alias ID (" + std::to_string(id) + ") that wasn't set before.", ReasonCodes::TopicAliasInvalid);

    return pos->second;
}

/**
 * @brief We use this for doing the checks on client traffic, as opposed to using settings.maxPacketSize, because the latter than change on config reload,
 *        possibly resulting in exceeding what the other side uses as maximum.
 * @return
 */
uint32_t Client::getMaxIncomingPacketSize() const
{
    return this->maxIncomingPacketSize;
}

/**
 * @brief We use this to send back in the connack, so we know we don't race with the value from settings, which may change during the connection handshake.
 * @return
 */
uint16_t Client::getMaxIncomingTopicAliasValue() const
{
    return this->maxIncomingTopicAliasValue;
}

void Client::sendOrQueueWill()
{
    if (this->threadData.expired())
        return;

    if (!this->willPublish)
        return;

    globals->subscriptionStore.queueOrSendWillMessage(willPublish, session);
    this->willPublish.reset();
}

/**
 * @brief Client::setRegistrationData sets parameters for the session to be registered. We set them as arguments here to
 * possibly use later, because with extended authentication, session registration doesn't happen on the first CONNECT packet.
 * @param clean_start
 * @param maxQosPackets
 * @param sessionExpiryInterval
 */
void Client::setRegistrationData(bool clean_start, uint16_t client_receive_max, uint32_t sessionExpiryInterval)
{
    this->clean_start = clean_start;
    this->registrationData = std::make_unique<StowedClientRegistrationData>(clean_start, client_receive_max, sessionExpiryInterval);
}

const std::unique_ptr<StowedClientRegistrationData> &Client::getRegistrationData() const
{
    return this->registrationData;
}

void Client::clearRegistrationData()
{
    this->registrationData.reset();
}

void Client::stageOrSendSubAck(const std::shared_ptr<Client> &this_client, SubAckAction &&action)
{
    (void)this_client;
    assert(this == this_client.get());

    if (action.mAckCountDown == 0)
    {
        sendSubAck(action);
        return;
    }

    const uint16_t packid = action.mPacketId;

    ThreadGlobals::getThreadData()->queueSubackReleaseTimeout(action.mSubAckReleaseTrigger);

    auto result = stagedSubAcks.insert({packid, std::move(action)});
    if (!std::get<bool>(result))
    {
        logger->log(LOG_WARNING)
            << "stageOrSendSubAck (" << clientid << "): staged SUBACK with id " << packid << " is already exists (id reused). This is probabaly a bug in the client. "
            << "Replying directly instead of staging.";
        sendSubAck(action);
        return;
    }
}

void Client::decrementStagedSubAckAndSend(const uint16_t packetId, bool force)
{
    assert(this->threadData.lock()->thread_id == pthread_self());

    auto pos = stagedSubAcks.find(packetId);

    if (pos == stagedSubAcks.end())
        return;

    if (--pos->second.mAckCountDown == 0 || force)
    {
        const SubAckAction x(std::move(pos->second));
        stagedSubAcks.erase(pos);
        sendSubAck(x);
    }
}

/**
 * @brief Client::stageConnack saves the success connack for later use.
 * @param c
 *
 * The connack to be generated is known on the initial connect packet, but in extended authentication, the client won't get it
 * until the authentication is complete.
 */
void Client::stageConnack(std::unique_ptr<ConnAck> &&c)
{
    this->stagedConnack = std::move(c);
}

void Client::sendConnackSuccess()
{
    if (!stagedConnack)
    {
        throw ProtocolError("Programming bug: trying to send a prepared connack when there is none.", ReasonCodes::ProtocolError);
    }

    ConnAck &connAck = *this->stagedConnack.get();
    MqttPacket response(connAck);
    writeMqttPacket(response);
    logger->logf(LOG_NOTICE, "Client '%s' logged in successfully", repr().c_str());
    this->stagedConnack.reset();
}

void Client::sendConnackDeny(ReasonCodes reason)
{
    ConnAck connDeny(protocolVersion, reason, false);
    MqttPacket response(connDeny);
    setDisconnectReason("Access denied");
    setDisconnectStage(DisconnectStage::SendPendingAppData);
    writeMqttPacket(response);
    logger->logf(LOG_NOTICE, "User '%s' access denied", username.c_str());
}

void Client::addAuthReturnDataToStagedConnAck(const std::string &authData)
{
    if (authData.empty())
        return;

    if (!stagedConnack)
    {
        throw ProtocolError("Programming bug: trying to add auth return data when there is no staged connack.", ReasonCodes::ProtocolError);
    }

    stagedConnack->propertyBuilder->writeAuthenticationData(authData);
}

void Client::setExtendedAuthenticationMethod(const std::string &authMethod)
{
    this->extendedAuthenticationMethod = authMethod;
}

const std::string &Client::getExtendedAuthenticationMethod() const
{
    return this->extendedAuthenticationMethod;
}

std::shared_ptr<ThreadData> Client::lockThreadData()
{
    return this->threadData.lock();
}

void Client::setBridgeState(std::shared_ptr<BridgeState> bridgeState)
{
    this->bridgeState = bridgeState;
    this->outgoingConnection = true;
    this->clientType = ClientType::LocalBridge;

    if (bridgeState)
    {
        this->protocolVersion = bridgeState->c.protocolVersion;
        this->clean_start = bridgeState->c.localCleanStart;
        this->clientid = bridgeState->c.getClientid();
        this->fmq_client_group_id = bridgeState->c.getFmqClientGroupId();
        this->client_id_prefix = bridgeState->c.clientidPrefix;
        this->username = bridgeState->c.local_username.value_or(std::string());
        this->keepalive = bridgeState->c.keepalive;
        this->addr.setAddressName(bridgeState->c.address);

        // Not setting maxOutgoingTopicAliasValue, because that must remain 0 until the other side says (in the connack) we can uses aliases.
        this->maxIncomingTopicAliasValue = bridgeState->c.maxIncomingTopicAliases;

        if (bridgeState->c.tlsMode > BridgeTLSMode::None)
        {
            const int mode = bridgeState->c.tlsMode == BridgeTLSMode::On ? SSL_VERIFY_PEER : SSL_VERIFY_NONE;
            ioWrapper.setSslVerify(mode, bridgeState->c.address);
        }
    }
}

bool Client::isOutgoingConnection() const
{
    return this->outgoingConnection;
}

std::shared_ptr<BridgeState> Client::getBridgeState()
{
    return this->bridgeState.lock();
}

void Client::setBridgeConnected()
{
    this->outgoingConnectionEstablished = true;

    std::shared_ptr<BridgeState> bridge = this->bridgeState.lock();

    if (bridge)
    {
        bridge->dnsResults.clear();
    }

    if (isSsl())
        this->startOrContinueSslHandshake();
    else
        this->writeLoginPacket();
}

void Client::detectOutgoingConnectionEstablished()
{
    int error = 0;
    socklen_t optlen = sizeof(int);
    int rc = getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &error, &optlen);

    if (rc == 0 && error == 0)
    {
        setBridgeConnected();
    }

    if (error > 0 && error != EINPROGRESS)
        throw BadClientException(strerror(error), LOG_WARNING);
}

bool Client::getOutgoingConnectionEstablished() const
{
    return this->outgoingConnectionEstablished;
}

void Client::setClientType(ClientType val)
{
    this->clientType = val;

    if (!session)
        return;

    session->setClientType(val);
}

#ifndef NDEBUG
/**
 * @brief IoWrapper::setFakeUpgraded().
 */
void Client::setFakeUpgraded()
{
    ioWrapper.setFakeUpgraded();
}
#endif

void Client::setReadyForWriting(bool val)
{
    auto write_buf_locked = writebuf.lock();
    setReadyForWriting(val, write_buf_locked);
}

void Client::setReadyForWriting(bool val, MutexLocked<WriteBuf> &writebuf)
{
#ifndef NDEBUG
    if (fuzzMode)
        return;
#endif

#ifdef TESTING
    if (fd.get() == 0)
        return;
#endif

    if (this->disconnectStage == DisconnectStage::Now)
        return;

    if (ioWrapper.getSslReadWantsWrite())
        val = true;

    // This looks a bit like a race condition, but all calls to this method should be under lock of writeBufMutex, so it should be OK.
    if (val == writebuf->readyForWriting)
        return;

    writebuf->readyForWriting = val;

    struct epoll_event ev {};
    ev.data.fd = fd.get();
    ev.events = readyForReading*EPOLLIN | val*EPOLLOUT;
    check<std::runtime_error>(epoll_ctl(this->epoll_fd, EPOLL_CTL_MOD, fd.get(), &ev));
}

void Client::setReadyForReading(bool val)
{
#ifndef NDEBUG
    if (fuzzMode)
        return;
#endif

#ifdef TESTING
    if (fd.get() == 0)
        return;
#endif

    if (this->disconnectStage == DisconnectStage::Now)
        return;

    // This looks a bit like a race condition, but all calls to this method are from a threads's event loop, so we should be OK.
    if (val == this->readyForReading)
        return;

    readyForReading = val;

    struct epoll_event ev {};
    ev.data.fd = fd.get();

    {
        auto write_buf_locked = writebuf.lock();
        ev.events = readyForReading*EPOLLIN | write_buf_locked->readyForWriting*EPOLLOUT;
        check<std::runtime_error>(epoll_ctl(this->epoll_fd, EPOLL_CTL_MOD, fd.get(), &ev));
    }
}

void Client::setAddr(const std::string &address)
{
    const Settings *settings = ThreadGlobals::getSettings();

    if (!settings->matchAddrWithSetRealIpFrom(this->addr.getSockaddr()))
        return;

    addr.setAddress(address);
}

void Client::sendSubAck(const SubAckAction &action)
{
    /*
     * Writing the suback here, as opposed to before adding subscriptions way back in the calling context, means the client may
     * have already received packets that match the subscription. That should not be a problem, because the spec says:
     *
     * "The Server is permitted to start sending PUBLISH packets matching the Subscription before the Server sends the SUBACK packet."
     */
    SubAck subAck(this->protocolVersion, action.mPacketId, action.mResponseCodes);
    MqttPacket response(subAck);
    writeMqttPacket(response);

    action.mSubAckReleaseTrigger.mark_sent();

    auto session = getSession();

    for (const DeferredRetainedSending &d : action.mRetainedSending)
    {
        globals->subscriptionStore.giveClientRetainedMessages(session, d.mSubtopics, d.mQos, d.mSubscriptionIdentifier);
    }
}

bool Client::tryAcmeRedirect()
{
    if (authenticated)
        return false;

    if (isSsl())
        return false;

    if (getConnectionProtocol() == ConnectionProtocol::AcmeOnly && !acmeRedirectUrl)
        throw std::runtime_error("ACME-only client has no redirect URL.");

    if (!acmeRedirectUrl)
        return false;

    std::optional<HttpRequest> req = parseHttpHeader(readbuf);

    if (!req)
        return false;

    if (!req.value())
        return false;

    const HttpRequest::Data &d = req.value().value();

    if (startsWith(d.request, "/.well-known/acme-challenge/"))
    {
        respondWithRedirectURL(d.request);
        return true;
    }

    return false;
}

void Client::respondWithRedirectURL(const std::string &request)
{
    if (!acmeRedirectUrl)
        throw std::runtime_error("Trying to redirect ACME without URL defined.");

    std::string redirected_request = *acmeRedirectUrl;
    rtrim(redirected_request, '/');
    redirected_request.append(request);

    std::string response = generateRedirect(redirected_request);
    writeText(response);
    setDisconnectReason("Redirecting ACME request");
    setDisconnectStage(DisconnectStage::SendPendingAppData);
}

void Client::bufferToMqttPackets(std::vector<MqttPacket> &packetQueueIn, std::shared_ptr<Client> &sender)
{
    MqttPacket::bufferToMqttPackets(readbuf, packetQueueIn, sender);
    setReadyForReading(readbuf.freeSpace() > 0);
}

void Client::setClientProperties(
    ProtocolVersion protocolVersion, const std::string &clientId, const std::optional<std::string> &fmq_client_group_id, const std::string username,
    bool connectPacketSeen, std::optional<uint16_t> keepalive)
{
    const Settings *settings = ThreadGlobals::getSettings();

    setClientProperties(protocolVersion, clientId, fmq_client_group_id, username, connectPacketSeen, keepalive, settings->maxPacketSize, 0);
}


void Client::setClientProperties(
    ProtocolVersion protocolVersion, const std::string &clientId, const std::optional<std::string> &fmq_client_group_id, const std::string username,
    bool connectPacketSeen, std::optional<uint16_t> keepalive, uint32_t maxOutgoingPacketSize, uint16_t maxOutgoingTopicAliasValue)
{
    this->protocolVersion = protocolVersion;
    this->clientid = clientId;
    if (!this->fmq_client_group_id)
        this->fmq_client_group_id = fmq_client_group_id;
    this->username = username;
    this->connectPacketSeen = connectPacketSeen;
    this->keepalive = keepalive;
    this->maxOutgoingTopicAliasValue = maxOutgoingTopicAliasValue;

    {
        auto write_buf_locked = writebuf.lock();
        write_buf_locked->maxOutgoingPacketSize = maxOutgoingPacketSize;
    }
}

void Client::setClientProperties(bool connectPacketSeen, std::optional<uint16_t> keepalive, uint32_t maxOutgoingPacketSize, uint16_t maxOutgoingTopicAliasValue, bool supportsRetained)
{
    if (logger->wouldLog(LOG_DEBUG))
    {
        logger->log(LOG_DEBUG) << "Client '" << repr() << "' properties set: keep_alive=" << keepaliveText() << ", max_outgoing_packet_size=" << maxOutgoingPacketSize
                               << ", max_outgoing_topic_aliases=" << maxOutgoingTopicAliasValue << ".";
    }

    this->connectPacketSeen = connectPacketSeen;
    this->keepalive = keepalive;
    this->maxOutgoingTopicAliasValue = maxOutgoingTopicAliasValue;
    this->supportsRetained = supportsRetained;

    {
        auto write_buf_locked = writebuf.lock();
        write_buf_locked->maxOutgoingPacketSize = maxOutgoingPacketSize;
    }
}

void Client::setClientIdPrefix(const std::optional<std::string> &p)
{
    assert(!this->client_id_prefix);

    if (p && (p.value().empty() || !startsWith(this->clientid, p.value())))
        throw ProtocolError("Client ID prefix must a substring of client ID", ReasonCodes::ImplementationSpecificError);

    this->client_id_prefix = p;
}

void Client::setPreAssignedFmqClientGroup(const std::string &s)
{
    assert(!this->pre_assigned_routing_group);
    this->pre_assigned_routing_group = true;
    this->fmq_client_group_id = s;
}

bool Client::hasPreAssignedRoutingGroup()
{
    return this->pre_assigned_routing_group;
}

void Client::stageWill(WillPublish &&willPublish)
{
    this->stagedWillPublish = std::make_shared<WillPublish>(std::move(willPublish));
    this->stagedWillPublish->client_id = this->clientid;
    this->stagedWillPublish->username = this->username;
}

void Client::setWillFromStaged()
{
    this->willPublish = std::move(stagedWillPublish);
}

void Client::assignSession(const std::shared_ptr<Session> &session)
{
    this->session = session;
}

std::shared_ptr<Session> Client::getSession()
{
    if (!this->session)
        throw std::runtime_error("Client has no session in getSession(). It was probably meant to be discarded.");

    return this->session;
}

void Client::setDisconnectReason(const std::string &reason, const int logLevel)
{
#ifndef TESTING // Because of testing trickery, we can't assert this in testing.
#ifndef NDEBUG
    auto td = this->threadData.lock();
    if (td)
    {
        assert(pthread_self() == td->thread_id);
    }
#endif
#endif

    if (!this->disconnectReason.empty())
        this->disconnectReason += ", ";
    this->disconnectReason.append(reason);

    // Purposefully disallow downgrading it again.
    if (logLevel > this->disconnectReasonLogLevel)
        this->disconnectReasonLogLevel = logLevel;
}

void Client::setExpirationReason()
{
    using namespace std::chrono;

    if (mAuthPendingSince)
    {
        const std::string msg("Authentication not completed within " + std::to_string(AUTHENTICATION_TIMEOUT.count()) + "s.");
        setDisconnectReason(msg);
        return;
    }

    seconds secondsSinceLastActivity = duration_cast<seconds>(steady_clock::now() - lastActivity);
    std::ostringstream oss;
    oss << "Keep-alive expired: authenticated=" << this->authenticated << ", keep-alive=" << keepaliveText()
        << ", last activity=" << secondsSinceLastActivity.count() << " seconds ago.";
    setDisconnectReason(oss.str());
}

void Client::setDisconnectReasonFromSocketError()
{
    int error = 0;
    socklen_t errlen = sizeof(error);
    if (getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &error, &errlen) == 0)
    {
       setDisconnectReason(strerror(error));
    }
}

/**
 * @brief Client::getSecondsTillKeepAliveAction gets the amount of seconds from now at which this client should be killed when
 * it was quiet, or in case of outgoing client, when a new ping is required.
 * @return
 *
 * "If the Keep Alive value is non-zero and the Server does not receive an MQTT Control Packet from the Client within one and a
 * half times the Keep Alive time period, it MUST close the Network Connection to the Client as if the network had failed [MQTT-3.1.2-22].
 */
std::chrono::seconds Client::getSecondsTillKeepAliveAction() const
{
    if (isOutgoingConnection())
        return std::chrono::seconds(this->keepalive.value_or(120));

    if (!this->authenticated)
        return UNAUTHENTICATED_RECHECK_INTERVAL;

    const std::chrono::seconds timeout = getKeepAliveTimeout().value_or(std::chrono::seconds(300));
    const std::chrono::time_point<std::chrono::steady_clock> kill_at = this->lastActivity + timeout + std::chrono::seconds(2);

    std::chrono::seconds secondsTillKillTime = std::chrono::duration_cast<std::chrono::seconds>(kill_at - std::chrono::steady_clock::now());
    return std::max(secondsTillKillTime, std::chrono::seconds::zero());
}

const std::optional<std::string> &Client::getLocalPrefix() const
{
    if (!this->session)
        throw std::runtime_error("Client has no session in getSession(). It was probably meant to be discarded.");

    return session->getLocalPrefix();
}

const std::optional<std::string> &Client::getRemotePrefix() const
{
    if (!this->session)
        throw std::runtime_error("Client has no session in getSession(). It was probably meant to be discarded.");

    return session->getRemotePrefix();
}

void Client::clearWill()
{
    willPublish.reset();
    stagedWillPublish.reset();

    if (session)
        session->clearWill();
}

void Client::setAuthenticated(bool value)
{
    authenticated = value;

    if (value)
        mAuthPendingSince.reset();
}

void Client::startAuthPending()
{
    this->mAuthPendingSince = std::chrono::steady_clock::now();
}

std::string Client::getClientIdOrPrefix() const
{
    return client_id_prefix.value_or(clientid);
}

void Client::setClientId(const std::string &id)
{
    this->clientid = id;
}

std::string &Client::getMutableUsername()
{
    return this->username;
}

void Client::setSslVerify(X509ClientVerification verificationMode)
{
    const int mode = verificationMode > X509ClientVerification::None ? SSL_VERIFY_PEER : SSL_VERIFY_NONE;
    this->x509ClientVerification = verificationMode;
    ioWrapper.setSslVerify(mode, "");
}

std::optional<std::string> Client::getUsernameFromPeerCertificate()
{
    if (!ioWrapper.isSsl() || x509ClientVerification == X509ClientVerification::None)
        return std::optional<std::string>();

    X509Manager client_cert = ioWrapper.getPeerCertificate();

    if (!client_cert)
        throw ProtocolError("Client did not provide X509 peer certificate", ReasonCodes::BadUserNameOrPassword);

    auto *x509_name = X509_get_subject_name(client_cert.get());
    int index = X509_NAME_get_index_by_NID(x509_name, NID_commonName, -1);

    if (index < 0)
        return std::optional<std::string>();

    auto *name_entry = X509_NAME_get_entry(x509_name, index);

    if (!name_entry)
        throw std::runtime_error("X509_NAME_get_entry failed. This should be impossible.");

    auto *asn1_string = X509_NAME_ENTRY_get_data(name_entry);

    if (!asn1_string)
        throw std::runtime_error("Cannot obtain asn1 string from x509 certificate.");

    const auto len = ASN1_STRING_length(asn1_string);
    const unsigned char *str = ASN1_STRING_get0_data(asn1_string);

    if (!str)
        throw std::runtime_error("ASN1_STRING_get0_data failed. This should be impossible.");

    std::vector<unsigned char> str_data(str, str + len);
    std::string username = make_string(str_data, 0, len);

    if (!isValidUtf8(username))
        throw ProtocolError("Common name from peer certificate is not valid UTF8.", ReasonCodes::MalformedPacket);

    return username;
}

X509ClientVerification Client::getX509ClientVerification() const
{
    return x509ClientVerification;
}

void Client::setAllowAnonymousOverride(const AllowListenerAnonymous allow)
{
    allowAnonymousOverride = allow;
}

AllowListenerAnonymous Client::getAllowAnonymousOverride() const
{
    return allowAnonymousOverride;
}

void Client::setAcmeRedirect(const std::optional<std::string> &url)
{
    if (url)
        this->acmeRedirectUrl = std::make_unique<std::string>(url.value());
}

void Client::addPacketToAfterAsyncQueue(MqttPacket &&p)
{
    if (!packetQueueAfterAsync)
        packetQueueAfterAsync = std::make_unique<std::vector<MqttPacket>>();

    if (packetQueueAfterAsync->size() > 64)
        throw ProtocolError("Client sending too many packets without waiting for CONNACK. This is likely an abuser", ReasonCodes::ImplementationSpecificError);

    packetQueueAfterAsync->push_back(std::move(p));
}

void Client::handleAfterAsyncQueue(std::shared_ptr<Client> &sender)
{
    if (!this->asyncAuthenticating)
        return;

    this->asyncAuthenticating = false;

    if (!this->packetQueueAfterAsync)
        return;

    std::unique_ptr<std::vector<MqttPacket>> packets = std::move(this->packetQueueAfterAsync);
    this->packetQueueAfterAsync.reset();

    for (MqttPacket &p : *packets)
    {
        p.handle(sender);
    }
}

void Client::setAsyncAuthResult(const AsyncAuthResult &v)
{
    this->asyncAuthResult = std::make_unique<AsyncAuthResult>(v);
    setReadyForWriting(true);
}

std::unique_ptr<AsyncAuthResult> Client::stealAsyncAuthResult()
{
    std::unique_ptr<AsyncAuthResult> r(std::move(this->asyncAuthResult));
    this->asyncAuthResult.reset();
    return r;
}



