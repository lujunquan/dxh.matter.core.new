/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Blocking RFC 6455 WebSocket client (ws:// and wss://) for the DUWI RPS
 * channel.  The Go baseline (dxh.homekit.core src/internal/smarthome/
 * rpsservice/module.go) dials `url.URL{Scheme: rpsScheme, Host: rpsHost,
 * Path: "/"}` with gorilla/websocket, then exchanges text frames:
 *
 *     "LINK {...}", "BIND {...}", "KEEPALIVE", "CLOSE"
 *     replies: "KEEPALIVE" or a JSON object with namespace/result
 *
 * It sets a 120 second read deadline before every ReadMessage() and sends a
 * KEEPALIVE text frame every 20 seconds.  All business JSON / LINK / BIND
 * semantics stay with the caller: this class only moves text/binary frames
 * and handles ping/pong/close at the protocol level.
 *
 * v2 security: TLS certificate chain and hostname (SNI for DNS names, IP
 * address check for IP literals) are always verified.  There is no option to
 * disable verification.  Only ws/wss schemes are accepted (no http URL).
 *
 * Threading contract:
 *   - one thread may block in ReceiveMessage() while another thread calls
 *     SendText()/SendBinary()/Close();  sends are serialized internally and
 *     the TLS object is only touched by one SSL_* call at a time;
 *   - Close() may be called from any thread (including while ReceiveMessage()
 *     is blocked) and wakes the blocked call;
 *   - Connect() should be called from the control thread; it first closes any
 *     previous connection, then performs a fresh TCP/TLS/HTTP-Upgrade;
 *   - the destructor must run only after every thread using the object has
 *     returned (as for any C++ object).
 *
 * Timeouts are per call.  A read timeout (status Timeout) leaves the
 * connection unusable because a partially consumed frame makes the stream
 * ambiguous: call Close(), then Connect() again.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "duwi/TransportError.h"

namespace dxh::duwi {

struct WebSocketOptions
{
    /// TCP connect + TLS handshake + HTTP Upgrade (including reading the
    /// response head) budget for one Connect().
    std::chrono::milliseconds connectTimeout{ 15000 };
    /// Budget for sending one complete message / control frame.
    std::chrono::milliseconds writeTimeout{ 10000 };
    /// Default budget for one ReceiveMessage()/ReceiveText() call.  The Go
    /// baseline sets a 120 second read deadline before every ReadMessage().
    std::chrono::milliseconds readTimeout{ 120000 };

    /// Maximum reassembled message size (incoming and outgoing).
    std::size_t maxMessageBytes{ 4 * 1024 * 1024 };
    /// Maximum size of the HTTP Upgrade response head.
    std::size_t maxHandshakeHeaderBytes{ 64 * 1024 };

    /// Optional extra trust anchors ADDED to the OpenSSL default store.
    /// These never disable certificate or hostname verification.
    std::string caFile;
    std::string caPath;
};

enum class WebSocketMessageType
{
    Text,
    Binary,
};

struct WebSocketMessage
{
    WebSocketMessageType type = WebSocketMessageType::Text;
    std::string data;
};

enum class WebSocketReceiveStatus
{
    Message, ///< a complete message is in WebSocketReceiveResult::message
    Closed,  ///< the peer sent a Close frame (closeCode/closeReason filled); no more messages
    Timeout, ///< the receive deadline expired; the connection is unusable -> Close + Connect
    Error,   ///< transport/protocol failure in error; the connection is unusable
};

struct WebSocketReceiveResult
{
    WebSocketReceiveStatus status = WebSocketReceiveStatus::Error;
    WebSocketMessage message;
    std::uint16_t closeCode = 0; ///< for status Closed: 1005 when the Close frame had no status code
    std::string closeReason;     ///< for status Closed: the UTF-8 reason, if any
    TransportError error;        ///< set for Timeout and Error (and NotConnected)

    bool ok() const noexcept { return status == WebSocketReceiveStatus::Message; }
};

class WebSocketClient
{
public:
    WebSocketClient();
    explicit WebSocketClient(WebSocketOptions options);
    ~WebSocketClient();

    WebSocketClient(const WebSocketClient &) = delete;
    WebSocketClient & operator=(const WebSocketClient &) = delete;
    WebSocketClient(WebSocketClient &&) noexcept;
    WebSocketClient & operator=(WebSocketClient &&) noexcept;

    /// Connects to an absolute ws:// or wss:// URL and performs the RFC 6455
    /// HTTP/1.1 Upgrade handshake.  A previous connection (if any) is closed
    /// first.  Returns an ok TransportError on success.
    TransportError Connect(std::string_view url);

    /// Sends one complete masked text (opcode 1) or binary (opcode 2) frame.
    /// Returns NotConnected when there is no usable connection; on a write
    /// failure the connection is marked unusable.
    TransportError SendText(std::string_view text);
    TransportError SendBinary(std::string_view data);

    /// Waits for one complete message.  |timeout| == 0 selects
    /// WebSocketOptions::readTimeout.  Fragmented messages are reassembled,
    /// Ping frames are answered with Pong internally and Pong frames are
    /// ignored; a peer Close frame is answered and reported as status Closed.
    WebSocketReceiveResult ReceiveMessage(std::chrono::milliseconds timeout = std::chrono::milliseconds(0));

    /// Same as ReceiveMessage, but a binary message is reported as status
    /// Error (ProtocolError, "expected a text message").  The binary message
    /// has already been consumed; the connection remains usable.
    WebSocketReceiveResult ReceiveText(std::chrono::milliseconds timeout = std::chrono::milliseconds(0));

    /// Idempotent, thread-safe.  Sends a best-effort Close frame (code 1000)
    /// when a connection is still usable, then shuts the socket down and
    /// drops the connection.  Blocked Receive/Send calls fail promptly.
    void Close();

    /// True when a connection is established and not closing / closed.
    bool IsConnected() const noexcept;

    const WebSocketOptions & Options() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace dxh::duwi