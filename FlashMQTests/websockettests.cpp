#include "maintests.h"
#include "testhelpers.h"

#include <fstream>
#include <sys/types.h>
#include <sys/socket.h>
#include <poll.h>

#include "threadglobals.h"
#include "http.h"

#include "filecloser.h"

void pollFd(int fd, bool throw_on_timeout)
{
    struct pollfd polls[1];
    memset(polls, 0, sizeof(struct pollfd));
    polls[0].fd = fd;
    polls[0].events = POLLIN;

    const int rc = poll(polls, 1, 1000);

    if (rc == 0 && throw_on_timeout)
        throw std::runtime_error("Poll readFromSocket timed out");
    if (rc < 0)
        throw std::runtime_error(strerror(errno));
}

std::vector<char> readFromSocket(int fd, bool throw_on_timeout, size_t expected_bytes=0)
{
    std::vector<char> answer;
    char buf[1024];

    pollFd(fd, throw_on_timeout);

    ssize_t n = 0;
    while ((n = read(fd, buf, 1024)) != 0)
    {
        if (n > 0)
            answer.insert(answer.end(), buf, buf + n);
        else if (errno == EWOULDBLOCK)
        {
            if (answer.size() < expected_bytes)
                pollFd(fd, throw_on_timeout);
            else
                break;
        }
        else
            throw std::runtime_error(strerror(errno));
    }

    return answer;
}

void MainTests::testWebsocketPing()
{
    try
    {
        Settings settings;
        std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
        std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
        std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

        int listen_socket = socket(AF_INET, SOCK_STREAM, 0);
        FileCloser listener_closer(listen_socket);

        int optval = 1;
        check<std::runtime_error>(setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &optval, sizeof(optval)));

        BindAddr bindAddr(AF_INET, "127.0.0.1", 22123);

        check<std::runtime_error>(bind(listen_socket, bindAddr.get(), bindAddr.getLen()));
        check<std::runtime_error>(listen(listen_socket, 64));

        int client_socket = socket(AF_INET, SOCK_STREAM, 0);
        int flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(client_socket, F_SETFL, flags | O_NONBLOCK ));

        std::shared_ptr<Client> c1(new Client(ClientType::Normal, client_socket, t, FmqSsl(), ConnectionProtocol::WebsocketMqtt, HaProxyMode::Off, nullptr, settings, false));
        c1->addToEpoll(EPOLLIN);
        std::shared_ptr<Client> client = c1;
        t->giveClient(std::move(c1));

        ::connect(client_socket, bindAddr.get(), bindAddr.getLen());

        int socket_to_client = accept(listen_socket, nullptr, nullptr);
        FileCloser socket_to_client_closer(socket_to_client);

        if (socket_to_client < 0)
            throw std::runtime_error("Couldn't accept socket.");

        flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(socket_to_client, F_SETFL, flags | O_NONBLOCK ));

        int error = 0;
        socklen_t optlen = sizeof(int);
        int count = 0;
        do
        {
            check<std::runtime_error>(getsockopt(client_socket, SOL_SOCKET, SO_ERROR, &error, &optlen));
        }
        while(error == EINPROGRESS && count++ < 1000);

        if (error > 0 && error != EINPROGRESS)
            throw std::runtime_error(strerror(error));

        std::ifstream input("plainwebsocketpacket1_handshake.dat", std::ios::binary);
        std::vector<unsigned char> websocketstart(std::istreambuf_iterator<char>(input), {});

        {
            write(socket_to_client, websocketstart.data(), websocketstart.size());
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            std::vector<char> answer = readFromSocket(socket_to_client, true);
            std::string answer_string(answer.begin(), answer.end());

            QVERIFY(startsWith(answer_string, "HTTP/1.1 101 Switching Protocols"));

        }

        // We now have an upgraded connection, and can test websocket frame decoding.

        {
            size_t l = 0;
            std::vector<char> pingFrame(1024);
            pingFrame[l++] = 0x09; // opcode 9
            pingFrame[l++] = 0x00; // Unmasked. payload length;
            write(socket_to_client, pingFrame.data(), l);
            pollFd(client_socket, true);
            client->readFdIntoBuffer();
            client->writeBufIntoFd();

            std::vector<char> answer = readFromSocket(socket_to_client, true);
            MYCASTCOMPARE(answer.at(0), 0x8A); // 'final bit', final fragment of message, opcode A (pong).
            MYCASTCOMPARE(answer.at(1), 0x00); // Zero payload.
        }

        {
            size_t l = 0;
            std::vector<char> pingFrameWithPayload(1024);
            pingFrameWithPayload[l++] = 0x09; // opcode 9
            pingFrameWithPayload[l++] = 0x05; // Unmasked. payload length;
            pingFrameWithPayload[l++] = 'h';
            pingFrameWithPayload[l++] = 'e';
            pingFrameWithPayload[l++] = 'l';
            pingFrameWithPayload[l++] = 'l';
            pingFrameWithPayload[l++] = 'o';
            write(socket_to_client, pingFrameWithPayload.data(), l);
            pollFd(client_socket, true);
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            {
                std::vector<char> answer = readFromSocket(socket_to_client, true);
                int i = 0;
                MYCASTCOMPARE(answer.at(i++), 0x8A); // 'final bit', final fragment of message, opcode A (pong).
                MYCASTCOMPARE(answer.at(i++), 0x05); // Payload length
                MYCASTCOMPARE(answer.at(i++), 'h');
                MYCASTCOMPARE(answer.at(i++), 'e');
                MYCASTCOMPARE(answer.at(i++), 'l');
                MYCASTCOMPARE(answer.at(i++), 'l');
                MYCASTCOMPARE(answer.at(i++), 'o');
            }

            // Again, but don't send all data. This would get stuck in a loop before, which should be fixed now.
            write(socket_to_client, pingFrameWithPayload.data(), l-1);
            pollFd(client_socket, true);
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            usleep(10000);
            {
                std::vector<char> answer = readFromSocket(socket_to_client, false);
                QVERIFY(answer.empty());
            }

            // And complete the last byte
            write(socket_to_client, pingFrameWithPayload.data() + (l-1), 1);
            pollFd(client_socket, true);
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            {
                std::vector<char> answer = readFromSocket(socket_to_client, true);
                int i = 0;
                MYCASTCOMPARE(answer.at(i++), 0x8A); // 'final bit', final fragment of message, opcode A (pong).
                MYCASTCOMPARE(answer.at(i++), 0x05); // Payload length
                MYCASTCOMPARE(answer.at(i++), 'h');
                MYCASTCOMPARE(answer.at(i++), 'e');
                MYCASTCOMPARE(answer.at(i++), 'l');
                MYCASTCOMPARE(answer.at(i++), 'l');
                MYCASTCOMPARE(answer.at(i++), 'o');
            }

            {
                int m = 0;
                char mask[4] = {31,11,66,120};

                size_t l = 0;
                std::vector<char> pingFrameWithMaskedPayload(1024);
                pingFrameWithMaskedPayload[l++] = 0x09; // opcode 9
                pingFrameWithMaskedPayload[l++] = 0x86; // Unmasked. payload length;
                pingFrameWithMaskedPayload[l++] = mask[0];
                pingFrameWithMaskedPayload[l++] = mask[1];
                pingFrameWithMaskedPayload[l++] = mask[2];
                pingFrameWithMaskedPayload[l++] = mask[3];
                pingFrameWithMaskedPayload[l++] = 'a' ^ mask[m++ % 4];
                pingFrameWithMaskedPayload[l++] = 'b' ^ mask[m++ % 4];
                pingFrameWithMaskedPayload[l++] = 'c' ^ mask[m++ % 4];
                pingFrameWithMaskedPayload[l++] = 'd' ^ mask[m++ % 4];
                pingFrameWithMaskedPayload[l++] = 'e' ^ mask[m++ % 4];
                pingFrameWithMaskedPayload[l++] = 'f' ^ mask[m++ % 4];

                write(socket_to_client, pingFrameWithMaskedPayload.data(), l);
                pollFd(client_socket, true);
                client->readFdIntoBuffer();
                client->writeBufIntoFd();

                std::vector<char> answer = readFromSocket(socket_to_client, true);
                std::string answer_string(answer.begin() + 2, answer.end());

                QCOMPARE(answer_string.c_str(), "abcdef");
            }
        }
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }
}

/**
 * At some point there was a bug where websocketBytesToReadBuffer() would spin if you'd specify a large frame length,
 * because it kept trying to read bytes that weren't there. The fix for it still had the issue that when a small
 * amount of bytes were left to read, it would consider it not enough and break out of the loop.
 */
void MainTests::testWebsocketCorruptLengthFrame()
{
    try
    {
        Settings settings;
        std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
        std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
        std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

        int listen_socket = socket(AF_INET, SOCK_STREAM, 0);
        FileCloser listener_closer(listen_socket);

        int optval = 1;
        check<std::runtime_error>(setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &optval, sizeof(optval)));

        BindAddr bindAddr(AF_INET, "127.0.0.1", 22123);

        check<std::runtime_error>(bind(listen_socket, bindAddr.get(), bindAddr.getLen()));
        check<std::runtime_error>(listen(listen_socket, 64));

        int client_socket = socket(AF_INET, SOCK_STREAM, 0);
        int flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(client_socket, F_SETFL, flags | O_NONBLOCK ));

        std::shared_ptr<Client> c1(new Client(ClientType::Normal, client_socket, t, FmqSsl(), ConnectionProtocol::WebsocketMqtt, HaProxyMode::Off, nullptr, settings, false));
        c1->addToEpoll(EPOLLIN);
        std::shared_ptr<Client> client = c1;
        t->giveClient(std::move(c1));

        ::connect(client_socket, bindAddr.get(), bindAddr.getLen());

        int socket_to_client = accept(listen_socket, nullptr, nullptr);
        FileCloser socket_to_client_closer(socket_to_client);

        if (socket_to_client < 0)
            throw std::runtime_error("Couldn't accept socket.");

        flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(socket_to_client, F_SETFL, flags | O_NONBLOCK ));

        int error = 0;
        socklen_t optlen = sizeof(int);
        int count = 0;
        do
        {
            check<std::runtime_error>(getsockopt(client_socket, SOL_SOCKET, SO_ERROR, &error, &optlen));
        }
        while(error == EINPROGRESS && count++ < 1000);

        if (error > 0 && error != EINPROGRESS)
            throw std::runtime_error(strerror(error));

        std::ifstream input("plainwebsocketpacket1_handshake.dat", std::ios::binary);
        std::vector<unsigned char> websocketstart(std::istreambuf_iterator<char>(input), {});

        {
            write(socket_to_client, websocketstart.data(), websocketstart.size());
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            std::vector<char> answer = readFromSocket(socket_to_client, true);
            std::string answer_string(answer.begin(), answer.end());

            QVERIFY(startsWith(answer_string, "HTTP/1.1 101 Switching Protocols"));

        }

        // We now have an upgraded connection, and can test websocket frame decoding.

        {
            size_t l = 0;
            std::vector<char> frame(1024);
            frame[l++] = 0x02; // opcode 2, binary
            frame[l++] = 127; // Unmasked. payload length;

            // Huge extended payload length
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;

            frame[l++] = 0b00010000; // invalid connect packet
            frame[l++] = 12; // length is too short.
            frame[l++] = 0;
            frame[l++] = 4;
            frame[l++] = 'M';
            frame[l++] = 'Q';
            frame[l++] = 'T';
            frame[l++] = 'T';
            frame[l++] = 4;
            frame[l++] = 0;

            // Keepalive
            frame[l++] = 0;
            frame[l++] = 60;

            // Clientid
            frame[l++] = 0;
            frame[l++] = 1;
            frame[l++] = 'a';

            write(socket_to_client, frame.data(), l);
            pollFd(client_socket, true);
            client->readFdIntoBuffer();

            std::vector<MqttPacket> packets;
            client->bufferToMqttPackets(packets, client);

            for (auto &pack : packets)
            {
                pack.handle(client);
            }

            QVERIFY2(false, "You shouldn't end up here.");

            std::vector<char> answer = readFromSocket(socket_to_client, true);
        }
    }
    catch (std::exception &ex)
    {
        const std::string msg(ex.what());
        QVERIFY(strContains(msg, "Invalid packet: header specifies invalid length."));
    }
}

void MainTests::testWebsocketHugePing()
{
    try
    {
        Settings settings;
        std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
        std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
        std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

        int listen_socket = socket(AF_INET, SOCK_STREAM, 0);
        FileCloser listener_closer(listen_socket);

        int optval = 1;
        check<std::runtime_error>(setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &optval, sizeof(optval)));

        BindAddr bindAddr(AF_INET, "127.0.0.1", 22123);

        check<std::runtime_error>(bind(listen_socket, bindAddr.get(), bindAddr.getLen()));
        check<std::runtime_error>(listen(listen_socket, 64));

        int client_socket = socket(AF_INET, SOCK_STREAM, 0);
        int flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(client_socket, F_SETFL, flags | O_NONBLOCK ));

        std::shared_ptr<Client> c1(new Client(ClientType::Normal, client_socket, t, FmqSsl(), ConnectionProtocol::WebsocketMqtt, HaProxyMode::Off, nullptr, settings, false));
        c1->addToEpoll(EPOLLIN);
        std::shared_ptr<Client> client = c1;
        t->giveClient(std::move(c1));

        ::connect(client_socket, bindAddr.get(), bindAddr.getLen());

        int socket_to_client = accept(listen_socket, nullptr, nullptr);
        FileCloser socket_to_client_closer(socket_to_client);

        if (socket_to_client < 0)
            throw std::runtime_error("Couldn't accept socket.");

        flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(socket_to_client, F_SETFL, flags | O_NONBLOCK ));

        int error = 0;
        socklen_t optlen = sizeof(int);
        int count = 0;
        do
        {
            check<std::runtime_error>(getsockopt(client_socket, SOL_SOCKET, SO_ERROR, &error, &optlen));
        }
        while(error == EINPROGRESS && count++ < 1000);

        if (error > 0 && error != EINPROGRESS)
            throw std::runtime_error(strerror(error));

        std::ifstream input("plainwebsocketpacket1_handshake.dat", std::ios::binary);
        std::vector<unsigned char> websocketstart(std::istreambuf_iterator<char>(input), {});

        {
            write(socket_to_client, websocketstart.data(), websocketstart.size());
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            std::vector<char> answer = readFromSocket(socket_to_client, true);
            std::string answer_string(answer.begin(), answer.end());

            QVERIFY(startsWith(answer_string, "HTTP/1.1 101 Switching Protocols"));

        }

        // We now have an upgraded connection, and can test websocket frame decoding.

        {
            size_t l = 0;
            std::vector<char> frame(1024);
            frame[l++] = 0x09; // opcode 9, ping
            frame[l++] = 127; // Unmasked. payload length;

            // Huge extended payload length
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;
            frame[l++] = 0x99;

            frame[l++] = 'h';
            frame[l++] = 'e';
            frame[l++] = 'l';
            frame[l++] = 'l';
            frame[l++] = 'o';

            write(socket_to_client, frame.data(), l);
            pollFd(client_socket, true);
            client->readFdIntoBuffer();
            client->writeBufIntoFd();

            usleep(10000);

            QVERIFY2(false, "Can't end up here. We must have gotten an exception");

            {
                std::vector<char> answer = readFromSocket(socket_to_client, false);
                QVERIFY(answer.empty());
            }
        }
    }
    catch (std::exception &ex)
    {
        std::string msg(ex.what());
        QVERIFY(strContains(msg, "The option 'client_max_write_buffer_size / 2' is lower than the ping frame we're are supposed to pong back"));
        QVERIFY2(true, ex.what());
    }
}

/**
 * @brief test sending many medium sized websocket ping frames, exceeding the initial buffer site of 1k. This
 * tests for stall conditions, for instance.
 */
void MainTests::testWebsocketManyBigPingFrames()
{
    try
    {
        Settings settings;

        MYCASTCOMPARE(settings.clientMaxWriteBufferSize, 1048576);
        MYCASTCOMPARE(settings.clientInitialBufferSize, 1024);

        std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
        std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
        std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

        int listen_socket = socket(AF_INET, SOCK_STREAM, 0);
        FileCloser listener_closer(listen_socket);

        int optval = 1;
        check<std::runtime_error>(setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &optval, sizeof(optval)));

        BindAddr bindAddr(AF_INET, "127.0.0.1", 22123);

        check<std::runtime_error>(bind(listen_socket, bindAddr.get(), bindAddr.getLen()));
        check<std::runtime_error>(listen(listen_socket, 64));

        int client_socket = socket(AF_INET, SOCK_STREAM, 0);
        int flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(client_socket, F_SETFL, flags | O_NONBLOCK ));

        std::shared_ptr<Client> c1(new Client(ClientType::Normal, client_socket, t, FmqSsl(), ConnectionProtocol::WebsocketMqtt, HaProxyMode::Off, nullptr, settings, false));
        c1->addToEpoll(EPOLLIN);
        std::shared_ptr<Client> client = c1;
        t->giveClient(std::move(c1));

        ::connect(client_socket, bindAddr.get(), bindAddr.getLen());

        int socket_to_client = accept(listen_socket, nullptr, nullptr);
        FileCloser socket_to_client_closer(socket_to_client);

        if (socket_to_client < 0)
            throw std::runtime_error("Couldn't accept socket.");

        flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(socket_to_client, F_SETFL, flags | O_NONBLOCK ));

        int error = 0;
        socklen_t optlen = sizeof(int);
        int count = 0;
        do
        {
            check<std::runtime_error>(getsockopt(client_socket, SOL_SOCKET, SO_ERROR, &error, &optlen));
        }
        while(error == EINPROGRESS && count++ < 1000);

        if (error > 0 && error != EINPROGRESS)
            throw std::runtime_error(strerror(error));

        std::ifstream input("plainwebsocketpacket1_handshake.dat", std::ios::binary);
        std::vector<unsigned char> websocketstart(std::istreambuf_iterator<char>(input), {});

        {
            write(socket_to_client, websocketstart.data(), websocketstart.size());
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            std::vector<char> answer = readFromSocket(socket_to_client, true);
            std::string answer_string(answer.begin(), answer.end());

            QVERIFY(startsWith(answer_string, "HTTP/1.1 101 Switching Protocols"));

        }

        // We now have an upgraded connection, and can test websocket frame decoding.

        {
            size_t l = 0;
            std::vector<unsigned char> frame(1048576);

            for (int z = 0; z < 10; z++)
            {
                frame[l++] = 0x09; // opcode 9, ping
                frame[l++] = 126; // Unmasked. payload length signals following two bytes specify length;

                const uint16_t payload_size = 32768;

                frame[l++] = static_cast<unsigned char>((payload_size & 0xFF00) >> 8);
                frame[l++] = static_cast<unsigned char>(payload_size & 0x00FF);

                frame[l++] = 'h';
                frame[l++] = 'e';
                frame[l++] = 'l';
                frame[l++] = 'l';
                frame[l++] = 'o';

                l += payload_size - 5;
            }

            write(socket_to_client, frame.data(), l);

            // Hacky, I know.
            while (true)
            {
                try
                {
                    pollFd(client_socket, true);
                    client->readFdIntoBuffer();
                }
                catch (std::exception &ex)
                {
                    break;
                }
            }

            client->writeBufIntoFd();

            std::vector<char> answer = readFromSocket(socket_to_client, true, 327720);
            MYCASTCOMPARE(answer.size(), 327720);

            size_t k = 0;
            for (int z = 0; z < 10; z++)
            {
                QVERIFY(static_cast<unsigned char>(answer[k++]) == 0x8a); // Final frame, opcode A (pong)
                QVERIFY(static_cast<unsigned char>(answer[k++]) == 126); // Payload length

                const uint8_t size_msb = answer[k++];
                const uint8_t size_lsb = answer[k++];
                const uint16_t size = (size_msb << 8) | size_lsb;

                QCOMPARE(size, 32768);

                QCOMPARE(answer[k++], 'h');
                QCOMPARE(answer[k++], 'e');
                QCOMPARE(answer[k++], 'l');
                QCOMPARE(answer[k++], 'l');
                QCOMPARE(answer[k++], 'o');

                for (int i = 0; i < size - 5; i++)
                {
                    QVERIFY(static_cast<unsigned char>(answer[k++]) == 0);
                }
            }

            QCOMPARE(l,k);
            MYCASTCOMPARE(l, 327720);
            QVERIFY(l == answer.size());
        }
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }
}

void MainTests::testWebsocketClose()
{
    try
    {
        Settings settings;
        std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
        std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
        std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

        int listen_socket = socket(AF_INET, SOCK_STREAM, 0);
        FileCloser listener_closer(listen_socket);

        int optval = 1;
        check<std::runtime_error>(setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &optval, sizeof(optval)));

        BindAddr bindAddr(AF_INET, "127.0.0.1", 22123);

        check<std::runtime_error>(bind(listen_socket, bindAddr.get(), bindAddr.getLen()));
        check<std::runtime_error>(listen(listen_socket, 64));

        int client_socket = socket(AF_INET, SOCK_STREAM, 0);
        int flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(client_socket, F_SETFL, flags | O_NONBLOCK ));

        std::shared_ptr<Client> c1(new Client(ClientType::Normal, client_socket, t, FmqSsl(), ConnectionProtocol::WebsocketMqtt, HaProxyMode::Off, nullptr, settings, false));
        c1->addToEpoll(EPOLLIN);
        std::shared_ptr<Client> client = c1;
        t->giveClient(std::move(c1));

        ::connect(client_socket, bindAddr.get(), bindAddr.getLen());

        int socket_to_client = accept(listen_socket, nullptr, nullptr);
        FileCloser socket_to_client_closer(socket_to_client);

        if (socket_to_client < 0)
            throw std::runtime_error("Couldn't accept socket.");

        flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(socket_to_client, F_SETFL, flags | O_NONBLOCK ));

        int error = 0;
        socklen_t optlen = sizeof(int);
        int count = 0;
        do
        {
            check<std::runtime_error>(getsockopt(client_socket, SOL_SOCKET, SO_ERROR, &error, &optlen));
        }
        while(error == EINPROGRESS && count++ < 1000);

        if (error > 0 && error != EINPROGRESS)
            throw std::runtime_error(strerror(error));

        std::ifstream input("plainwebsocketpacket1_handshake.dat", std::ios::binary);
        std::vector<unsigned char> websocketstart(std::istreambuf_iterator<char>(input), {});

        {
            write(socket_to_client, websocketstart.data(), websocketstart.size());
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            std::vector<char> answer = readFromSocket(socket_to_client, true);
            std::string answer_string(answer.begin(), answer.end());

            QVERIFY(startsWith(answer_string, "HTTP/1.1 101 Switching Protocols"));

        }

        // We now have an upgraded connection, and can test websocket frame decoding.

        {
            {
                size_t l = 0;
                std::vector<char> closeFrame(1024);
                closeFrame[l++] = 0x08; // opcode 8 = close
                closeFrame[l++] = 0x00; // Unmasked. payload length;
                write(socket_to_client, closeFrame.data(), l);
            }

            {
                size_t l = 0;
                std::vector<char> pingFrameWithPayload(1024);
                pingFrameWithPayload[l++] = 0x09; // opcode 9
                pingFrameWithPayload[l++] = 0x05; // Unmasked. payload length;
                pingFrameWithPayload[l++] = 'h';
                pingFrameWithPayload[l++] = 'e';
                pingFrameWithPayload[l++] = 'l';
                pingFrameWithPayload[l++] = 'l';
                pingFrameWithPayload[l++] = 'o';

                write(socket_to_client, pingFrameWithPayload.data(), l);
            }

            pollFd(client_socket, true);
            DisconnectStage ds = client->readFdIntoBuffer();

            QVERIFY(ds == DisconnectStage::Now);
        }
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }
}

/**
 * Websocket reads can return data together with 'would block'. There was a bug where, when such data exactly filled the read
 * buffer, the buffer wasn't grown. If that data was an incomplete MQTT packet, the client would never be read from again.
 */
void MainTests::testWebsocketFrameExactlyFillsReadBuffer()
{
    try
    {
        Settings settings;
        std::shared_ptr<PluginLoader> pluginLoader = std::make_shared<PluginLoader>();
        std::shared_ptr<SubscriptionStore> store(new SubscriptionStore());
        std::shared_ptr<ThreadData> t(new ThreadData(0, settings, pluginLoader, std::weak_ptr<MainApp>()));

        int listen_socket = socket(AF_INET, SOCK_STREAM, 0);
        FileCloser listener_closer(listen_socket);

        int optval = 1;
        check<std::runtime_error>(setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &optval, sizeof(optval)));

        BindAddr bindAddr(AF_INET, "127.0.0.1", 22123);

        check<std::runtime_error>(bind(listen_socket, bindAddr.get(), bindAddr.getLen()));
        check<std::runtime_error>(listen(listen_socket, 64));

        int client_socket = socket(AF_INET, SOCK_STREAM, 0);
        int flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(client_socket, F_SETFL, flags | O_NONBLOCK ));

        std::shared_ptr<Client> c1(new Client(ClientType::Normal, client_socket, t, FmqSsl(), ConnectionProtocol::WebsocketMqtt, HaProxyMode::Off, nullptr, settings, false));
        c1->addToEpoll(EPOLLIN);
        std::shared_ptr<Client> client = c1;
        t->giveClient(std::move(c1));

        ::connect(client_socket, bindAddr.get(), bindAddr.getLen());

        int socket_to_client = accept(listen_socket, nullptr, nullptr);
        FileCloser socket_to_client_closer(socket_to_client);

        if (socket_to_client < 0)
            throw std::runtime_error("Couldn't accept socket.");

        flags = fcntl(listen_socket, F_GETFL);
        check<std::runtime_error>(fcntl(socket_to_client, F_SETFL, flags | O_NONBLOCK ));

        int error = 0;
        socklen_t optlen = sizeof(int);
        int count = 0;
        do
        {
            check<std::runtime_error>(getsockopt(client_socket, SOL_SOCKET, SO_ERROR, &error, &optlen));
        }
        while(error == EINPROGRESS && count++ < 1000);

        if (error > 0 && error != EINPROGRESS)
            throw std::runtime_error(strerror(error));

        std::ifstream input("plainwebsocketpacket1_handshake.dat", std::ios::binary);
        std::vector<unsigned char> websocketstart(std::istreambuf_iterator<char>(input), {});

        {
            write(socket_to_client, websocketstart.data(), websocketstart.size());
            client->readFdIntoBuffer();
            client->writeBufIntoFd();
            std::vector<char> answer = readFromSocket(socket_to_client, true);
            std::string answer_string(answer.begin(), answer.end());

            QVERIFY(startsWith(answer_string, "HTTP/1.1 101 Switching Protocols"));
        }

        // A CONNECT packet that is bigger than the initial read buffer.
        const size_t clientIdLength = 1086;
        const size_t remainingLength = 12 + clientIdLength;
        QCOMPARE(remainingLength, 1098u);

        std::vector<char> connect;
        connect.push_back(0x10);
        connect.push_back(static_cast<char>((remainingLength % 128) | 0x80));
        connect.push_back(static_cast<char>(remainingLength / 128));
        connect.push_back(0);
        connect.push_back(4);
        connect.push_back('M');
        connect.push_back('Q');
        connect.push_back('T');
        connect.push_back('T');
        connect.push_back(4); // Protocol level
        connect.push_back(0x02); // Clean session
        connect.push_back(0); // Keep alive
        connect.push_back(0);
        connect.push_back(static_cast<char>(clientIdLength >> 8));
        connect.push_back(static_cast<char>(clientIdLength & 0xFF));
        connect.insert(connect.end(), clientIdLength, 'a');
        QCOMPARE(connect.size(), 3 + remainingLength);

        // The usable space of a circular buffer is one less than its capacity.
        const size_t firstPayloadSize = settings.clientInitialBufferSize - 1;
        QCOMPARE(firstPayloadSize, 1023u);

        auto writeBinaryFrame = [&](const char *data, size_t len) {
            std::vector<char> frame;
            frame.push_back(static_cast<char>(0x82)); // Final fragment, opcode 2, binary.

            if (len < 126)
            {
                frame.push_back(static_cast<char>(len)); // Unmasked.
            }
            else
            {
                frame.push_back(126); // Unmasked, 16 bit extended payload length.
                frame.push_back(static_cast<char>(len >> 8));
                frame.push_back(static_cast<char>(len & 0xFF));
            }

            frame.insert(frame.end(), data, data + len);
            QCOMPARE(write(socket_to_client, frame.data(), frame.size()), static_cast<ssize_t>(frame.size()));
        };

        std::vector<MqttPacket> packetQueueIn;

        writeBinaryFrame(connect.data(), firstPayloadSize);
        pollFd(client_socket, true);
        QVERIFY(client->readFdIntoBuffer() == DisconnectStage::NotInitiated);
        client->bufferToMqttPackets(packetQueueIn, client);
        QVERIFY(packetQueueIn.empty());

        writeBinaryFrame(connect.data() + firstPayloadSize, connect.size() - firstPayloadSize);
        pollFd(client_socket, true);
        QVERIFY(client->readFdIntoBuffer() == DisconnectStage::NotInitiated);
        client->bufferToMqttPackets(packetQueueIn, client);

        QCOMPARE(packetQueueIn.size(), 1u);
        QVERIFY(packetQueueIn.front().packetType == PacketType::CONNECT);
    }
    catch (std::exception &ex)
    {
        QVERIFY2(false, ex.what());
    }
}

static std::optional<HttpRequest> parseHttpHeaderFromString(const std::string &s)
{
    CirBuf buf(1024);
    buf.write(s.data(), s.size());
    return parseHttpHeader(buf);
}

/**
 * Header parsing must end exactly at the first "\r\n\r\n" and reject stray CR or LF characters.
 */
void MainTests::testHttpHeaderNewlines()
{
    const std::string start = "GET / HTTP/1.1\r\nUpgrade: websocket\r\nSec-WebSocket-Key: abc\r\n";

    // Normal request.
    {
        std::optional<HttpRequest> r = parseHttpHeaderFromString(start + "\r\n");
        QVERIFY(r);
        QVERIFY(r.value());
        QVERIFY(r->value().upgrade);
        QCOMPARE(r->value().websocketKey.value_or(""), "abc");
    }

    // Header split across reads, right before the final LF: not complete yet.
    QVERIFY(!parseHttpHeaderFromString(start + "\r"));

    // Bare LF line endings never complete the header.
    QVERIFY(!parseHttpHeaderFromString("GET / HTTP/1.1\nUpgrade: websocket\n\n"));

    const std::vector<std::string> invalid = {
        "GET / HTTP/1.1\r\n \r\nUpgrade: websocket\r\n\r\n",                   // Whitespace-only line
        "GET / HTTP/1.1\r\n\r\r\nUpgrade: websocket\r\n\r\n",                  // CR-only line
        "GET / HTTP/1.1\r\nX: a\rSec-WebSocket-Key: evil\r\n\r\n",             // Embedded CR
        "GET / HTTP/1.1\r\nX: a\nSec-WebSocket-Key: evil\r\n\r\n",             // Embedded LF
        "GET / HTTP/1.1\nUpgrade: websocket\n\nxx\r\n\r\n",                    // Bare LF, with CRLFCRLF later
        std::string("\x10\x20\x00\x04MQTT", 8),                                // Not HTTP, no terminator
    };

    for (const std::string &s : invalid)
    {
        std::optional<HttpRequest> r = parseHttpHeaderFromString(s);
        QVERIFY2(r, s.c_str());
        QVERIFY2(!r.value(), s.c_str());
    }
}
