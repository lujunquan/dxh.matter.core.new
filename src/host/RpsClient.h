/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-free C++17 RPS WebSocket client state machine (DUWI cloud push channel).
 * Behaviour follows docs/DESIGN.md v2 and the actual Go baseline
 * (dxh.homekit.core src/internal/smarthome/rpsservice/module.go).
 *
 * STATE MACHINE
 * =============
 *   kDisconnected -> kConnecting -> kLinking -> kBinding -> kBound
 *
 *   kConnecting  ws:// / wss:// WebSocketClient connect (TCP, TLS, HTTP
 *                Upgrade) is running.
 *   kLinking     connected and "LINK {...}" has been sent; waiting for the
 *                "Duwi.RPS.Link" result.
 *   kBinding     LINK accepted and "BIND {...}" has been sent; waiting for
 *                "Duwi.RPS.Bind".
 *   kBound       LINK and BIND both accepted. Only now may
 *                Duwi.RPS.DeviceValue / Duwi.RPS.DeviceGroupValue be delivered.
 *
 *   Any fatal handshake / transport / timeout error moves to kDisconnected and
 *   ends this run iteration (the client NEVER reconnects by itself).
 *
 * WIRE PROTOCOL (Go baseline)
 * ===========================
 *   LINK {"clientID":uuidV4,"appKey":...,"time":"<unix-ms>","sign":md5}
 *     clientID is a fresh UUID v4 built from 16 random bytes; time is the
 *     decimal Unix-millisecond timestamp; sign is the lower-case MD5 of
 *     clientID + secretKey + time.  The exact text is produced by
 *     duwi::RpsLinkMessage() (src/duwi/Signatures.h).
 *   BIND {"accessToken":...,"houseNo":...} (no sign) after LINK success.
 *     The two values come from options.bindCredentials, evaluated on the
 *     client run thread when the LINK success arrives.  A missing provider,
 *     empty optional, thrown exception, or an empty field is a fatal failure:
 *     no BIND is sent, kFailure is emitted and the connection is closed.
 *   CLOSE is sent best-effort by WebSocketClient::Close, as in the Go code.
 *   KEEPALIVE is sent as a text frame every keepAliveInterval (20 s default)
 *     once LINK has been sent.  Incoming text exactly "KEEPALIVE" is ignored.
 *
 *   Incoming text frames have every "&excision&" substring removed before JSON
 *   parsing (Go: strings.Replace(message, "&excision&", "", -1)).
 *
 *   Non-fatal protocol oddities keep the connection and the state unchanged
 *   and are delivered as kProtocolWarning: invalid JSON, an empty frame, a
 *   non-object JSON value, malformed typed fields (non-string namespace, a
 *   non-object result, a non-string result.code - Go's json.Unmarshal errors
 *   are logged and skipped), unknown namespaces, a handshake response in the
 *   wrong state (e.g. Bind before Link was accepted), a non-success code on a
 *   business message, a business message while not kBound, and an absent or
 *   explicit-null DeviceValue/DeviceGroupValue "msg" member.
 *
 *   Fatal: Duwi.RPS.Link or Duwi.RPS.Bind in the matching state whose
 *   result.code decodes to an absent/null/empty or any non-"success" string.
 *   This produces kFailure and kDisconnected.
 *
 *   A Duwi.RPS.DeviceValue / Duwi.RPS.DeviceGroupValue message whose
 *   result.code is "success" is forwarded exactly when the state is kBound.
 *   Its result.msg is preserved as a generic JSON value for every non-null
 *   JSON type (object, array, string, number, bool).  Exactly like the Go
 *   baseline, an absent "msg" member and an explicit null "msg" are NOT
 *   forwarded to the business value events; they produce kProtocolWarning
 *   (diagnostic) instead.  RpsEvent::msg always has a value for
 *   kDeviceValue/kDeviceGroupValue, and that value is never JSON null.
 *
 * EVENTS AND THREADING
 * ====================
 *   RpsEvent is a plain copyable value: type plus optional detail, nameSpace,
 *   code, msg and raw.  `nameSpace` mirrors the Go field name (`namespace` is
 *   a C++ keyword).  `raw` preserves the original text frame (pre-excision)
 *   for warnings/failures that come from a text frame; successful LINK/BIND/
 *   value events rely on the structured fields instead.
 *
 *   Events are called synchronously, in order, on the client's own run thread
 *   (never on the caller/Matter thread and never on the socket-reader helper
 *   thread).  The sink must only enqueue/post and must not block: the helper
 *   reader keeps reading into an unbounded in-memory inbox while a callback
 *   is slow (there is no built-in back-pressure).  Exceptions thrown by the
 *   sink are swallowed.
 *
 *   RpsEvent sequence for a healthy connection:
 *     kConnected -> kLinkAccepted -> kBound -> kDeviceValue / kDeviceGroupValue ...
 *   Every non-Stop end of a run then delivers kFailure followed by
 *   kDisconnected (detail explains the cause).  Stop() delivers no event.
 *   By the time kFailure is delivered State() is already kDisconnected and
 *   IsBound() is false; IsRunning() becomes false as the run thread exits
 *   (i.e. immediately after the terminal events, or before Stop() returns).
 *
 * LIFECYCLE
 * =========
 *   Start() validates only that url is non-empty, spawns the run thread and
 *   returns immediately (all connection errors arrive as events).  It returns
 *   false when a run is already active or the URL is empty.
 *   Stop() requests stop, wakes/closes the WebSocket and joins the run thread.
 *   After Stop() returns no callback is running or will run for that run.  It
 *   is safe to call from another thread while the client is in any state,
 *   including a blocked ReceiveMessage() (WebSocketClient::Close wakes it).
 *   Stop() called from inside the event sink only requests the stop and
 *   returns: it must not join the current thread.  No further events are
 *   dispatched after that callback returns.
 *   Start()/Stop()/the destructor must be serialized by the owner (do not
 *   call them concurrently from two threads, except Stop() from the sink as
 *   described).  A Stop() during an in-flight Connect() can wait up to
 *   webSocketOptions.connectTimeout: WebSocketClient::Close only interrupts
 *   Receive/Write, not its blocking Connect.
 *   Start() after a run ended (failure or Stop) joins the old thread and
 *   starts a new attempt; the caller owns the retry/backoff policy.
 *
 *   The getters IsRunning(), IsBound() and State() are thread-safe.
 *
 * TIMEOUTS / TLS / RECONNECT
 * ==========================
 *   webSocketOptions.readTimeout (default 120000 ms) is the Go 120 s read
 *   deadline; a timeout leaves WebSocketClient unusable and is fatal here
 *   (kFailure detail "websocket read timeout ..." then kDisconnected).
 *   keepAliveInterval 0 disables the periodic heartbeat.  A KEEPALIVE send
 *   failure is fatal (kFailure + kDisconnected).  Heartbeat ticks are
 *   fixed-rate (scheduling lateness does not accumulate).  If a send fails
 *   because the reader concurrently declared the socket unusable - most
 *   commonly the read deadline expiring at the same instant - the reader's
 *   terminal result is preferred over the derived "send ... failed" error,
 *   so the reported cause is the read timeout.
 *   Connect wss:// through WebSocketClient; certificate-chain and host-name
 *   verification are always on.  caFile/caPath only ADD trust anchors.  There
 *   is intentionally no "skip verify" option.
 *   NO AUTOMATIC RECONNECT and no backoff are implemented.  After any failure
 *   the run thread exits with State()==kDisconnected; HostRuntime decides
 *   when to Start() again (with its own backoff).
 *
 * Injection for tests: url/appKey/secretKey, WebSocketOptions (timeouts and
 * CA), keepAliveInterval, nowMs (Unix epoch milliseconds), randomBytes (16
 * bytes for the UUID), bindCredentials and the event sink.  Empty
 * randomBytes/nowMs fall back to platform::FillRandomBytes and the system
 * clock.  No production credential is ever embedded.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "duwi/JsonValue.h"
#include "duwi/WebSocketClient.h"

namespace dxh::host {

enum class RpsState : std::uint8_t
{
    kDisconnected = 0,
    kConnecting,
    kLinking,
    kBinding,
    kBound,
};

const char * RpsStateName(RpsState state) noexcept;

enum class RpsEventType : std::uint8_t
{
    kConnected,       ///< WebSocket upgrade completed; LINK is sent next
    kLinkAccepted,    ///< Duwi.RPS.Link result.code == "success"; BIND follows
    kBound,           ///< Duwi.RPS.Bind result.code == "success"
    kDeviceValue,     ///< bound Duwi.RPS.DeviceValue, code == "success"
    kDeviceGroupValue,///< bound Duwi.RPS.DeviceGroupValue, code == "success"
    kProtocolWarning, ///< non-fatal ignored frame; detail says why
    kFailure,         ///< fatal for this connection; kDisconnected follows
    kDisconnected,    ///< terminal event for every non-Stop end of a run
};

const char * RpsEventTypeName(RpsEventType type) noexcept;

struct RpsEvent
{
    RpsEventType type = RpsEventType::kDisconnected;
    std::optional<std::string> detail;
    std::optional<std::string> nameSpace;
    std::optional<std::string> code;
    std::optional<duwi::JsonValue> msg;
    std::optional<std::string> raw; ///< original text frame; set for warnings/failures
};

struct RpsBindCredentials
{
    std::string accessToken;
    std::string houseNo;
};

using RpsRandomBytes = std::function<bool(void * data, std::size_t size, std::string * error)>;
using RpsNowMs = std::function<std::int64_t()>;
using RpsBindCredentialsProvider = std::function<std::optional<RpsBindCredentials>()>;
using RpsEventSink = std::function<void(const RpsEvent & event)>;

struct RpsClientOptions
{
    /// Absolute ws:// or wss:// URL.  Go baseline: url.URL{Scheme: scheme,
    /// Host: host, Path: "/"} == scheme + "://" + host + "/".
    std::string url;
    std::string appKey;
    std::string secretKey;

    /// Go baseline sends KEEPALIVE every 20 s.  0 disables periodic sends.
    std::chrono::milliseconds keepAliveInterval{ 20000 };

    /// readTimeout defaults to 120000 ms (Go 120 s read deadline).  The TLS
    /// policy is entirely WebSocketClient's: chain + host name always
    /// verified; caFile/caPath only add anchors.
    duwi::WebSocketOptions webSocketOptions;

    /// Empty -> platform::FillRandomBytes.  Called once per Start for the 16
    /// random bytes of the UUID v4 clientID.
    RpsRandomBytes randomBytes;

    /// Unix epoch milliseconds for LINK "time".  Empty -> system clock.
    RpsNowMs nowMs;

    /// Called on the client run thread after Duwi.RPS.Link success.  Absent
    /// provider, nullopt, exception, or an empty field is a fatal failure.
    RpsBindCredentialsProvider bindCredentials;

    /// Called on the client run thread; only post/queue, never block.
    RpsEventSink onEvent;
};

class RpsClient
{
public:
    explicit RpsClient(RpsClientOptions options);
    ~RpsClient();

    RpsClient(const RpsClient &) = delete;
    RpsClient & operator=(const RpsClient &) = delete;
    RpsClient(RpsClient &&) = delete;
    RpsClient & operator=(RpsClient &&) = delete;

    /// Non-blocking.  Returns false when already running or url is empty.
    bool Start();

    /// Requests stop, closes the WebSocket (wakes blocked ReceiveMessage)
    /// and joins the run thread.  No callbacks run after it returns.
    void Stop();

    bool IsRunning() const noexcept;
    bool IsBound() const noexcept;
    RpsState State() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace dxh::host
