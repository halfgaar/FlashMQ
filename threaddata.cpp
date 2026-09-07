/*
This file is part of FlashMQ (https://www.flashmq.org)
Copyright (C) 2021-2023 Wiebe Cazemier

FlashMQ is free software: you can redistribute it and/or modify
it under the terms of The Open Software License 3.0 (OSL-3.0).

See LICENSE for license details.
*/

#include "threaddata.h"
#include <string>
#include <sstream>
#include <cassert>

#include "globalstats.h"
#include "subscriptionstore.h"
#include "mainapp.h"
#include "utils.h"
#include "threadloop.h"

void logStringStreamQueuedHelper(std::ostringstream &oss, Client *client)
{
    oss << client->repr();
}

KeepAliveCheck::KeepAliveCheck(const std::shared_ptr<Client> client) :
    client(client)
{

}

QueuedRetainedMessage::QueuedRetainedMessage(const Publish &p, const std::vector<std::string> &subtopics, const std::chrono::time_point<std::chrono::steady_clock> limit) :
    p(p),
    subtopics(subtopics),
    limit(limit)
{

}

ThreadData::ThreadData(int threadnr, const Settings &settings, const std::shared_ptr<PluginLoader> &pluginLoader, const std::weak_ptr<MainApp> mainApp) :
    epollfd(check<std::runtime_error>(epoll_create(999))),
    pluginLoader(pluginLoader),
    settingsLocalCopy(settings),
    authentication(settingsLocalCopy),
    threadnr(threadnr),
    processLazySubscriptionAffectedThreadsFd(eventfd(0, EFD_NONBLOCK)),
    lazySubscriptionsEventFd(eventfd(0, EFD_NONBLOCK)),
    subacksEventFd(eventfd(0, EFD_NONBLOCK)),
    mMainApp(mainApp)
{
    logger = Logger::getInstance();

    taskEventFd = eventfd(0, EFD_NONBLOCK);
    disconnectingAllEventFd = eventfd(0, EFD_NONBLOCK);

    randomish.seed(get_random_int<unsigned long>());

    auto all_event_fds = {
        taskEventFd, disconnectingAllEventFd, pub->acceptQueue.event_fd.get(), lazySubscriptionsEventFd.get(),
        subacksEventFd.get(), processLazySubscriptionAffectedThreadsFd.get()
    };

    for (const int efd : all_event_fds)
    {
        if (efd < 0)
            throw std::runtime_error("Can't create eventfd.");

        struct epoll_event ev{};
        ev.data.fd = efd;
        ev.events = EPOLLIN;
        check<std::runtime_error>(epoll_ctl(this->epollfd.get(), EPOLL_CTL_ADD, efd, &ev));
    }
}

ThreadData::~ThreadData()
{
    if (taskEventFd >= 0)
        close(taskEventFd);

    if (disconnectingAllEventFd >= 0)
    {
        close(disconnectingAllEventFd);
        disconnectingAllEventFd = -1;
    }

}

void ThreadData::setName()
{
    this->thread_id = pthread_self();
    std::string name("FlashMQ T " + std::to_string(this->threadnr));

    if (!this->threadPrefix.empty())
        name = this->threadPrefix + " T " + std::to_string(this->threadnr);

    pthread_setname_np(this->thread_id, name.c_str());
}

void ThreadData::setThreadPrefix(const std::string &prefix)
{
    this->threadPrefix = prefix.substr(0, 8);
}

void ThreadData::quit()
{
    running = false;
}

/**
 * @brief ThreadData::queuePublishStatsOnDollarTopic makes this thread publish the $SYS topics.
 * @param threads
 *
 * We want to do that in a thread because all authentication state is thread local.
 */
void ThreadData::queuePublishStatsOnDollarTopic(std::vector<std::shared_ptr<ThreadData>> &threads)
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::publishStatsOnDollarTopic, this, threads);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::queueSendingQueuedWills()
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::sendQueuedWills, this);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::queueRemoveExpiredSessions()
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::removeExpiredSessions, this);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::queuePurgeSubscriptionTree()
{
    if (globals->subscriptionStore.hasDeferredSubscriptionTreeNodesForPurging())
        return;

    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::purgeSubscriptionTree, this);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::queueRemoveExpiredRetainedMessages()
{
    if (globals->subscriptionStore.hasDeferredRetainedMessageNodesForPurging())
        return;

    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::removeExpiredRetainedMessages, this);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::queueImmediateStagedSuback(const std::weak_ptr<Client> &client, const uint16_t originatingPacketId)
{
    bool wakeup = true;

    {
        auto locked = queuedImmediateSubacks.lock();
        wakeup = locked->empty();
        locked->emplace_back(client, originatingPacketId);
    }

    if (!wakeup)
        return;

    uint64_t one = 1;
    check<std::runtime_error>(write(subacksEventFd.get(), &one, sizeof(uint64_t)));
}

void ThreadData::processImmediateSubacks()
{
    uint64_t eventfd_value = 0;
    if (read(subacksEventFd.get(), &eventfd_value, sizeof(uint64_t)) < 0)
        Logger::getInstance()->log(LOG_ERROR) << "Error reading fd in processImmediateSubacks: " << strerror(errno);

    try
    {
        std::vector<QueuedSubackTrigger> copies;

        {
            auto locked = queuedImmediateSubacks.lock();
            copies = std::move(*locked);
            locked->clear();
            locked->reserve(1024);
        }

        for (const QueuedSubackTrigger &entry : copies)
        {
            std::shared_ptr<Client> client = entry.m_client.lock();

            if (!client)
                continue;

            client->decrementStagedSubAckAndSend(entry.m_packet_id, false);
        }
    }
    catch (std::exception &ex)
    {
        Logger::getInstance()->log(LOG_ERR)
            << "Error in processImmediateSubacks: " << ex.what() << ". This shouldn't "
            << "happen and is likely a bug.";
    }
}

void ThreadData::queueSubackReleaseTimeout(const SubAckReleaseTrigger &t)
{
    assert(pthread_self() == thread_id);

    const std::chrono::time_point<std::chrono::steady_clock> timeout = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    priv->queuedSubackTimeouts.emplace(std::chrono::time_point_cast<std::chrono::seconds>(timeout), t);
}

void ThreadData::queuePublishLazySubscriptionStats()
{
    auto f = [this](){
        for (auto &pair : priv->clients.bridges)
        {
            std::shared_ptr<BridgeState> bridge = pair.second;

            if (!bridge)
                continue;

            CheckedSharedPtr<TrackedSubscriptionState> tracked_subs = bridge->getTrackedSubscriptions();

            if (!tracked_subs)
                continue;

            {
                std::string topic("$SYS/broker/bridge/");
                topic.append(bridge->c.clientidPrefix);
                topic.append("/lazy_subscriptions/tracked/count");

                globals->stats.setExtra(topic, std::to_string(tracked_subs->trackedSubscriptionCount()), true);
            }

            {
                std::string topic("$SYS/broker/bridge/");
                topic.append(bridge->c.clientidPrefix);
                topic.append("/lazy_subscriptions/tracked/resend_total");

                globals->stats.setExtra(topic, std::to_string(tracked_subs->getResendTotal()), true);
            }

            {
                std::string topic("$SYS/broker/bridge/");
                topic.append(bridge->c.clientidPrefix);
                topic.append("/lazy_subscriptions/tracked/resend_current");

                globals->stats.setExtra(topic, std::to_string(tracked_subs->getResendCount()), true);
            }

            {
                std::string topic("$SYS/broker/bridge/");
                topic.append(bridge->c.clientidPrefix);
                topic.append("/lazy_subscriptions/mutations/pending_count");

                globals->stats.setExtra(topic, std::to_string(tracked_subs->trackedSubscriptionMutationCount()), true);
            }

            size_t buf_peak_size {};
            size_t buf_remainder_peak_size {};

            std::shared_ptr<Session> session = bridge->session->lock();
            if (session)
            {
                std::shared_ptr<Client> client = session->makeSharedClient();
                if (client)
                {
                    buf_peak_size = { client->getWriteBufPeakSize() };
                    buf_remainder_peak_size = { client->getWriteBufFlushRemainderPeakSize() };
                }
            }

            {
                std::string topic("$SYS/broker/bridge/");
                topic.append(bridge->c.clientidPrefix);
                topic.append("/write_buffer/peak_size");
                globals->stats.setExtra(topic, std::to_string(buf_peak_size), true);
            }

            {
                std::string topic("$SYS/broker/bridge/");
                topic.append(bridge->c.clientidPrefix);
                topic.append("/write_buffer/flush_remainder_peak_size");
                globals->stats.setExtra(topic, std::to_string(buf_remainder_peak_size), true);
            }
        }

        for (auto pos = priv->clients.remote_routing_group_clients.begin(); pos != priv->clients.remote_routing_group_clients.end();)
        {
            std::shared_ptr<Client> c = pos->lock();

            if (!c)
            {
                pos = priv->clients.remote_routing_group_clients.erase(pos);
                continue;
            }

            {
                std::string topic("$SYS/broker/bridge_clients/");
                topic.append(c->getClientIdOrPrefix());
                topic.append("/write_buffer/peak_size");
                globals->stats.setExtra(topic, std::to_string(c->getWriteBufPeakSize()), true);
            }

            {
                std::string topic("$SYS/broker/bridge_clients/");
                topic.append(c->getClientIdOrPrefix());
                topic.append("/write_buffer/flush_remainder_peak_size");
                globals->stats.setExtra(topic, std::to_string(c->getWriteBufFlushRemainderPeakSize()), true);
            }

            pos++;
        }
    };

    this->addImmediateTask(f);
}

void ThreadData::expandAllCurrentSubscriptionsImpl(
        const std::shared_ptr<std::unordered_map<std::string, std::list<SubscriptionForSerializing>>> &subs)
{
    auto lazy_subscriptions = globals->getLazySubscriptions(false);
    if (!lazy_subscriptions)
        return;

    if (!subs)
        return;

    Logger::getInstance()->log(LOG_NOTICE) << subs->size() << " subscriptions obtained to process through lazy subscription expansion.";

    const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);

    for (auto _ = subs->begin(); _ != subs->end();)
    {
        auto pos = _++;
        const std::string &topic = pos->first;
        const auto &infos = pos->second;

        const std::vector<std::string> subtopics = splitTopic(topic);

        for (const SubscriptionForSerializing &info : infos)
        {
            std::shared_ptr<Session> session = info.session.lock();

            if (!session)
                continue;

            lazy_subscriptions->expandLazySubscriptions(
                TrackedSubscriptionMutationTask::Subscribe, TrackedSubscriptionMutation::InsertionLocation::Front,
                session, nullptr, subtopics, info.qos);
        }

        subs->erase(pos);

        if (std::chrono::steady_clock::now() > limit)
            break;
    }

    if (!subs->empty())
    {
        auto f = std::bind(&ThreadData::expandAllCurrentSubscriptionsImpl, this, subs);
        addImmediateTask(f);
    }
    else
    {
        std::shared_ptr<MainApp> main_app = mMainApp.lock();

        if (main_app)
        {
            main_app->queueInitiateAllTrackedSubscriptionMutationsProcessing();
        }
    }
}

/**
 * @brief Process all existing subscriptions to (new) lazy subscriptions.
 *
 * The primary reason for this function is when a running server gets new lazy subscriptions, either on an existing or new
 * bridge. Normally lazy subscriptions are expanded as they come in, but we need to do that retroactively for all existing
 * subscriptions.
 *
 * The insertion of the mutions to the front of the mutation list should ensure full integrity of the tracked
 * subscriptions.
 */
void ThreadData::queueExpandAllCurrentSubscriptions()
{
    auto start = [this]()
    {
        auto f = std::bind(&ThreadData::expandAllCurrentSubscriptionsImpl, this, std::placeholders::_1);
        globals->subscriptionStore.doWithSubscriptions(f);
    };

    addImmediateTask(start);
}



void ThreadData::queuePurgeStaleTrackedLazySubscriptionsAll(const PurgeTrackedSubscriptionModifier modifier)
{
    auto f = [this, modifier](){
        for (auto &pair : priv->clients.bridges)
        {
            if (!pair.second)
                continue;

            auto tracked_subs = pair.second->getTrackedSubscriptions();

            if (!tracked_subs)
                continue;

            tracked_subs->expireOldMutations();

            if (modifier == PurgeTrackedSubscriptionModifier::Retry && !tracked_subs->hasOutdatedInFlightTrackedUnsubscriptions())
                continue;

            Logger::getInstance()->log(LOG_NOTICE) << "Initiating purging of stale lazy subscriptions with modifier " << static_cast<int>(modifier);
            tracked_subs->cleanupExpiredTrackedSubscriptions(pair.second, modifier);
        }
    };

    this->addImmediateTask(f);
}

void ThreadData::queuePurgeStaleTrackedLazySubscriptions(const std::shared_ptr<BridgeState> &bridgeState, const PurgeTrackedSubscriptionModifier modifier)
{
    if (!bridgeState)
        return;

    auto tracked_subs = bridgeState->getTrackedSubscriptions();

    if (!tracked_subs)
        return;

    auto f = [bridgeState, modifier]() {
        auto tracked_subs = bridgeState->getTrackedSubscriptions();
        tracked_subs->cleanupExpiredTrackedSubscriptions(bridgeState, modifier);
    };

    this->addImmediateTask(f);
}

void ThreadData::queueClientNextKeepAliveCheck(std::shared_ptr<Client> &client)
{
    assert(pthread_self() == thread_id);

    const std::chrono::seconds k = client->getSecondsTillKeepAliveAction();
    const std::chrono::seconds when = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch() + k);

    KeepAliveCheck check(client);
    priv->queuedKeepAliveChecks[when].push_back(check);
}



/**
 * @brief ThreadData::continuationOfAuthentication is logic that either needs to be called synchronously, or by the a plugin.
 * @param client
 * @param authResult
 * @param authMethod
 * @param returnData
 *
 * It always needs to run in the client's thread. For that, also see queueContinuationOfAuthentication().
 */
void ThreadData::continuationOfAuthentication(std::shared_ptr<Client> &client, AuthResult authResult, const std::string &authMethod, const std::string &returnData)
{
    assert(pthread_self() == thread_id);

    if (authResult == AuthResult::auth_continue)
    {
        Auth auth(ReasonCodes::ContinueAuthentication, authMethod, returnData);
        MqttPacket pack(auth);
        client->writeMqttPacket(pack);
    }
    else if (authResult == AuthResult::success)
    {
        if (!client->getAuthenticated()) // First auth sends connack packets on success.
        {
            if (!returnData.empty())
                client->addAuthReturnDataToStagedConnAck(returnData);

            const std::shared_ptr<WillPublish> will = client->getStagedWill();

            if (will && authentication.aclWriteCheck(*will, will->payload, AclAccess::register_will) == AuthResult::success)
            {
                client->setWillFromStaged();
            }

            globals->subscriptionStore.registerClientAndKickExistingOne(client);
            client->sendConnackSuccess();
            client->setAuthenticated(true);
            client->getSession()->sendAllPendingQosData();
            client->handleAfterAsyncQueue(client);
        }
        else // Reauth (to authenticated clients) sends AUTH on success.
        {
            Auth auth(ReasonCodes::Success, authMethod, returnData);
            MqttPacket authPack(auth);
            client->writeMqttPacket(authPack);
            logger->logf(LOG_NOTICE, "Client '%s', user '%s' reauthentication successful.", client->getClientId().c_str(), client->getUsername().c_str());
        }
    }
    else
    {
        if (!client->getAuthenticated()) // First auth sends connack with 'deny' code packets on failure.
        {
            const ReasonCodes reason = authResultToReasonCode(authResult);
            client->sendConnackDeny(reason);
        }
        else  // Reauth (to authenticated clients) sends DISCONNECT on failure.
        {
            const ReasonCodes finalResult = authResultToReasonCode(authResult);
            Disconnect disconnect(client->getProtocolVersion(), finalResult);
            MqttPacket disconnectPack(disconnect);
            client->setDisconnectReason("Reauth denied");
            client->setDisconnectStage(DisconnectStage::SendPendingAppData);
            client->writeMqttPacket(disconnectPack);
            logger->logf(LOG_NOTICE, "Client '%s', user '%s' reauthentication denied.", client->getClientId().c_str(), client->getUsername().c_str());
        }
    }
}

void ThreadData::clientDisconnectEvent(const std::string &clientid)
{
    authentication.clientDisconnected(clientid);
}

void ThreadData::bridgeReconnect(bool do_mainapp_callback)
{
    acceptPendingBridges(do_mainapp_callback);

    bool requeue = false;
    std::shared_ptr<BridgeState> bridge;
    std::shared_ptr<ThreadData> _threadData;

    for (auto &pair : priv->clients.bridges)
    {
        bridge = pair.second;

        if (!bridge)
            continue;

        try
        {
            std::shared_ptr<Client> client;
            std::shared_ptr<Session> session = bridge->session->lock();

            if (session)
                client = session->makeSharedClient();

            if (client)
                continue;

            if (!bridge->timeForNewReconnectAttempt())
            {
                continue;
            }

            _threadData = bridge->threadData->lock();

            if (!_threadData)
                continue;

            _threadData->publishBridgeState(bridge, false, "Connecting");

            if (bridge->dnsResults.empty())
            {
                // If no DNS query is pending, queue one.
                if (bridge->dns.idle())
                {
                    bridge->dns.query(bridge->c.address, bridge->c.inet_protocol, std::chrono::milliseconds(5000));
                    requeue = true;
                    continue;
                }

                const std::list<FMQSockaddr> &results = bridge->dns.getResult();

                // If empty, we're still waiting for the result but there is no error.
                if (results.empty())
                {
                    requeue = true;
                    continue;
                }

                bridge->dnsResults = results;
            }

            FMQSockaddr addr = bridge->popDnsResult();

            bridge->initSSLAllowSoftfail(false);
            bridge->registerReconnect();

            int sockfd = check<std::runtime_error>(socket(addr.getFamily(), SOCK_STREAM, 0));
            int flags = fcntl(sockfd, F_GETFL);
            fcntl(sockfd, F_SETFL, flags | O_NONBLOCK);

            FmqSsl clientSSL;
            if (bridge->c.tlsMode > BridgeTLSMode::None)
            {
                clientSSL = FmqSsl(bridge->sslctx.value());

                if (!clientSSL)
                {
                    logger->logf(LOG_ERR, "Problem creating SSL object for bridge. Closing client.");
                    close(sockfd);
                    continue;
                }

                clientSSL.set_fd(sockfd);
            }

            std::shared_ptr<Client> c = std::make_shared<Client>(ClientType::LocalBridge, sockfd, _threadData, std::move(clientSSL),
                ConnectionProtocol::Mqtt, HaProxyMode::Off, addr.getSockaddr(), settingsLocalCopy);
            c->addToEpoll(EPOLLIN | EPOLLOUT);
            c->setBridgeState(bridge);
            if (bridge->c.maxBufferSize)
                c->setMaxBufSizeOverride(bridge->c.maxBufferSize.value());

            logger->logf(LOG_NOTICE, "Connecting brige: %s", c->repr().c_str());

            priv->clients.by_fd[sockfd] = c;

            queueClientNextKeepAliveCheck(c);

            if (session)
            {
                session->assignActiveConnection(c);
                c->assignSession(session);
            }
            else
            {
                session = globals->subscriptionStore.getBridgeSession(c);
                bridge->session = std::weak_ptr<Session>(session);
            }

            session->setLocalPrefix(bridge->c.local_prefix);
            session->setRemotePrefix(bridge->c.remote_prefix);

            c->connectToBridgeTarget(addr);
        }
        catch (std::exception &ex)
        {
            logger->log(LOG_WARNING) << "Error creating bridge '" << bridge->c.clientidPrefix << "': " << ex.what();
            bridge->registerReconnect();

            if (_threadData && bridge)
                _threadData->publishBridgeState(bridge, false, ex.what());
        }
    }

    if (requeue)
    {
        auto f = std::bind(&ThreadData::bridgeReconnect, this, false);
        pub->delayedTasks.addTask(f, 500);
    }
}

void ThreadData::queueContinuationOfAuthentication(
        const std::shared_ptr<Client> &client, AuthResult authResult, const std::string &authMethod, const std::string &returnData, const uint32_t delay_in_ms)
{
    auto f = [client, authResult, authMethod, returnData]
    {
        client->setAsyncAuthResult({authResult, authMethod, returnData});
    };

    bool wake_up_needed = false;

    if (delay_in_ms == 0)
    {
        auto task_queue_locked = pub->taskQueue.lock();
        wake_up_needed = task_queue_locked->empty();
        task_queue_locked->push_back(std::move(f));
    }
    else
    {
        auto fdelayed = [this, f, delay_in_ms]
        {
            this->addDelayedTask(f, delay_in_ms);
        };

        auto task_queue_locked = pub->taskQueue.lock();
        wake_up_needed = task_queue_locked->empty();
        task_queue_locked->push_back(std::move(fdelayed));
    }

    if (wake_up_needed)
        wakeUpThread();
}

void ThreadData::clientDisconnectActions(
        bool authenticated, const std::string &clientid, std::shared_ptr<WillPublish> &willPublish, std::shared_ptr<Session> &session,
        std::weak_ptr<BridgeState> &bridgeState, const std::string &disconnect_reason)
{
    publishBridgeState(bridgeState.lock(), false, disconnect_reason);

    if (willPublish)
    {
        globals->subscriptionStore.queueOrSendWillMessage(willPublish, session);
    }

    if (session && session->getDestroyOnDisconnect())
    {
        globals->subscriptionStore.removeSession(session);
    }
    else
    {
        globals->subscriptionStore.queueSessionRemoval(session);
    }

    if (authenticated)
        clientDisconnectEvent(clientid);
}

void ThreadData::queueClientDisconnectActions(
        bool authenticated, const std::string &clientid, std::shared_ptr<WillPublish> &&willPublish, std::shared_ptr<Session> &&session,
        std::weak_ptr<BridgeState> &&bridgeState, const std::string &disconnect_reason)
{
    auto f = std::bind(
                &ThreadData::clientDisconnectActions, this, authenticated, clientid, std::move(willPublish),
                std::move(session), std::move(bridgeState), disconnect_reason);
    assert(!willPublish);
    assert(!session);
    auto task_queue_locked = pub->taskQueue.lock();
    task_queue_locked->push_back(std::move(f));

    wakeUpThread();
}

void ThreadData::queueBridgeReconnect(bool do_mainapp_callback)
{
    auto f = std::bind(&ThreadData::bridgeReconnect, this, do_mainapp_callback);

    {
        auto task_queue_locked = pub->taskQueue.lock();
        task_queue_locked->push_back(f);
    }

    wakeUpThread();
}

void ThreadData::publishStatsOnDollarTopic(std::vector<std::shared_ptr<ThreadData>> &threads)
{
    size_t nrOfClients = 0;
    double receivedMessageCountPerSecond = 0;
    int64_t receivedMessageCount = 0;
    double sentMessageCountPerSecond = 0;
    int64_t sentMessageCount = 0;

    double mqttConnectCountPerSecond = 0;
    int64_t mqttConnectCount = 0;

    double aclReadChecksPerSecond = 0;
    int64_t aclReadCheckCount = 0;

    double aclWriteChecksPerSecond = 0;
    int64_t aclWriteCheckCount = 0;

    double aclSubscribeChecksPerSecond = 0;
    int64_t aclSubscribeCheckCount = 0;

    double aclRegisterWillChecksPerSecond = 0;
    int64_t aclRegisterWillCheckCount = 0;

    double retainedMessagesSetPerSecond = 0;
    int64_t retainedMessagesSetCount = 0;

    for (const std::shared_ptr<ThreadData> &thread : threads)
    {
        nrOfClients += thread->getNrOfClients();

        receivedMessageCountPerSecond += thread->receivedMessageCounter.getPerSecond();
        receivedMessageCount += thread->receivedMessageCounter.get();

        sentMessageCountPerSecond += thread->sentMessageCounter.getPerSecond();
        sentMessageCount += thread->sentMessageCounter.get();

        mqttConnectCountPerSecond += thread->mqttConnectCounter.getPerSecond();
        mqttConnectCount += thread->mqttConnectCounter.get();

        aclReadChecksPerSecond += thread->aclReadChecks.getPerSecond();
        aclReadCheckCount += thread->aclReadChecks.get();

        aclWriteChecksPerSecond += thread->aclWriteChecks.getPerSecond();
        aclWriteCheckCount += thread->aclWriteChecks.get();

        aclSubscribeChecksPerSecond += thread->aclSubscribeChecks.getPerSecond();
        aclSubscribeCheckCount += thread->aclSubscribeChecks.get();

        aclRegisterWillChecksPerSecond += thread->aclRegisterWillChecks.getPerSecond();
        aclRegisterWillCheckCount += thread->aclRegisterWillChecks.get();

        retainedMessagesSetPerSecond += thread->retainedMessageSet.getPerSecond();
        retainedMessagesSetCount += thread->retainedMessageSet.get();

        publishStat("$SYS/broker/threads/" + std::to_string(thread->threadnr) + "/drift/latest__ms", thread->driftCounter.getDrift().count());
        publishStat("$SYS/broker/threads/" + std::to_string(thread->threadnr) + "/drift/moving_avg__ms", thread->driftCounter.getAvgDrift().count());

        publishStat("$SYS/broker/threads/" + std::to_string(thread->threadnr) + "/retained_deferrals/count", thread->deferredRetainedMessagesSet.get());
        publishStat("$SYS/broker/threads/" + std::to_string(thread->threadnr) + "/retained_deferrals/persecond",
            static_cast<int64_t>(thread->deferredRetainedMessagesSet.getPerSecond()));
        publishStat("$SYS/broker/threads/" + std::to_string(thread->threadnr) + "/retained_deferrals/timeout/count", thread->deferredRetainedMessagesSetTimeout.get());
        publishStat("$SYS/broker/threads/" + std::to_string(thread->threadnr) + "/retained_deferrals/timeout/persecond",
            static_cast<int64_t>(thread->deferredRetainedMessagesSetTimeout.getPerSecond()));
    }

    publishStat("$SYS/broker/network/socketconnects/total", globals->stats.socketConnects.get());
    publishStat("$SYS/broker/network/socketconnects/persecond", static_cast<int64_t>(globals->stats.socketConnects.getPerSecond()));

    publishStat("$SYS/broker/clients/mqttconnects/total", mqttConnectCount);
    publishStat("$SYS/broker/clients/mqttconnects/persecond", static_cast<int64_t>(mqttConnectCountPerSecond));

    publishStat("$SYS/broker/clients/total", nrOfClients);

    publishStat("$SYS/broker/load/messages/received/total", receivedMessageCount);
    publishStat("$SYS/broker/load/messages/received/persecond", static_cast<int64_t>(receivedMessageCountPerSecond));

    publishStat("$SYS/broker/load/messages/sent/total", sentMessageCount);
    publishStat("$SYS/broker/load/messages/sent/persecond", static_cast<int64_t>(sentMessageCountPerSecond));

    publishStat("$SYS/broker/load/messages/set_retained/total", retainedMessagesSetCount);
    publishStat("$SYS/broker/load/messages/set_retained/persecond", static_cast<int64_t>(retainedMessagesSetPerSecond));

    publishStat("$SYS/broker/load/aclchecks/read/total", aclReadCheckCount);
    publishStat("$SYS/broker/load/aclchecks/read/persecond", static_cast<int64_t>(aclReadChecksPerSecond));

    publishStat("$SYS/broker/load/aclchecks/write/total", aclWriteCheckCount);
    publishStat("$SYS/broker/load/aclchecks/write/persecond", static_cast<int64_t>(aclWriteChecksPerSecond));

    publishStat("$SYS/broker/load/aclchecks/subscribe/total", aclSubscribeCheckCount);
    publishStat("$SYS/broker/load/aclchecks/subscribe/persecond", static_cast<int64_t>(aclSubscribeChecksPerSecond));

    publishStat("$SYS/broker/load/aclchecks/registerwill/total", aclRegisterWillCheckCount);
    publishStat("$SYS/broker/load/aclchecks/registerwill/persecond", static_cast<int64_t>(aclRegisterWillChecksPerSecond));

    publishStat("$SYS/broker/retained messages/count", globals->subscriptionStore.getRetainedMessageCount());
    publishStat("$SYS/broker/retained messages/node_count", globals->subscriptionStore.getRetainedNodeCount());

    publishStat("$SYS/broker/sessions/total", globals->subscriptionStore.getSessionCount());

    publishStat("$SYS/broker/subscriptions/count", globals->subscriptionStore.getSubscriptionCount());

    for (auto &pair : globals->stats.getExtras())
    {
        publishStat(pair.first, pair.second);
    }
}

void ThreadData::publishStat(const std::string &topic, int64_t n)
{
    const std::string payload = std::to_string(n);
    publishStat(topic, payload);
}

void ThreadData::publishStat(const std::string &topic, const std::string &payload)
{
    Publish p(topic, payload, 0);
    p.setExpireAfter(60);
    publishStatWithAcl(p, true);
}

void ThreadData::publishBridgeState(std::shared_ptr<BridgeState> bridge, bool connected, const std::optional<std::string> &error)
{
    if (!bridge)
        return;

    {
        const std::string payload = connected ? "1" : "0";

        std::stringstream ss;
        ss << "$SYS/broker/bridge/" << bridge->c.clientidPrefix << "/connected";
        const std::string topic = ss.str();

        globals->stats.setExtra(topic, payload, false);
        publishStat(topic, payload);
    }

    {
        const std::string message_on_no_error = connected ? "Connected" : "Not connected";
        const std::string message = error.value_or(message_on_no_error);
        const std::string topic = "$SYS/broker/bridge/" + bridge->c.clientidPrefix + "/connection_status";

        globals->stats.setExtra(topic, message, false);
        publishStat(topic, message);
    }
}

void ThreadData::queueSettingRetainedMessage(const Publish &p, const std::vector<std::string> &subtopics, const std::chrono::time_point<std::chrono::steady_clock> limit)
{
    assert(pthread_self() == thread_id);
    const bool wakeup_required = priv->queuedRetainedMessages.empty();
    priv->queuedRetainedMessages.emplace_front(p, subtopics, limit);
    this->deferredRetainedMessagesSet.inc(1);

    if (wakeup_required)
        wakeUpThread();
}

void ThreadData::publishStatWithAcl(Publish &pub, bool setRetain)
{
    authentication.aclWriteCheck(pub, pub.payload, AclAccess::write);

    PublishCopyFactory factory(&pub);
    globals->subscriptionStore.queuePacketAtSubscribers(factory, "", {}, true);

    if (setRetain)
        globals->subscriptionStore.setRetainedMessage(pub, factory.getSubtopics(), true, false);
}

/**
 * @brief ThreadData::sendQueuedWills is not an operation per thread, but it's good practice to perform certain tasks in the worker threads, where
 * the thread-local globals work.
 */
void ThreadData::sendQueuedWills()
{
    globals->subscriptionStore.sendQueuedWillMessages();
}

/**
 * @brief ThreadData::removeExpiredSessions is not an operation per thread, but it's good practice to perform certain tasks in the worker threads, where
 * the thread-local globals work.
 */
void ThreadData::removeExpiredSessions()
{
    globals->subscriptionStore.removeExpiredSessionsClients();
}

void ThreadData::purgeSubscriptionTree()
{
    bool done = globals->subscriptionStore.purgeSubscriptionTree();

    if (!done)
    {
        auto f = std::bind(&ThreadData::purgeSubscriptionTree, this);
        addDelayedTask(f, 100);
    }
}

/**
 * @brief ThreadData::removeExpiredRetainedMessages is not an operation per thread, but it's good practice to perform certain tasks in the worker threads, where
 * the thread-local globals work.
 */
void ThreadData::removeExpiredRetainedMessages()
{
    bool done = globals->subscriptionStore.expireRetainedMessages();

    if (!done)
    {
        auto f = std::bind(&ThreadData::removeExpiredRetainedMessages, this);

#ifdef TESTING
        addImmediateTask(f);
#else
        addDelayedTask(f, 100);
#endif
    }
}

void ThreadData::sendAllWills()
{
    assert(pthread_self() == thread_id);

    for(auto &pair : priv->clients.by_fd)
    {
        std::shared_ptr<Client> &c = pair.second;
        c->sendOrQueueWill();
    }

    allWillsQueued = true;
}

void ThreadData::sendAllDisconnects()
{
    assert(pthread_self() == thread_id);

    std::vector<std::shared_ptr<Client>> clientsFound;
    clientsFound.reserve(priv->clients.by_fd.size());

    // We collect them first, so we are sure they are all added to 'disconnectingClients'.
    for(auto &pair : priv->clients.by_fd)
    {
        clientsFound.push_back(pair.second);
    }

    for (std::shared_ptr<Client> &c : clientsFound)
    {
        serverInitiatedDisconnect(c, ReasonCodes::ServerShuttingDown, "");
    }

    auto queued_collect_disconnecting_clients = [clientsFound, this](){
        for (const std::shared_ptr<Client> &c : clientsFound)
        {
            pub->disconnectingClients.push_back(c);
        }

        uint64_t one = 1;
        check<std::runtime_error>(write(disconnectingAllEventFd, &one, sizeof(uint64_t)));
    };
    addImmediateTask(queued_collect_disconnecting_clients);
}

void ThreadData::removeQueuedClients()
{
    assert(pthread_self() == thread_id);

    for (const std::weak_ptr<Client> &c : priv->clientsQueuedForRemoving)
    {
        std::shared_ptr<Client> client = c.lock();

        if (!client)
            continue;

        const int fd = client->getFd();
        auto pos = priv->clients.by_fd.find(fd);
        if (pos != priv->clients.by_fd.end() && pos->second == client)
        {
            priv->clients.by_fd.erase(pos);
        }
    }

    priv->clientsQueuedForRemoving.clear();
}

void ThreadData::giveClient(std::shared_ptr<Client> &&client)
{
    pub->acceptQueue.giveClient(std::move(client));
}

void ThreadData::giveBridge(std::shared_ptr<BridgeState> &bridgeState)
{
    if (!bridgeState)
        return;

    pub->acceptQueue.giveBridge(std::move(bridgeState));
}

void ThreadData::removeBridgeQueued(const BridgeConfig &bridgeConfig, const std::string &reason)
{
    auto f = std::bind(&ThreadData::removeBridge, this, bridgeConfig, reason);
    addImmediateTask(f);
}

void ThreadData::removeBridge(const BridgeConfig &bridgeConfig, const std::string &reason)
{
    assert(pthread_self() == thread_id);

    auto pos = priv->clients.bridges.find(bridgeConfig.clientidPrefix);

    if (pos == priv->clients.bridges.end())
        return;

    std::shared_ptr<BridgeState> bridge = pos->second;
    priv->clients.bridges.erase(pos);

    if (!bridge)
        return;

    std::shared_ptr<Session> session = bridge->session->lock();

    if (!session)
        return;

    std::shared_ptr<Client> client = session->makeSharedClient();

    if (!client)
        return;

    if (!reason.empty())
        client->setDisconnectReason(reason);

    publishBridgeState(bridge, false, reason);
    removeClientQueued(client);
}

void ThreadData::acceptPendingClients()
{
    assert(pthread_self() == thread_id);

    std::vector<std::shared_ptr<Client>> clientsToAccept = pub->acceptQueue.takeClients();

    for (std::shared_ptr<Client> &client : clientsToAccept)
    {
        if (!client)
            continue;

        const int fd = client->getFd();

        queueClientNextKeepAliveCheck(client);

        // TODO: perhaps also check if client id prefix is present
        if (client->hasPreAssignedRoutingGroup())
        {
            priv->clients.remote_routing_group_clients.push_back(client);
        }

        client->addToEpoll(EPOLLIN);
        priv->clients.by_fd[fd] = std::move(client);
    }
}

void ThreadData::acceptPendingBridges(bool do_mainapp_callback)
{
    assert(pthread_self() == thread_id);

    std::optional<ThreadBridgeAcceptLazySubscriptionResult> new_lazy_subs;
    std::vector<std::shared_ptr<BridgeState>> bridgesToAccept = pub->acceptQueue.takeBridges();

    for (std::shared_ptr<BridgeState> &bridgeState : bridgesToAccept)
    {
        bridgeState->resetThreadOwners();

        auto pos = priv->clients.bridges.find(bridgeState->c.clientidPrefix);

        if (pos != priv->clients.bridges.end())
        {
            std::shared_ptr<BridgeState> &existingState = pos->second;

            if (!existingState)
                existingState = bridgeState;
            else
            {
                if (existingState->c != bridgeState->c)
                {
                    logger->log(LOG_NOTICE) << "Bridge '" << existingState->c.clientidPrefix << "' has changed. Reconnecting.";
                    bridgeState->stealTrackedSubscriptions(*existingState);
                    existingState = bridgeState;
                }
            }
        }
        else
        {
            priv->clients.bridges[bridgeState->c.clientidPrefix] = bridgeState;
        }

        // If the candidate is actually used, register the lazy subscriptions.
        {
            auto npos = priv->clients.bridges.find(bridgeState->c.clientidPrefix);

            if (npos->second == bridgeState)
            {
                if (registerLazySubscriptions(bridgeState))
                    new_lazy_subs = ThreadBridgeAcceptLazySubscriptionResult::New;
            }
        }
    }

    if (do_mainapp_callback)
    {
        if (!new_lazy_subs.has_value())
        {
            new_lazy_subs = ThreadBridgeAcceptLazySubscriptionResult::None;

            if (std::any_of(priv->clients.bridges.begin(), priv->clients.bridges.end(), [](const auto &c){
                return !c.second->c.lazySubscriptions.empty();}))
            {
                new_lazy_subs = ThreadBridgeAcceptLazySubscriptionResult::NoNew;
            }
        }

        auto lockedMainApp = mMainApp.lock();

        if (lockedMainApp)
        {
            Logger::getInstance()->log(LOG_NOTICE)
                    << "Thread " << threadnr << " informing main thread bridges have been accecpted. New lazy subs: " << static_cast<int>(new_lazy_subs.value());
            lockedMainApp->queueThreadsPendingLazySubsRegisteringDecrement(new_lazy_subs.value());
        }
    }
}

void ThreadData::clear()
{
    pub.emplace();
    queuedImmediateSubacks.lock()->clear();
    priv.emplace();
}

void ThreadData::retryProcessingTrackedSubscriptionMutationsAll(ProcessTrackedSubscriptionMutationsModifier modifier)
{
    logger->log(LOG_DEBUG) << "Doing retryProcessingTrackedSubscriptionMutationsAll in thread " << threadnr;

    try
    {
        for (auto &pair : priv->clients.bridges)
        {
            std::shared_ptr<BridgeState> &bridge = pair.second;

            if (!bridge)
                continue;

            auto tracked_subs = bridge->getTrackedSubscriptions();

            if (!tracked_subs)
                continue;

            if (modifier == ProcessTrackedSubscriptionMutationsModifier::Retry && !tracked_subs->hasOutdatedInFlightTrackedSubscriptions())
                continue;

            tracked_subs->processTrackedSubscriptionMutations(bridge, modifier);
        }
    }
    catch (std::exception &ex)
    {
        logger->log(LOG_ERROR) << "Error in queueProcessTrackedSubscriptionMutationsAll: " << ex.what();
    }
}

void ThreadData::setQueuedRetainedMessages()
{
    if (priv->queuedRetainedMessages.empty())
        return;

    auto _pos = priv->queuedRetainedMessages.begin();
    while (_pos != priv->queuedRetainedMessages.end())
    {
        auto cur = _pos;
        _pos++;

        const bool try_lock_fail = cur->limit > std::chrono::steady_clock::now();

        if (!try_lock_fail)
        {
            deferredRetainedMessagesSetTimeout.inc(1);
        }

        if (globals->subscriptionStore.setRetainedMessage(cur->p, cur->subtopics, false, try_lock_fail))
        {
            priv->queuedRetainedMessages.erase(cur);
            continue;
        }
        else
        {
            wakeUpThread();
            return;
        }
    }
}

bool ThreadData::queuedRetainedMessagesEmpty() const
{
    return priv->queuedRetainedMessages.empty();
}

void ThreadData::clearQueuedRetainedMessages()
{
    priv->queuedRetainedMessages.clear();
}

void ThreadData::queueProcessTrackedSubscriptionMutations(const std::shared_ptr<BridgeState> &bridgeState, const ProcessTrackedSubscriptionMutationsModifier modifier)
{
    if (!bridgeState)
        return;

    auto tracked_subs = bridgeState->getTrackedSubscriptions();

    if (!tracked_subs)
        return;

    auto f = [bridgeState, modifier]() {
        auto tracked_subs = bridgeState->getTrackedSubscriptions();
        tracked_subs->processTrackedSubscriptionMutations(bridgeState, modifier);
    };
    addImmediateTask(f);
}

void ThreadData::queueTimeoutTrackedSubscriptionStagedSubacksTimeouts()
{
    auto f = [this] () {
        Logger::getInstance()->log(LOG_DEBUG) << "Processing timed out subacks" << threadnr;

        const auto now = std::chrono::steady_clock::now();

        for (auto i = priv->queuedSubackTimeouts.begin() ; i != priv->queuedSubackTimeouts.end();)
        {
            if (i->first > now)
                break;

            auto cur = i++;

            if (cur->second.sent())
            {
                priv->queuedSubackTimeouts.erase(cur);
                continue;
            }

            std::shared_ptr<Client> client = cur->second.m_client.lock();
            const uint16_t packid{ cur->second.m_staged_suback_packet_id };
            priv->queuedSubackTimeouts.erase(cur);

            if (!client)
                continue;

            client->decrementStagedSubAckAndSend(packid, true);
        }
    };

    addImmediateTask(f);
}

void ThreadData::queueInternalHeartbeat()
{
    auto f = [this](std::chrono::time_point<std::chrono::steady_clock> t){
        this->driftCounter.update(t);

        if (this->driftCounter.getDrift() > settingsLocalCopy.maxEventLoopDrift)
            Logger::getInstance()->log(LOG_WARNING) << "Thread " << threadnr << " drift is: " << this->driftCounter.getDrift().count() << " ms";
    };

    {
        auto bound = std::bind(f, std::chrono::steady_clock::now());
        auto task_queue_locked = pub->taskQueue.lock();
        task_queue_locked->push_back(bound);
    }

    wakeUpThread();
}

std::shared_ptr<Client> ThreadData::getClient(int fd)
{
    assert(pthread_self() == thread_id);

    auto pos = priv->clients.by_fd.find(fd);

    if (pos == priv->clients.by_fd.end())
        return std::shared_ptr<Client>();

    return pos->second;
}

void ThreadData::removeClientQueued(const std::shared_ptr<Client> &client)
{
    // This is for same-thread calling, to avoid the calling side ending up with
    // the last reference on the shared pointer to client.
    assert(pthread_self() == thread_id);

    bool wakeUpNeeded = true;

    wakeUpNeeded = priv->clientsQueuedForRemoving.empty();
    priv->clientsQueuedForRemoving.push_front(client);

    if (wakeUpNeeded)
    {
        auto f = std::bind(&ThreadData::removeQueuedClients, this);
        auto task_queue_locked = pub->taskQueue.lock();
        task_queue_locked->push_back(f);

        wakeUpThread();
    }
}

void ThreadData::removeClientQueued(int fd, const Client *client, const std::string &reason)
{
    auto f = [this, fd, client, reason] {
        bool wakeUpNeeded = true;
        std::shared_ptr<Client> clientFound;

        auto client_it = priv->clients.by_fd.find(fd);
        if (client_it != priv->clients.by_fd.end())
        {
            clientFound = client_it->second;
        }

        // Raw client pointer only for checking; don't dereference.
        if (!clientFound || clientFound.get() != client)
            return;

        if (!reason.empty())
            clientFound->setDisconnectReason(reason);

        wakeUpNeeded = priv->clientsQueuedForRemoving.empty();
        priv->clientsQueuedForRemoving.push_front(std::move(clientFound));

        if (!wakeUpNeeded)
            return;

        auto f = std::bind(&ThreadData::removeQueuedClients, this);
        addImmediateTask(f);
    };

    addImmediateTask(f);
}

void ThreadData::removeClient(std::shared_ptr<Client> client)
{
    // This function is only for same-thread calling.
    assert(pthread_self() == thread_id);

    if (!client)
        return;

    client->setDisconnectStage(DisconnectStage::Now);

    auto pos = priv->clients.by_fd.find(client->getFd());
    if (pos != priv->clients.by_fd.end() && pos->second == client)
        priv->clients.by_fd.erase(pos);
}

void ThreadData::serverInitiatedDisconnect(std::shared_ptr<Client> &&client, ReasonCodes reason, const std::string &reason_text)
{
    auto c = std::move(client);
    serverInitiatedDisconnect(c, reason, reason_text);
}

/**
 * @brief ThreadData::serverInitiatedDisconnect queues a disconnect packet and when the last bytes are written, the thread loop will disconnect it.
 * @param client
 * @param reason
 * @param reason_text
 *
 * Sending clients disconnect packets is only supported by MQTT >= 5, so in case of MQTT3, just close the connection.
 *
 * There is a chance that an client's TCP buffers are full (when the client is gone, for example) and epoll will not report the
 * fd as EPOLLOUT, which means the disconnect will not happen. It will then be up to the keep-alive mechanism to kick the client out.
 */
void ThreadData::serverInitiatedDisconnect(const std::shared_ptr<Client> &client, ReasonCodes reason, const std::string &reason_text)
{
    if (!client)
        return;

    auto f = [client, reason, reason_text, this]() {
        if (!reason_text.empty())
            client->setDisconnectReason(reason_text);

        ReasonCodes new_reason = reason;
        std::string code_to_text;

        if (client->getClientType() == ClientType::LocalBridge && reason == ReasonCodes::ServerShuttingDown)
        {
            code_to_text = "sending disconnect to server";
            new_reason = ReasonCodes::Success;
        }

        if (code_to_text.empty())
        {
            code_to_text = reasonCodeToString(reason);
        }

        client->setDisconnectReason(code_to_text);

        if (client->getProtocolVersion() >= ProtocolVersion::Mqtt5)
        {
            client->setDisconnectStage(DisconnectStage::SendPendingAppData);
            Disconnect d(ProtocolVersion::Mqtt5, new_reason);
            client->writeMqttPacket(d);
        }
        else
        {
            client->setDisconnectStage(DisconnectStage::Now);
            removeClientQueued(client);
        }
    };

    addImmediateTask(f);
}

void ThreadData::queueDoKeepAliveCheck()
{
    auto f = [this]() {
        this->doKeepAliveCheck();
    };
    addImmediateTask(f);
}

void ThreadData::queueQuit()
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::quit, this);
    task_queue_locked->push_back(f);

    authentication.setQuitting();

    wakeUpThread();
}

void ThreadData::queuePasswdFileReload()
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&Authentication::loadMosquittoPasswordFile, &authentication);
    task_queue_locked->push_back(f);

    auto f2 = std::bind(&Authentication::loadMosquittoAclFile, &authentication);
    task_queue_locked->push_back(f2);

    wakeUpThread();
}

size_t ThreadData::getNrOfClients()
{
    return this->clientCount.load(std::memory_order_relaxed);
}

void ThreadData::updateNrOfClients()
{
    this->clientCount.store(priv->clients.by_fd.size(), std::memory_order_relaxed);
}

void ThreadData::queuepluginPeriodicEvent()
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::pluginPeriodicEvent, this);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::pluginPeriodicEvent()
{
    authentication.periodicEvent();
}

void ThreadData::queueSendWills()
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::sendAllWills, this);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::queueSendDisconnects()
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::sendAllDisconnects, this);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::pollExternalFd(int fd, uint32_t events, const std::weak_ptr<void> &p)
{
    int mode = EPOLL_CTL_MOD;
    auto pos = pub->externalFds.find(fd);
    if (pos == pub->externalFds.end())
    {
        mode = EPOLL_CTL_ADD;
    }

    if (mode == EPOLL_CTL_ADD || !p.expired())
        pub->externalFds[fd] = p;

    struct epoll_event ev {};
    ev.data.fd = fd;
    ev.events = events;
    check<std::runtime_error>(epoll_ctl(this->epollfd.get(), mode, fd, &ev));
}

void ThreadData::pollExternalRemove(int fd)
{
    pub->externalFds.erase(fd);
    if (epoll_ctl(this->epollfd.get(), EPOLL_CTL_DEL, fd, NULL) != 0)
    {
        Logger *logger = Logger::getInstance();
        logger->logf(LOG_ERR, "Removing externally watched fd %d from epoll produced error: %s", fd, strerror(errno));
    }
}

uint32_t ThreadData::addDelayedTask(std::function<void ()> f, uint32_t delayMs)
{
    return pub->delayedTasks.addTask(f, delayMs);
}

void ThreadData::removeDelayedTask(uint32_t id)
{
    pub->delayedTasks.eraseTask(id);
}

void ThreadData::addImmediateTask(std::function<void ()> f)
{
    bool wakeupNeeded = true;

    {
        auto task_queue_locked = pub->taskQueue.lock();
        wakeupNeeded = task_queue_locked->empty();
        task_queue_locked->push_back(f);
    }

    if (wakeupNeeded)
    {
        wakeUpThread();
    }
}

void ThreadData::performAllImmediateTasks()
{
    uint64_t eventfd_value = 0;
    if (read(taskEventFd, &eventfd_value, sizeof(uint64_t)) < 0)
        logger->log(LOG_ERROR) << "Error reading taskEventFd: " << strerror(errno);

    std::list<std::function<void()>> copiedTasks;

    {
        auto task_queue_locked = pub->taskQueue.lock();
        copiedTasks = std::move(*task_queue_locked);
        task_queue_locked->clear();
    }

    for(auto &f : copiedTasks)
    {
        try
        {
            f();
        }
        catch (std::exception &ex)
        {
            Logger *logger = Logger::getInstance();
            logger->logf(LOG_ERR, "Error in queued task: %s", ex.what());
        }
    }
}

void ThreadData::queueProcessTrackedSubscriptionMutationsAllBridges()
{
    auto already_queued = queuedLazySubscriptionProcessingAllBridges.lock();

    if (*already_queued)
        return;

    *already_queued = true;

    uint64_t one = 1;
    check<std::runtime_error>(write(lazySubscriptionsEventFd.get(), &one, sizeof(uint64_t)));
}

/**
 * @brief ThreadData::processLazySubsubscriptionsAllBridges is for calling processTrackedSubscriptionMutations after lazy
 * subscriptions have been expanded and mutations placed.
 *
 * We use this method with eventfd instead of queueing functions because on a server with many subscription actions,
 * which potentially cause many bridge connections in many threads to be ready this would queue
 * processTrackedSubscriptionMutations() sequently while it's enough to just get to it when the event loop restarts.
 *
 * There are still other places where we do target queueing processTrackedSubscriptionMutations() more directly. That's
 * when we know it's caused by one bridge connection for itself, with a one-to-one cause and requeue.
 */
void ThreadData::processLazySubsubscriptionsAllBridges() noexcept
{
    assert(pthread_self() == thread_id);

    try
    {
        {
            auto already_queued = queuedLazySubscriptionProcessingAllBridges.lock();
            *already_queued = false;

            uint64_t eventfd_value = 0;
            if (read(lazySubscriptionsEventFd.get(), &eventfd_value, sizeof(uint64_t)) < 0)
                Logger::getInstance()->log(LOG_ERROR) << "Error reading fd in processLazySubsubscriptions: " << strerror(errno);
        }

        for(auto &bridge_pair : priv->clients.bridges)
        {
            if (!bridge_pair.second)
                continue;

            auto tracked_subs = bridge_pair.second->getTrackedSubscriptions();

            if (!tracked_subs)
                continue;

            tracked_subs->processTrackedSubscriptionMutations(bridge_pair.second, ProcessTrackedSubscriptionMutationsModifier::FirstFinishResending);
        }
    }
    catch (std::exception &ex)
    {
        Logger::getInstance()->log(LOG_ERR)
            << "Error in processLazySubsubscriptions: " << ex.what() << ". This shouldn't "
            << "happen and is likely a bug.";
    }
}

/**
 * @brief This is not for queueing in threads, but to defer actions
 * @param td
 *
 * When expanding lazy subscriptions, various actions done by the clients need to be finished until we can start
 * processing the mutations in all threads. For instance, the SUBACKs needs to be staged. This function is merely
 * a way to make it easy to make sure mutation processing is done after we return to the event loop. This prevents
 * having to pass that knowledge all the way up the originating call site.
 *
 * That's why there is no mutex around the data.
 */
void ThreadData::addThreadToDeferredMutationProcessing(const std::weak_ptr<ThreadData> &td)
{
    assert(pthread_self() == thread_id);

    const bool wakeup = priv->threadsToQueueAllLazySubMutationsIn.empty();
    priv->threadsToQueueAllLazySubMutationsIn.push_back(td);

    if (!wakeup)
        return;

    uint64_t one = 1;
    check<std::runtime_error>(write(processLazySubscriptionAffectedThreadsFd.get(), &one, sizeof(uint64_t)));
}

/**
 * @brief Counterpart of addThreadToDeferredMutationProcessing().
 */
void ThreadData::queueAllDeferredMutationProcessing() noexcept
{
    assert(pthread_self() == thread_id);

    try
    {
        uint64_t eventfd_value = 0;
        if (read(processLazySubscriptionAffectedThreadsFd.get(), &eventfd_value, sizeof(uint64_t)) < 0)
            Logger::getInstance()->log(LOG_ERROR) << "Error reading fd in queueAllDeferredMutationProcessing: " << strerror(errno);

        /*
         * A simple and fast (cache-local) way to filter out duplicates. Duplicates should be rare enough that we care more about
         * always being fast than sometimes trying to queue again.
         */
        std::array<ThreadData*, 8> dups {};
        size_t dups_pos {};

        for (const auto &t : priv->threadsToQueueAllLazySubMutationsIn)
        {
            std::shared_ptr<ThreadData> td = t.lock();

            if (!td)
                continue;

            assert(dups_pos <= dups.size());
            const auto end = dups.begin() + std::min<size_t>(dups.size(), dups_pos);
            if (std::find(dups.begin(), end, td.get()) != end)
                continue;

            if (dups_pos < dups.size())
                dups.at(dups_pos++) = td.get();

            td->queueProcessTrackedSubscriptionMutationsAllBridges();
        }

        priv->threadsToQueueAllLazySubMutationsIn.clear();
    }
    catch (std::exception &ex)
    {
        Logger::getInstance()->log(LOG_ERR)
            << "Error in queueAllDeferredMutationProcessing: " << ex.what() << ". This shouldn't "
            << "happen and is likely a bug.";
    }
}

void ThreadData::queueInitiateAllTrackedSubscriptionMutationsProcessing()
{
    auto f = [this]()
    {
        for (auto &pair : priv->clients.bridges)
        {
            auto t = pair.second->getTrackedSubscriptions();

            if (!t)
                continue;

            t->startProcessingMutations();
        }

        retryProcessingTrackedSubscriptionMutationsAll(ProcessTrackedSubscriptionMutationsModifier::Continue);
    };

    addImmediateTask(f);
}

void ThreadData::doKeepAliveCheck()
{
    assert(pthread_self() == thread_id);

    logger->logf(LOG_DEBUG, "doKeepAliveCheck in thread %d", threadnr);

    retryProcessingTrackedSubscriptionMutationsAll(ProcessTrackedSubscriptionMutationsModifier::Retry);
    queuePurgeStaleTrackedLazySubscriptionsAll(PurgeTrackedSubscriptionModifier::Retry);
    queueTimeoutTrackedSubscriptionStagedSubacksTimeouts();

    const std::chrono::seconds now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch());

    try
    {
        // Put clients to delete in here, to avoid holding two locks.
        std::vector<std::shared_ptr<Client>> clientsToRemove;

        std::vector<std::shared_ptr<Client>> clientsToRecheck;

        int slotsTotal = 0;
        int slotsProcessed = 0;
        int clientsChecked = 0;

        {
            logger->logf(LOG_DEBUG, "Checking clients with pending keep-alive checks in thread %d", threadnr);

            slotsTotal = priv->queuedKeepAliveChecks.size();

            auto pos = priv->queuedKeepAliveChecks.begin();
            while (pos != priv->queuedKeepAliveChecks.end())
            {
                const std::chrono::seconds &doCheckAt = pos->first;

                if (doCheckAt > now)
                    break;

                slotsProcessed++;

                std::vector<KeepAliveCheck> const &checks = pos->second;

                for (KeepAliveCheck const &k : checks)
                {
                    std::shared_ptr<Client> client = k.client.lock();
                    if (!client)
                        continue;

                    try
                    {
                        clientsChecked++;

                        if (client->isOutgoingConnection() && client->getAuthenticated())
                        {
                            client->writePing();
                        }

                        if (client->connectionExpired())
                        {
                            client->setExpirationReason();
                            clientsToRemove.push_back(client);
                        }
                        else
                        {
                            clientsToRecheck.push_back(client);
                        }
                    }
                    catch (std::exception &ex)
                    {
                        client->setDisconnectReason(ex.what());
                        clientsToRemove.push_back(client);
                    }
                }

                pos = priv->queuedKeepAliveChecks.erase(pos);
            }

            for (std::shared_ptr<Client> &c : clientsToRecheck)
            {
                try
                {
                    c->resetBuffersIfEligible();
                    queueClientNextKeepAliveCheck(c);
                }
                catch (std::exception &ex)
                {
                    c->setDisconnectReason(ex.what());
                    clientsToRemove.push_back(c);
                }
            }
        }

        logger->logf(LOG_DEBUG, "Checked %d clients in %d of %d keep-alive slots in thread %d", clientsChecked, slotsProcessed, slotsTotal, threadnr);


        for (std::shared_ptr<Client> c : clientsToRemove)
        {
            priv->clients.by_fd.erase(c->getFd());
        }
    }
    catch (std::exception &ex)
    {
        logger->logf(LOG_ERR, "Error handling keep-alives: %s.", ex.what());
    }
}

void ThreadData::initplugin()
{
    authentication.loadMosquittoPasswordFile();
    authentication.loadMosquittoAclFile();
    authentication.loadPlugin(*pluginLoader);
    authentication.init();
    authentication.securityInit(false);
}

void ThreadData::cleanupplugin()
{
    authentication.cleanup();
}

void ThreadData::reload(const Settings &settings)
{
    assert(pthread_self() == thread_id);

    logger->logf(LOG_DEBUG, "Doing reload in thread %d", threadnr);

    try
    {
        // Because the auth plugin has a reference to it, it will also be updated.
        settingsLocalCopy = settings;

        for (auto &pair : priv->clients.bridges)
        {
            std::shared_ptr<BridgeState> b = pair.second;

            if (!b)
                continue;

            b->resetReconnectCounter();
            b->initSSLAllowSoftfail(true);
        }

        authentication.securityCleanup(true);
        authentication.securityInit(true);
    }
    catch (std::exception &ex)
    {
        logger->logf(LOG_ERR, "Error reloading auth plugin: %s. Security checks will now fail, because we don't know the status of the plugin anymore.", ex.what());
    }
}

void ThreadData::queueReload(const Settings &settings)
{
    auto task_queue_locked = pub->taskQueue.lock();

    auto f = std::bind(&ThreadData::reload, this, settings);
    task_queue_locked->push_back(f);

    wakeUpThread();
}

void ThreadData::wakeUpThread()
{
    uint64_t one = 1;
    check<std::runtime_error>(write(taskEventFd, &one, sizeof(uint64_t)));
}


ThreadDataOwner::ThreadDataOwner(int threadnr, const Settings &settings, const std::shared_ptr<PluginLoader> &pluginLoader, const std::weak_ptr<MainApp> mainApp) :
    threadnr(threadnr),
    td(std::make_shared<ThreadData>(threadnr, settings, pluginLoader, mainApp)),
    td_weak(td)
{

}

ThreadDataOwner::~ThreadDataOwner()
{
    waitForQuit();
}

void ThreadDataOwner::start()
{
    this->thread = std::thread(&do_thread_work, std::move(td));
}

void ThreadDataOwner::waitForQuit()
{
    if (thread.joinable())
        thread.join();
}

std::shared_ptr<ThreadData> ThreadDataOwner::getThreadData() const
{
    auto result = td_weak.lock();
    if (!result)
        throw std::runtime_error("ThreadDataOwner::getThreadData() null");
    return result;
}

bool ThreadDataOwner::running() const
{
    auto t = td_weak.lock();
    if (!t)
        return false;
    return t->running;
}

bool ThreadDataOwner::finished() const
{
    auto t = td_weak.lock();
    if (!t)
        return true;
    return t->finished;
}

bool ThreadDataOwner::notAllWillQueuedButStillRunning() const
{
    auto t = td_weak.lock();
    if (!t)
        return false;
    return !t->allWillsQueued && t->running;
}

std::chrono::milliseconds ThreadDataOwner::getDrift() const
{
    auto t = td_weak.lock();
    if (!t)
        return std::chrono::milliseconds(0);
    return t->driftCounter.getAvgDrift();
}

void ThreadDataOwner::setThreadPrefix(const std::string prefix)
{
    auto t = td_weak.lock();
    if (!t)
        return;

    t->setThreadPrefix(prefix);
}




