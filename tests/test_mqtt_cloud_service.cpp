/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for src/host/MqttCloudService.h/.cpp (the Go
 * dxh.homekit.core cloud service + subscribe/publish handler port):
 *   - broker URL normalization ("mqtt://host:port" -> bare host + port)
 *   - DUWI AES payload encrypt/decrypt
 *   - MakeMqttCloudServiceOptions() from HostConfig + AppConfig
 *   - loopback fake MQTT broker end to end: DUWI credential connect, five
 *     auto-subscriptions, decrypted inbound messages, decrypt/empty/unknown
 *     topic drops, encrypted outbound publish, reconnect + resubscribe,
 *     failed-SUBACK health-check resubscribe (Tick)
 *
 * Needs OpenSSL libcrypto and pthread.  Every key and credential below is a
 * fake test value; only 127.0.0.1 loopback sockets are used.
 *
 * Build (repository root):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -I tests \
 *       tests/test_mqtt_cloud_service.cpp src/host/MqttCloudService.cpp \
 *       src/duwi/MqttClient.cpp src/duwi/MqttCodec.cpp src/duwi/Mqtt.cpp \
 *       src/duwi/Crypto.cpp src/duwi/JsonValue.cpp src/platform/Log.cpp \
 *       src/platform/AppConfig.cpp src/platform/HostConfig.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/openssl/lib -lcrypto -pthread \
 *       -o out/tests/dxh-mqtt-cloud-service-tests
 *   out/tests/dxh-mqtt-cloud-service-tests
 *
 * This suite is wired into tests/run_host_tests.sh.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "FakeMqttBroker.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"
#include "host/MqttCloudService.h"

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

using dxh::host::DecryptMqttPayload;
using dxh::host::EncryptMqttPayload;
using dxh::host::MakeMqttCloudServiceOptions;
using dxh::host::MqttCloudMessage;
using dxh::host::MqttCloudService;
using dxh::host::MqttCloudServiceOptions;
using dxh::host::MqttCloudServiceStats;
using dxh::host::MqttCloudTopic;
using dxh::host::NormalizeMqttBroker;

constexpr char kFakeSecretKeyHex[] = "00112233445566778899aabbccddeeff"; // 16-byte AES-128 key in hex
constexpr char kOtherSecretKeyHex[] = "ffeeddccbbaa99887766554433221100";

std::string EncryptedPayload(std::string_view plaintext)
{
    std::string ciphertext;
    std::string error;
    CHECK(EncryptMqttPayload(kFakeSecretKeyHex, plaintext, ciphertext, &error));
    return ciphertext;
}

template <typename Predicate>
bool WaitUntil(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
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

MqttCloudServiceOptions TestServiceOptions(std::uint16_t port)
{
    MqttCloudServiceOptions options;
    options.host                    = "127.0.0.1";
    options.port                    = port;
    options.hostSequence            = "SEQ123";
    options.secretKeyHex            = kFakeSecretKeyHex;
    options.productModel            = "test-model";
    options.reconnectMinDelay       = std::chrono::milliseconds(50);
    options.reconnectMaxDelay       = std::chrono::milliseconds(100);
    options.subscribeRetryInterval  = std::chrono::milliseconds(50);
    return options;
}

void TestNormalizeMqttBroker()
{
    std::string host;
    std::uint16_t port = 0;
    std::string error;

    CHECK(NormalizeMqttBroker("mqtt://8.140.128.174", 1883, host, port, &error));
    CHECK(host == "8.140.128.174");
    CHECK(port == 1883);

    CHECK(NormalizeMqttBroker("tcp://broker.example:1884", 1883, host, port, &error));
    CHECK(host == "broker.example");
    CHECK(port == 1884);

    CHECK(NormalizeMqttBroker("  MQTT://Broker.Example/path  ", 1883, host, port, &error));
    CHECK(host == "Broker.Example");
    CHECK(port == 1883);

    CHECK(NormalizeMqttBroker("127.0.0.1:1885", 1883, host, port, &error));
    CHECK(host == "127.0.0.1");
    CHECK(port == 1885);

    CHECK(NormalizeMqttBroker("[::1]:1886", 1883, host, port, &error));
    CHECK(host == "::1");
    CHECK(port == 1886);

    CHECK(!NormalizeMqttBroker("", 1883, host, port, &error));
    CHECK(!error.empty());
    CHECK(!NormalizeMqttBroker("127.0.0.1", 0, host, port, &error));
    CHECK(!NormalizeMqttBroker("127.0.0.1", 70000, host, port, &error));
    CHECK(!NormalizeMqttBroker("mqtts://broker.example", 8883, host, port, &error));
    CHECK(error.find("scheme") != std::string::npos);
    CHECK(!NormalizeMqttBroker("ssl://broker.example", 8883, host, port, &error));
    CHECK(!NormalizeMqttBroker("broker.example:abc", 1883, host, port, &error));
    CHECK(!NormalizeMqttBroker("a:b:c", 1883, host, port, &error));
    CHECK(!NormalizeMqttBroker("mqtt://", 1883, host, port, &error));
}

void TestPayloadCrypto()
{
    const std::string plaintext = "{\"type\":\"sys.op\",\"data\":{\"x\":1}}";
    std::string ciphertext;
    std::string error;
    CHECK(EncryptMqttPayload(kFakeSecretKeyHex, plaintext, ciphertext, &error));
    CHECK(!ciphertext.empty());
    CHECK(ciphertext != plaintext);

    std::string decrypted;
    CHECK(DecryptMqttPayload(kFakeSecretKeyHex, ciphertext, decrypted, &error));
    CHECK(decrypted == plaintext);

    std::string wrongKeyPlain;
    CHECK(!DecryptMqttPayload(kOtherSecretKeyHex, ciphertext, wrongKeyPlain, &error));
    CHECK(!error.empty());

    std::string out;
    CHECK(!EncryptMqttPayload(kFakeSecretKeyHex, "", out, &error));
    CHECK(!DecryptMqttPayload(kFakeSecretKeyHex, "", out, &error));
    CHECK(!EncryptMqttPayload("not-hex", plaintext, out, &error));
}

void TestMakeOptions()
{
    dxh::platform::HostConfig host;
    host.hostSequence = "HOSTSEQ01";
    host.secretKey    = kFakeSecretKeyHex;
    host.productModel = "duwi.host";

    dxh::platform::AppConfig app;
    dxh::platform::DuwiMqttBrokerConfig broker;
    broker.host   = "mqtt://10.0.0.5";
    broker.port   = 1883;
    app.duwiMqttBrokerConfig = broker;

    std::string error;
    const std::optional<MqttCloudServiceOptions> options = MakeMqttCloudServiceOptions(host, app, &error);
    CHECK(options.has_value());
    if (options.has_value())
    {
        CHECK(options->host == "10.0.0.5");
        CHECK(options->port == 1883);
        CHECK(options->hostSequence == "HOSTSEQ01");
        CHECK(options->secretKeyHex == kFakeSecretKeyHex);
        CHECK(options->productModel == "duwi.host");
        CHECK(options->autoReconnect);
        CHECK(options->reconnectMinDelay == std::chrono::milliseconds(5000));
        CHECK(options->reconnectMaxDelay == std::chrono::milliseconds(60000));
        CHECK(options->subscribeRetryInterval == std::chrono::milliseconds(10000));
    }

    dxh::platform::AppConfig missing;
    CHECK(!MakeMqttCloudServiceOptions(host, missing, &error).has_value());
    CHECK(!error.empty());

    dxh::platform::AppConfig badScheme = app;
    badScheme.duwiMqttBrokerConfig->host = "mqtts://10.0.0.5";
    CHECK(!MakeMqttCloudServiceOptions(host, badScheme, &error).has_value());

    dxh::platform::HostConfig noSequence = host;
    noSequence.hostSequence.clear();
    CHECK(!MakeMqttCloudServiceOptions(noSequence, app, &error).has_value());

    dxh::platform::HostConfig noModel = host;
    noModel.productModel.clear();
    CHECK(!MakeMqttCloudServiceOptions(noModel, app, &error).has_value());
}

void TestConnectSubscribeInboundOutboundAndReconnect()
{
    dxh::testutil::FakeMqttBroker broker;
    CHECK(broker.Start());
    if (broker.Port() == 0)
    {
        return;
    }

    MqttCloudServiceOptions options = TestServiceOptions(broker.Port());
    std::mutex mutex;
    std::vector<MqttCloudMessage> messages;
    options.onMessage = [&mutex, &messages](const MqttCloudMessage & message) {
        std::lock_guard<std::mutex> lock(mutex);
        messages.push_back(message);
    };
    MqttCloudService service(options);
    CHECK(service.Start());
    CHECK(service.IsRunning());

    // DUWI credential connect: username duwi_host_0_<seq>, password present,
    // clientId duwi_host_<seq>_<millis>.
    CHECK(broker.WaitForConnects(1));
    const std::vector<dxh::testutil::FakeMqttConnect> connects = broker.Connects();
    CHECK(!connects.empty());
    if (!connects.empty())
    {
        CHECK(connects[0].username == "duwi_host_0_SEQ123");
        CHECK(connects[0].hasUsername);
        CHECK(connects[0].hasPassword);
        CHECK(!connects[0].password.empty());
        CHECK(connects[0].clientId.rfind("duwi_host_SEQ123_", 0) == 0);
    }

    // Five auto-subscriptions (Go subscribe order) and IsSubscribed().
    CHECK(broker.WaitForSubscriptionTopics(5));
    CHECK(WaitUntil([&] { return service.IsSubscribed(); }));
    CHECK(service.IsConnected());
    const dxh::duwi::MqttTopics & topics = service.Topics();
    CHECK(topics.systemServiceSubscribe == "sys/test-model/SEQ123/general/service/send");

    // Inbound encrypted SystemService message.
    const std::string systemPlain = "{\"traceId\":\"t-1\",\"version\":\"1.0\",\"type\":\"sys.op\",\"data\":{}}";
    CHECK(broker.PublishToClient(topics.systemServiceSubscribe, EncryptedPayload(systemPlain)));
    CHECK(WaitUntil([&] {
        std::lock_guard<std::mutex> lock(mutex);
        return messages.size() == 1;
    }));
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(messages.size() == 1);
        if (messages.size() == 1)
        {
            CHECK(messages[0].topic == MqttCloudTopic::kSystemService);
            CHECK(messages[0].plaintext == systemPlain);
            CHECK(messages[0].topicName == topics.systemServiceSubscribe);
        }
    }

    // Terminal property inbound maps to its own enum value.
    const std::string propertyPlain = "{\"data\":{\"sequence\":\"SEQ123\"}}";
    CHECK(broker.PublishToClient(topics.terminalPropertySubscribe, EncryptedPayload(propertyPlain)));
    CHECK(WaitUntil([&] {
        std::lock_guard<std::mutex> lock(mutex);
        return messages.size() == 2;
    }));
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(messages.size() == 2 && messages[1].topic == MqttCloudTopic::kTerminalProperty);
    }

    // Drops: decrypt failure, empty payload, unexpected topic.
    CHECK(broker.PublishToClient(topics.deviceServiceSubscribe, std::string("\x01\x02\x03\x04", 4)));
    CHECK(WaitUntil([&] { return service.Stats().decryptFailures == 1; }));
    CHECK(messages.size() == 2);

    CHECK(broker.PublishToClient(topics.deviceServiceSubscribe, std::string_view()));
    CHECK(WaitUntil([&] { return service.Stats().emptyPayloads == 1; }));
    // Empty MQTT PUBLISH is still a packet on a subscribed topic; broker sends
    // an empty payload with QoS 0.

    CHECK(broker.PublishToClient("unknown/topic", EncryptedPayload(systemPlain)));
    CHECK(WaitUntil([&] { return service.Stats().unknownTopics == 1; }));
    CHECK(messages.size() == 2);

    const MqttCloudServiceStats statsBefore = service.Stats();
    CHECK(statsBefore.received == 5);
    CHECK(statsBefore.decrypted == 2);
    CHECK(statsBefore.decryptFailures == 1);
    CHECK(statsBefore.emptyPayloads == 1);
    CHECK(statsBefore.unknownTopics == 1);

    // Outbound encrypted publish on the SystemService channel.
    dxh::duwi::JsonValue command = dxh::duwi::JsonValue::MakeObject();
    command.Set("traceId", std::string("reply-1"));
    command.Set("version", std::string("1.0"));
    command.Set("type", std::string("sys.reply"));
    command.Set("data", dxh::duwi::JsonValue::MakeObject());
    CHECK(service.PublishCommand(dxh::duwi::DuwiMqttPublishChannel::SystemService, command));
    CHECK(broker.WaitForPublished(1));
    const std::vector<dxh::testutil::FakeMqttPublish> published = broker.Publishes();
    CHECK(!published.empty());
    if (!published.empty())
    {
        CHECK(published[0].topic == topics.systemServicePublish);
        std::string plaintext;
        std::string error;
        CHECK(DecryptMqttPayload(kFakeSecretKeyHex, published[0].payload, plaintext, &error));
        CHECK(plaintext == command.Serialize());
    }

    // Broker drop -> MqttClient auto reconnect -> onConnected -> five
    // SUBSCRIBE packets again -> IsSubscribed() true again.
    CHECK(broker.DropConnection());
    CHECK(broker.WaitForConnects(2));
    CHECK(broker.WaitForSubscriptionTopics(10));
    CHECK(WaitUntil([&] { return service.IsConnected() && service.IsSubscribed(); }));

    service.Stop();
    CHECK(!service.IsRunning());
    CHECK(!service.IsConnected());
    CHECK(!service.IsSubscribed());
    CHECK(!service.PublishCommand(dxh::duwi::DuwiMqttPublishChannel::SystemService, command));
}

void TestFailedSubAckTickResubscribes()
{
    dxh::testutil::FakeMqttBroker broker;
    CHECK(broker.Start());
    if (broker.Port() == 0)
    {
        return;
    }

    MqttCloudService probe(TestServiceOptions(broker.Port()));
    const dxh::duwi::MqttTopics topics = probe.Topics();
    broker.SetFailSubscribeTopics({ topics.terminalServiceSubscribe });

    MqttCloudServiceOptions options = TestServiceOptions(broker.Port());
    MqttCloudService service(options);
    CHECK(service.Start());
    CHECK(broker.WaitForSubscribeAcks(5));
    CHECK(WaitUntil([&] { return service.IsConnected(); }));
    CHECK(WaitUntil([&] { return service.Stats().subscribeFailures == 1; }));
    CHECK(!service.IsSubscribed());

    // Clear the broker failure and let Tick() re-send the five SUBSCRIBEs.
    broker.SetFailSubscribeTopics({});
    CHECK(WaitUntil([&] {
        service.Tick();
        return service.IsSubscribed();
    }));
    CHECK(service.Stats().resubscribeAttempts >= 1);
    CHECK(WaitUntil([&] { return broker.SubscribeTopics().size() >= 10; }));

    service.Stop();
}

void TestStartRejectsBadOptions()
{
    MqttCloudServiceOptions options = TestServiceOptions(1883);
    options.host.clear();
    MqttCloudService missingHost(options);
    CHECK(!missingHost.Start());
    CHECK(!missingHost.IsRunning());
    CHECK(!missingHost.LastError().empty());

    MqttCloudServiceOptions badKey = TestServiceOptions(1883);
    badKey.secretKeyHex            = "not-hex";
    MqttCloudService badKeyService(badKey);
    CHECK(!badKeyService.Start());
    CHECK(badKeyService.LastError().find("secretKeyHex") != std::string::npos);
}

} // namespace

int main()
{
    TestNormalizeMqttBroker();
    TestPayloadCrypto();
    TestMakeOptions();
    TestConnectSubscribeInboundOutboundAndReconnect();
    TestFailedSubAckTickResubscribes();
    TestStartRejectsBadOptions();

    std::printf("mqtt cloud service tests: %d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
