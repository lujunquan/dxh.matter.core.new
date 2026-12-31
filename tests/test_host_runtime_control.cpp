/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for HostRuntime phase 6: binding-table persistence,
 * host_control_mode load/save, network-health monitor, control-mode routing
 * gates, host entity reset (terminal_unbind/terminal_clear + the
 * ClearHostEntities API) and LAN UDP
 * command routing (auto + offline, lan mode).
 *
 * All keys/IDs are fake test values; the only network use is a loopback UDP
 * socket pair for the LAN command test.  Needs OpenSSL + sqlite3 + pthread.
 *
 * Build (repository root):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src ... (see
 *   tests/run_host_tests.sh step 31 for the full source list)
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "duwi/Crypto.h"
#include "duwi/JsonValue.h"
#include "duwi/UdpPackage.h"
#include "host/HostRuntime.h"
#include "host/LanUdpService.h"
#include "host/MqttCloudService.h"
#include "host/RpsClient.h"
#include "host/StateStore.h"
#include "model/EntityTypes.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"
#include "TestSupport.h"

namespace {




namespace fs = std::filesystem;

using dxh::duwi::JsonValue;
using dxh::host::HostRuntime;
using dxh::host::HostRuntimeErrorCode;
using dxh::host::HostRuntimeMqttResult;
using dxh::host::HostRuntimeOptions;
using dxh::host::LanUdpEvent;
using dxh::host::LanUdpServiceOptions;
using dxh::host::MqttCloudMessage;
using dxh::host::MqttCloudTopic;
using dxh::host::RpsEvent;
using dxh::host::RpsEventType;
using dxh::host::StateStore;
using dxh::host::StateStoreErrorCode;
using dxh::host::StoredBinding;
using dxh::model::EntityKind;
using dxh::model::EntityRecord;
using dxh::model::ProfileId;
using dxh::model::StableUid;

constexpr char kHostSequence[] = "HOST-SEQ-1";
constexpr char kLanSecretKey[] = "00112233445566778899aabbccddeeff";

std::atomic<int> gTempCounter{ 0 };

class TempDir
{
public:
    TempDir()
    {
        const int id = gTempCounter.fetch_add(1);
        mPath        = fs::temp_directory_path() /
            ("dxh-control-test-" + std::to_string(static_cast<long>(::getpid())) + "-" + std::to_string(id));
        std::error_code ec;
        fs::remove_all(mPath, ec);
        fs::create_directories(mPath, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(mPath, ec);
    }
    TempDir(const TempDir &)             = delete;
    TempDir & operator=(const TempDir &) = delete;
    const fs::path & Path() const { return mPath; }
    std::string DbPath() const { return (mPath / "state.sqlite").string(); }

private:
    fs::path mPath;
};

StableUid Uid(uint8_t value)
{
    StableUid uid{};
    uid[15] = value;
    return uid;
}

EntityRecord MinimalDevice(uint8_t number, const std::string & hostSequence = kHostSequence)
{
    EntityRecord record;
    record.stableUid                  = Uid(number);
    record.kind                       = EntityKind::kDevice;
    record.sourceKey.kind             = EntityKind::kDevice;
    record.sourceKey.houseNo          = "house-1";
    record.sourceKey.terminalSequence = "TERM-1";
    record.sourceKey.routeNum         = 1;
    record.sourceKey.objectNo         = "dev-" + std::to_string(number);
    record.name                       = "Lamp " + std::to_string(number);
    record.profile                    = ProfileId::kOnOffLight;
    record.state.onOff                = true;
    record.sourceTypeNo               = "1-001";
    record.hostSequence               = hostSequence;
    return record;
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
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

/// Fake cloud transport answering hostlogin / deviceInfos / deviceGroupInfos.
HostRuntimeOptions BaseOptions(const std::string & dbPath, bool networkNormal)
{
    HostRuntimeOptions options;
    options.stateStorePath   = dbPath;
    options.cloud.baseUrl    = "http://fake.invalid/smarthome/v1";
    options.cloud.appKey     = "APP-KEY";
    options.cloud.appSecret  = "APP-SECRET";
    options.cloud.hostSequence = kHostSequence;
    options.cloud.hostSecretKey = "HOST-SECRET";
    options.cloud.nowMillis  = []() -> std::int64_t { return 1700000000000LL; };
    options.cloud.randomCode = []() { return std::string("Random12"); };
    options.cloud.transport  = [](const dxh::duwi::HttpRequest & request) {
        dxh::duwi::HttpResult result;
        result.response.statusCode   = 200;
        result.response.reasonPhrase = "OK";
        if (request.url.find("/account/hostlogin") != std::string::npos)
        {
            result.response.body =
                "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"accessToken\":\"ACCESS-TOKEN-1\","
                "\"accessTokenExpireTime\":\"2999-12-31 23:59:59\",\"refreshToken\":\"REFRESH-TOKEN-1\","
                "\"refreshTokenExpireTime\":\"2999-12-31 23:59:59\",\"houseNo\":\"HOUSE-1\","
                "\"lanSecretKey\":\"00112233445566778899aabbccddeeff\"}}";
        }
        else if (request.url.find("/homeAssistant/deviceInfos") != std::string::npos)
        {
            result.response.body = "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"devices\":[]}}";
        }
        else if (request.url.find("/homeAssistant/deviceGroupInfos") != std::string::npos)
        {
            result.response.body = "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"deviceGroups\":[]}}";
        }
        else
        {
            result.response.body = "{\"code\":\"10000\",\"message\":\"success\",\"data\":true}";
        }
        return result;
    };
    options.hostSequence     = kHostSequence;
    options.shortCode        = "SC-1";
    options.hostVersion      = "1.2.3";
    options.networkNormal    = networkNormal;
    options.hostEpochFactory = []() -> std::optional<std::string> { return std::string("epoch-1"); };
    options.stableUidFactory = []() -> std::optional<StableUid> { return Uid(200); };
    return options;
}

StoredBinding MakeBinding(const std::string & mode, const std::string & lanKey = kLanSecretKey)
{
    StoredBinding binding;
    binding.hostSequence    = kHostSequence;
    binding.shortCode       = "SC-1";
    binding.houseNo         = "HOUSE-1";
    binding.lanSecretKey    = lanKey;
    binding.hostControlMode = mode;
    binding.createTime      = "2026-01-01 00:00:00";
    binding.updateTime      = "2026-01-01 00:00:00";
    return binding;
}

void TestBindingPersistOnLoginAndControlModeReload()
{
    TempDir dir;
    {
        HostRuntime runtime(BaseOptions(dir.DbPath(), true));
        CHECK(runtime.Initialize().ok());
        const dxh::host::HostRuntimeSyncResult sync = runtime.SynchronizeOnce();
        CHECK(sync.ok());

        // Login persisted the binding row (hostSequence/shortCode/houseNo/
        // lanSecretKey/control mode).
        CHECK(runtime.ApplyMqttMessage(MqttCloudMessage{ MqttCloudTopic::kTerminalProperty, "t",
                                                         "{\"data\":{\"sequence\":\"HOST-SEQ-1\",\"property\":"
                                                         "{\"host_control_mode\":\"lan\"}}}" })
                  .ok());
        CHECK(runtime.HostControlMode() == "lan");
        CHECK(runtime.Stop().ok());
    }
    {
        StateStore store;
        CHECK(store.Open(dir.DbPath()).ok());
        std::optional<StoredBinding> binding;
        CHECK(store.LoadBinding(kHostSequence, binding).ok());
        CHECK(binding.has_value());
        if (binding.has_value())
        {
            CHECK(binding->shortCode == "SC-1");
            CHECK(binding->houseNo == "HOUSE-1");
            CHECK(binding->lanSecretKey == kLanSecretKey);
            CHECK(binding->hostControlMode == "lan");
            CHECK(!binding->createTime.empty());
            CHECK(!binding->updateTime.empty());
        }
        CHECK(store.Close().ok());
    }
    {
        // A new runtime loads the persisted control mode at Initialize().
        HostRuntime runtime(BaseOptions(dir.DbPath(), false));
        CHECK(runtime.Initialize().ok());
        CHECK(runtime.HostControlMode() == "lan");
        CHECK(runtime.HostVersion() == "1.2.3");
        CHECK(runtime.IsNetworkNormal() == false);
        CHECK(runtime.Stop().ok());
    }
}

void TestClearHostEntitiesAndMqttFlags()
{
    TempDir dir;
    {
        StateStore store;
        CHECK(store.Open(dir.DbPath()).ok());
        CHECK(store.SaveEntity(MinimalDevice(1)).ok());
        CHECK(store.SaveBinding(MakeBinding("lan")).ok());
        CHECK(store.Close().ok());
    }
    {
        HostRuntime runtime(BaseOptions(dir.DbPath(), true));
        CHECK(runtime.Initialize().ok());
        CHECK(runtime.HostControlMode() == "lan");
        const dxh::host::CatalogSnapshot before = runtime.Snapshot();
        CHECK(before.records.size() == 1);

        // A device that was already published: ClearHostEntities must remove
        // the endpoint_publication row together with the entity; the later
        // Matter endpoint retirement then sees kNotFound (stale, no tombstone
        // to write).
        const StableUid publishedUid = Uid(1);
        dxh::host::StoredEndpointPublication publication;
        publication.stableUid            = publishedUid;
        publication.endpointId           = 42;
        publication.uniqueId             = dxh::model::ToUniqueId(publishedUid);
        publication.profile              = ProfileId::kOnOffLight;
        publication.profileRevision      = 1;
        publication.configurationVersion = 1;
        publication.active               = true;
        CHECK(runtime.SaveEndpointPublication(publication).ok());
        std::vector<dxh::host::StoredEndpointPublication> publications;
        CHECK(runtime.LoadEndpointPublications(publications).ok());
        CHECK(publications.size() == 1);

        // device_clear (route=1) only sets the action flag.  HostBridge
        // consumes it as a Matter-controller unbind (fabric reset only; the
        // synced host entities/endpoints are KEPT - that side needs the SDK
        // and is not host-testable here).  ClearHostEntities(false) is then
        // exercised directly as the HostRuntime API: entities cleared,
        // binding/control mode kept.
        const HostRuntimeMqttResult clearResult = runtime.ApplyMqttMessage(MqttCloudMessage{
            MqttCloudTopic::kTerminalService, "t",
            "{\"data\":{\"sequence\":\"HOST-SEQ-1\",\"service\":{\"device_clear\":{\"route\":1}}}}" });
        CHECK(clearResult.ok());
        CHECK(clearResult.deviceClearRequested);
        CHECK(runtime.ClearHostEntities(false).ok());
        CHECK(runtime.LoadEndpointPublications(publications).ok());
        CHECK(publications.empty());
        CHECK(runtime.SetEndpointPublicationActive(publishedUid, false).code == StateStoreErrorCode::kNotFound);
        const dxh::host::CatalogSnapshot afterClear = runtime.Snapshot();
        CHECK(afterClear.records.empty());
        CHECK(afterClear.revision > before.revision);
        CHECK(runtime.HostControlMode() == "lan");
        CHECK(runtime.Snapshot().records.empty());

        // terminal_clear: binding is deleted and control mode resets to auto.
        const HostRuntimeMqttResult unbindResult = runtime.ApplyMqttMessage(MqttCloudMessage{
            MqttCloudTopic::kSystemService, "t",
            "{\"data\":{\"terminal_clear\":{\"sequence\":\"HOST-SEQ-1\"}}}" });
        CHECK(unbindResult.ok());
        CHECK(unbindResult.terminalUnbindRequested);
        CHECK(runtime.ClearHostEntities(true).ok());
        CHECK(runtime.HostControlMode() == "auto");
        CHECK(runtime.Snapshot().records.empty());
        CHECK(runtime.Stop().ok());
    }
    {
        StateStore store;
        CHECK(store.Open(dir.DbPath()).ok());
        uint64_t count = 99;
        CHECK(store.CountEntities(count).ok());
        CHECK(count == 0);
        std::optional<StoredBinding> binding;
        CHECK(store.LoadBinding(kHostSequence, binding).code == StateStoreErrorCode::kNotFound);
        CHECK(store.Close().ok());
    }
}

void TestNetworkMonitor()
{
    TempDir dir;
    std::atomic<bool> probe{ true };
    HostRuntimeOptions options = BaseOptions(dir.DbPath(), false);
    options.networkProbe                  = [&probe]() { return probe.load(); };
    options.networkProbeNormalInterval    = std::chrono::milliseconds(10);
    options.networkProbeAbnormalInterval  = std::chrono::milliseconds(10);
    HostRuntime runtime(std::move(options));
    CHECK(runtime.Initialize().ok());
    CHECK(WaitUntil([&] { return runtime.IsNetworkNormal(); }));
    probe.store(false);
    CHECK(WaitUntil([&] { return !runtime.IsNetworkNormal(); }));
    runtime.SetNetworkNormal(true);
    CHECK(runtime.IsNetworkNormal());
    CHECK(runtime.Stop().ok());
}

void TestControlModeRoutingGates()
{
    TempDir dir;
    {
        StateStore store;
        CHECK(store.Open(dir.DbPath()).ok());
        CHECK(store.SaveEntity(MinimalDevice(2)).ok());
        CHECK(store.SaveBinding(MakeBinding("lan")).ok());
        CHECK(store.Close().ok());
    }
    HostRuntime runtime(BaseOptions(dir.DbPath(), true));
    CHECK(runtime.Initialize().ok());
    CHECK(runtime.HostControlMode() == "lan");

    // RPS is bound first (lifecycle events are not gated).
    RpsEvent bound;
    bound.type = RpsEventType::kBound;
    CHECK(runtime.ApplyRpsEvent(bound).ok());

    RpsEvent value;
    value.type = RpsEventType::kDeviceValue;
    value.code = std::string("success");
    std::string msgError;
    value.msg = JsonValue::Parse("[{\"deviceNo\":\"dev-2\",\"switch\":\"off\"}]", &msgError);
    CHECK(value.msg.has_value());

    // lan mode: RPS data pushes are ignored.
    dxh::host::HostRuntimeRpsResult rps = runtime.ApplyRpsEvent(value);
    CHECK(rps.ok());
    CHECK(rps.stats.skippedByControlMode == 1);
    CHECK(rps.stats.applied == 0);
    CHECK(!rps.warnings.empty());

    // Back to auto with network normal: RPS applies.
    CHECK(runtime.ApplyMqttMessage(MqttCloudMessage{ MqttCloudTopic::kTerminalProperty, "t",
                                                     "{\"data\":{\"sequence\":\"HOST-SEQ-1\",\"property\":"
                                                     "{\"host_control_mode\":\"auto\"}}}" })
              .ok());
    CHECK(runtime.HostControlMode() == "auto");
    rps = runtime.ApplyRpsEvent(value);
    CHECK(rps.ok());
    CHECK(rps.stats.skippedByControlMode == 0);
    CHECK(rps.stats.applied == 1);

    // LAN events are ignored in auto + network normal.
    LanUdpEvent lanEvent;
    lanEvent.deviceId      = "PEER-HOST";
    lanEvent.sourceAddress = "127.0.0.1";
    lanEvent.msgType       = 1;
    lanEvent.payload       = dxh::duwi::Bytes{ 1, 2, 3 };
    dxh::host::HostRuntimeLanResult lan = runtime.ApplyLanEvent(lanEvent);
    CHECK(lan.ok());
    CHECK(lan.stats.skippedByControlMode == 1);
    CHECK(lan.stats.skippedEvents == 1);

    // Network abnormal -> LAN accepted far enough to reach the JSON gate.
    runtime.SetNetworkNormal(false);
    lan = runtime.ApplyLanEvent(lanEvent);
    CHECK(lan.ok());
    CHECK(lan.stats.skippedByControlMode == 0);
    CHECK(lan.stats.skippedEvents == 1); // no parsed JSON

    // lan mode also accepts (does not control-mode skip) LAN events.
    runtime.SetNetworkNormal(true);
    CHECK(runtime.ApplyMqttMessage(MqttCloudMessage{ MqttCloudTopic::kTerminalProperty, "t",
                                                     "{\"data\":{\"sequence\":\"HOST-SEQ-1\",\"property\":"
                                                     "{\"host_control_mode\":\"lan\"}}}" })
              .ok());
    lan = runtime.ApplyLanEvent(lanEvent);
    CHECK(lan.ok());
    CHECK(lan.stats.skippedByControlMode == 0);
    CHECK(runtime.Stop().ok());
}

bool BindLoopbackPeer(std::uint16_t port, int & fd)
{
    fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
    {
        return false;
    }
    const int one = 1;
    (void) ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
    {
        ::close(fd);
        fd = -1;
        return false;
    }
    return true;
}

void TestLanCommandRouting()
{
    TempDir dir;
    {
        StateStore store;
        CHECK(store.Open(dir.DbPath()).ok());
        EntityRecord record             = MinimalDevice(3);
        record.sourceKey.routeNum       = 1;
        record.sourceKey.terminalSequence = "TERM-1";
        record.hostSequence             = kHostSequence;
        record.sourceTypeNo             = "1-001";
        CHECK(store.SaveEntity(record).ok());
        CHECK(store.SaveBinding(MakeBinding("auto")).ok());
        CHECK(store.Close().ok());
    }

    int peerFd = -1;
    CHECK(BindLoopbackPeer(dxh::host::kLanUdpPort, peerFd));

    HostRuntimeOptions options = BaseOptions(dir.DbPath(), false); // auto + offline -> LAN
    LanUdpServiceOptions lanOptions;
    lanOptions.bindAddress       = "127.0.0.1";
    lanOptions.bindPort          = 0;
    lanOptions.joinMulticastGroup = false;
    lanOptions.multicastAddress  = std::string();
    options.lan                  = lanOptions;
    HostRuntime runtime(std::move(options));
    CHECK(runtime.Initialize().ok());
    // Persisted binding LAN key lets the listener start before login.
    CHECK(runtime.IsLanStarted());

    // Register the peer host address from a synthetic LAN frame.
    LanUdpEvent registerEvent;
    registerEvent.deviceId      = kHostSequence;
    registerEvent.sourceAddress = "127.0.0.1";
    registerEvent.msgType       = 2;
    registerEvent.heartbeat     = true;
    registerEvent.payload       = dxh::duwi::Bytes{};
    const dxh::host::HostRuntimeLanResult registered = runtime.ApplyLanEvent(registerEvent);
    CHECK(registered.ok());
    CHECK(registered.stats.heartbeatEvents == 1);

    dxh::host::HostCommandRequest request;
    request.stableUid          = Uid(3);
    request.command.onOff      = true;
    const dxh::host::HostCommandResult result = runtime.ExecuteCommand(request);
    CHECK(result.ok());
    CHECK(result.route == dxh::host::HostCommandRoute::kLan);
    CHECK(result.status == dxh::host::HostCommandStatus::kAccepted);

    // The peer receives one encrypted DuwiCommand frame.
    if (peerFd >= 0)
    {
        pollfd item{};
        item.fd      = peerFd;
        item.events  = POLLIN;
        item.revents = 0;
        const int ready = ::poll(&item, 1, 2000);
        CHECK(ready == 1);
        if (ready == 1)
        {
            unsigned char buffer[2048];
            const ssize_t received = ::recv(peerFd, buffer, sizeof(buffer), 0);
            CHECK(received > 0);
            if (received > 0)
            {
                dxh::duwi::UdpPackage package;
                std::string error;
                CHECK(dxh::duwi::ParseUdpPackage(buffer, static_cast<std::size_t>(received), package, &error));
                dxh::duwi::Bytes plaintext;
                CHECK(dxh::duwi::DuwiAesDecrypt(package.payload, kLanSecretKey, plaintext, &error));
                const std::optional<JsonValue> parsed = JsonValue::Parse(
                    std::string(plaintext.begin(), plaintext.end()), &error);
                CHECK(parsed.has_value());
                if (parsed.has_value())
                {
                    const JsonValue * type = parsed->Find("type");
                    CHECK(type != nullptr && type->IsString() && type->AsString() == "device.power");
                    const JsonValue * data = parsed->Find("data");
                    CHECK(data != nullptr && data->IsObject());
                    if (data != nullptr && data->IsObject())
                    {
                        const JsonValue * seq = data->Find("sequence");
                        CHECK(seq != nullptr && seq->IsString() && seq->AsString() == "TERM-1");
                        const JsonValue * route = data->Find("route");
                        CHECK(route != nullptr && route->TryInt64().has_value() && *route->TryInt64() == 1);
                        const JsonValue * property = data->Find("property");
                        CHECK(property != nullptr && property->IsObject());
                        if (property != nullptr && property->IsObject())
                        {
                            const JsonValue * sw = property->Find("switch");
                            CHECK(sw != nullptr && sw->IsString() && sw->AsString() == "on");
                        }
                    }
                }
            }
        }
        ::close(peerFd);
    }

    // In lan mode even a "network normal" runtime routes commands to LAN.
    runtime.SetNetworkNormal(true);
    CHECK(runtime.ApplyMqttMessage(MqttCloudMessage{ MqttCloudTopic::kTerminalProperty, "t",
                                                     "{\"data\":{\"sequence\":\"HOST-SEQ-1\",\"property\":"
                                                     "{\"host_control_mode\":\"lan\"}}}" })
              .ok());
    CHECK(runtime.HostControlMode() == "lan");
    CHECK(runtime.Stop().ok());
}

} // namespace

int main()
{
    TestBindingPersistOnLoginAndControlModeReload();
    TestClearHostEntitiesAndMqttFlags();
    TestNetworkMonitor();
    TestControlModeRoutingGates();
    TestLanCommandRouting();

    std::printf("host runtime control tests: %d checks, %d failure(s)\n", gChecks.load(), gFailures.load());
    return gFailures == 0 ? 0 : 1;
}
