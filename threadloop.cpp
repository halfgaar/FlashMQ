/*
This file is part of FlashMQ (https://www.flashmq.org)
Copyright (C) 2021-2023 Wiebe Cazemier

FlashMQ is free software: you can redistribute it and/or modify
it under the terms of The Open Software License 3.0 (OSL-3.0).

See LICENSE for license details.
*/

#include "threadloop.h"
#include "settings.h"
#include "threadglobals.h"
#include "mainapp.h"
#include "utils.h"
#include "exceptions.h"

void do_thread_work(std::shared_ptr<ThreadData> &&threadData)
{
    maskAllSignalsCurrentThread();
    threadData->setName();

    int epoll_fd = threadData->getEpollFd();
    ThreadGlobals::assignThreadData(threadData);
    ThreadGlobals::assignSettings(&threadData->settingsLocalCopy);

    std::vector<epoll_event> events(MAX_EVENTS);
    std::vector<MqttPacket> packetQueueIn;

    Logger *logger = Logger::getInstance();

    threadData->running = false;

    try
    {
        logger->logf(LOG_NOTICE, "Thread %d doing auth init.", threadData->threadnr);
        threadData->initplugin();
        threadData->running = true;

        auto lockedMainApp = threadData->mMainApp.lock();

        if (!threadData->deferThreadReady && lockedMainApp)
        {
            lockedMainApp->queueThreadInitDecrement();
        }
    }
    catch(std::exception &ex)
    {
        logger->logf(LOG_ERR, "Error initializing auth back-end: %s", ex.what());

        auto lockedMainApp = threadData->mMainApp.lock();

        if (lockedMainApp)
        {
            lockedMainApp->quit();
        }
    }

    std::vector<ReadyClient> ready_clients;

    while (threadData->running)
    {
        VectorClearGuard clear_ready_clients(ready_clients);

        const uint32_t next_task_delay = threadData->pub->delayedTasks.getTimeTillNext();
        const uint32_t epoll_wait_time = std::min<uint32_t>(next_task_delay, 100);

        int fdcount = epoll_wait(epoll_fd, events.data(), events.size(), epoll_wait_time);

        if (__builtin_expect(epoll_wait_time == 0, 0))
        {
            threadData->pub->delayedTasks.performAll();
        }

        threadData->updateNrOfClients();

        if (fdcount < 0)
        {
            if (errno == EINTR)
                continue;
            logger->logf(LOG_ERR, "Problem waiting for fd: %s", strerror(errno));
        }
        for (int i = 0; i < fdcount; i++)
        {
            struct epoll_event cur_ev = events.at(i);
            int fd = cur_ev.data.fd;

            if (fd == threadData->taskEventFd)
            {
                threadData->performAllImmediateTasks();

                try
                {
                    threadData->setQueuedRetainedMessages();
                }
                catch (std::exception &ex)
                {
                    Logger *logger = Logger::getInstance();
                    logger->log(LOG_ERR) << "Error in setting queued retained messages: " << ex.what() << ". This shouldn't "
                                         << "happen and is likely a bug. Clearing the queue for safety.";
                    threadData->clearQueuedRetainedMessages();
                }
            }
            else if (fd == threadData->disconnectingAllEventFd)
            {
                /*
                 * This block (and related) ensures all the clients get processed at least once when a shutdown
                 * is initiated, so that all clients (that can), are sent a disconnect packet.
                 */

                uint64_t eventfd_value = 0;
                if (read(fd, &eventfd_value, sizeof(uint64_t)) < 0)
                    logger->log(LOG_ERROR) << "Error reading event fd: " << strerror(errno);

                for (std::weak_ptr<Client> &wc : threadData->pub->disconnectingClients)
                {
                    std::shared_ptr<Client> c = wc.lock();

                    if (!c)
                        continue;

                    ready_clients.emplace_back(EPOLLOUT, std::move(c));
                }

                threadData->pub->disconnectingClients.clear();
                threadData->queueQuit();
            }
            else if (fd == threadData->pub->acceptQueue.event_fd.get())
            {
                threadData->pub->acceptQueue.readFd();
                threadData->acceptPendingClients();
            }
            else if (fd == threadData->processLazySubscriptionAffectedThreadsFd.get())
            {
                threadData->queueAllDeferredMutationProcessing();
            }
            else if (fd == threadData->lazySubscriptionsEventFd.get())
            {
                threadData->processLazySubsubscriptionsAllBridges();
            }
            else if (fd == threadData->subacksEventFd.get())
            {
                threadData->processImmediateSubacks();
            }
            else
            {
                ready_clients.emplace_back(static_cast<uint32_t>(cur_ev.events), threadData->getClient(fd));

                if (__builtin_expect(!ready_clients.back().client, 0))
                {
                    ready_clients.pop_back();

                    // If the fd is not a client, it may be an externally monitored fd, from the plugin.
                    auto pos = threadData->pub->externalFds.find(fd);
                    if (pos != threadData->pub->externalFds.end())
                    {
                        std::weak_ptr<void> &p = pos->second;
                        threadData->authentication.fdReady(fd, cur_ev.events, p);
                    }
                }
            }
        }

        for (ReadyClient &ready_client : ready_clients)
        {
            std::shared_ptr<Client> &client = ready_client.client;

            if (!client)
                continue;

            try
            {
                if (client->getHaProxyStage() != HaProxyStage::DoneOrNotNeeded)
                {
                    if (client->readHaProxyData() == HaProxyStage::DoneOrNotNeeded)
                    {
                        if (client->getHaProxyConnectionType() == HaProxyConnectionType::Local)
                        {
                            client->setDisconnectReason("HAProxy health check");
                            threadData->removeClient(client);
                        }
                    }

                    continue;
                }
                if (client->isOutgoingConnection() && !client->getOutgoingConnectionEstablished())
                {
                    client->detectOutgoingConnectionEstablished();
                    continue;
                }
                if (ready_client.events & EPOLLHUP)
                {
                    client->setDisconnectReason("Hang up");
                }
                if (ready_client.events & EPOLLERR)
                {
                    client->setDisconnectReasonFromSocketError();
                    threadData->removeClient(client);
                    continue;
                }
                if (client->isSsl() && !client->isSslAccepted())
                {
                    client->startOrContinueSslHandshake();
                    continue;
                }
                if (__builtin_expect((ready_client.events & EPOLLOUT) && client->hasAsyncAuthResult(), 0))
                {
                    const std::unique_ptr<AsyncAuthResult> auth = client->stealAsyncAuthResult();

                    if (auth)
                        threadData->continuationOfAuthentication(client, auth->result, auth->authMethod, auth->authData);
                }
                if ((ready_client.events & EPOLLIN) || ((ready_client.events & EPOLLOUT) && client->getSslReadWantsWrite()))
                {
                    VectorClearGuard vectorClear(packetQueueIn);
                    const DisconnectStage disconnect = client->readFdIntoBuffer();
                    client->bufferToMqttPackets(packetQueueIn, client);

                    for (MqttPacket &packet : packetQueueIn)
                    {
#ifdef TESTING
                        if (client->onPacketReceived)
                            client->onPacketReceived(packet);
                        else
#endif
                        if (packet.handle(client) == HandleResult::Defer)
                        {
                            client->addPacketToAfterAsyncQueue(std::move(packet));
                        }
                    }

                    if (disconnect == DisconnectStage::Now)
                    {
                        client->setDisconnectReason("socket disconnect detected");
                        threadData->removeClient(client);
                        continue;
                    }
                }
                if ((ready_client.events & EPOLLOUT) || ((ready_client.events & EPOLLIN) && client->getSslWriteWantsRead()))
                {
                    client->writeBufIntoFd();

                    if (client->getDisconnectStage() == DisconnectStage::Now)
                    {
                        threadData->removeClient(client);
                        continue;
                    }
                }
            }
            catch (ProtocolError &ex)
            {
                std::string reason("Protocol error: ");
                reason.append(ex.what());
                client->setDisconnectReason(reason, LOG_WARNING);
                bool clientRemoved = true;

                try
                {
                    if (!client->getAuthenticated())
                    {
                        ConnAck connAck(client->getProtocolVersion(), ex.reasonCode);

                        if (connAck.supported_reason_code && !client->isOutgoingConnection())
                        {
                            MqttPacket p(connAck);
                            client->writeMqttPacket(p);
                            client->setDisconnectStage(DisconnectStage::SendPendingAppData);
                        }
                        else
                        {
                            clientRemoved = false;
                        }
                    }
                    else if (client->getProtocolVersion() >= ProtocolVersion::Mqtt5)
                    {
                        Disconnect d(client->getProtocolVersion(), ex.reasonCode);
                        MqttPacket p(d);
                        client->writeMqttPacket(p);
                        client->setDisconnectStage(DisconnectStage::SendPendingAppData);

                        // When a client's TCP buffers are full (when the client is gone, for instance), EPOLLOUT will never be
                        // reported. In those cases, the client is not removed; not until the keep-alive mechanism anyway. Is
                        // that a problem?
                    }
                    else
                    {
                        clientRemoved = false;
                    }
                }
                catch (std::exception &inner_ex)
                {
                    clientRemoved = false;
                    logger->log(LOG_ERROR) << "Exception when notyfing client about ProtocolError: " << inner_ex.what();
                }

                if (!clientRemoved)
                {
                    threadData->removeClient(client);
                }
            }
            catch(BadClientException &ex)
            {
                client->setDisconnectReason(ex.what(), ex.getLogLevel().value_or(-1));
                threadData->removeClient(client);
            }
            catch(std::exception &ex)
            {
                client->setDisconnectReason(ex.what());
                logger->log(LOG_ERR) << "Error handling client: " << ex.what() << ". Removing client " << client->repr();
                threadData->removeClient(client);
            }
        }
    }

    try
    {
        logger->logf(LOG_NOTICE, "Thread %d doing auth cleanup.", threadData->threadnr);
        threadData->cleanupplugin();
    }
    catch(std::exception &ex)
    {
        logger->logf(LOG_ERR, "Error cleaning auth back-end: %s", ex.what());
    }

    threadData->clear();
    threadData->finished = true;
}

ReadyClient::ReadyClient(uint32_t events, std::shared_ptr<Client> &&client) :
    events(events),
    client(std::move(client))
{

}
