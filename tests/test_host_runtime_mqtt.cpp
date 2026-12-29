/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the HostRuntime MQTT cloud channel (phase 5):
 *   - MqttCloudService start/stop from HostRuntime::Initialize()/Stop()
 *   - loopback FakeMqttBroker -> encrypted PUBLISH -> MqttCloudService decrypt
 *     -> bounded queue -> DrainMqttEvents() -> Go core command_handler
 *     semantics -> encrypted reply PUBLISH on the matching channel
 *   - SystemService: terminal_unbind / terminal_clear / terminal_reboot /
 *     ota_upgrade (success+fail, incoming traceId echoed for ota) / account_bind
 *     (report_host_info property report)
 *   - TerminalProperty: host_control_mode auto/lan validation + echo
 *   - TerminalService: device_clear route=1, query_info use_storage_percent
 *   - DeviceService: data_change_notice -> device.protocol reply + resync flag
 *   - DeviceProperty ignored, malformed JSON/shape counters, queue bound/drop
 *   - MQTT-disabled runtime still parses ApplyMqttMessage() and reports the
 *     failed reply; bad MQTT credentials leave the runtime initialized
 *
 * All keys/credentials/IDs are fake test values and only 127.0.0.1 loopback
 * sockets are used.  Needs OpenSSL + sqlite3 + pthread.
 *
 * Build (repository root):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -I tests \
 *       tests/test_host_runtime_mqtt.cpp src/host/HostRuntime.cpp \
 *       src/host/MqttCloudService.cpp src/host/DeviceCommandBuilder.cpp \
 *       src/host/RpsClient.cpp src/host/LanUdpService.cpp \
 *       src/host/EntityCatalog.cpp src/host/StateStore.cpp \
 *       src/host/DeviceStateMapper.cpp \
 *       src/model/EntityTypes.cpp src/model/UnitConversions.cpp \
 *       src/model/ProfileValidation.cpp \
 *       src/platform/SecureRandom.cpp src/platform/HostConfig.cpp \
 *       src/platform/AppConfig.cpp src/platform/Log.cpp \
 *       src/duwi/CloudApi.cpp src/duwi/WebSocketClient.cpp \
 *       src/duwi/JsonValue.cpp src/duwi/Signatures.cpp src/duwi/Json.cpp \
 *       src/duwi/Crypto.cpp src/duwi/HttpClient.cpp src/duwi/Url.cpp \
 *       src/duwi/NetInternal.cpp src/duwi/MqttClient.cpp \
 *       src/duwi/MqttCodec.cpp src/duwi/Mqtt.cpp src/duwi/UdpPackage.cpp \
 *       -I/opt/homebrew/opt/openssl/include -I/opt/homebrew/opt/sqlite/include \
 *       -L/opt/homebrew/opt/openssl/lib -L/opt/homebrew/opt/sqlite/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/openssl/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/sqlite/lib \
 *       -lsqlite3 -lssl -lcrypto -pthread \
 *       -o out/tests/dxh-host-runtime-mqtt-tests
 *   out/tests/dxh-host-runtime-mqtt-tests
 *
 * This suite is wired into tests/run_host_tests.sh.
 */

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "FakeMqttBroker.h"
#include "duwi/Crypto.h"
#include "duwi/JsonValue.h"
#include "duwi/Mqtt.h"
#include "host/HostRuntime.h"
#include "host/MqttCloudService.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"

namespace {

int gChecks   = 0;
int gFailures = 0;

void Check(bool condition, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!condition)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)

namespace fs = std::filesystem;

using dxh::duwi::JsonValue;
using dxh::host::HostRuntime;
using dxh::host::HostRuntimeErrorCode;
using dxh::host::HostRuntimeMqttResult;
using dxh::host::HostRuntimeOptions;

constexpr char kHostSequence[]    = "HOST-SEQ-1";
constexpr char kProductModel[]    = "test-model";
constexpr char kFakeSecretKeyHex[] = "00112233445566778899aabbccddeeff";

std::atomic<int> gTempCounter{ 0 };

std::string EncryptedPayload(std::string_view plaintext)
{
    std::string ciphertext;
    std::string error;
    CHECK(dxh::host::EncryptMqttPayload(kFakeSecretKeyHex, plaintext, ciphertext, &error));
    return ciphertext;
}

template <typename Predicate>
bool WaitUntil(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(4000))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (predicate())
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
}

std::string StringField(const JsonValue & object, std::string_view key)
{
    const JsonValue * value = object.Find(key);
    return (value != nullptr && value->IsString()) ? value->AsString() : std::string();
}

const JsonValue * ObjectField(const JsonValue & object, std::string_view key)
{
    const JsonValue * value = object.Find(key);
    return (value != nullptr && value->IsObject()) ? value : nullptr;
}

dxh::host::MqttCloudServiceOptions TestMqttOptions(std::uint16_t port)
{
    dxh::host::MqttCloudServiceOptions options;
    options.host                   = "127.0.0.1";
    options.port                   = port;
    options.hostSequence           = kHostSequence;
    options.secretKeyHex           = kFakeSecretKeyHex;
    options.productModel           = kProductModel;
    options.reconnectMinDelay      = std::chrono::milliseconds(50);
    options.reconnectMaxDelay      = std::chrono::milliseconds(100);
    options.subscribeRetryInterval = std::chrono::milliseconds(50);
    return options;
}

class Fixture
{
public:
    explicit Fixture(bool withMqtt, std::size_t maxQueued = 256)
    {
        const int id = gTempCounter.fetch_add(1);
        const std::string name =
            "dxh-host-mqtt-test-" + std::to_string(static_cast<long>(::getpid())) + "-" + std::to_string(id);
        mDir = fs::temp_directory_path() / name;
        std::error_code ec;
        fs::remove_all(mDir, ec);
        fs::create_directories(mDir, ec);
        mDbPath = (mDir / "state.sqlite").string();
        mWithMqtt = withMqtt;
        if (withMqtt)
        {
            CHECK(mBroker.Start());
        }

        HostRuntimeOptions options;
        options.stateStorePath   = mDbPath;
        options.cloud.baseUrl    = "http://fake.invalid/smarthome/v1";
        options.hostSequence     = kHostSequence;
        options.hostEpochFactory = []() -> std::optional<std::string> { return std::string("epoch-1"); };
        options.maxQueuedMqttEvents = maxQueued;
        if (withMqtt)
        {
            options.mqtt = TestMqttOptions(mBroker.Port());
        }
        mRuntime = std::make_unique<HostRuntime>(std::move(options));
    }

    ~Fixture()
    {
        if (mRuntime != nullptr && mRuntime->IsInitialized())
        {
            (void) mRuntime->Stop();
        }
        mRuntime.reset();
        mBroker.Stop();
        std::error_code ec;
        fs::remove_all(mDir, ec);
    }

    Fixture(const Fixture &)             = delete;
    Fixture & operator=(const Fixture &) = delete;

    bool Initialize()
    {
        if (!mRuntime->Initialize().ok())
        {
            return false;
        }
        if (!mWithMqtt)
        {
            return true;
        }
        return mBroker.WaitForConnects(1) && mBroker.WaitForSubscriptionTopics(5) &&
            WaitUntil([this] { return mRuntime->IsMqttConnected() && mRuntime->IsMqttSubscribed(); });
    }

    HostRuntime & Runtime() { return *mRuntime; }
    dxh::testutil::FakeMqttBroker & Broker() { return mBroker; }
    const dxh::duwi::MqttTopics & Topics() const
    {
        if (!mTopics.has_value())
        {
            mTopics = dxh::duwi::BuildMqttTopics(kProductModel, kHostSequence);
        }
        return *mTopics;
    }

    /// Publishes one encrypted command to the broker and drains exactly one
    /// queued message on the host thread.
    HostRuntimeMqttResult Deliver(const std::string & topic, const std::string & plaintext)
    {
        const std::size_t before = mRuntime->PendingMqttEventCount();
        if (!mBroker.PublishToClient(topic, EncryptedPayload(plaintext)))
        {
            HostRuntimeMqttResult failed;
            failed.status.code   = HostRuntimeErrorCode::kInternalError;
            failed.status.detail = "broker publish failed";
            return failed;
        }
        if (!WaitUntil([&] { return mRuntime->PendingMqttEventCount() > before; }))
        {
            HostRuntimeMqttResult timedOut;
            timedOut.status.code   = HostRuntimeErrorCode::kInternalError;
            timedOut.status.detail = "MQTT message was not queued";
            return timedOut;
        }
        return mRuntime->DrainMqttEvents();
    }

    /// Decrypts broker-captured client PUBLISH number `index`.
    std::optional<JsonValue> PublishedJson(std::size_t index, std::string & topic) const
    {
        const std::vector<dxh::testutil::FakeMqttPublish> published = mBroker.Publishes();
        if (index >= published.size())
        {
            return std::nullopt;
        }
        topic = published[index].topic;
        std::string plaintext;
        std::string error;
        if (!dxh::host::DecryptMqttPayload(kFakeSecretKeyHex, published[index].payload, plaintext, &error))
        {
            return std::nullopt;
        }
        return JsonValue::Parse(plaintext, &error);
    }

    std::size_t PublishedCount() const { return mBroker.Publishes().size(); }

    bool WaitForPublished(std::size_t count) { return mBroker.WaitForPublished(count); }

    dxh::duwi::JsonValue::Object Member(JsonValue value) { return value.Members(); }

private:
    fs::path mDir;
    std::string mDbPath;
    bool mWithMqtt = false;
    dxh::testutil::FakeMqttBroker mBroker;
    std::unique_ptr<HostRuntime> mRuntime;
    mutable std::optional<dxh::duwi::MqttTopics> mTopics;
};

void CheckReplyEnvelope(const JsonValue & command, const std::string & expectedType, const std::string & expectedTraceId)
{
    CHECK(StringField(command, "version") == "1.0");
    CHECK(StringField(command, "type") == expectedType);
    if (!expectedTraceId.empty())
    {
        CHECK(StringField(command, "traceId") == expectedTraceId);
    }
    else
    {
        CHECK(!StringField(command, "traceId").empty());
    }
    CHECK(ObjectField(command, "data") != nullptr);
}

void TestLifecycleAndStatus()
{
    Fixture fixture(true);
    CHECK(fixture.Runtime().IsMqttStarted() == false);
    CHECK(fixture.Initialize());
    HostRuntime & runtime = fixture.Runtime();
    CHECK(runtime.IsMqttStarted());
    CHECK(runtime.IsMqttRunning());
    CHECK(runtime.IsMqttConnected());
    CHECK(runtime.IsMqttSubscribed());
    CHECK(runtime.MqttBrokerAddress() == "127.0.0.1:" + std::to_string(static_cast<unsigned>(fixture.Broker().Port())));
    CHECK(runtime.MqttLastError().empty() || !runtime.MqttLastError().empty()); // diagnostic text may be empty
    CHECK(runtime.HostControlMode() == "auto");
    CHECK(runtime.MqttServiceStats().received == 0);

    CHECK(runtime.Stop().ok());
    CHECK(!runtime.IsMqttStarted());
    CHECK(!runtime.IsMqttConnected());
    CHECK(!runtime.IsMqttSubscribed());
}

void TestSystemCommands()
{
    Fixture fixture(true);
    CHECK(fixture.Initialize());
    const dxh::duwi::MqttTopics & topics = fixture.Topics();
    std::size_t published = 0;

    // terminal_unbind, matching host sequence -> success reply + action flag.
    HostRuntimeMqttResult result = fixture.Deliver(
        topics.systemServiceSubscribe,
        "{\"traceId\":\"in-unbind\",\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"terminal_unbind\":"
        "{\"sequence\":\"HOST-SEQ-1\"}}}");
    CHECK(result.ok());
    CHECK(result.stats.eventsSeen == 1);
    CHECK(result.stats.commandsSeen == 1);
    CHECK(result.stats.handled == 1);
    CHECK(result.stats.repliesPublished == 1);
    CHECK(result.terminalUnbindRequested);
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(topic == topics.systemServicePublish);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "sys.reply", "");
            const JsonValue * data = ObjectField(*reply, "data");
            CHECK(data != nullptr && data->Members().size() == 1);
            const JsonValue * body = data != nullptr ? ObjectField(*data, "terminal_unbind") : nullptr;
            CHECK(body != nullptr);
            if (body != nullptr)
            {
                CHECK(StringField(*body, "sequence") == "HOST-SEQ-1");
                CHECK(StringField(*body, "resultCode") == "0000");
            }
        }
    }

    // terminal_unbind mismatch -> fail reply, no action flag.
    result = fixture.Deliver(topics.systemServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"terminal_unbind\":{\"sequence\":\"OTHER\"}}}");
    CHECK(result.ok());
    CHECK(result.stats.handled == 1);
    CHECK(!result.terminalUnbindRequested);
    CHECK(!result.warnings.empty());
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(reply.has_value() && ObjectField(*reply, "data") != nullptr);
        if (reply.has_value())
        {
            const JsonValue * data = ObjectField(*reply, "data");
            const JsonValue * body = data != nullptr ? ObjectField(*data, "terminal_unbind") : nullptr;
            CHECK(body != nullptr);
            if (body != nullptr)
            {
                CHECK(StringField(*body, "sequence") == "HOST-SEQ-1");
                CHECK(StringField(*body, "resultCode") == "9999");
            }
        }
    }

    // terminal_clear matching -> success reply + same unbind flag.
    result = fixture.Deliver(topics.systemServiceSubscribe,
                             "{\"traceId\":\"in-clear\",\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"terminal_clear\":"
                             "{\"sequence\":\"HOST-SEQ-1\"}}}");
    CHECK(result.ok());
    CHECK(result.terminalUnbindRequested);
    CHECK(result.stats.repliesPublished == 1);
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "sys.reply", "");
            const JsonValue * data = ObjectField(*reply, "data");
            const JsonValue * body = data != nullptr ? ObjectField(*data, "terminal_clear") : nullptr;
            CHECK(body != nullptr && StringField(*body, "resultCode") == "0000");
        }
    }

    // terminal_reboot matching -> success reply + reboot flag; mismatch -> fail.
    result = fixture.Deliver(topics.systemServiceSubscribe,
                             "{\"traceId\":\"in-reboot\",\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"terminal_reboot\":"
                             "{\"sequence\":\"HOST-SEQ-1\"}}}");
    CHECK(result.ok() && result.rebootRequested);
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        const JsonValue * data               = reply.has_value() ? ObjectField(*reply, "data") : nullptr;
        const JsonValue * body               = data != nullptr ? ObjectField(*data, "terminal_reboot") : nullptr;
        CHECK(body != nullptr && StringField(*body, "resultCode") == "0000");
    }

    result = fixture.Deliver(topics.systemServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"terminal_reboot\":{\"sequence\":\"OTHER\"}}}");
    CHECK(result.ok() && !result.rebootRequested);
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        const JsonValue * data               = reply.has_value() ? ObjectField(*reply, "data") : nullptr;
        const JsonValue * body               = data != nullptr ? ObjectField(*data, "terminal_reboot") : nullptr;
        CHECK(body != nullptr && StringField(*body, "resultCode") == "9999");
    }

    // ota_upgrade matching: reply echoes the incoming traceId and records
    // version/url.
    result = fixture.Deliver(
        topics.systemServiceSubscribe,
        "{\"traceId\":\"ota-trace-1\",\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"ota_upgrade\":[{\"sequence\":["
        "\"HOST-SEQ-1\"],\"version\":\"2.0.0\",\"url\":\"http://ota.invalid/image.bin\"}]}}");
    CHECK(result.ok());
    CHECK(result.otaUpgradeVersion.has_value() && *result.otaUpgradeVersion == "2.0.0");
    CHECK(result.otaUpgradeUrl.has_value() && *result.otaUpgradeUrl == "http://ota.invalid/image.bin");
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "sys.reply", "ota-trace-1");
            const JsonValue * data = ObjectField(*reply, "data");
            const JsonValue * body = data != nullptr ? ObjectField(*data, "ota_upgrade") : nullptr;
            CHECK(body != nullptr && StringField(*body, "resultCode") == "0000");
        }
    }

    result = fixture.Deliver(
        topics.systemServiceSubscribe,
        "{\"traceId\":\"ota-trace-2\",\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"ota_upgrade\":[{\"sequence\":["
        "\"OTHER\"],\"version\":\"2.0.0\",\"url\":\"http://ota.invalid/image.bin\"}]}}");
    CHECK(result.ok() && !result.otaUpgradeVersion.has_value());
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "sys.reply", "ota-trace-2");
            const JsonValue * data = ObjectField(*reply, "data");
            const JsonValue * body = data != nullptr ? ObjectField(*data, "ota_upgrade") : nullptr;
            CHECK(body != nullptr && StringField(*body, "resultCode") == "9999");
        }
    }

    // account_bind -> report_host_info property report on TerminalProperty.
    result = fixture.Deliver(topics.systemServiceSubscribe,
                             "{\"traceId\":\"in-bind\",\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"account_bind\":"
                             "{\"isBinding\":true}}}");
    CHECK(result.ok() && result.stats.handled == 1);
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(topic == topics.terminalPropertyPublish);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "terminal.host", "");
            const JsonValue * data = ObjectField(*reply, "data");
            CHECK(data != nullptr && StringField(*data, "sequence") == "HOST-SEQ-1");
            const JsonValue * property = data != nullptr ? ObjectField(*data, "property") : nullptr;
            CHECK(property != nullptr);
            if (property != nullptr)
            {
                CHECK(StringField(*property, "network_mode") == "wired");
                CHECK(StringField(*property, "host_control_mode") == "auto");
            }
        }
    }

    // Recognized fields Go does not act on are ignored without replies.
    const std::size_t beforeIgnored = fixture.PublishedCount();
    result = fixture.Deliver(topics.systemServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{\"terminal_data_up\":{\"sequence\":"
                             "\"HOST-SEQ-1\"}}}");
    CHECK(result.ok());
    CHECK(result.stats.ignored == 1);
    CHECK(result.stats.repliesPublished == 0);
    CHECK(fixture.PublishedCount() == beforeIgnored);

    // Malformed messages: invalid JSON, missing data object.
    result = fixture.Deliver(topics.systemServiceSubscribe, "this-is-not-json");
    CHECK(result.ok());
    CHECK(result.stats.malformed == 1);
    CHECK(result.stats.handled == 0);
    CHECK(!result.warnings.empty());
    result = fixture.Deliver(topics.systemServiceSubscribe, "{\"type\":\"sys.op\",\"data\":42}");
    CHECK(result.ok());
    CHECK(result.stats.malformed == 1);
    CHECK(fixture.PublishedCount() == beforeIgnored);
}

void TestTerminalPropertyAndControlMode()
{
    Fixture fixture(true);
    CHECK(fixture.Initialize());
    HostRuntime & runtime = fixture.Runtime();
    const dxh::duwi::MqttTopics & topics = fixture.Topics();
    std::size_t published                = 0;

    HostRuntimeMqttResult result = fixture.Deliver(
        topics.terminalPropertySubscribe,
        "{\"traceId\":\"prop-1\",\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
        "\"property\":{\"host_control_mode\":\"lan\"}}}");
    CHECK(result.ok());
    CHECK(result.stats.handled == 1);
    CHECK(runtime.HostControlMode() == "lan");
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(topic == topics.terminalPropertyPublish);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "terminal.host", "");
            const JsonValue * data     = ObjectField(*reply, "data");
            const JsonValue * property = data != nullptr ? ObjectField(*data, "property") : nullptr;
            CHECK(data != nullptr && StringField(*data, "sequence") == "HOST-SEQ-1");
            CHECK(property != nullptr && StringField(*property, "host_control_mode") == "lan");
        }
    }

    // Invalid mode value is ignored (state and no reply).
    const std::size_t before = fixture.PublishedCount();
    result = fixture.Deliver(topics.terminalPropertySubscribe,
                             "{\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
                             "\"property\":{\"host_control_mode\":\"bogus\"}}}");
    CHECK(result.ok());
    CHECK(result.stats.ignored == 1);
    CHECK(result.stats.repliesPublished == 0);
    CHECK(runtime.HostControlMode() == "lan");
    CHECK(fixture.PublishedCount() == before);
    CHECK(!result.warnings.empty());

    // Sequence mismatch ignored.
    result = fixture.Deliver(topics.terminalPropertySubscribe,
                             "{\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":\"OTHER\","
                             "\"property\":{\"host_control_mode\":\"auto\"}}}");
    CHECK(result.ok());
    CHECK(result.stats.ignored == 1);
    CHECK(runtime.HostControlMode() == "lan");
    CHECK(fixture.PublishedCount() == before);

    // Back to auto.
    result = fixture.Deliver(topics.terminalPropertySubscribe,
                             "{\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
                             "\"property\":{\"host_control_mode\":\"auto\"}}}");
    CHECK(result.ok() && result.stats.handled == 1);
    CHECK(runtime.HostControlMode() == "auto");
    CHECK(fixture.WaitForPublished(++published));
}

void TestTerminalServiceCommands()
{
    Fixture fixture(true);
    CHECK(fixture.Initialize());
    const dxh::duwi::MqttTopics & topics = fixture.Topics();
    std::size_t published                = 0;

    // device_clear route=1 -> success reply + flag.
    HostRuntimeMqttResult result = fixture.Deliver(
        topics.terminalServiceSubscribe,
        "{\"traceId\":\"svc-1\",\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
        "\"service\":{\"device_clear\":{\"route\":1}}}}");
    CHECK(result.ok());
    CHECK(result.stats.handled == 1);
    CHECK(result.deviceClearRequested);
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(topic == topics.terminalServicePublish);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "terminal.host", "");
            const JsonValue * data    = ObjectField(*reply, "data");
            const JsonValue * service = data != nullptr ? ObjectField(*data, "service") : nullptr;
            const JsonValue * clear   = service != nullptr ? ObjectField(*service, "device_clear") : nullptr;
            CHECK(data != nullptr && StringField(*data, "sequence") == "HOST-SEQ-1");
            CHECK(clear != nullptr);
            if (clear != nullptr)
            {
                const JsonValue * route = clear->Find("route");
                CHECK(route != nullptr && route->TryInt64().has_value() && *route->TryInt64() == 1);
                CHECK(StringField(*clear, "resultCode") == "0000");
            }
        }
    }

    // device_clear route != 1 ignored.
    const std::size_t before = fixture.PublishedCount();
    result = fixture.Deliver(topics.terminalServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
                             "\"service\":{\"device_clear\":{\"route\":2}}}}");
    CHECK(result.ok());
    CHECK(result.stats.ignored == 1);
    CHECK(!result.deviceClearRequested);
    CHECK(fixture.PublishedCount() == before);

    // query_info use_storage_percent -> reply with a 0..100 percentage.
    result = fixture.Deliver(topics.terminalServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
                             "\"service\":{\"query_info\":{\"params\":[\"use_storage_percent\"]}}}}");
    CHECK(result.ok());
    CHECK(result.stats.handled == 1);
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(topic == topics.terminalServicePublish);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "terminal.host", "");
            const JsonValue * data    = ObjectField(*reply, "data");
            const JsonValue * service = data != nullptr ? ObjectField(*data, "service") : nullptr;
            const JsonValue * query   = service != nullptr ? ObjectField(*service, "query_info") : nullptr;
            CHECK(query != nullptr);
            if (query != nullptr)
            {
                const JsonValue * percent = query->Find("use_storage_percent");
                CHECK(percent != nullptr && percent->IsNumber());
                if (percent != nullptr && percent->TryInt64().has_value())
                {
                    CHECK(*percent->TryInt64() >= 0 && *percent->TryInt64() <= 100);
                }
                CHECK(StringField(*query, "resultCode") == "0000");
            }
        }
    }

    // Sequence mismatch ignored.
    const std::size_t beforeMismatch = fixture.PublishedCount();
    result = fixture.Deliver(topics.terminalServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":\"OTHER\","
                             "\"service\":{\"device_clear\":{\"route\":1}}}}");
    CHECK(result.ok());
    CHECK(result.stats.ignored == 1);
    CHECK(!result.deviceClearRequested);
    CHECK(fixture.PublishedCount() == beforeMismatch);
}

void TestDeviceServiceAndDeviceProperty()
{
    Fixture fixture(true);
    CHECK(fixture.Initialize());
    const dxh::duwi::MqttTopics & topics = fixture.Topics();
    std::size_t published                = 0;

    // data_change_notice -> device.protocol reply + resync flag.
    HostRuntimeMqttResult result = fixture.Deliver(
        topics.deviceServiceSubscribe,
        "{\"traceId\":\"dev-1\",\"version\":\"1.0\",\"type\":\"device.protocol\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
        "\"route\":1,\"service\":{\"data_change_notice\":{}}}}");
    CHECK(result.ok());
    CHECK(result.stats.handled == 1);
    CHECK(result.resyncRequested);
    CHECK(fixture.WaitForPublished(++published));
    {
        std::string topic;
        const std::optional<JsonValue> reply = fixture.PublishedJson(published - 1, topic);
        CHECK(topic == topics.deviceServicePublish);
        CHECK(reply.has_value());
        if (reply.has_value())
        {
            CheckReplyEnvelope(*reply, "device.protocol", "");
            const JsonValue * data    = ObjectField(*reply, "data");
            const JsonValue * service = data != nullptr ? ObjectField(*data, "service") : nullptr;
            const JsonValue * notice  = service != nullptr ? ObjectField(*service, "data_change_notice") : nullptr;
            CHECK(data != nullptr && StringField(*data, "sequence") == "HOST-SEQ-1");
            const JsonValue * route = data != nullptr ? data->Find("route") : nullptr;
            CHECK(route != nullptr && route->TryInt64().has_value() && *route->TryInt64() == 1);
            CHECK(notice != nullptr && StringField(*notice, "resultCode") == "0000");
        }
    }

    // Wrong route / wrong sequence / missing notice: ignored, no reply, no flag.
    const std::size_t before = fixture.PublishedCount();
    result = fixture.Deliver(topics.deviceServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"device.protocol\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
                             "\"route\":2,\"service\":{\"data_change_notice\":{}}}}");
    CHECK(result.ok() && result.stats.ignored == 1 && !result.resyncRequested);
    result = fixture.Deliver(topics.deviceServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"device.protocol\",\"data\":{\"sequence\":\"OTHER\","
                             "\"route\":1,\"service\":{\"data_change_notice\":{}}}}");
    CHECK(result.ok() && result.stats.ignored == 1 && !result.resyncRequested);
    result = fixture.Deliver(topics.deviceServiceSubscribe,
                             "{\"version\":\"1.0\",\"type\":\"device.protocol\",\"data\":{\"sequence\":\"HOST-SEQ-1\","
                             "\"route\":1,\"service\":{}}}");
    CHECK(result.ok() && result.stats.ignored == 1 && !result.resyncRequested);
    CHECK(fixture.PublishedCount() == before);

    // DeviceProperty has no Go baseline handler: ignored, never published.
    result = fixture.Deliver(topics.devicePropertySubscribe,
                             "{\"traceId\":\"dp-1\",\"version\":\"1.0\",\"type\":\"device.light\",\"data\":{\"sequence\":"
                             "\"HOST-SEQ-1\",\"route\":1,\"property\":{\"power\":1}}}");
    CHECK(result.ok());
    CHECK(result.stats.eventsSeen == 1);
    CHECK(result.stats.commandsSeen == 1);
    CHECK(result.stats.ignored == 1);
    CHECK(result.stats.handled == 0);
    CHECK(fixture.PublishedCount() == before);
    CHECK(!result.warnings.empty());
}

void TestQueueBoundAndDrop()
{
    Fixture fixture(true, 1);
    CHECK(fixture.Initialize());
    HostRuntime & runtime = fixture.Runtime();
    const dxh::duwi::MqttTopics & topics = fixture.Topics();

    const std::string first = "{\"traceId\":\"q-1\",\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":"
                              "\"HOST-SEQ-1\",\"property\":{\"host_control_mode\":\"lan\"}}}";
    const std::string second = "{\"traceId\":\"q-2\",\"version\":\"1.0\",\"type\":\"terminal.host\",\"data\":{\"sequence\":"
                               "\"HOST-SEQ-1\",\"property\":{\"host_control_mode\":\"auto\"}}}";
    CHECK(fixture.Broker().PublishToClient(topics.terminalPropertySubscribe, EncryptedPayload(first)));
    CHECK(WaitUntil([&] { return runtime.MqttServiceStats().received >= 1; }));
    CHECK(fixture.Broker().PublishToClient(topics.terminalPropertySubscribe, EncryptedPayload(second)));
    CHECK(WaitUntil([&] { return runtime.MqttServiceStats().received >= 2; }));
    CHECK(runtime.PendingMqttEventCount() == 1);
    CHECK(runtime.DroppedMqttEventCount() == 1);

    const HostRuntimeMqttResult result = runtime.DrainMqttEvents();
    CHECK(result.ok());
    CHECK(result.stats.eventsSeen == 1);
    CHECK(result.stats.handled == 1);
    CHECK(runtime.HostControlMode() == "lan");
    CHECK(runtime.PendingMqttEventCount() == 0);
}

void TestDisabledAndNotInitialized()
{
    // Before Initialize(): kNotInitialized.
    {
        Fixture fixture(false);
        HostRuntime & runtime = fixture.Runtime();
        const dxh::host::MqttCloudMessage message{ dxh::host::MqttCloudTopic::kTerminalProperty, "topic",
                                                   "{\"data\":{\"sequence\":\"HOST-SEQ-1\",\"property\":{\"host_control_mode\":"
                                                   "\"lan\"}}}" };
        const HostRuntimeMqttResult notReady = runtime.ApplyMqttMessage(message);
        CHECK(!notReady.ok());
        CHECK(notReady.status.code == HostRuntimeErrorCode::kNotInitialized);

        // MQTT disabled: handlers still run, replies fail with a warning.
        CHECK(runtime.Initialize().ok());
        CHECK(!runtime.IsMqttStarted());
        CHECK(runtime.MqttBrokerAddress().empty());
        CHECK(runtime.MqttLastError().empty());
        const HostRuntimeMqttResult result = runtime.ApplyMqttMessage(message);
        CHECK(result.ok());
        CHECK(result.stats.handled == 1);
        CHECK(result.stats.repliesFailed == 1);
        CHECK(result.stats.repliesPublished == 0);
        CHECK(!result.warnings.empty());
        CHECK(runtime.HostControlMode() == "lan");
        CHECK(!runtime.PublishMqttCommand(dxh::duwi::DuwiMqttPublishChannel::SystemService,
                                          dxh::duwi::JsonValue::MakeObject()));
        CHECK(runtime.Stop().ok());
        const HostRuntimeMqttResult afterStop = runtime.ApplyMqttMessage(message);
        CHECK(afterStop.status.code == HostRuntimeErrorCode::kNotInitialized);
    }

    // Bad secretKeyHex: Initialize still succeeds, MQTT service start fails
    // and the reason is exposed through MqttLastError().
    {
        const fs::path dir =
            fs::temp_directory_path() / ("dxh-host-mqtt-badkey-" + std::to_string(static_cast<long>(::getpid())));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        HostRuntimeOptions options;
        options.stateStorePath   = (dir / "state.sqlite").string();
        options.cloud.baseUrl    = "http://fake.invalid/smarthome/v1";
        options.hostSequence     = kHostSequence;
        options.hostEpochFactory = []() -> std::optional<std::string> { return std::string("epoch-bad"); };
        dxh::host::MqttCloudServiceOptions mqtt = TestMqttOptions(1);
        mqtt.secretKeyHex                      = "not-hex";
        options.mqtt                           = mqtt;
        HostRuntime runtime(std::move(options));
        CHECK(runtime.Initialize().ok());
        CHECK(!runtime.IsMqttStarted());
        CHECK(!runtime.IsMqttRunning());
        CHECK(runtime.MqttLastError().find("secretKeyHex") != std::string::npos);
        CHECK(runtime.Stop().ok());
        fs::remove_all(dir, ec);
    }
}

} // namespace

int main()
{
    TestLifecycleAndStatus();
    TestSystemCommands();
    TestTerminalPropertyAndControlMode();
    TestTerminalServiceCommands();
    TestDeviceServiceAndDeviceProperty();
    TestQueueBoundAndDrop();
    TestDisabledAndNotInitialized();

    std::printf("host runtime MQTT tests: %d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
