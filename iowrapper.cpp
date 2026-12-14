/*
This file is part of FlashMQ (https://www.flashmq.org)
Copyright (C) 2021-2023 Wiebe Cazemier

FlashMQ is free software: you can redistribute it and/or modify
it under the terms of The Open Software License 3.0 (OSL-3.0).

See LICENSE for license details.
*/

#include "iowrapper.h"

#include <cassert>
#include <string.h>
#include <openssl/x509v3.h>
#include <openssl/sslerr.h>
#include <array>
#include <optional>

#include "logger.h"
#include "client.h"
#include "utils.h"
#include "exceptions.h"
#include "threadglobals.h"
#include "settings.h"
#include "http.h"

IncompleteSslWrite::IncompleteSslWrite(size_t nbytes) :
    valid(true),
    nbytes(nbytes)
{

}

void IncompleteSslWrite::reset()
{
    valid = false;
    nbytes = 0;
}

bool IncompleteSslWrite::hasPendingWrite() const
{
    return valid;
}

void IncompleteWebsocketRead::reset()
{
    maskingKeyI = 0;
    memset(maskingKey,0, 4);
    frame_bytes_left = 0;
    opcode = WebsocketOpcode::Unknown;
}

bool IncompleteWebsocketRead::sillWorkingOnFrame() const
{
    return frame_bytes_left > 0;
}

char IncompleteWebsocketRead::getNextMaskingByte()
{
    return maskingKey[maskingKeyI++ % 4];
}

IncompleteWebsocketRead::IncompleteWebsocketRead()
{
    reset();
}

IoWrapper::IoWrapper(FmqSsl &&ssl, ConnectionProtocol connectionProtocol, const size_t initialBufferSize, Client *parent) :
    parentClient(parent),
    ssl(std::move(ssl)),
    connectionProtocol(connectionProtocol),
    websocketPendingBytes(connectionProtocol == ConnectionProtocol::WebsocketMqtt ? initialBufferSize : 0),
    websocketWriteRemainder(connectionProtocol == ConnectionProtocol::WebsocketMqtt ? initialBufferSize : 0)
{

}

void IoWrapper::startOrContinueSslHandshake()
{
    if (parentClient->isOutgoingConnection())
        startOrContinueSslConnect();
    else
        startOrContinueSslAccept();
}

void IoWrapper::startOrContinueSslConnect()
{
    assert(ssl);
    ERR_clear_error();
    int connected = SSL_connect(ssl.get());
    if (connected <= 0)
    {
        int err = SSL_get_error(ssl.get(), connected);

        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
        {
            parentClient->setReadyForWriting(err == SSL_ERROR_WANT_WRITE);
            return;
        }

        unsigned long error_code = ERR_get_error();
        std::array<char, OPENSSL_ERROR_STRING_SIZE> error_buf;
        ERR_error_string_n(error_code, error_buf.data(), error_buf.size());
        std::string errorMsg(error_buf.data());

        if (error_code == 0)
            errorMsg = "Error code was 0. Are you really connecting to a TLS socket?";

        // We upgrade the error to WARNING because outgoing connections are under our control and failures
        // should not be 'normal' in the log, as opposed to incoming clients.
        throw BadClientException("Problem connecting to SSL socket: " + errorMsg, LOG_WARNING);

    }
    parentClient->setReadyForWriting(false); // Undo write readiness that may have have happened during SSL handshake
    sslAccepted = true;
}

void IoWrapper::startOrContinueSslAccept()
{
    ERR_clear_error();
    int accepted = SSL_accept(ssl.get());
    if (accepted <= 0)
    {
        int err = SSL_get_error(ssl.get(), accepted);

        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
        {
            parentClient->setReadyForWriting(err == SSL_ERROR_WANT_WRITE);
            return;
        }

        unsigned long error_code = ERR_get_error();
        std::array<char, OPENSSL_ERROR_STRING_SIZE> error_buf;
        ERR_error_string_n(error_code, error_buf.data(), error_buf.size());
        std::string errorMsg(error_buf.data());

        if (error_code == OPENSSL_WRONG_VERSION_NUMBER)
            errorMsg = "Wrong protocol version number. Probably a non-SSL connection on SSL socket.";

        throw BadClientException("Problem accepting SSL socket: " + errorMsg);
    }
    parentClient->setReadyForWriting(false); // Undo write readiness that may have have happened during SSL handshake
    sslAccepted = true;
}

bool IoWrapper::getSslReadWantsWrite() const
{
    return this->sslReadWantsWrite;
}

bool IoWrapper::getSslWriteWantsRead() const
{
    return sslWriteWantsRead;
}

bool IoWrapper::isSslAccepted() const
{
    return this->sslAccepted;
}

bool IoWrapper::isSsl() const
{
    return this->ssl;
}

static int verify_callback(int preverify_ok, X509_STORE_CTX *ctx)
{
    SSL *ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));

    const int mode = SSL_get_verify_mode(ssl);

    if (mode == SSL_VERIFY_NONE)
        return 1;

    std::optional<int> err;
    const int depth = X509_STORE_CTX_get_error_depth(ctx);

    /*
     * Explicity catch long chains, to avoid other random chain errors.
     */
    if (depth > 50)
    {
        preverify_ok = 0;
        err = X509_V_ERR_CERT_CHAIN_TOO_LONG;
        X509_STORE_CTX_set_error(ctx, err.value());
    }

    if (!preverify_ok)
    {
        if (!err)
            err = X509_STORE_CTX_get_error(ctx);

        std::array<char, 256> buf;
        const X509 *err_cert = X509_STORE_CTX_get_current_cert(ctx);
        X509_NAME_oneline(X509_get_subject_name(err_cert), buf.data(), buf.size());
        const std::string subject_name(buf.data());

        Logger *logger = Logger::getInstance();
        X509_NAME_oneline(X509_get_issuer_name(err_cert), buf.data(), buf.size());
        const std::string issuer(buf.data());
        logger->log(LOG_ERROR) << "X509 verify error. Num=" << err.value() << ". Error: " << X509_verify_cert_error_string(err.value())
                               << ". Depth=" << depth << ". Subject = " << subject_name << ". Issuer = " << issuer;
    }

    return preverify_ok;
}

void IoWrapper::setSslVerify(int mode, const std::string &hostname)
{
    assert(mode == SSL_VERIFY_PEER || mode == SSL_VERIFY_NONE);

    if (!ssl)
        return;

    SSL_set_hostflags(ssl.get(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);

    if (!hostname.empty())
    {
        if (!SSL_set1_host(ssl.get(), hostname.c_str()))
            throw std::runtime_error("Failed setting hostname of SSL context.");

        if (SSL_set_tlsext_host_name(ssl.get(), hostname.c_str()) != 1)
            throw std::runtime_error("Failed setting SNI hostname of SSL context.");
    }

    SSL_set_verify(ssl.get(), mode, verify_callback);
}

bool IoWrapper::hasPendingWrite() const
{
    return incompleteSslWrite.hasPendingWrite() || websocketWriteRemainder.usedBytes() > 0;
}

/**
 * @brief IoWrapper::hasProcessedBufferedBytesToRead needs to be used for when event-based IO (epoll) won't inform you there are pending bytes.
 * @return
 *
 * When the system sockets is readable, epoll will say so. But when you buffer that with SSL and/or websockets, it can happen that you
 * don't fully read that, because the client buffers are full. So, use this function on 'buffer full' conditions to determine that you
 * need to grow the buffer and read again.
 */
bool IoWrapper::hasProcessedBufferedBytesToRead() const
{
    bool result = false;

    if (ssl)
        result |= SSL_pending(ssl.get()) > 0;

    /*
     * Note that this is tecnhically not 100% correct. If the only bytes are part of a header, doing a read will actually
     * result in 0 bytes. But, for the intended purpose at time of writing (see git), we can get away with this.
     */
    if (connectionProtocol == ConnectionProtocol::WebsocketMqtt)
        result |= websocketPendingBytes.usedBytes() > 0;

    return result;
}

WebsocketState IoWrapper::getWebsocketState() const
{
    return websocketState;
}

X509Manager IoWrapper::getPeerCertificate() const
{
    X509Manager result(this->ssl.get());
    return result;
}

const char *IoWrapper::getSslVersion() const
{
    return SSL_get_version(ssl.get());
}

/**
 * @brief IoWrapper::readHaProxyData Reads the PROXY protocol header in one go. It must fit in one TCP segment.
 * @param fd
 * @param addr
 *
 * https://www.haproxy.org/download/1.8/doc/proxy-protocol.txt
 */
std::optional<FMQSockaddr> IoWrapper::readHaProxyHeader(int fd)
{
    assert(mHaProxyStage == HaProxyStage::HeaderPending);

    struct proxy_hdr_v2 hdr {};
    const size_t read = read_ha_proxy_helper(fd, &hdr, sizeof(hdr));

    if (read != sizeof(hdr))
        throw std::runtime_error("Reading haproxy header resulted in wrong number of bytes.");

    if (std::memcmp(hdr.sig, "\r\n\r\n\0\r\nQUIT\n", 12) != 0)
        throw BadClientException("Invalid HAProxy signature.");

    const uint8_t family = (hdr.fam & 0xF0) >> 4;
    const uint8_t prot = hdr.fam & 0x0F;

    const uint8_t ver = (hdr.ver_cmd & 0xF0) >> 4;
    const uint8_t cmd = hdr.ver_cmd & 0x0F;

    const uint16_t total_len{ntohs(hdr.len)};

    uint16_t addr_len = 0;

    if (family == 0)
        addr_len = 0;
    else if (family == 1)
        addr_len = sizeof(proxy_ipv4_addr);
    else if (family == 2)
        addr_len = sizeof(proxy_ipv6_addr);
    else if (family == 3)
        addr_len = sizeof(proxy_unix_addr);
    else
        throw BadClientException("Unsupported haproxy address family");

    if (total_len < addr_len)
        throw BadClientException("Bad HAProxy length: length specified is less than the signaled address length");
    else if (total_len == addr_len)
        mHaProxyStage = HaProxyStage::DoneOrNotNeeded;
    else
    {
        mHaProxyStage = HaProxyStage::AdditionalBytesPending;
        mHaProxyAdditionalBytesLeft = total_len - addr_len;
    }

    std::array<char, sizeof(union proxy_addr)> addr_block{};
    read_ha_proxy_helper(fd, addr_block.data(), addr_len);

    if (ver != 2)
        throw BadClientException("Only HAProxy protocol version 2 is supported");

    if (cmd == 0)
    {
        mHaProxyConnectionType = HaProxyConnectionType::Local;
        return {};
    }

    if (cmd != 1)
        throw BadClientException("HAProxy command must be 1");

    if (prot == 0)
    {
        mHaProxyConnectionType = HaProxyConnectionType::Local;
        return {};
    }

    mHaProxyConnectionType = HaProxyConnectionType::Remote;

    if (prot > 2)
        throw BadClientException("Invalid protocol in HAProxy.");

    if (family == 1)
    {
        struct proxy_ipv4_addr paddr;
        std::memcpy(&paddr, addr_block.data(), sizeof(paddr));

        struct sockaddr_in addr {};

        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = paddr.src_addr;
        addr.sin_port = paddr.src_port;

        return FMQSockaddr(reinterpret_cast<struct sockaddr*>(&addr));
    }
    else if (family == 2)
    {
        struct proxy_ipv6_addr paddr;
        std::memcpy(&paddr, addr_block.data(), sizeof(paddr));

        struct sockaddr_in6 addr {};

        addr.sin6_family = AF_INET6;
        memcpy(&addr.sin6_addr, paddr.src_addr, sizeof(struct in6_addr));
        addr.sin6_port = paddr.src_port;

        return FMQSockaddr(reinterpret_cast<struct sockaddr*>(&addr));
    }

    throw BadClientException("Unsupported haproxy address family");
}

void IoWrapper::readHaProxyAdditionalData(int fd)
{
    assert(mHaProxyStage == HaProxyStage::AdditionalBytesPending);

    while (mHaProxyAdditionalBytesLeft > 0)
    {
        std::array<unsigned char, 256> buf{};
        const size_t readlen{std::min<size_t>(buf.size(), mHaProxyAdditionalBytesLeft)};
        const ssize_t n{read(fd, buf.data(), readlen)};

        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EWOULDBLOCK || errno == EAGAIN)
                break;
            check<BadClientException>(n);
        }
        else if (n == 0)
        {
            throw BadClientException("HaProxy client disconnected before additional data could be read");
        }

        FMQ_ENSURE(n <= mHaProxyAdditionalBytesLeft && static_cast<size_t>(n) <= buf.size());

        const size_t oldSize{mHaProxyAdditionalData.size()};
        mHaProxyAdditionalData.resize(oldSize + n);
        std::copy(buf.begin(), buf.begin() + n, mHaProxyAdditionalData.begin() + oldSize);
        mHaProxyAdditionalBytesLeft -= n;
    }

    if (mHaProxyAdditionalBytesLeft == 0)
    {
        mHaProxyStage = HaProxyStage::DoneOrNotNeeded;

        int recurse_counter = 0;
        const auto haproxy_tlvs = read_ha_proxy_pp2_tlv(this->mHaProxyAdditionalData, recurse_counter);
        std::vector<unsigned char>().swap(this->mHaProxyAdditionalData);

        auto pos = haproxy_tlvs.find(PP2_TYPE_SSL);
        if (pos != haproxy_tlvs.end())
        {
            HaProxySslData data = std::get<HaProxySslData>(pos->second);

            // At this point, we don't use anything but the CN.
            mHaProxySslCnName = data.ssl_cn;
        }
    }
}

void IoWrapper::setHaProxy()
{
    this->mHaProxyStage = HaProxyStage::HeaderPending;
}

#ifndef NDEBUG
/**
 * @brief IoWrapper::setFakeUpgraded marks this wrapper as upgraded. This is for fuzzing, so to bypass the sha1 protected handshake
 * of websockets.
 */
void IoWrapper::setFakeUpgraded()
{
    websocketState = WebsocketState::Upgraded;
}
#endif

/**
 * @brief SSL and non-SSL sockets behave differently. For one, reading 0 doesn't mean 'disconnected' with an SSL
 * socket. This wrapper unifies behavor for the caller.
 *
 * @param fd
 * @param buf
 * @param nbytes
 * @param error is an out-argument with the result.
 * @return
 */
ssize_t IoWrapper::readOrSslRead(int fd, void *buf, size_t nbytes, IoWrapResult *error)
{
    *error = IoWrapResult::Success;
    if (!ssl)
    {
        ssize_t n = read(fd, buf, nbytes);
        if (n < 0)
        {
            if (errno == EINTR)
                *error = IoWrapResult::Interrupted;
            else if (errno == EAGAIN || errno == EWOULDBLOCK)
                *error = IoWrapResult::Wouldblock;
            else
                check<BadClientException>(n);
        }
        else if (n == 0)
        {
            *error = IoWrapResult::Disconnected;
        }

        return n;
    }
    else
    {
        this->sslReadWantsWrite = false;
        ERR_clear_error();
        ssize_t n = SSL_read(ssl.get(), buf, nbytes);

        if (n > 0)
            return n;

        int err = SSL_get_error(ssl.get(), n);
        unsigned long error_code = ERR_get_error();

        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
        {
            *error = IoWrapResult::Wouldblock;
            if (err == SSL_ERROR_WANT_WRITE)
            {
                sslReadWantsWrite = true;
                parentClient->setReadyForWriting(true);
            }
            return -1;
        }

        if (err == SSL_ERROR_ZERO_RETURN)
        {
            parentClient->setDisconnectReason("SSL socket close with close_notify");
            *error = IoWrapResult::Disconnected;
            return 0;
        }

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        if (err == SSL_ERROR_SSL && ERR_GET_REASON(error_code) == SSL_R_UNEXPECTED_EOF_WHILE_READING)
        {
            parentClient->setDisconnectReason("SSL socket close without close_notify");
            *error = IoWrapResult::Disconnected;
            return 0;
        }
#endif

        if (err == SSL_ERROR_SYSCALL && errno == 0)
        {
            // See https://www.openssl.org/docs/man1.1.1/man3/SSL_get_error.html "BUGS" why unexpected EOF is seen as SSL_ERROR_SYSCALL.

            *error = IoWrapResult::Disconnected;
            parentClient->setDisconnectReason("SSL<3 socket close without close_notify");
            return 0;
        }

        if (err == SSL_ERROR_SYSCALL)
        {
            // I don't actually know if OpenSSL hides this or passes EINTR on. The docs say
            // 'Some non-recoverable, fatal I/O error occurred' for SSL_ERROR_SYSCALL, so it
            // implies EINTR is not included? Also, we use non-blocking sockets, which don't
            // return EINTR.
            if (errno == EINTR)
            {
                *error = IoWrapResult::Interrupted;
                return -1;
            }

            char *err = strerror(errno);
            std::string msg(err);
            throw BadClientException("SSL read syscall error: " + msg);
        }

        std::array<char, OPENSSL_ERROR_STRING_SIZE> error_buf;
        ERR_error_string_n(error_code, error_buf.data(), error_buf.size());
        const std::string errorString(error_buf.data());
        ERR_print_errors_cb(logSslError, NULL);
        throw BadClientException("SSL socket error reading: " + errorString);
    }
}

// SSL and non-SSL sockets behave differently. This wrapper unifies behavor for the caller.
ssize_t IoWrapper::writeOrSslWrite(int fd, const void *buf, size_t nbytes, IoWrapResult *error)
{
    *error = IoWrapResult::Success;
    ssize_t n = 0;

    if (!ssl)
    {
        // A write on a socket with count=0 is unspecified.
        assert(nbytes > 0);

        n = write(fd, buf, nbytes);
        if (n < 0)
        {
            if (errno == EINTR)
                *error = IoWrapResult::Interrupted;
            else if (errno == EAGAIN || errno == EWOULDBLOCK)
                *error = IoWrapResult::Wouldblock;
            else
                check<BadClientException>(n);
        }
    }
    else
    {
        size_t nbytes_ = nbytes;

        /*
         * OpenSSL doc: When a write function call has to be repeated because SSL_get_error(3) returned
         * SSL_ERROR_WANT_READ or SSL_ERROR_WANT_WRITE, it must be repeated with the same arguments
         */
        if (this->incompleteSslWrite.hasPendingWrite())
        {
            nbytes_ = this->incompleteSslWrite.nbytes;
        }

        // OpenSSL: "You should not call SSL_write() with num=0, it will return an error"
        assert(nbytes_ > 0);

        this->sslWriteWantsRead = false;
        this->incompleteSslWrite.reset();

        ERR_clear_error();
        n = SSL_write(ssl.get(), buf, nbytes_);

        if (n <= 0)
        {
            int err = SSL_get_error(ssl.get(), n);
            unsigned long error_code = ERR_get_error();
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
            {
                logger->logf(LOG_DEBUG, "SSL Write is incomplete: %d. Will be retried later.", err);
                *error = IoWrapResult::Wouldblock;
                IncompleteSslWrite sslAction(nbytes_);
                this->incompleteSslWrite = sslAction;
                if (err == SSL_ERROR_WANT_READ)
                    this->sslWriteWantsRead = true;
                n = 0;
            }
            else
            {
                if (err == SSL_ERROR_SYSCALL)
                {
                    // I don't actually know if OpenSSL hides this or passes EINTR on. The docs say
                    // 'Some non-recoverable, fatal I/O error occurred' for SSL_ERROR_SYSCALL, so it
                    // implies EINTR is not included?
                    if (errno == EINTR)
                        *error = IoWrapResult::Interrupted;
                    else
                    {
                        char *err = strerror(errno);
                        std::string msg(err);
                        throw BadClientException(msg);
                    }
                }

                std::array<char, OPENSSL_ERROR_STRING_SIZE> error_buf;
                ERR_error_string_n(error_code, error_buf.data(), error_buf.size());
                const std::string errorString(error_buf.data());
                ERR_print_errors_cb(logSslError, NULL);
                throw BadClientException("SSL socket error writing: " + errorString);
            }
        }
    }

    return n;
}

/**
 * @brief Read the fd into buf. For websockets, reads the fd into an intermediate buffer and decodes the result to buf. MQTT is already a frames
 * protocol, so we don't care about websocket frames being incomplete.
 * @param fd
 * @param buf
 * @param nbytes
 * @param error May still be set when bytes are written.
 * @return number of bytes read, despite also possibly having an error. This is possible when there was still buffered data when you called it.
 *
 * Because of its buffered nature, it can legitimately return a number of bytes read AND set an error. So, the
 * interface is somewhat different from normal 'read()' syscalls.
 */
ssize_t IoWrapper::readWebsocketAndOrSsl(int fd, void *buf, size_t nbytes, IoWrapResult *error)
{
    if (connectionProtocol < ConnectionProtocol::WebsocketMqtt)
    {
        return readOrSslRead(fd, buf, nbytes, error);
    }

    ssize_t n = 0;
    while (websocketPendingBytes.freeSpace() > 0 && (n = readOrSslRead(fd, websocketPendingBytes.headPtr(), websocketPendingBytes.maxWriteSize(), error)) != 0)
    {
        if (n > 0)
            websocketPendingBytes.advanceHead(n);
        else if (n < 0)
        {
            if (*error == IoWrapResult::Interrupted)
                return n;
            break; // On other errors, like 'would block' it depends on our 'pending bytes' what we will tell the caller.
        }

        // Make sure we either always have enough space for a next loop iteration, or stop reading the fd.
        if (websocketPendingBytes.freeSpace() == 0)
        {
            if (websocketState == WebsocketState::NotUpgraded)
            {
                if (websocketPendingBytes.getCapacity() * 2 <= 8192)
                    websocketPendingBytes.doubleCapacity();
                else
                    throw BadClientException("Trying to exceed websocket buffer. Probably not valid websocket traffic.");
            }
            else
            {
                const Settings *settings = ThreadGlobals::getSettings();
                if (websocketPendingBytes.getCapacity() * 2 <= settings->clientMaxWriteBufferSize)
                {
                    websocketPendingBytes.doubleCapacity();
                }
                else
                {
                    break;
                }
            }
        }
    }

    const bool hasWebsocketPendingBytes = websocketPendingBytes.usedBytes() > 0;

    // When some or all the data has been read, we can continue.
    if (!(*error == IoWrapResult::Wouldblock || *error == IoWrapResult::Success) && !hasWebsocketPendingBytes)
        return n; // TODO: I guess because of the error condition check this is never > 0? It needs a bit of clarification.

    // This should never happen, because of the above check, but I'm leaving it in just in case.
    if (!hasWebsocketPendingBytes)
        return n;

    if (websocketState == WebsocketState::NotUpgraded)
    {
        try
        {
            std::optional<HttpRequest> req = parseHttpHeader(websocketPendingBytes);

            if (!req)
                return 0;

            const HttpRequest::Data &req_data = req.value().value();

            if (parentClient->getAcmeRedirectUrl() && startsWith(req_data.request, "/.well-known/acme-challenge/"))
            {
                parentClient->respondWithRedirectURL(req_data.request);
                return 0;
            }

            if (!req_data.connectionUpgrade || !req_data.upgrade)
                throw BadHttpRequest("HTTP request is not a websocket upgrade request.");
            if (!req_data.subprotocol)
                throw BadHttpRequest("HTTP header Sec-WebSocket-Protocol with value 'mqtt' must be present.");
            if (!req_data.websocketKey)
                throw BadHttpRequest("No websocket key specified.");
            if (req_data.websocketVersion != 13)
                throw BadWebsocketVersionException("Websocket version 13 required.");

            const std::string acceptString = generateWebsocketAcceptString(req_data.websocketKey.value());

            const Settings *settings = ThreadGlobals::getSettings();
            const size_t initialBufferSize = settings->clientInitialBufferSize;

            std::string answer = generateWebsocketAnswer(acceptString, req_data.subprotocol.value());
            parentClient->writeText(answer);
            websocketState = WebsocketState::Upgrading;
            websocketPendingBytes.reset();
            websocketPendingBytes.resetCapacity(initialBufferSize);
            *error = IoWrapResult::Success;

            if (req_data.xRealIp)
                parentClient->setAddr(req_data.xRealIp.value());

            return 0;
        }
        catch (BadWebsocketVersionException &ex)
        {
            std::string response = generateInvalidWebsocketVersionHttpHeaders(13);
            parentClient->writeText(response);
            parentClient->setDisconnectReason("Invalid websocket version");
            parentClient->setDisconnectStage(DisconnectStage::SendPendingAppData);
        }
        catch (BadHttpRequest &ex) // Should should also properly deal with attempt at HTTP2 with PRI.
        {
            std::string response = generateBadHttpRequestReponse(ex.what());
            parentClient->writeText(response);
            const std::string reason = formatString("Invalid websocket start: %s", ex.what());
            parentClient->setDisconnectReason(reason);
            parentClient->setDisconnectStage(DisconnectStage::SendPendingAppData);
        }

        return 0;
    }

    n = websocketBytesToReadBuffer(buf, nbytes, error);

    /*
     * Like SSL reads: WantRead when there are buffered websocket bytes left that epoll won't tell us about. Otherwise, it's
     * like a normal read: Success when we returned data, Wouldblock when there is nothing.
     */
    if (*error != IoWrapResult::Disconnected)
    {
        if (websocketPendingBytes.usedBytes() > 0)
            *error = IoWrapResult::WantRead;
        else if (n > 0)
            *error = IoWrapResult::Success;
        else
            *error = IoWrapResult::Wouldblock;
    }

    return n;
}

/**
 * @brief IoWrapper::websocketBytesToReadBuffer takes the payload from a websocket packet and puts it in the 'normal' read buffer, the
 * buffer that contains the MQTT bytes.
 * @param buf
 * @param nbytes
 * @return the number of bytes read. Can be 0 when only websocket meta or empty frames are processed.
 *
 * When websocketPendingBytes still has bytes when we return, the following could have happened:
 * - We don't have enough bytes to know how long the frame is.
 * - On ping/close, we don't have enough bytes of the frame.
 */
ssize_t IoWrapper::websocketBytesToReadBuffer(void *buf, const size_t nbytes, IoWrapResult *error)
{
    size_t nbytesRead = 0;

    int iter_count = 0;

    auto log_spin = [&](const std::string &id) {
        logger->log(LOG_ERR) << std::boolalpha << "Websocket spin loop in " << id << " detected. Please report at https://github.com/halfgaar/FlashMQ. Variables: "
                             << "usedBytes=" << websocketPendingBytes.usedBytes() << ". nbytesRead=" << nbytesRead << ". nbytes=" << nbytes
                             << ". sillWorkingOnFrame=" << incompleteWebsocketRead.sillWorkingOnFrame() << ". "
                             << "frameBytesLeft=" << incompleteWebsocketRead.frame_bytes_left << ". opcode="
                             << std::hex << static_cast<int>(incompleteWebsocketRead.opcode) << ".";
        throw std::runtime_error("Websocket spin loop detected. Please report at https://github.com/halfgaar/FlashMQ with log.");
    };

    while (websocketPendingBytes.usedBytes() > 0 && nbytesRead < nbytes)
    {
        if (iter_count++ >= 1000000)
            log_spin("A");

        // This block decodes the header.
        if (!incompleteWebsocketRead.sillWorkingOnFrame())
        {
            if (websocketPendingBytes.usedBytes() < WEBSOCKET_MIN_HEADER_BYTES_NEEDED)
                break;

            const uint8_t byte1 = websocketPendingBytes.peakAhead(0);
            const uint8_t byte2 = websocketPendingBytes.peakAhead(1);
            bool masked = !!(byte2 & 0b10000000);
            uint8_t reserved = (byte1 & 0b01110000) >> 4;
            WebsocketOpcode opcode = (WebsocketOpcode)(byte1 & 0b00001111);
            const uint8_t payloadLength = byte2 & 0b01111111;
            uint64_t realPayloadLength { payloadLength };
            uint64_t extendedPayloadLengthLength = 0;
            uint8_t headerLength = masked ? 6 : 2;

            std::optional<uint64_t> extendedPayloadLength;

            if (payloadLength == 126)
                extendedPayloadLengthLength = 2;
            else if (payloadLength == 127)
                extendedPayloadLengthLength = 8;
            headerLength += extendedPayloadLengthLength;

            if (extendedPayloadLengthLength > 0)
                extendedPayloadLength.emplace();

            //if (!masked)
            //    throw BadClientException("Client must send masked websocket bytes.");

            if (reserved != 0)
                throw BadClientException("Reserved bytes in header must be 0.");

            if (headerLength > websocketPendingBytes.usedBytes())
                return nbytesRead;

            int i = 2;
            int shift = extendedPayloadLengthLength * 8;
            while (shift > 0)
            {
                shift -= 8;
                uint64_t byte {static_cast<uint8_t>(websocketPendingBytes.peakAhead(i++))};
                extendedPayloadLength.value() += (byte << shift);
            }

            if (extendedPayloadLength)
                realPayloadLength = { extendedPayloadLength.value() };

            // This also deals with the fact that many of our int operations are done with size_t, which is too small for the complete frame on 32 bit.
            if (realPayloadLength > std::numeric_limits<size_t>::max())
                throw BadClientException("Unlikely big websocket frame");

            if (headerLength > websocketPendingBytes.usedBytes())
                return nbytesRead;

            if (masked)
            {
                for (int j = 0; j < 4; j++)
                {
                    incompleteWebsocketRead.maskingKey[j] = websocketPendingBytes.peakAhead(i++);
                }
            }

            assert(i == headerLength);
            assert(headerLength <= websocketPendingBytes.usedBytes());
            websocketPendingBytes.advanceTail(headerLength);

            incompleteWebsocketRead.frame_bytes_left = { realPayloadLength };
            incompleteWebsocketRead.opcode = opcode;
        }

        if (incompleteWebsocketRead.opcode == WebsocketOpcode::Binary)
        {
            // The following reads one websocket frame max: it will continue with the previous, or start a new one, which it may or may not finish.

            const size_t frame_bytes_left = std::min<size_t>(websocketPendingBytes.usedBytes(), incompleteWebsocketRead.frame_bytes_left);
            const size_t max_read_size = std::min<size_t>(frame_bytes_left, nbytes - nbytesRead);

            FMQ_ENSURE(max_read_size + nbytesRead <= nbytes);

            char *offset_in_buf = &static_cast<char*>(buf)[nbytesRead];
            for (size_t x = 0; x < max_read_size; x++)
            {
                offset_in_buf[x] = websocketPendingBytes.peakAhead(x) ^ incompleteWebsocketRead.getNextMaskingByte();
            }
            websocketPendingBytes.advanceTail(max_read_size);
            incompleteWebsocketRead.frame_bytes_left -= max_read_size;
            nbytesRead += max_read_size;
        }
        else if (incompleteWebsocketRead.opcode == WebsocketOpcode::Ping)
        {
            // A ping MAY have user data, which needs to be ponged back. Pings contain no MQTT data, so nbytesRead is
            // not touched, nor are we writing to the client's MQTT buffer.

            const Settings *settings = ThreadGlobals::getSettings();

            // Because these internal websocket frames don't contain bytes for the client, we need to allow them to fit
            // fully in websocketPendingBytes, otherwise you can get stuck.
            if (incompleteWebsocketRead.frame_bytes_left > (settings->clientMaxWriteBufferSize / 2))
                throw BadClientException("The option 'client_max_write_buffer_size / 2' is lower than the ping frame we're are supposed to pong back. Abusing client?");

            if (incompleteWebsocketRead.frame_bytes_left > websocketPendingBytes.usedBytes())
                break;

            logger->logf(LOG_DEBUG, "Ponging websocket");

            std::vector<char> masked_payload = websocketPendingBytes.readToVector(incompleteWebsocketRead.frame_bytes_left);

            for (size_t i = 0; i < masked_payload.size(); i++)
            {
                masked_payload.at(i) = masked_payload.at(i) ^ incompleteWebsocketRead.getNextMaskingByte();
            }

            websocketWriteRemainder.ensureFreeSpace(masked_payload.size() + WEBSOCKET_MAX_SENDING_HEADER_SIZE);
            writeAsMuchOfBufAsWebsocketFrame(masked_payload.data(), masked_payload.size(), WebsocketOpcode::Pong);
            parentClient->setReadyForWriting(true);

            incompleteWebsocketRead.frame_bytes_left -= masked_payload.size();
        }
        else if (incompleteWebsocketRead.opcode == WebsocketOpcode::Pong)
        {
            // See ping comments

            const Settings *settings = ThreadGlobals::getSettings();

            if (incompleteWebsocketRead.frame_bytes_left > (settings->clientMaxWriteBufferSize / 2))
                throw BadClientException("The option 'client_max_write_buffer_size / 2' is lower than the pong frame we're getting. Abusing client?");

            if (incompleteWebsocketRead.frame_bytes_left > websocketPendingBytes.usedBytes())
                break;

            std::vector<char> payload = websocketPendingBytes.readToVector(incompleteWebsocketRead.frame_bytes_left);
            logger->log(LOG_DEBUG) << "Received websocket pong (with length " << payload.size() << ")? We never sent a ping...";
            incompleteWebsocketRead.frame_bytes_left -= payload.size();
        }
        else if (incompleteWebsocketRead.opcode == WebsocketOpcode::Close)
        {
            const Settings *settings = ThreadGlobals::getSettings();

            // Because these internal websocket frames don't contain bytes for the client, we need to allow them to fit
            // fully in websocketPendingBytes, otherwise you can get stuck.
            if (incompleteWebsocketRead.frame_bytes_left > (settings->clientMaxWriteBufferSize / 2))
                throw BadClientException("Websocket close frame is too big.");

            if (incompleteWebsocketRead.frame_bytes_left > websocketPendingBytes.usedBytes())
                break;

            std::string websocketCloseString = "Websocket close without reason code";

            if (incompleteWebsocketRead.frame_bytes_left >= 2)
            {
                // If there is payload, MUST be a 2-byte unsigned integer (in network byte order) representing a status code with value /code/ defined
                const uint8_t msb = websocketPendingBytes.peakAhead(0) ^ incompleteWebsocketRead.getNextMaskingByte();
                const uint8_t lsb = websocketPendingBytes.peakAhead(1) ^ incompleteWebsocketRead.getNextMaskingByte();
                websocketPendingBytes.advanceTail(2);

                const uint16_t code = msb << 8 | lsb;

                websocketCloseString = websocketCloseCodeToString(code);
            }

            // An actual MQTT disconnect doesn't send websocket close frames, or perhaps after the MQTT
            // disconnect when it doesn't matter anymore. So, when users close the tab or stuff like that,
            // we can consider it a closed transport i.e. failed connection. This means will messages
            // will be sent.
            parentClient->setDisconnectReason(websocketCloseString);
            *error = IoWrapResult::Disconnected;

            // There may be a UTF8 string with a reason in the packet still, but ignoring that for now.
            incompleteWebsocketRead.reset();
            websocketPendingBytes.reset();
        }
        else
        {
            // Specs: "MQTT Control Packets MUST be sent in WebSocket binary data frames. If any other type of data frame is
            // received the recipient MUST close the Network Connection [MQTT-6.0.0-1]".
            std::ostringstream opcode_oss;
            opcode_oss << "Unsupported websocket frame type: " << std::hex << static_cast<int>(incompleteWebsocketRead.opcode);
            throw BadClientException(opcode_oss.str());
        }

        if (!incompleteWebsocketRead.sillWorkingOnFrame())
            incompleteWebsocketRead.reset();
    }
    assert(nbytesRead <= nbytes);

    return nbytesRead;
}

/**
 * @brief IoWrapper::writeAsMuchOfBufAsWebsocketFrame writes buf or part of buf as websocket frame to websocketWriteRemainder
 * @param buf
 * @param nbytes. The amount of bytes. Can be 0, for just an empty websocket frame.
 * @return
 */
ssize_t IoWrapper::writeAsMuchOfBufAsWebsocketFrame(const void *buf, const size_t nbytes, WebsocketOpcode opcode)
{
    // We do allow pong frames to generate a zero payload packet, but for binary, that's not necessary.
    if (nbytes == 0 && opcode == WebsocketOpcode::Binary)
        return 0;

    const Settings *settings = ThreadGlobals::getSettings();

    websocketWriteRemainder.ensureFreeSpace(nbytes + WEBSOCKET_MAX_SENDING_HEADER_SIZE, settings->clientMaxWriteBufferSize);

    const uint32_t bytesFree = websocketWriteRemainder.freeSpace();
    const size_t bodyBytesAvailable = bytesFree < WEBSOCKET_MAX_SENDING_HEADER_SIZE ? 0 : bytesFree - WEBSOCKET_MAX_SENDING_HEADER_SIZE;
    const ssize_t nBytesReal = std::min<size_t>(nbytes, bodyBytesAvailable);

    // We normally wrap each write in a frame, but if a previous one didn't fit in the system's write buffers, we're still working on it.
    if (websocketWriteRemainder.freeSpace() > WEBSOCKET_MAX_SENDING_HEADER_SIZE)
    {
        uint8_t extended_payload_length_num_bytes = 0;
        uint8_t payload_length = 0;
        if (nBytesReal < 126)
            payload_length = nBytesReal;
        else if (nBytesReal >= 126 && nBytesReal <= 0xFFFF)
        {
            payload_length = 126;
            extended_payload_length_num_bytes = 2;
        }
        else if (nBytesReal > 0xFFFF)
        {
            payload_length = 127;
            extended_payload_length_num_bytes = 8;
        }

        int x = 0;
        std::array<char, WEBSOCKET_MAX_SENDING_HEADER_SIZE> header;
        header[x++] = (0b10000000 | static_cast<char>(opcode));
        header[x++] = payload_length;

        const int header_length = x + extended_payload_length_num_bytes;

        // This block writes the extended payload length.
        const uint64_t nbytes64 = nBytesReal;
        for (int z = extended_payload_length_num_bytes - 1; z >= 0; z--)
        {
            header[x++] = (nbytes64 >> (z*8)) & 0xFF;
        }
        assert(x <= WEBSOCKET_MAX_SENDING_HEADER_SIZE);
        assert(x == header_length);

        websocketWriteRemainder.writerange(header.begin(), header.begin() + header_length);
        websocketWriteRemainder.write(buf, nBytesReal);
    }

    return nBytesReal;
}

/**
 * @brief write the buffer to the fd, potentially as websocket frame.
 * @param fd
 * @param buf
 * @param nbytes
 * @param error May still be set when bytes are written.
 * @return number of bytes written, despite also possibly having an error.
 *
 * Because of its buffered nature (for websockets), it can legitimately return a number of bytes written AND set an
 * error. So, the interface is somewhat different from normal 'write()' syscalls.
 *
 * This also means there is no need to do that repeating of the write thing that SSL_write() has when there is
 * still buffered data. Just obey the 'wouldblock' error.
 *
 * Mqtt docs: "A single WebSocket data frame can contain multiple or partial MQTT Control Packets. The receiver
 * MUST NOT assume that MQTT Control Packets are aligned on WebSocket frame boundaries [MQTT-6.0.0-2]." We
 * make use of that here, and wrap each write in a frame.
 */
ssize_t IoWrapper::writeWebsocketAndOrSsl(int fd, const void *buf, size_t nbytes, IoWrapResult *error)
{
    if (websocketState != WebsocketState::Upgraded)
    {
        if (connectionProtocol == ConnectionProtocol::WebsocketMqtt && websocketState == WebsocketState::Upgrading)
            websocketState = WebsocketState::Upgraded;

        return writeOrSslWrite(fd, buf, nbytes, error);
    }
    else
    {
        const ssize_t nBytesReal = writeAsMuchOfBufAsWebsocketFrame(buf, nbytes);

        while (websocketWriteRemainder.usedBytes() > 0)
        {
            const ssize_t n = writeOrSslWrite(fd, websocketWriteRemainder.tailPtr(), websocketWriteRemainder.maxReadSize(), error);

            if (n > 0)
                websocketWriteRemainder.advanceTail(n);
            else
                break;
        }

        return nBytesReal;
    }
}

void IoWrapper::resetBuffersIfEligible()
{
    const Settings *settings = ThreadGlobals::getSettings();
    const size_t initialBufferSize = settings->clientInitialBufferSize;

    const size_t sz = connectionProtocol == ConnectionProtocol::WebsocketMqtt ? initialBufferSize : 0;
    websocketPendingBytes.resetCapacityIfEligable(sz);
    websocketWriteRemainder.resetCapacityIfEligable(sz);
}
