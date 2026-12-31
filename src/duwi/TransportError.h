/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Error classification shared by the blocking DUWI HTTP and WebSocket
 * transport clients (HttpClient.h / WebSocketClient.h).  No OpenSSL type is
 * exposed here: the TLS implementation is a .cpp detail.
 */

#pragma once

#include <string>
#include <string_view>

namespace dxh::duwi {

enum class TransportErrorKind
{
    None = 0,
    InvalidArgument,   // malformed URL, header, option or argument supplied by the caller
    UnsupportedScheme, // URL scheme is not usable by the selected client
    DnsFailure,        // getaddrinfo() failed
    ConnectFailed,     // TCP connect failed (connection refused, unreachable, ...)
    TlsFailure,        // TLS handshake or certificate / hostname verification failed
    Timeout,           // connect, write or read deadline expired
    WriteFailed,       // send() / SSL_write() failed
    ReadFailed,        // recv() / SSL_read() failed
    ConnectionClosed,  // peer closed before a complete response / message arrived
    ProtocolError,     // HTTP/1.x response or RFC 6455 frame violated the protocol
    ResponseTooLarge,  // response header or body exceeded the configured limit
    MessageTooLarge,   // WebSocket message exceeded maxMessageBytes
    NotConnected,      // operation needs an open connection
    Internal,
};

inline const char * TransportErrorKindName(TransportErrorKind kind) noexcept
{
    switch (kind)
    {
    case TransportErrorKind::None:
        return "none";
    case TransportErrorKind::InvalidArgument:
        return "invalid-argument";
    case TransportErrorKind::UnsupportedScheme:
        return "unsupported-scheme";
    case TransportErrorKind::DnsFailure:
        return "dns-failure";
    case TransportErrorKind::ConnectFailed:
        return "connect-failed";
    case TransportErrorKind::TlsFailure:
        return "tls-failure";
    case TransportErrorKind::Timeout:
        return "timeout";
    case TransportErrorKind::WriteFailed:
        return "write-failed";
    case TransportErrorKind::ReadFailed:
        return "read-failed";
    case TransportErrorKind::ConnectionClosed:
        return "connection-closed";
    case TransportErrorKind::ProtocolError:
        return "protocol-error";
    case TransportErrorKind::ResponseTooLarge:
        return "response-too-large";
    case TransportErrorKind::MessageTooLarge:
        return "message-too-large";
    case TransportErrorKind::NotConnected:
        return "not-connected";
    case TransportErrorKind::Internal:
        return "internal";
    }
    return "unknown";
}

/// Transport failure: a stable machine-readable kind, the OS errno when one
/// applies (otherwise 0) and a human-readable message safe for logs.  Messages
/// never contain credentials; callers must not echo request headers/secrets
/// into logs themselves either.
struct TransportError
{
    TransportErrorKind kind = TransportErrorKind::None;
    int systemError = 0;
    std::string message;

    bool ok() const noexcept { return kind == TransportErrorKind::None; }
    explicit operator bool() const noexcept { return !ok(); }

    std::string ToString() const
    {
        std::string out = TransportErrorKindName(kind);
        if (systemError != 0)
        {
            out += " (os error ";
            out += std::to_string(systemError);
            out += ')';
        }
        if (!message.empty())
        {
            out += ": ";
            out += message;
        }
        return out;
    }
};

} // namespace dxh::duwi
