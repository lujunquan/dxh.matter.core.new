/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent MQTT 3.1.1 client for the DUWI cloud topics.  No external
 * MQTT library is used; the wire codec lives in MqttCodec.h.
 *
 * Behaviour ported from the Go baseline (dxh.homekit.core):
 *   src/internal/cloud/module.go  connect(), onConnect(), onConnectionLost(),
 *                                 onReconnecting()
 *   src/internal/cloud/internal/{publish,subscribe}_handler.go
 *
 *   - plain TCP to Config host:port (Go AddBroker("host:port"), no TLS is
 *     implied or silently negotiated);
 *   - CleanSession=1, KeepAlive=20s, ping timeout 120s, auto reconnect with
 *     a 5s..60s backoff by default (all configurable in MqttClientOptions);
 *   - on every CONNACK the five DUWI subscribe topics are subscribed at
 *     QoS 0 (one SUBSCRIBE packet per topic, like the Go code's five
 *     Subscribe calls);
 *   - in DUWI credential mode the ClientId is
 *     MqttClientId(hostSequence, unixMillis-at-connect-time), the username is
 *     MqttUsername(hostSequence) and the password is
 *     MqttPassword(clientId, secretKeyHex).  Every reconnect attempt
 *     recomputes the timestamp (Go's OnReconnecting does the same);
 *   - the client only delivers raw PUBLISH topic+payload.  It does not
 *     decrypt payloads, parse JSON or dispatch by topic — the upper layer
 *     owns that.
 *
 * Threading:
 *   - Start() spawns one worker thread and returns immediately.  The worker
 *     connects, reads, sends keep-alive pings, reconnects on failure and
 *     exits after Stop().
 *   - Publish(), Subscribe(), IsConnected(), IsRunning(), LastError() may be
 *     called from any thread.  Start()/Stop() are serialized too.
 *   - Callbacks run on the worker thread.  They must not block for long and
 *     must not call Stop() or destroy the client (Stop joins that thread);
 *     Publish()/Subscribe() from a callback are fine.
 *   - Stop() sends DISCONNECT, wakes a worker blocked in poll(), joins it and
 *     frees the socket.  It is idempotent.  A worker blocked inside a
 *     blocking getaddrinfo() can delay Stop() (POSIX has no portable
 *     timeout); all socket I/O is poll-based and is woken immediately via
 *     an internal self-pipe.
 *
 * Inbound PUBLISH QoS 0 and QoS 1 are supported: QoS 1 is acknowledged with
 * PUBACK (sent before onMessage is invoked).  QoS 2 is rejected as a protocol
 * error.  Outbound PUBLISH is always QoS 0.
 *
 * Manual build/test command (macOS Homebrew OpenSSL; Linux drops -I/-L):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -pthread \
 *       tests/test_mqtt_client.cpp src/duwi/MqttClient.cpp \
 *       src/duwi/MqttCodec.cpp src/duwi/Mqtt.cpp src/duwi/Crypto.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *       -lcrypto -o out/tests/dxh-mqtt-client-tests
 *   out/tests/dxh-mqtt-client-tests
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "duwi/Mqtt.h"
#include "duwi/MqttCodec.h"

namespace dxh::duwi {

/// One raw inbound PUBLISH.  The topic and payload are copied verbatim from
/// the wire; no JSON parsing, decryption or handler selection happens here.
struct MqttIncomingMessage
{
    std::string topic;
    std::string payload;
    std::uint8_t qos = 0; // 0 or 1 (inbound QoS 1 is PUBACKed by the client)
    bool duplicate   = false;
    bool retain      = false;
};

/// The six publish channels of the Go baseline (publish_handler.go).
enum class DuwiMqttPublishChannel : std::uint8_t
{
    SystemService,
    TerminalProperty,
    TerminalService,
    TerminalEvent,
    DeviceProperty,
    DeviceService,
};

struct MqttClientOptions
{
    /// TCP endpoint.  Plain MQTT over TCP only; there is no TLS opt-in in
    /// this client (the Go baseline also uses AddBroker("host:port")).
    std::string host;
    std::uint16_t port = 1883;

    // ---- DUWI credential mode -------------------------------------------------
    // When hostSequence is non-empty the client derives credentials on every
    // connect attempt from the Go baseline helpers:
    //   clientId = MqttClientId(hostSequence, current unixMillis)
    //   username = MqttUsername(hostSequence)
    //   password = MqttPassword(clientId, secretKeyHex)
    // secretKeyHex is the fake/real AES key in hex; invalid hex/key length
    // makes Start() fail.  productModel + hostSequence build the standard
    // MqttTopics via BuildMqttTopics when `topics` is left empty.
    std::string hostSequence;
    std::string secretKeyHex;
    std::string productModel;

    // ---- explicit credential mode --------------------------------------------
    // Used verbatim when hostSequence is empty.  clientId is required.
    // A non-empty password requires a non-empty username.
    std::string clientId;
    std::string username;
    std::string password;

    // ---- topics ---------------------------------------------------------------
    // Prebuilt topics (BuildMqttTopics).  When every field is empty and both
    // productModel and hostSequence are set, BuildMqttTopics(productModel,
    // hostSequence) is used.  The six publish strings feed PublishDuwi(); the
    // five subscribe strings are auto-subscribed at QoS 0 after each CONNACK.
    MqttTopics topics;

    // Explicit auto-subscribe list; when non-empty it replaces the five
    // subscribe fields of `topics` above.
    std::vector<std::string> subscribeTopics;

    // ---- protocol / keepalive -------------------------------------------------
    std::uint16_t keepAliveSeconds = 20; // Go SetKeepAlive(20s); 0 disables pings

    // ---- timing ---------------------------------------------------------------
    std::chrono::milliseconds connectTimeout{ 10000 }; // per phase: TCP connect and CONNACK wait
    std::chrono::milliseconds writeTimeout{ 10000 };   // per PUBLISH/SUBSCRIBE write
    std::chrono::milliseconds pingTimeout{ 120000 };   // Go SetPingTimeout(120s)

    // ---- reconnect ------------------------------------------------------------
    // Defaults mirror Go: SetAutoReconnect(true), connect retry 5s,
    // SetMaxReconnectInterval 60s.  The retry delay doubles after each
    // consecutive failure and is reset after a successful CONNACK.
    bool autoReconnect = true;
    std::chrono::milliseconds reconnectMinDelay{ 5000 };
    std::chrono::milliseconds reconnectMaxDelay{ 60000 };

    // ---- limits ---------------------------------------------------------------
    // Maximum size of a complete inbound packet (fixed header + body).  The
    // codec rejects a declared packet larger than this before buffering its
    // body.  Topic names/filters are limited to 65535 bytes by MQTT itself.
    std::size_t maxPacketBytes = 1024 * 1024;
};

struct MqttClientCallbacks
{
    /// CONNACK accepted.  Called before the automatic SUBSCRIBE packets are
    /// sent.  Runs on the worker thread.
    std::function<void()> onConnected;

    /// An established connection ended (network error, protocol error,
    /// keepalive timeout or a local Stop()).  |reason| is valid only for the
    /// duration of the call.  Runs on the worker thread and is not called
    /// for a failed connection attempt (use LastError()/IsConnected()).
    std::function<void(std::string_view reason)> onDisconnected;

    /// A raw PUBLISH arrived.  QoS 1 messages were already PUBACKed.
    std::function<void(const MqttIncomingMessage & message)> onMessage;

    /// One SUBACK return code for one subscribed topic: 0x00/0x01/0x02 grant
    /// that QoS, 0x80 means failure.  |topic| is valid only during the call.
    std::function<void(std::string_view topic, std::uint8_t returnCode)> onSubscribeAck;
};

class MqttClient
{
public:
    MqttClient(MqttClientOptions options, MqttClientCallbacks callbacks = {});
    ~MqttClient();

    MqttClient(const MqttClient &)            = delete;
    MqttClient & operator=(const MqttClient &) = delete;

    /// Validates the options and starts the worker thread (non-blocking).
    /// Returns false without starting anything when the configuration is
    /// invalid or the client is already running; see LastError().
    bool Start();

    /// Sends DISCONNECT when connected, wakes a worker blocked in poll(),
    /// joins it and closes the socket.  Idempotent.  Do not call from a
    /// MqttClient callback (the callback runs on the worker thread).
    void Stop();

    /// True while the worker thread is alive.
    bool IsRunning() const noexcept { return m_running.load(); }

    /// True only after an accepted CONNACK and before the connection ended.
    bool IsConnected() const noexcept { return m_connected.load(); }

    /// Sends one QoS 0 PUBLISH (one atomic packet write).  False when not
    /// connected, the topic is invalid, or the socket write failed.  A
    /// failed write is treated as a lost connection (the read side is shut
    /// down so the worker reports onDisconnected and reconnects when enabled).
    bool Publish(std::string_view topic, std::string_view payload);

    /// Subscribes to one topic filter at requested QoS 0.  A packet id is
    /// allocated internally (1..65535, skipping ids still pending); the
    /// SUBACK result arrives via onSubscribeAck.  False when not connected,
    /// the filter is invalid or the write failed.
    bool Subscribe(std::string_view topicFilter);

    /// Publishes on one of the six DUWI channels, using the topics of
    /// `MqttClientOptions::topics` (or the topics derived from productModel
    /// and hostSequence).  False when that topic is empty or not connected.
    bool PublishDuwi(DuwiMqttPublishChannel channel, std::string_view payload);
    bool PublishSystem(std::string_view payload);
    bool PublishTerminalProperty(std::string_view payload);
    bool PublishTerminalService(std::string_view payload);
    bool PublishTerminalEvent(std::string_view payload);
    bool PublishDeviceProperty(std::string_view payload);
    bool PublishDeviceService(std::string_view payload);

    /// The resolved topics (immutable after construction).
    const MqttTopics & Topics() const noexcept { return m_topics; }

    /// The last configuration / connection / write error, empty if none.
    std::string LastError() const;

private:
    bool ValidateOptions(std::string & error) const;
    bool ResolveIdentity(std::string & clientId, std::optional<std::string> & username,
                         std::optional<std::string> & password, std::string & error);

    void Run();
    bool ConnectAndServe(std::string & error);
    int OpenTcpConnection(std::string & error);
    bool WaitForConnAck(int fd, MqttPacketDecoder & decoder, MqttConnAck & ack, std::string & error);
    bool ProcessPackets(MqttPacketDecoder & decoder, bool & pingOutstanding, std::string & error);
    bool HandleSubAck(const MqttSubAck & ack, std::string & error);

    bool SendPacket(std::string_view packet, bool requireConnected, std::string & error);
    bool WriteAll(int fd, std::string_view data, std::chrono::steady_clock::time_point deadline, bool abortOnStop,
                  std::string & error);
    void CloseSocket();
    void TrySendDisconnect();
    int PollSocket(int fd, short events, int timeoutMs, short & revents);
    bool SleepBeforeReconnect(std::chrono::milliseconds delay);

    void WriteWakeByte();
    void DrainWakePipe();
    void SetLastError(std::string text);

    static std::int64_t SteadyNowNs();

    MqttClientOptions m_options;
    MqttClientCallbacks m_callbacks;
    MqttTopics m_topics;
    std::vector<std::string> m_subscribeTopics;

    int m_wakePipe[2] = { -1, -1 };
    bool m_wakePipeReady = false;

    std::thread m_thread;
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stopRequested{ false };
    std::atomic<bool> m_connected{ false };

    std::mutex m_lifecycleMutex; // serializes Start() and Stop()
    std::mutex m_sendMutex;      // serializes packet writes; owns m_socketFd
    int m_socketFd = -1;         // guarded by m_sendMutex
    std::atomic<std::int64_t> m_lastSendNs{ 0 };

    std::mutex m_packetMutex; // owns m_nextPacketId and m_pendingSubscribes
    std::uint16_t m_nextPacketId = 1;
    std::map<std::uint16_t, std::vector<std::string>> m_pendingSubscribes;

    std::mutex m_waitMutex;
    std::condition_variable m_waitCv;

    mutable std::mutex m_errorMutex;
    std::string m_lastError;
};

} // namespace dxh::duwi
