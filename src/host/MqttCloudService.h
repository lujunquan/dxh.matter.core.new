/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-free C++17 DUWI cloud MQTT service (HostRuntime phase 5).
 *
 * Baseline (dxh.homekit.core):
 *   src/internal/cloud/module.go               connect()/onConnect()/
 *                                              onConnectionLost()/subscribe()
 *                                              + 10 s health check
 *   src/internal/cloud/internal/subscribe_handler.go
 *                                              topic -> decrypt (DUWI AES
 *                                              key=hex(secretKey), IV=MD5(key))
 *   src/internal/cloud/internal/publish_handler.go
 *                                              JSON -> encrypt -> six channels
 *
 * WHAT THIS IS
 * ============
 *   A lifecycle + protocol adapter around duwi::MqttClient:
 *     - builds the DUWI credential-mode MqttClientOptions from
 *       HostConfig + AppConfig duwiMqttBrokerConfig (hostSequence, secretKeyHex,
 *       productModel) and normalizes the Go-style broker URL
 *       ("mqtt://host:port") into the bare host + port MqttClient expects;
 *     - Start()/Stop() own the MqttClient worker thread; IsConnected() /
 *       IsSubscribed() mirror CONNACK and the five SUBACK answers;
 *     - onMessage: maps the five subscribe topics to MqttCloudTopic, decrypts
 *       the payload with DUWI AES and invokes the sink callback on the MQTT
 *       worker thread.  Decrypt failures / empty payloads / unexpected topics
 *       are counted in MqttCloudServiceStats and logged, never delivered;
 *     - onConnected / onDisconnected / onSubscribeAck log connection state;
 *       MqttClient itself recomputes the DUWI clientId/username/password on
 *       every reconnect and re-subscribes all five topics after every CONNACK;
 *     - Tick() is the host-thread health check (Go's 10 s ticker): when the
 *       client is connected but a SUBACK failed, it re-sends SUBSCRIBE at most
 *       once per subscribeRetryInterval;
 *     - PublishCommand() serializes one DuwiCommand JSON, encrypts it and
 *       publishes on one of the six DUWI publish channels.
 *
 *   It does NOT parse DuwiCommand JSON or decide what a command means:
 *   HostRuntime owns the queue, ApplyMqttMessage()/DrainMqttEvents() and the
 *   Go core command_handler semantics.
 *
 * THREADING
 * =========
 *   Start()/Stop()/Tick()/PublishCommand() may be called from any thread and
 *   are serialized internally.  Callbacks (including onMessage) run on the
 *   MqttClient worker thread; the sink must not block and must not call
 *   Stop().  HostRuntime's sink only appends to its bounded mutex queue.
 *   secretKeyHex is never logged, returned in errors or placed in stats.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "duwi/JsonValue.h"
#include "duwi/Mqtt.h"
#include "duwi/MqttClient.h"

namespace dxh::platform {
struct HostConfig;
struct AppConfig;
} // namespace dxh::platform

namespace dxh::host {

/// The five MQTT subscribe topics from the Go baseline subscribe_handler.go.
enum class MqttCloudTopic : std::uint8_t
{
    kSystemService = 0,   ///< sys/.../general/service/send
    kTerminalProperty,    ///< terminal/.../thing/property/set
    kTerminalService,     ///< terminal/.../thing/service/operate
    kDeviceProperty,      ///< device/.../thing/property/set
    kDeviceService,       ///< device/.../thing/service/operate
};

const char * MqttCloudTopicName(MqttCloudTopic topic) noexcept;

/// One decrypted inbound PUBLISH handed to the service sink.
struct MqttCloudMessage
{
    MqttCloudTopic topic = MqttCloudTopic::kSystemService;
    std::string topicName; ///< wire topic (diagnostics)
    std::string plaintext; ///< decrypted UTF-8 JSON (Go decryptionMessage result)
};

struct MqttCloudServiceOptions
{
    /// Bare broker host (no scheme), e.g. "8.140.128.174".
    std::string host;
    std::uint16_t port = 1883;

    /// DUWI credential mode inputs (HostConfig k2/k3/k4, k3 after decryption).
    std::string hostSequence;
    std::string secretKeyHex;
    std::string productModel;

    /// Reconnect policy passed to MqttClient (Go defaults: 5 s .. 60 s).
    bool autoReconnect = true;
    std::chrono::milliseconds reconnectMinDelay{ 5000 };
    std::chrono::milliseconds reconnectMaxDelay{ 60000 };

    /// Minimum interval between resubscribe attempts after a failed SUBACK
    /// (Go health check ticker is 10 s).
    std::chrono::milliseconds subscribeRetryInterval{ 10000 };

    /// Decrypted message sink, called on the MQTT worker thread.  HostRuntime
    /// overwrites this in its private copy.
    std::function<void(const MqttCloudMessage &)> onMessage;
};

struct MqttCloudServiceStats
{
    std::size_t received         = 0; ///< every inbound PUBLISH (post-subscription)
    std::size_t decrypted        = 0; ///< delivered to onMessage
    std::size_t decryptFailures  = 0; ///< DUWI AES decrypt error
    std::size_t emptyPayloads    = 0; ///< empty payload (Go: "message is empty")
    std::size_t unknownTopics    = 0; ///< PUBLISH on a topic we did not subscribe to
    std::size_t publishFailures  = 0; ///< encryption or MqttClient publish failure
    std::size_t subscribeFailures = 0; ///< SUBACK 0x80 answer
    std::size_t resubscribeAttempts = 0; ///< Tick() resubscribe rounds started
};

/// Normalizes duwiMqttBrokerConfig.host (Go paho accepted "mqtt://host:port")
/// to the bare host + port MqttClient expects.  Accepts mqtt:// and tcp://;
/// any other scheme (including mqtts:// / ssl://: no TLS in this client) is
/// rejected.  An embedded :port overrides `port`.  Returns false with a
/// log-safe error on invalid input.
bool NormalizeMqttBroker(std::string_view host, int port, std::string & outHost, std::uint16_t & outPort,
                         std::string * error = nullptr);

/// DUWI AES convention for MQTT payloads (subscribe_handler.go decryptionMessage
/// / publish_handler.go encryptMessage): key = HexDecode(secretKeyHex),
/// IV = MD5(key), AES-CBC/PKCS#7.  Ciphertext / plaintext are raw bytes.
bool EncryptMqttPayload(std::string_view secretKeyHex, std::string_view plaintext, std::string & ciphertext,
                        std::string * error = nullptr);
bool DecryptMqttPayload(std::string_view secretKeyHex, std::string_view ciphertext, std::string & plaintext,
                        std::string * error = nullptr);

/// Maps HostConfig + AppConfig into MQTT service options.  Returns nullopt
/// when duwiMqttBrokerConfig is absent or unusable (invalid host/port,
/// empty hostSequence/secretKey/productModel), with `error` set.
std::optional<MqttCloudServiceOptions> MakeMqttCloudServiceOptions(const platform::HostConfig & hostConfig,
                                                                   const platform::AppConfig & appConfig,
                                                                   std::string * error = nullptr);

class MqttCloudService
{
public:
    explicit MqttCloudService(MqttCloudServiceOptions options);
    ~MqttCloudService();

    MqttCloudService(const MqttCloudService &)             = delete;
    MqttCloudService & operator=(const MqttCloudService &) = delete;

    /// Validates the options, builds MqttClient in DUWI credential mode and
    /// starts its worker thread (non-blocking; CONNACK happens asynchronously).
    /// Returns false without starting anything on invalid options/thread error
    /// (see LastError()).
    bool Start();
    /// Stops and joins the MqttClient worker.  Idempotent.
    void Stop();
    bool IsRunning() const noexcept { return mRunning.load(); }
    bool IsConnected() const noexcept { return mConnected.load(); }
    /// True once all five subscribe topics received a successful SUBACK on the
    /// current connection; reset on every CONNACK/disconnect.
    bool IsSubscribed() const noexcept { return mSubscribed.load(); }

    /// Health check (host thread): after a SUBACK failure on a still-connected
    /// client, re-sends SUBSCRIBE for the five topics, at most once per
    /// subscribeRetryInterval.
    void Tick();

    /// Serializes and encrypts one DuwiCommand and publishes it on `channel`.
    bool PublishCommand(duwi::DuwiMqttPublishChannel channel, const duwi::JsonValue & command);
    bool PublishCommandJson(duwi::DuwiMqttPublishChannel channel, std::string_view plaintextJson);

    std::string LastError() const;
    MqttCloudServiceStats Stats() const;
    const duwi::MqttTopics & Topics() const noexcept { return mTopics; }
    const MqttCloudServiceOptions & Options() const noexcept { return mOptions; }

private:
    void HandleConnected();
    void HandleDisconnected(std::string_view reason);
    void HandleSubscribeAck(std::string_view topic, std::uint8_t returnCode);
    void HandleMessage(const duwi::MqttIncomingMessage & message);
    void SetLastError(const std::string & text);
    bool AllSubscribeTopicsAckedLocked() const;

    MqttCloudServiceOptions mOptions;
    duwi::MqttTopics mTopics;
    std::vector<std::string> mSubscribeTopics;

    mutable std::mutex mClientMutex;
    std::unique_ptr<duwi::MqttClient> mClient;

    mutable std::mutex mStateMutex;
    std::set<std::string> mSubscribedSet;
    MqttCloudServiceStats mStats;
    std::string mLastError;
    std::chrono::steady_clock::time_point mNextResubscribeAttempt{};

    std::atomic<bool> mRunning{ false };
    std::atomic<bool> mConnected{ false };
    std::atomic<bool> mSubscribed{ false };
};

} // namespace dxh::host
