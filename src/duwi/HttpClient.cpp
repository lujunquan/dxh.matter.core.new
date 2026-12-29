/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/HttpClient.h"

#include <cstdint>
#include <limits>
#include <utility>

#include "duwi/NetInternal.h"
#include "duwi/Url.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <unistd.h>

namespace dxh::duwi {

namespace {

using internal::Deadline;
using internal::HttpHead;
using internal::SocketStream;

bool MethodUsuallyHasBody(std::string_view method)
{
    return internal::EqualsIgnoreCase(method, "POST") || internal::EqualsIgnoreCase(method, "PUT") ||
           internal::EqualsIgnoreCase(method, "PATCH");
}

bool ContainsForbiddenHeaderChars(std::string_view value)
{
    for (const char c : value)
    {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u == '\t')
        {
            continue;
        }
        if (u < 0x20 || u == 0x7F)
        {
            return true;
        }
    }
    return false;
}

std::vector<std::string> CommaSeparatedTokens(const std::vector<std::pair<std::string, std::string>> & headers,
                                              std::string_view name)
{
    std::vector<std::string> tokens;
    for (const auto & header : headers)
    {
        if (!internal::EqualsIgnoreCase(header.first, name))
        {
            continue;
        }
        std::string_view value = header.second;
        std::size_t start = 0;
        while (start <= value.size())
        {
            const std::size_t comma = value.find(',', start);
            const std::string_view item =
                value.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
            std::string token = internal::TrimOws(item);
            if (!token.empty())
            {
                tokens.push_back(std::move(token));
            }
            if (comma == std::string_view::npos)
            {
                break;
            }
            start = comma + 1;
        }
    }
    return tokens;
}

bool ParseHexSize(std::string_view text, std::uint64_t & out)
{
    if (text.empty())
    {
        return false;
    }
    std::uint64_t value = 0;
    for (const char c : text)
    {
        unsigned digit = 0;
        if (c >= '0' && c <= '9')
        {
            digit = static_cast<unsigned>(c - '0');
        }
        else if (c >= 'a' && c <= 'f')
        {
            digit = static_cast<unsigned>(c - 'a') + 10U;
        }
        else if (c >= 'A' && c <= 'F')
        {
            digit = static_cast<unsigned>(c - 'A') + 10U;
        }
        else
        {
            return false;
        }
        if (value > (std::numeric_limits<std::uint64_t>::max() >> 4))
        {
            return false;
        }
        value = (value << 4) | digit;
    }
    out = value;
    return true;
}

bool ParseContentLengthValues(const std::vector<std::string> & values, std::uint64_t & length)
{
    bool seen = false;
    std::uint64_t agreed = 0;
    for (const std::string & value : values)
    {
        std::string_view text = value;
        std::size_t start = 0;
        while (start <= text.size())
        {
            const std::size_t comma = text.find(',', start);
            const std::string_view item =
                text.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
            const std::string trimmed = internal::TrimOws(item);
            if (trimmed.empty())
            {
                return false;
            }
            std::uint64_t parsed = 0;
            for (const char c : trimmed)
            {
                if (c < '0' || c > '9')
                {
                    return false;
                }
                const auto digit = static_cast<std::uint64_t>(c - '0');
                if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
                {
                    return false;
                }
                parsed = parsed * 10 + digit;
            }
            if (seen && parsed != agreed)
            {
                return false;
            }
            agreed = parsed;
            seen = true;
            if (comma == std::string_view::npos)
            {
                break;
            }
            start = comma + 1;
        }
    }
    if (!seen)
    {
        return false;
    }
    length = agreed;
    return true;
}

/// Decodes a Transfer-Encoding: chunked body into |body|.  Chunk extensions
/// are skipped, trailers are consumed and counted against |maxTrailerBytes|.
bool DecodeChunkedBody(SocketStream & stream, std::size_t maxBody, std::size_t maxTrailerBytes, const Deadline & deadline,
                       std::string & body, TransportError & error)
{
    for (;;)
    {
        std::string line;
        if (!stream.ReadLine(line, 8192, deadline, error))
        {
            return false;
        }
        std::string_view sizePart = line;
        const std::size_t semicolon = sizePart.find(';');
        if (semicolon != std::string_view::npos)
        {
            sizePart = sizePart.substr(0, semicolon);
        }
        std::uint64_t chunkSize = 0;
        if (!ParseHexSize(sizePart, chunkSize))
        {
            error = { TransportErrorKind::ProtocolError, 0, "invalid chunk size in chunked HTTP response" };
            return false;
        }
        if (chunkSize == 0)
        {
            std::size_t trailerBytes = 0;
            for (;;)
            {
                std::string trailer;
                if (!stream.ReadLine(trailer, 8192, deadline, error))
                {
                    return false;
                }
                trailerBytes += trailer.size() + 2;
                if (trailerBytes > maxTrailerBytes)
                {
                    error = { TransportErrorKind::ResponseTooLarge, 0,
                              "chunked HTTP trailer exceeds the configured header limit" };
                    return false;
                }
                if (trailer.empty())
                {
                    return true;
                }
                if (trailer.find(':') == std::string::npos)
                {
                    error = { TransportErrorKind::ProtocolError, 0, "malformed chunked trailer in HTTP response" };
                    return false;
                }
            }
        }
        if (chunkSize > static_cast<std::uint64_t>(maxBody - body.size()))
        {
            error = { TransportErrorKind::ResponseTooLarge, 0,
                      "HTTP response body exceeds the configured limit of " + std::to_string(maxBody) + " bytes" };
            return false;
        }
        if (!stream.ReadExact(static_cast<std::size_t>(chunkSize), body, deadline, error))
        {
            return false;
        }
        std::string terminator;
        if (!stream.ReadLine(terminator, 64, deadline, error))
        {
            return false;
        }
        if (!terminator.empty())
        {
            error = { TransportErrorKind::ProtocolError, 0, "chunk data is not terminated by CRLF" };
            return false;
        }
    }
}

struct SocketGuard
{
    int fd = -1;
    SSL_CTX * ctx = nullptr;
    SSL * ssl = nullptr;

    SocketGuard() = default;
    SocketGuard(const SocketGuard &) = delete;
    SocketGuard & operator=(const SocketGuard &) = delete;

    ~SocketGuard()
    {
        if (ssl != nullptr)
        {
            // Best effort close_notify; the socket is non-blocking so this
            // cannot wait for the peer.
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
};

} // namespace

std::optional<std::string> HttpResponse::Header(std::string_view name) const
{
    for (const HttpHeader & header : headers)
    {
        if (internal::EqualsIgnoreCase(header.name, name))
        {
            return header.value;
        }
    }
    return std::nullopt;
}

bool HttpResponse::HasHeader(std::string_view name) const
{
    for (const HttpHeader & header : headers)
    {
        if (internal::EqualsIgnoreCase(header.name, name))
        {
            return true;
        }
    }
    return false;
}

HttpResult HttpClient::Send(const HttpRequest & request) const
{
    HttpResult result;
    TransportError & error = result.error;

    if (mOptions.connectTimeout.count() <= 0 || mOptions.writeTimeout.count() <= 0 || mOptions.readTimeout.count() <= 0 ||
        mOptions.totalTimeout.count() <= 0)
    {
        error = { TransportErrorKind::InvalidArgument, 0, "all HttpOptions timeouts must be greater than zero" };
        return result;
    }
    if (mOptions.maxResponseHeaderBytes == 0 || mOptions.maxResponseBodyBytes == 0)
    {
        error = { TransportErrorKind::InvalidArgument, 0, "HttpOptions limits must be greater than zero" };
        return result;
    }
    if (!internal::IsValidHttpToken(request.method))
    {
        error = { TransportErrorKind::InvalidArgument, 0, "invalid HTTP method token" };
        return result;
    }

    std::string urlError;
    const std::optional<Url> url = ParseUrl(request.url, &urlError);
    if (!url)
    {
        error = { TransportErrorKind::InvalidArgument, 0, "invalid request URL: " + urlError };
        return result;
    }
    if (url->scheme != "http" && url->scheme != "https")
    {
        error = { TransportErrorKind::UnsupportedScheme, 0, "HttpClient supports only http:// and https:// URLs" };
        return result;
    }

    // ---- request head ---------------------------------------------------
    std::string head;
    head += request.method;
    head.push_back(' ');
    head += url->RequestTarget();
    head += " HTTP/1.1\r\n";

    bool haveHost = false;
    std::string hostValue;
    std::string userHeaders;
    for (const HttpHeader & header : request.headers)
    {
        if (!internal::IsValidHttpToken(header.name))
        {
            error = { TransportErrorKind::InvalidArgument, 0, "invalid HTTP header name in request headers" };
            return result;
        }
        if (ContainsForbiddenHeaderChars(header.value))
        {
            error = { TransportErrorKind::InvalidArgument, 0,
                      "request header '" + header.name + "' contains a control character" };
            return result;
        }
        if (internal::EqualsIgnoreCase(header.name, "connection") ||
            internal::EqualsIgnoreCase(header.name, "content-length") ||
            internal::EqualsIgnoreCase(header.name, "transfer-encoding"))
        {
            error = { TransportErrorKind::InvalidArgument, 0,
                      "request header '" + header.name + "' is managed by HttpClient" };
            return result;
        }
        if (internal::EqualsIgnoreCase(header.name, "host"))
        {
            if (haveHost)
            {
                error = { TransportErrorKind::InvalidArgument, 0, "duplicate Host request header" };
                return result;
            }
            if (header.value.empty())
            {
                error = { TransportErrorKind::InvalidArgument, 0, "empty Host request header" };
                return result;
            }
            hostValue = header.value;
            haveHost = true;
            continue;
        }
        userHeaders += header.name;
        userHeaders += ": ";
        userHeaders += header.value;
        userHeaders += "\r\n";
    }

    head += "Host: ";
    head += haveHost ? hostValue : url->HostHeader();
    head += "\r\n";
    head += userHeaders;
    if (!request.body.empty() || MethodUsuallyHasBody(request.method))
    {
        head += "Content-Length: " + std::to_string(request.body.size()) + "\r\n";
    }
    head += "Connection: close\r\n\r\n";

    // ---- connect + TLS ----------------------------------------------------
    const Deadline overall = Deadline::After(mOptions.totalTimeout);
    const Deadline connectDeadline = Deadline::Earlier(overall, Deadline::After(mOptions.connectTimeout));

    SocketGuard socket;
    socket.fd = internal::ConnectTcp(url->host, url->port, connectDeadline, error);
    if (socket.fd < 0)
    {
        return result;
    }
    if (url->scheme == "https")
    {
        socket.ctx = internal::CreateClientSslContext(mOptions.caFile, mOptions.caPath, error);
        if (socket.ctx == nullptr)
        {
            return result;
        }
        socket.ssl = internal::TlsHandshake(socket.ctx, socket.fd, url->host, internal::HostIsIpLiteral(url->host),
                                            connectDeadline, error);
        if (socket.ssl == nullptr)
        {
            return result;
        }
    }

    SocketStream stream(socket.fd, socket.ssl);

    // ---- request ----------------------------------------------------------
    {
        std::string wire = head;
        wire += request.body;
        const Deadline writeDeadline = Deadline::Earlier(overall, Deadline::After(mOptions.writeTimeout));
        if (!stream.WriteAll(wire.data(), wire.size(), writeDeadline, error))
        {
            return result;
        }
    }

    // ---- response ---------------------------------------------------------
    HttpHead responseHead;
    {
        const Deadline headDeadline = Deadline::Earlier(overall, Deadline::After(mOptions.readTimeout));
        if (!internal::ReadHttpResponseHead(stream, mOptions.maxResponseHeaderBytes, headDeadline, responseHead, error))
        {
            return result;
        }
    }
    if (responseHead.status == 101)
    {
        error = { TransportErrorKind::ProtocolError, 0, "unexpected 101 Switching Protocols response" };
        return result;
    }

    std::string body;
    const bool noBody =
        internal::EqualsIgnoreCase(request.method, "HEAD") || responseHead.status == 204 || responseHead.status == 304;
    if (!noBody)
    {
        const Deadline bodyDeadline = Deadline::Earlier(overall, Deadline::After(mOptions.readTimeout));
        const std::vector<std::string> transferEncodings =
            CommaSeparatedTokens(responseHead.headers, "transfer-encoding");

        bool chunked = false;
        if (!transferEncodings.empty())
        {
            const bool chunkedIsLast = internal::EqualsIgnoreCase(transferEncodings.back(), "chunked");
            bool chunkedSeen = false;
            for (const std::string & token : transferEncodings)
            {
                if (internal::EqualsIgnoreCase(token, "chunked"))
                {
                    chunkedSeen = true;
                }
            }
            if (!chunkedIsLast || (chunkedSeen && transferEncodings.size() != 1))
            {
                error = { TransportErrorKind::ProtocolError, 0,
                          "unsupported Transfer-Encoding in HTTP response (only chunked is supported)" };
                return result;
            }
            chunked = true;
        }

        if (chunked)
        {
            if (!DecodeChunkedBody(stream, mOptions.maxResponseBodyBytes, mOptions.maxResponseHeaderBytes, bodyDeadline,
                                   body, error))
            {
                return result;
            }
        }
        else
        {
            std::vector<std::string> contentLengths;
            for (const auto & header : responseHead.headers)
            {
                if (internal::EqualsIgnoreCase(header.first, "content-length"))
                {
                    contentLengths.push_back(header.second);
                }
            }
            if (contentLengths.empty())
            {
                // Connection-close delimited body (the client sent Connection: close).
                if (!stream.ReadUntilEof(body, mOptions.maxResponseBodyBytes, bodyDeadline, error))
                {
                    return result;
                }
            }
            else
            {
                std::uint64_t length = 0;
                if (!ParseContentLengthValues(contentLengths, length))
                {
                    error = { TransportErrorKind::ProtocolError, 0,
                              "invalid or conflicting Content-Length in HTTP response" };
                    return result;
                }
                if (length > static_cast<std::uint64_t>(mOptions.maxResponseBodyBytes))
                {
                    error = { TransportErrorKind::ResponseTooLarge, 0,
                              "HTTP response body exceeds the configured limit of " +
                                  std::to_string(mOptions.maxResponseBodyBytes) + " bytes" };
                    return result;
                }
                if (!stream.ReadExact(static_cast<std::size_t>(length), body, bodyDeadline, error))
                {
                    return result;
                }
            }
        }
    }

    HttpResponse & response = result.response;
    response.statusCode = responseHead.status;
    response.reasonPhrase = std::move(responseHead.reason);
    response.httpVersion = std::move(responseHead.version);
    response.headers.reserve(responseHead.headers.size());
    for (auto & header : responseHead.headers)
    {
        response.headers.push_back(HttpHeader{ std::move(header.first), std::move(header.second) });
    }
    response.body = std::move(body);
    return result;
}

HttpResult HttpClient::Get(std::string_view url, const HttpHeaders & headers) const
{
    HttpRequest request;
    request.method = "GET";
    request.url = std::string(url);
    request.headers = headers;
    return Send(request);
}

HttpResult HttpClient::Post(std::string_view url, const HttpHeaders & headers, std::string_view body) const
{
    HttpRequest request;
    request.method = "POST";
    request.url = std::string(url);
    request.headers = headers;
    request.body = std::string(body);
    return Send(request);
}

HttpResult HttpClient::Put(std::string_view url, const HttpHeaders & headers, std::string_view body) const
{
    HttpRequest request;
    request.method = "PUT";
    request.url = std::string(url);
    request.headers = headers;
    request.body = std::string(body);
    return Send(request);
}

HttpResult HttpClient::Delete(std::string_view url, const HttpHeaders & headers, std::string_view body) const
{
    HttpRequest request;
    request.method = "DELETE";
    request.url = std::string(url);
    request.headers = headers;
    request.body = std::string(body);
    return Send(request);
}

} // namespace dxh::duwi