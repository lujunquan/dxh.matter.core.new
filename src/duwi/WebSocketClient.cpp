/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/WebSocketClient.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "duwi/NetInternal.h"
#include "duwi/Url.h"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace dxh::duwi {

namespace {

constexpr char kWebSocketGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr std::uint8_t kOpcodeContinuation = 0x0;
constexpr std::uint8_t kOpcodeText = 0x1;
constexpr std::uint8_t kOpcodeBinary = 0x2;
constexpr std::uint8_t kOpcodeClose = 0x8;
constexpr std::uint8_t kOpcodePing = 0x9;
constexpr std::uint8_t kOpcodePong = 0xA;

std::string Sha1Raw(std::string_view data)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_Digest(data.data(), data.size(), digest, &length, EVP_sha1(), nullptr) != 1 || length != 20)
    {
        return std::string();
    }
    return std::string(reinterpret_cast<const char *>(digest), length);
}

std::string Base64Encode(std::string_view raw)
{
    std::string out(4 * ((raw.size() + 2) / 3) + 1, '\0');
    // OpenSSL declares the input length as int and returns int (< 0 on
    // failure); BoringSSL declares both as size_t and returns 0 on failure.
#if defined(OPENSSL_IS_BORINGSSL)
    const size_t written = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&out[0]),
                                           reinterpret_cast<const unsigned char *>(raw.data()), raw.size());
    if (written == 0)
    {
        return std::string();
    }
#else
    const int written = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&out[0]),
                                        reinterpret_cast<const unsigned char *>(raw.data()), static_cast<int>(raw.size()));
    if (written < 0)
    {
        return std::string();
    }
#endif
    out.resize(static_cast<std::size_t>(written));
    return out;
}

bool IsValidUtf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size())
    {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        if (lead < 0x80)
        {
            ++i;
            continue;
        }
        std::size_t extra = 0;
        std::uint32_t codePoint = 0;
        if ((lead & 0xE0) == 0xC0)
        {
            extra = 1;
            codePoint = lead & 0x1F;
        }
        else if ((lead & 0xF0) == 0xE0)
        {
            extra = 2;
            codePoint = lead & 0x0F;
        }
        else if ((lead & 0xF8) == 0xF0)
        {
            extra = 3;
            codePoint = lead & 0x07;
        }
        else
        {
            return false;
        }
        if (i + extra >= text.size())
        {
            return false;
        }
        for (std::size_t k = 1; k <= extra; ++k)
        {
            const unsigned char continuation = static_cast<unsigned char>(text[i + k]);
            if ((continuation & 0xC0) != 0x80)
            {
                return false;
            }
            codePoint = (codePoint << 6) | (continuation & 0x3F);
        }
        if ((extra == 2 && codePoint < 0x800) || (extra == 3 && codePoint < 0x10000) || codePoint > 0x10FFFF ||
            (codePoint >= 0xD800 && codePoint <= 0xDFFF))
        {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

std::string ClosePayload(std::uint16_t code)
{
    std::string payload(2, '\0');
    payload[0] = static_cast<char>((code >> 8) & 0xFF);
    payload[1] = static_cast<char>(code & 0xFF);
    return payload;
}

} // namespace

struct WebSocketClient::Impl
{
    struct Connection;

    explicit Impl(WebSocketOptions optionsIn) : options(std::move(optionsIn)) {}

    WebSocketOptions options;
    std::mutex stateMutex;
    std::shared_ptr<Connection> connection; // guarded by stateMutex

    std::shared_ptr<Connection> Acquire()
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        return connection;
    }

    bool PerformHandshake(Connection & conn, const Url & url, const internal::Deadline & deadline, TransportError & error);
    TransportError SendData(std::uint8_t opcode, std::string_view payload);
    WebSocketReceiveResult Receive(std::chrono::milliseconds timeout);
};

struct WebSocketClient::Impl::Connection
{
    int fd;
    SSL_CTX * ctx;
    SSL * ssl;

    std::atomic<bool> usable{ true };  // false once closed / failed / peer closed
    std::atomic<bool> closing{ false }; // true once Close() started

    std::mutex sslMutex;   // held only around one SSL_* call (never around poll)
    std::mutex writeMutex; // serializes complete frames
    std::mutex readMutex;  // serializes ReceiveMessage calls

    internal::SocketStream stream;

    Connection(int fdIn, SSL_CTX * ctxIn, SSL * sslIn)
        : fd(fdIn), ctx(ctxIn), ssl(sslIn), stream(fdIn, sslIn, &sslMutex, &usable)
    {
    }

    Connection(const Connection &) = delete;
    Connection & operator=(const Connection &) = delete;

    ~Connection()
    {
        if (ssl != nullptr)
        {
            (void)SSL_shutdown(ssl);
            SSL_free(ssl);
        }
        if (ctx != nullptr)
        {
            SSL_CTX_free(ctx);
        }
        if (fd >= 0)
        {
            ::close(fd);
        }
    }

    void Shutdown() noexcept
    {
        if (fd >= 0)
        {
            (void)::shutdown(fd, SHUT_RDWR);
        }
    }

    /// Writes one complete masked client frame.  The caller must hold
    /// writeMutex (and must have checked usable).  client-to-server frames are
    /// always masked, FIN is always set (outgoing messages are never
    /// fragmented).
    bool WriteFrameLocked(std::uint8_t opcode, std::string_view payload, const internal::Deadline & deadline,
                          TransportError & error)
    {
        const std::size_t length = payload.size();
        std::string frame;
        frame.reserve(length + 14);
        frame.push_back(static_cast<char>(0x80 | opcode));
        if (length <= 125)
        {
            frame.push_back(static_cast<char>(0x80 | static_cast<unsigned char>(length)));
        }
        else if (length <= 0xFFFF)
        {
            frame.push_back(static_cast<char>(0x80 | 126));
            frame.push_back(static_cast<char>((length >> 8) & 0xFF));
            frame.push_back(static_cast<char>(length & 0xFF));
        }
        else
        {
            frame.push_back(static_cast<char>(0x80 | 127));
            const std::uint64_t wide = static_cast<std::uint64_t>(length);
            for (int shift = 56; shift >= 0; shift -= 8)
            {
                frame.push_back(static_cast<char>((wide >> shift) & 0xFF));
            }
        }

        unsigned char mask[4] = { 0, 0, 0, 0 };
        if (RAND_bytes(mask, 4) != 1)
        {
            error = { TransportErrorKind::Internal, 0, "RAND_bytes() failed while masking a WebSocket frame" };
            return false;
        }
        for (const unsigned char m : mask)
        {
            frame.push_back(static_cast<char>(m));
        }
        const std::size_t payloadOffset = frame.size();
        frame.append(payload.data(), payload.size());
        for (std::size_t i = 0; i < length; ++i)
        {
            frame[payloadOffset + i] =
                static_cast<char>(static_cast<unsigned char>(frame[payloadOffset + i]) ^ mask[i % 4]);
        }
        return stream.WriteAll(frame.data(), frame.size(), deadline, error);
    }
};

bool WebSocketClient::Impl::PerformHandshake(Connection & conn, const Url & url, const internal::Deadline & deadline,
                                             TransportError & error)
{
    std::string keyBytes(16, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(&keyBytes[0]), 16) != 1)
    {
        error = { TransportErrorKind::Internal, 0, "RAND_bytes() failed while generating Sec-WebSocket-Key" };
        return false;
    }
    const std::string key = Base64Encode(keyBytes);
    const std::string expectedAccept = Base64Encode(Sha1Raw(key + kWebSocketGuid));
    if (key.empty() || expectedAccept.empty())
    {
        error = { TransportErrorKind::Internal, 0, "failed to compute the Sec-WebSocket-Accept value" };
        return false;
    }

    std::string request;
    request += "GET " + url.RequestTarget() + " HTTP/1.1\r\n";
    request += "Host: " + url.HostHeader() + "\r\n";
    request += "Upgrade: websocket\r\n";
    request += "Connection: Upgrade\r\n";
    request += "Sec-WebSocket-Key: " + key + "\r\n";
    request += "Sec-WebSocket-Version: 13\r\n";
    request += "\r\n";

    if (!conn.stream.WriteAll(request.data(), request.size(), deadline, error))
    {
        return false;
    }

    internal::HttpHead head;
    if (!internal::ReadHttpResponseHead(conn.stream, options.maxHandshakeHeaderBytes, deadline, head, error))
    {
        return false;
    }
    if (head.status != 101)
    {
        error = { TransportErrorKind::ProtocolError, 0,
                  "WebSocket upgrade was refused (HTTP status " + std::to_string(head.status) + ")" };
        return false;
    }
    if (!internal::HttpHeaderHasToken(head.headers, "upgrade", "websocket"))
    {
        error = { TransportErrorKind::ProtocolError, 0, "WebSocket upgrade response is missing 'Upgrade: websocket'" };
        return false;
    }
    if (!internal::HttpHeaderHasToken(head.headers, "connection", "upgrade"))
    {
        error = { TransportErrorKind::ProtocolError, 0, "WebSocket upgrade response is missing 'Connection: Upgrade'" };
        return false;
    }
    const std::string * accept = internal::FindHttpHeader(head.headers, "sec-websocket-accept");
    if (accept == nullptr)
    {
        error = { TransportErrorKind::ProtocolError, 0, "WebSocket upgrade response is missing Sec-WebSocket-Accept" };
        return false;
    }
    if (*accept != expectedAccept)
    {
        error = { TransportErrorKind::ProtocolError, 0, "WebSocket upgrade response has an invalid Sec-WebSocket-Accept" };
        return false;
    }
    const std::string * extensions = internal::FindHttpHeader(head.headers, "sec-websocket-extensions");
    if (extensions != nullptr && !extensions->empty())
    {
        error = { TransportErrorKind::ProtocolError, 0,
                  "server selected a WebSocket extension that was not requested" };
        return false;
    }
    const std::string * protocol = internal::FindHttpHeader(head.headers, "sec-websocket-protocol");
    if (protocol != nullptr && !protocol->empty())
    {
        error = { TransportErrorKind::ProtocolError, 0,
                  "server selected a WebSocket subprotocol that was not requested" };
        return false;
    }
    return true;
}

TransportError WebSocketClient::Impl::SendData(std::uint8_t opcode, std::string_view payload)
{
    if (payload.size() > options.maxMessageBytes)
    {
        return { TransportErrorKind::MessageTooLarge, 0, "WebSocket message exceeds maxMessageBytes" };
    }
    std::shared_ptr<Connection> conn = Acquire();
    if (!conn)
    {
        return { TransportErrorKind::NotConnected, 0, "not connected" };
    }
    if (conn->closing.load() || !conn->usable.load())
    {
        return { TransportErrorKind::NotConnected, 0, "connection is closed" };
    }

    std::lock_guard<std::mutex> writeLock(conn->writeMutex);
    if (conn->closing.load() || !conn->usable.load())
    {
        return { TransportErrorKind::NotConnected, 0, "connection is closed" };
    }

    TransportError error;
    const internal::Deadline deadline = internal::Deadline::After(options.writeTimeout);
    if (!conn->WriteFrameLocked(opcode, payload, deadline, error))
    {
        conn->usable.store(false);
        return error;
    }
    return error;
}

WebSocketReceiveResult WebSocketClient::Impl::Receive(std::chrono::milliseconds timeout)
{
    WebSocketReceiveResult result;

    std::shared_ptr<Connection> conn = Acquire();
    if (!conn)
    {
        result.error = { TransportErrorKind::NotConnected, 0, "not connected" };
        return result;
    }

    std::lock_guard<std::mutex> readLock(conn->readMutex);
    if (conn->closing.load() || !conn->usable.load())
    {
        result.error = { TransportErrorKind::NotConnected, 0, "connection is closed" };
        return result;
    }

    if (timeout.count() < 0)
    {
        result.error = { TransportErrorKind::InvalidArgument, 0, "receive timeout must not be negative" };
        return result;
    }
    if (timeout.count() == 0)
    {
        timeout = options.readTimeout;
    }
    if (timeout.count() <= 0)
    {
        result.error = { TransportErrorKind::InvalidArgument, 0, "receive timeout must be greater than zero" };
        return result;
    }
    const internal::Deadline deadline = internal::Deadline::After(timeout);

    auto failRead = [&conn, &result]() -> WebSocketReceiveResult {
        conn->usable.store(false);
        result.status = result.error.kind == TransportErrorKind::Timeout ? WebSocketReceiveStatus::Timeout
                                                                         : WebSocketReceiveStatus::Error;
        return result;
    };
    auto protocolError = [&conn, &result](std::string message) -> WebSocketReceiveResult {
        conn->usable.store(false);
        result.status = WebSocketReceiveStatus::Error;
        result.error = { TransportErrorKind::ProtocolError, 0, std::move(message) };
        return result;
    };

    std::string message;
    bool assembling = false;
    bool messageIsText = true;

    for (;;)
    {
        std::string header;
        if (!conn->stream.ReadExact(2, header, deadline, result.error))
        {
            return failRead();
        }
        const unsigned char first = static_cast<unsigned char>(header[0]);
        const unsigned char second = static_cast<unsigned char>(header[1]);
        if ((first & 0x70) != 0)
        {
            return protocolError("server frame sets reserved bits without a negotiated extension");
        }
        if ((second & 0x80) != 0)
        {
            return protocolError("server-to-client WebSocket frame must not be masked");
        }
        const bool fin = (first & 0x80) != 0;
        const std::uint8_t opcode = static_cast<std::uint8_t>(first & 0x0F);
        std::uint64_t payloadLength = static_cast<std::uint64_t>(second & 0x7F);

        if (payloadLength == 126)
        {
            std::string extended;
            if (!conn->stream.ReadExact(2, extended, deadline, result.error))
            {
                return failRead();
            }
            payloadLength = (static_cast<std::uint64_t>(static_cast<unsigned char>(extended[0])) << 8) |
                            static_cast<std::uint64_t>(static_cast<unsigned char>(extended[1]));
        }
        else if (payloadLength == 127)
        {
            std::string extended;
            if (!conn->stream.ReadExact(8, extended, deadline, result.error))
            {
                return failRead();
            }
            payloadLength = 0;
            for (const char c : extended)
            {
                payloadLength = (payloadLength << 8) | static_cast<unsigned char>(c);
            }
            if ((payloadLength & (static_cast<std::uint64_t>(1) << 63)) != 0)
            {
                return protocolError("WebSocket frame has the most significant length bit set");
            }
        }

        if ((opcode & 0x8) != 0)
        {
            // Control frame.
            if (!fin)
            {
                return protocolError("fragmented WebSocket control frame");
            }
            if (payloadLength > 125)
            {
                return protocolError("WebSocket control frame payload exceeds 125 bytes");
            }
            std::string payload;
            if (payloadLength > 0 &&
                !conn->stream.ReadExact(static_cast<std::size_t>(payloadLength), payload, deadline, result.error))
            {
                return failRead();
            }

            if (opcode == kOpcodePing)
            {
                TransportError sendError;
                {
                    std::lock_guard<std::mutex> writeLock(conn->writeMutex);
                    if (conn->closing.load() || !conn->usable.load())
                    {
                        result.error = { TransportErrorKind::NotConnected, 0, "connection was closed locally" };
                        return result;
                    }
                    if (!conn->WriteFrameLocked(kOpcodePong, payload, internal::Deadline::After(options.writeTimeout),
                                                sendError))
                    {
                        conn->usable.store(false);
                        result.status = WebSocketReceiveStatus::Error;
                        result.error = std::move(sendError);
                        return result;
                    }
                }
                continue;
            }
            if (opcode == kOpcodePong)
            {
                continue;
            }
            if (opcode != kOpcodeClose)
            {
                return protocolError("unknown WebSocket control opcode");
            }

            // Close frame.
            if (payloadLength == 1)
            {
                return protocolError("WebSocket close frame payload has 1 byte");
            }
            std::uint16_t code = 1005;
            std::string reason;
            if (payloadLength >= 2)
            {
                code = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[0]) << 8) |
                                                  static_cast<unsigned char>(payload[1]));
                reason = payload.substr(2);
                if (!IsValidUtf8(reason))
                {
                    return protocolError("WebSocket close reason is not valid UTF-8");
                }
            }
            {
                // Best-effort echo of the close frame; then the connection is
                // done regardless of whether the echo could be written.
                std::lock_guard<std::mutex> writeLock(conn->writeMutex);
                if (conn->usable.load() && !conn->closing.load())
                {
                    TransportError ignored;
                    (void)conn->WriteFrameLocked(kOpcodeClose, payload, internal::Deadline::After(options.writeTimeout),
                                                 ignored);
                }
            }
            conn->usable.store(false);
            result.status = WebSocketReceiveStatus::Closed;
            result.closeCode = code;
            result.closeReason = std::move(reason);
            return result;
        }

        // Data frame.
        if (opcode == kOpcodeContinuation)
        {
            if (!assembling)
            {
                return protocolError("unexpected WebSocket continuation frame");
            }
        }
        else if (opcode == kOpcodeText || opcode == kOpcodeBinary)
        {
            if (assembling)
            {
                return protocolError("new WebSocket data frame while a fragmented message is in progress");
            }
            assembling = true;
            messageIsText = (opcode == kOpcodeText);
            message.clear();
        }
        else
        {
            return protocolError("unknown WebSocket data opcode");
        }

        if (payloadLength > static_cast<std::uint64_t>(options.maxMessageBytes) ||
            message.size() > options.maxMessageBytes - static_cast<std::size_t>(payloadLength))
        {
            conn->usable.store(false);
            result.status = WebSocketReceiveStatus::Error;
            result.error = { TransportErrorKind::MessageTooLarge, 0, "WebSocket message exceeds maxMessageBytes" };
            return result;
        }
        if (payloadLength > 0 &&
            !conn->stream.ReadExact(static_cast<std::size_t>(payloadLength), message, deadline, result.error))
        {
            return failRead();
        }
        if (!fin)
        {
            continue;
        }

        assembling = false;
        if (messageIsText && !IsValidUtf8(message))
        {
            return protocolError("WebSocket text message is not valid UTF-8");
        }
        result.status = WebSocketReceiveStatus::Message;
        result.message.type = messageIsText ? WebSocketMessageType::Text : WebSocketMessageType::Binary;
        result.message.data = std::move(message);
        return result;
    }
}

WebSocketClient::WebSocketClient() : mImpl(std::make_unique<Impl>(WebSocketOptions{}))
{
}

WebSocketClient::WebSocketClient(WebSocketOptions options) : mImpl(std::make_unique<Impl>(std::move(options)))
{
}

WebSocketClient::~WebSocketClient()
{
    Close();
}

WebSocketClient::WebSocketClient(WebSocketClient &&) noexcept = default;
WebSocketClient & WebSocketClient::operator=(WebSocketClient &&) noexcept = default;

const WebSocketOptions & WebSocketClient::Options() const noexcept
{
    return mImpl->options;
}

bool WebSocketClient::IsConnected() const noexcept
{
    if (mImpl == nullptr)
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(mImpl->stateMutex);
    const std::shared_ptr<Impl::Connection> & conn = mImpl->connection;
    return conn != nullptr && conn->usable.load() && !conn->closing.load();
}

TransportError WebSocketClient::Connect(std::string_view urlText)
{
    Impl & impl = *mImpl;
    const WebSocketOptions & options = impl.options;
    TransportError error;

    if (options.connectTimeout.count() <= 0 || options.writeTimeout.count() <= 0 || options.readTimeout.count() <= 0)
    {
        return { TransportErrorKind::InvalidArgument, 0, "all WebSocketOptions timeouts must be greater than zero" };
    }
    if (options.maxMessageBytes == 0 || options.maxHandshakeHeaderBytes == 0)
    {
        return { TransportErrorKind::InvalidArgument, 0, "WebSocketOptions limits must be greater than zero" };
    }

    std::string urlError;
    const std::optional<Url> url = ParseUrl(urlText, &urlError);
    if (!url)
    {
        return { TransportErrorKind::InvalidArgument, 0, "invalid WebSocket URL: " + urlError };
    }
    if (url->scheme != "ws" && url->scheme != "wss")
    {
        return { TransportErrorKind::UnsupportedScheme, 0, "WebSocketClient supports only ws:// and wss:// URLs" };
    }

    Close(); // drop any previous connection (and wake its blocked reader)

    const internal::Deadline deadline = internal::Deadline::After(options.connectTimeout);
    const int fd = internal::ConnectTcp(url->host, url->port, deadline, error);
    if (fd < 0)
    {
        return error;
    }

    SSL_CTX * ctx = nullptr;
    SSL * ssl = nullptr;
    if (url->scheme == "wss")
    {
        ctx = internal::CreateClientSslContext(options.caFile, options.caPath, error);
        if (ctx == nullptr)
        {
            ::close(fd);
            return error;
        }
        ssl = internal::TlsHandshake(ctx, fd, url->host, internal::HostIsIpLiteral(url->host), deadline, error);
        if (ssl == nullptr)
        {
            SSL_CTX_free(ctx);
            ::close(fd);
            return error;
        }
    }

    std::shared_ptr<Impl::Connection> conn = std::make_shared<Impl::Connection>(fd, ctx, ssl);
    if (!impl.PerformHandshake(*conn, *url, deadline, error))
    {
        return error; // conn's destructor closes fd / frees SSL
    }

    {
        std::lock_guard<std::mutex> lock(impl.stateMutex);
        impl.connection = std::move(conn);
    }
    return error;
}

TransportError WebSocketClient::SendText(std::string_view text)
{
    return mImpl->SendData(kOpcodeText, text);
}

TransportError WebSocketClient::SendBinary(std::string_view data)
{
    return mImpl->SendData(kOpcodeBinary, data);
}

WebSocketReceiveResult WebSocketClient::ReceiveMessage(std::chrono::milliseconds timeout)
{
    return mImpl->Receive(timeout);
}

WebSocketReceiveResult WebSocketClient::ReceiveText(std::chrono::milliseconds timeout)
{
    WebSocketReceiveResult result = mImpl->Receive(timeout);
    if (result.status == WebSocketReceiveStatus::Message && result.message.type != WebSocketMessageType::Text)
    {
        result.status = WebSocketReceiveStatus::Error;
        result.error = { TransportErrorKind::ProtocolError, 0,
                         "received a binary WebSocket message where text was expected" };
    }
    return result;
}

void WebSocketClient::Close()
{
    if (mImpl == nullptr)
    {
        return; // moved-from object: nothing to close
    }
    Impl & impl = *mImpl;
    std::shared_ptr<Impl::Connection> conn;
    {
        std::lock_guard<std::mutex> lock(impl.stateMutex);
        conn = std::move(impl.connection);
        impl.connection.reset();
    }
    if (!conn)
    {
        return;
    }

    // Only one thread sends the close frame; others just wake the I/O.
    bool expected = false;
    if (conn->closing.compare_exchange_strong(expected, true) && conn->usable.load())
    {
        std::lock_guard<std::mutex> writeLock(conn->writeMutex);
        if (conn->usable.load())
        {
            TransportError ignored;
            (void)conn->WriteFrameLocked(kOpcodeClose, ClosePayload(1000),
                                         internal::Deadline::After(impl.options.writeTimeout), ignored);
        }
    }
    conn->usable.store(false);
    conn->Shutdown();
    // The shared_ptr may still be held by in-flight calls.  Connection's
    // destructor closes the socket and frees SSL after the last holder is gone.
}

} // namespace dxh::duwi
