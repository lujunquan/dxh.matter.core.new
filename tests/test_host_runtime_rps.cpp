/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for HostRuntime phase 2: consuming Duwi.RPS.DeviceValue /
 * Duwi.RPS.DeviceGroupValue status pushes through the RPS client.  No cloud
 * is contacted: the CloudApi transport is a scripted in-process fake and the
 * RPS value events are injected through the public ApplyRpsEvent() seam
 * (CloudApi->RpsClient credentials and start/stop are still exercised with a
 * refused loopback URL, and the CloudApi-backed bind-credentials provider is
 * tested directly).
 *
 * Covered:
 *   - partial DeviceValue and DeviceGroupValue updates through the mapper ->
 *     EntityCatalog::ApplyState merge: omitted fields keep their old values,
 *     availability becomes kFresh, revisions/events follow the catalog, the
 *     dirty record is persisted, and the event sink sees the new record;
 *   - msg is an array or a single object, array items are processed in order,
 *     an object "value" member is accepted as the state object;
 *   - strict gate: events before kBound, after kFailure/kDisconnected,
 *     result.code != "success", absent msg, and explicit null msg are skipped;
 *     kProtocolWarning leaves the bound view unchanged;
 *   - malformed msg/item, missing/empty/wrong-type deviceNo,
 *     DeviceGroupValue delivered as DeviceValue, unknown ids, ambiguous ids,
 *     unknown state keys, missing state fields and mapping errors (wrong type
 *     or out of range) only increment stats/warnings and never crash;
 *   - SQLite persistence (real temp file), Stop() + Initialize() restart with
 *     a new hostEpoch: the RPS-updated state is loaded with the same stableUid,
 *     loaded availability is kStale, kBound resets, and a fresh RPS update
 *     makes it kFresh again;
 *   - an injected SQLite update failure during an RPS update returns
 *     kPersistenceFailed, keeps the dirty set, withholds the queued entity
 *     event until FlushPendingWrites() succeeds;
 *   - RPS config wiring from AppConfig.duwiRpsConfig (url/appKey/secretKey),
 *     bindCredentials from CloudApi::SessionInfo(), and RpsClient start only
 *     after a successful HostLogin then stop on Stop();
 *   - the RpsClient event queue is drained on the host thread and the client
 *     lifecycle events (kFailure/kDisconnected after a refused connection)
 *     are consumed through DrainRpsEvents().
 *
 * Manual build & run (from the repository root; C++17, verified on macOS):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_host_runtime_rps.cpp \
 *       src/host/HostRuntime.cpp src/host/LanUdpService.cpp \
 *       src/host/DeviceCommandBuilder.cpp src/host/RpsClient.cpp \
 *       src/host/EntityCatalog.cpp \
 *       src/host/StateStore.cpp \
 *       src/host/DeviceStateMapper.cpp \
 *       src/model/EntityTypes.cpp src/model/UnitConversions.cpp \
 *       src/model/ProfileValidation.cpp \
 *       src/platform/SecureRandom.cpp src/platform/HostConfig.cpp \
 *       src/platform/AppConfig.cpp \
 *       src/duwi/CloudApi.cpp src/duwi/WebSocketClient.cpp \
 *       src/duwi/JsonValue.cpp src/duwi/Signatures.cpp src/duwi/Json.cpp \
 *       src/duwi/Crypto.cpp src/duwi/HttpClient.cpp src/duwi/Url.cpp \
 *       src/duwi/NetInternal.cpp src/duwi/UdpPackage.cpp \
 *       -I/opt/homebrew/opt/openssl/include \
 *       -I/opt/homebrew/opt/sqlite/include \
 *       -L/opt/homebrew/opt/openssl/lib -L/opt/homebrew/opt/sqlite/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/openssl/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/sqlite/lib \
 *       -lsqlite3 -lssl -lcrypto -pthread \
 *       -o out/tests/dxh-host-runtime-rps-tests
 *   ./out/tests/dxh-host-runtime-rps-tests
 *
 * Requirements: SQLite 3 dev headers/library (-lsqlite3), OpenSSL
 * libssl+libcrypto (-lssl -lcrypto), pthread (-pthread).  On Linux install
 * libssl-dev libsqlite3-dev and drop the Homebrew prefix/-rpath flags.  The
 * test never opens a real network connection: 127.0.0.1:1 is used only for
 * an expected connection-refused lifecycle probe.
 *
 * The test prints "<n> checks, <m> failure(s)" and exits non-zero on failure.
 */

#include <sqlite3.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "duwi/CloudApi.h"
#include "duwi/HttpClient.h"
#include "duwi/Json.h"
#include "host/HostRuntime.h"
#include "host/RpsClient.h"
#include "model/EntityTypes.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"

namespace {

using dxh::host::HostRuntime;
using dxh::host::HostRuntimeErrorCode;
using dxh::host::HostRuntimeOptions;
using dxh::host::HostRuntimeRpsResult;
using dxh::host::HostRuntimeRpsStats;
using dxh::host::HostRuntimeStatus;
using dxh::host::HostRuntimeSyncResult;
using dxh::host::RpsEvent;
using dxh::host::RpsEventType;
using dxh::model::Availability;
using dxh::model::EntityKind;
using dxh::model::EntityRecord;
using dxh::model::OnlineState;
using dxh::model::ProfileId;
using dxh::model::StableUid;

// ---------------------------------------------------------------------------
// check harness
// ---------------------------------------------------------------------------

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

void CheckEqStr(std::string_view actual, std::string_view expected, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (actual == expected)
    {
        return;
    }
    ++gFailures;
    std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %s\n  expected: %s\n", file, line, expression, std::string(actual).c_str(),
                 std::string(expected).c_str());
}

void CheckEqInt(long long actual, long long expected, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (actual == expected)
    {
        return;
    }
    ++gFailures;
    std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %lld\n  expected: %lld\n", file, line, expression, actual, expected);
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)
#define CHECK_EQ_STR(actual, expected) CheckEqStr((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)
#define CHECK_EQ_INT(actual, expected)                                                                                             \
    CheckEqInt(static_cast<long long>(actual), static_cast<long long>(expected), #actual " == " #expected, __FILE__, __LINE__)

// ---------------------------------------------------------------------------
// temporary SQLite file
// ---------------------------------------------------------------------------

struct TempFile
{
    std::string path;

    TempFile()
    {
        std::string pattern = "/tmp/dxh-host-runtime-rps-XXXXXX";
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        const int fd = mkstemp(buffer.data());
        if (fd < 0)
        {
            std::perror("mkstemp");
            std::abort();
        }
        ::close(fd);
        path.assign(buffer.data());
    }

    ~TempFile() { Remove(); }

    TempFile(const TempFile &)             = delete;
    TempFile & operator=(const TempFile &) = delete;

    void Remove()
    {
        if (path.empty())
        {
            return;
        }
        std::remove(path.c_str());
        std::remove((path + "-wal").c_str());
        std::remove((path + "-shm").c_str());
        std::remove((path + "-journal").c_str());
    }
};

// ---------------------------------------------------------------------------
// fake cloud (identical shape to tests/test_host_runtime.cpp)
// ---------------------------------------------------------------------------

constexpr const char * kHostSequence = "HOST-SEQ-1";
constexpr const char * kHostSecret   = "HOST-SECRET-1";
constexpr const char * kHouseNo      = "HOUSE-1";

struct FakeReply
{
    bool transportError = false;
    int httpStatus      = 200;
    std::string body;
};

struct FakeCloud
{
    FakeReply login;
    FakeReply devices;
    FakeReply groups;
    int loginCalls  = 0;
    int deviceCalls = 0;
    int groupCalls  = 0;

    dxh::duwi::HttpResult Handle(const dxh::duwi::HttpRequest & request)
    {
        dxh::duwi::HttpResult result;
        FakeReply reply;
        if (request.url.find("/account/hostlogin") != std::string::npos)
        {
            ++loginCalls;
            reply = login;
        }
        else if (request.url.find("/homeAssistant/deviceInfos") != std::string::npos)
        {
            ++deviceCalls;
            reply = devices;
        }
        else if (request.url.find("/homeAssistant/deviceGroupInfos") != std::string::npos)
        {
            ++groupCalls;
            reply = groups;
        }
        else
        {
            result.error.kind    = dxh::duwi::TransportErrorKind::InvalidArgument;
            result.error.message = "unexpected fake URL: " + request.url;
            return result;
        }

        if (reply.transportError)
        {
            result.error.kind    = dxh::duwi::TransportErrorKind::ConnectFailed;
            result.error.message = "fake transport failure";
            return result;
        }
        result.response.statusCode   = reply.httpStatus;
        result.response.reasonPhrase = "OK";
        result.response.body         = reply.body;
        return result;
    }
};

std::string LoginSuccessBody()
{
    return "{\"code\":\"10000\",\"message\":\"success\",\"data\":{"
           "\"accessToken\":\"ACCESS-TOKEN-1\","
           "\"accessTokenExpireTime\":\"2999-12-31 23:59:59\","
           "\"refreshToken\":\"REFRESH-TOKEN-1\","
           "\"refreshTokenExpireTime\":\"2999-12-31 23:59:59\","
           "\"hostSequence\":\"HOST-SEQ-1\","
           "\"houseNo\":\"HOUSE-1\","
           "\"lanSecretKey\":\"LAN-SECRET-1\"}}";
}

std::string ApiErrorBody(const char * code, const char * message)
{
    return "{\"code\":" + dxh::duwi::JsonQuote(code) + ",\"message\":" + dxh::duwi::JsonQuote(message) + ",\"data\":null}";
}

struct DeviceSpec
{
    std::string deviceNo         = "dev-1";
    std::string deviceName       = "Lamp One";
    std::string terminalSequence = "TERM-1";
    int routeNum                 = 1;
    std::string houseNo          = kHouseNo;
    int isUse                    = 1;
    bool isOnline                = true;
    std::string deviceTypeNo     = "1-001";
    std::string deviceSubTypeNo  = "1-001-001";
    std::string value            = "{\"switch\":\"on\"}";

    std::string ToJson() const
    {
        using dxh::duwi::JsonQuote;
        return "{\"deviceNo\":" + JsonQuote(deviceNo) + ",\"deviceName\":" + JsonQuote(deviceName) +
            ",\"terminalSequence\":" + JsonQuote(terminalSequence) + ",\"hostSequence\":" + JsonQuote(kHostSequence) +
            ",\"routeNum\":" + std::to_string(routeNum) + ",\"houseNo\":" + JsonQuote(houseNo) +
            ",\"roomNo\":\"ROOM-1\",\"isUse\":" + std::to_string(isUse) + ",\"isOnline\":" + (isOnline ? "true" : "false") +
            ",\"deviceTypeNo\":" + JsonQuote(deviceTypeNo) + ",\"deviceSubTypeNo\":" + JsonQuote(deviceSubTypeNo) +
            ",\"value\":" + value + "}";
    }
};

struct GroupSpec
{
    std::string deviceGroupNo   = "grp-1";
    std::string deviceGroupName = "Group One";
    std::string houseNo         = kHouseNo;
    std::string deviceGroupType = "Light";
    std::string value           = "{\"switch\":\"on\",\"light\":80,\"online\":true}";

    std::string ToJson() const
    {
        using dxh::duwi::JsonQuote;
        return "{\"deviceGroupNo\":" + JsonQuote(deviceGroupNo) + ",\"deviceGroupName\":" + JsonQuote(deviceGroupName) +
            ",\"houseNo\":" + JsonQuote(houseNo) +
            ",\"roomNo\":\"ROOM-1\",\"syncHostSequences\":[\"HOST-SEQ-1\"],"
            "\"deviceGroupType\":" +
            JsonQuote(deviceGroupType) + ",\"value\":" + value + "}";
    }
};

std::string DevicesBody(const std::vector<DeviceSpec> & devices)
{
    std::string body = "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"devices\":[";
    for (size_t index = 0; index < devices.size(); ++index)
    {
        if (index != 0)
        {
            body += ',';
        }
        body += devices[index].ToJson();
    }
    body += "]}}";
    return body;
}

std::string GroupsBody(const std::vector<GroupSpec> & groups)
{
    std::string body = "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"deviceGroups\":[";
    for (size_t index = 0; index < groups.size(); ++index)
    {
        if (index != 0)
        {
            body += ',';
        }
        body += groups[index].ToJson();
    }
    body += "]}}";
    return body;
}

dxh::model::SourceKey DeviceSource(const DeviceSpec & device)
{
    dxh::model::SourceKey key;
    key.kind             = EntityKind::kDevice;
    key.houseNo          = device.houseNo;
    key.terminalSequence = device.terminalSequence;
    key.routeNum         = static_cast<uint32_t>(device.routeNum);
    key.objectNo         = device.deviceNo;
    return key;
}

dxh::model::SourceKey GroupSource(const GroupSpec & group)
{
    dxh::model::SourceKey key;
    key.kind             = EntityKind::kGroup;
    key.houseNo          = group.houseNo;
    key.terminalSequence = std::string();
    key.routeNum         = 0;
    key.objectNo         = group.deviceGroupNo;
    return key;
}

// ---------------------------------------------------------------------------
// fixture
// ---------------------------------------------------------------------------

struct TestEnv
{
    TempFile db;
    FakeCloud cloud;
    std::deque<StableUid> uidPool;
    std::deque<std::string> epochs;

    TestEnv()
    {
        cloud.login.body   = LoginSuccessBody();
        cloud.devices.body = DevicesBody({});
        cloud.groups.body  = GroupsBody({});
        for (int index = 0; index < 64; ++index)
        {
            StableUid uid{};
            uid[0]  = 0x5A;
            uid[15] = static_cast<uint8_t>(index + 1);
            uidPool.push_back(uid);
        }
        for (int index = 0; index < 16; ++index)
        {
            epochs.push_back("epoch-" + std::to_string(index + 1));
        }
    }

    std::optional<StableUid> NextStableUid()
    {
        if (uidPool.empty())
        {
            return std::nullopt;
        }
        const StableUid uid = uidPool.front();
        uidPool.pop_front();
        return uid;
    }

    std::optional<std::string> NextHostEpoch()
    {
        if (epochs.empty())
        {
            return std::nullopt;
        }
        std::string epoch = epochs.front();
        epochs.pop_front();
        return epoch;
    }

    HostRuntimeOptions Options()
    {
        HostRuntimeOptions options;
        options.stateStorePath      = db.path;
        options.cloud.baseUrl       = "http://fake.invalid/smarthome/v1";
        options.cloud.appKey        = "APP-KEY-1";
        options.cloud.appSecret     = "APP-SECRET-1";
        options.cloud.appVersion    = "1.0.0";
        options.cloud.clientVersion = "1.0.0";
        options.cloud.clientModel   = "test-model";
        options.cloud.hostSequence  = kHostSequence;
        options.cloud.hostSecretKey = kHostSecret;
        options.cloud.nowMillis     = []() -> std::int64_t { return 1700000000000LL; };
        options.cloud.randomCode    = []() { return std::string("Random12"); };
        FakeCloud * fake            = &cloud;
        options.cloud.transport     = [fake](const dxh::duwi::HttpRequest & request) { return fake->Handle(request); };
        options.stableUidFactory    = [this]() { return NextStableUid(); };
        options.hostEpochFactory    = [this]() { return NextHostEpoch(); };
        return options;
    }

    std::unique_ptr<HostRuntime> MakeRuntime()
    {
        HostRuntimeOptions options = Options();
        return std::make_unique<HostRuntime>(std::move(options));
    }
};

// ---------------------------------------------------------------------------
// RPS event helpers
// ---------------------------------------------------------------------------

RpsEvent EventOfType(RpsEventType type)
{
    RpsEvent event;
    event.type = type;
    return event;
}

RpsEvent DeviceValue(const char * json)
{
    RpsEvent event;
    event.type      = RpsEventType::kDeviceValue;
    event.nameSpace = std::string("Duwi.RPS.DeviceValue");
    event.code      = std::string("success");
    event.msg       = dxh::duwi::JsonValue::Parse(json);
    return event;
}

RpsEvent GroupValue(const char * json)
{
    RpsEvent event;
    event.type      = RpsEventType::kDeviceGroupValue;
    event.nameSpace = std::string("Duwi.RPS.DeviceGroupValue");
    event.code      = std::string("success");
    event.msg       = dxh::duwi::JsonValue::Parse(json);
    return event;
}

void BindRps(HostRuntime & runtime)
{
    CHECK(runtime.ApplyRpsEvent(EventOfType(RpsEventType::kConnected)).ok());
    CHECK(runtime.ApplyRpsEvent(EventOfType(RpsEventType::kLinkAccepted)).ok());
    CHECK(runtime.ApplyRpsEvent(EventOfType(RpsEventType::kBound)).ok());
    CHECK(runtime.IsRpsBound());
}

struct RpsWorld
{
    TestEnv env;
    DeviceSpec lamp;
    DeviceSpec dimmer;
    GroupSpec group;
    std::unique_ptr<HostRuntime> runtime;
    std::vector<std::shared_ptr<const EntityRecord>> events;

    RpsWorld()
    {
        lamp.deviceNo   = "dev-lamp";
        lamp.deviceName = "Lamp One";

        dimmer.deviceNo        = "dev-dimmer";
        dimmer.deviceName      = "Dimmer One";
        dimmer.deviceTypeNo    = "3-001";
        dimmer.deviceSubTypeNo = "3-001-001";
        dimmer.value           = "{\"switch\":\"on\",\"light\":65}";

        group.deviceGroupNo   = "grp-light";
        group.deviceGroupName = "Group Light";
        group.deviceGroupType = "Light";
        group.value           = "{\"switch\":\"on\",\"light\":80,\"online\":true}";

        env.cloud.devices.body = DevicesBody({ lamp, dimmer });
        env.cloud.groups.body  = GroupsBody({ group });

        runtime = env.MakeRuntime();
        CHECK(runtime->Initialize().ok());
        runtime->SetEventSink([this](std::shared_ptr<const EntityRecord> record) { events.push_back(std::move(record)); });
        CHECK(runtime->SynchronizeOnce().ok());
        CHECK(!runtime->IsRpsStarted()); // no rps.url configured in Options()
        events.clear();                  // ignore the initial Add events
    }

    std::optional<EntityRecord> Lamp() const { return runtime->FindBySource(DeviceSource(lamp)); }
    std::optional<EntityRecord> Dimmer() const { return runtime->FindBySource(DeviceSource(dimmer)); }
    std::optional<EntityRecord> Group() const { return runtime->FindBySource(GroupSource(group)); }
};

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

void TestPartialDeviceAndGroupUpdates()
{
    RpsWorld world;
    const std::optional<EntityRecord> lampBefore   = world.Lamp();
    const std::optional<EntityRecord> dimmerBefore = world.Dimmer();
    const std::optional<EntityRecord> groupBefore  = world.Group();
    CHECK(lampBefore.has_value());
    CHECK(dimmerBefore.has_value());
    CHECK(groupBefore.has_value());
    if (!lampBefore || !dimmerBefore || !groupBefore)
    {
        return;
    }
    const StableUid lampUid   = lampBefore->stableUid;
    const StableUid dimmerUid = dimmerBefore->stableUid;
    const StableUid groupUid  = groupBefore->stableUid;
    const uint64_t dimmerRev  = dimmerBefore->revision;
    const uint64_t groupRev   = groupBefore->revision;

    // Also prove reentrancy protection from inside an entity sink.
    bool sawBusyFromSink = false;
    world.runtime->SetEventSink([&world, &sawBusyFromSink](std::shared_ptr<const EntityRecord> record) {
        world.events.push_back(std::move(record));
        if (!sawBusyFromSink)
        {
            const HostRuntimeRpsResult busy =
                world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-lamp","switch":"off"}])"));
            sawBusyFromSink = busy.status.code == HostRuntimeErrorCode::kBusy;
        }
    });

    BindRps(*world.runtime);
    CHECK(world.events.empty());

    HostRuntimeRpsResult result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":40}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.eventsSeen, 1);
    CHECK_EQ_INT(result.stats.itemsSeen, 1);
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    CHECK_EQ_INT(result.stats.unchanged, 0);
    CHECK_EQ_INT(result.stats.skippedEvents, 0);
    CHECK_EQ_INT(result.stats.unknownIds, 0);
    CHECK_EQ_INT(result.stats.malformedItems, 0);
    CHECK_EQ_INT(result.stats.mappingErrors, 0);
    CHECK(result.warnings.empty());
    CHECK(sawBusyFromSink);
    CHECK_EQ_INT(world.events.size(), 1);

    std::optional<EntityRecord> dimmer = world.Dimmer();
    CHECK(dimmer.has_value());
    CHECK(dimmer && dimmer->stableUid == dimmerUid);
    CHECK(dimmer && dimmer->state.brightnessPercent == std::optional<uint8_t>(40));
    CHECK(dimmer && dimmer->state.onOff == std::optional<bool>(true)); // omitted field kept
    CHECK(dimmer && dimmer->availability == Availability::kFresh);
    CHECK(dimmer && dimmer->name == "Dimmer One");
    CHECK(dimmer && dimmer->online == OnlineState::kOnline);
    CHECK(dimmer && dimmer->revision == dimmerRev + 1);
    CHECK_EQ_INT(world.events.size(), 1);
    CHECK(world.events.back() && world.events.back()->stableUid == dimmerUid);
    CHECK(world.events.back() && world.events.back()->state.brightnessPercent == std::optional<uint8_t>(40));
    CHECK(world.events.back() && world.events.back()->revision == (dimmer ? dimmer->revision : 0));
    CHECK(!world.runtime->PersistencePending());
    CHECK_EQ_INT(world.runtime->QueuedEventCount(), 0);

    // A second partial update (only "switch") leaves "light" alone.
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","switch":"off"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    dimmer = world.Dimmer();
    CHECK(dimmer && dimmer->state.onOff == std::optional<bool>(false));
    CHECK(dimmer && dimmer->state.brightnessPercent == std::optional<uint8_t>(40));

    // msg may be a single object rather than an array.
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"({"deviceNo":"dev-lamp","switch":"off"})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.itemsSeen, 1);
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    std::optional<EntityRecord> lamp = world.Lamp();
    CHECK(lamp && lamp->stableUid == lampUid);
    CHECK(lamp && lamp->state.onOff == std::optional<bool>(false));
    CHECK(lamp && lamp->state.brightnessPercent == std::nullopt);

    // Array with several items: all are processed in one call.
    result = world.runtime->ApplyRpsEvent(
        DeviceValue(R"([{"deviceNo":"dev-lamp","switch":"on"},{"deviceNo":"dev-dimmer","light":55}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.itemsSeen, 2);
    CHECK_EQ_INT(result.stats.applied, 2);
    CHECK_EQ_INT(result.stats.changed, 2);
    lamp   = world.Lamp();
    dimmer = world.Dimmer();
    CHECK(lamp && lamp->state.onOff == std::optional<bool>(true));
    CHECK(dimmer && dimmer->state.brightnessPercent == std::optional<uint8_t>(55));
    CHECK(dimmer && dimmer->state.onOff == std::optional<bool>(false)); // previous partial map kept

    // DeviceGroupValue: partial group update by deviceGroupNo.
    result = world.runtime->ApplyRpsEvent(GroupValue(R"([{"deviceGroupNo":"grp-light","light":20}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    std::optional<EntityRecord> group = world.Group();
    CHECK(group && group->stableUid == groupUid);
    CHECK(group && group->state.brightnessPercent == std::optional<uint8_t>(20));
    CHECK(group && group->state.onOff == std::optional<bool>(true));
    CHECK(group && group->revision == groupRev + 1);
    CHECK(group && group->availability == Availability::kFresh);

    // Unknown state keys are ignored by the mapper (no state change, no
    // revision bump), but the item still counts as matched/applied.
    const int eventsBeforeUnknownKey = static_cast<int>(world.events.size());
    dimmer                           = world.Dimmer();
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","not_a_state_key":123}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.itemsSeen, 1);
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 0);
    CHECK_EQ_INT(result.stats.unchanged, 1);
    CHECK(world.Dimmer() && world.Dimmer()->revision == (dimmer ? dimmer->revision : 0));
    CHECK_EQ_INT(static_cast<int>(world.events.size()), eventsBeforeUnknownKey);

    // The object member "value" (shape used by the RpsClient tests) is
    // accepted as the state object.
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"({"deviceNo":"dev-dimmer","value":{"light":33}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(33));

    // No state field at all: merge is a no-op, not a clear.
    const uint64_t beforeMissing = world.Dimmer() ? world.Dimmer()->revision : 0;
    result                       = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.unchanged, 1);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(33));
    CHECK(world.Dimmer() && world.Dimmer()->revision == beforeMissing);
}

void TestBoundSuccessAndMessageGate()
{
    RpsWorld world;
    const std::optional<EntityRecord> before = world.Dimmer();
    CHECK(before.has_value());
    if (!before)
    {
        return;
    }
    const uint64_t revisionBefore = before->revision;
    CHECK(!world.runtime->IsRpsBound());

    // Not bound yet -> ignored with a warning, no item processing.
    HostRuntimeRpsResult result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":10}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    CHECK_EQ_INT(result.stats.itemsSeen, 0);
    CHECK_EQ_INT(result.stats.applied, 0);
    CHECK(!result.warnings.empty());
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(world.Dimmer() && world.Dimmer()->revision == revisionBefore);

    CHECK(world.runtime->ApplyRpsEvent(EventOfType(RpsEventType::kConnected)).ok());
    CHECK(!world.runtime->IsRpsBound());
    CHECK(world.runtime->ApplyRpsEvent(EventOfType(RpsEventType::kLinkAccepted)).ok());
    CHECK(!world.runtime->IsRpsBound());
    // A protocol warning is not a state transition.
    CHECK(world.runtime->ApplyRpsEvent(EventOfType(RpsEventType::kProtocolWarning)).ok());
    CHECK(!world.runtime->IsRpsBound());
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":10}])"));
    CHECK_EQ_INT(result.stats.skippedEvents, 1);

    CHECK(world.runtime->ApplyRpsEvent(EventOfType(RpsEventType::kBound)).ok());
    CHECK(world.runtime->IsRpsBound());
    CHECK(world.runtime->ApplyRpsEvent(EventOfType(RpsEventType::kProtocolWarning)).ok());
    CHECK(world.runtime->IsRpsBound()); // still bound

    // Business failures: wrong / missing code.
    RpsEvent failedCode = DeviceValue(R"([{"deviceNo":"dev-dimmer","light":11}])");
    failedCode.code     = std::string("failed");
    result              = world.runtime->ApplyRpsEvent(failedCode);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    CHECK_EQ_INT(result.stats.itemsSeen, 0);
    RpsEvent missingCode = DeviceValue(R"([{"deviceNo":"dev-dimmer","light":12}])");
    missingCode.code.reset();
    result = world.runtime->ApplyRpsEvent(missingCode);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.skippedEvents, 1);

    // msg absent or explicit JSON null are not forwarded.
    RpsEvent absentMsg = DeviceValue(R"([{"deviceNo":"dev-dimmer","light":13}])");
    absentMsg.msg.reset();
    result = world.runtime->ApplyRpsEvent(absentMsg);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    RpsEvent nullMsg = DeviceValue(R"([{"deviceNo":"dev-dimmer","light":14}])");
    nullMsg.msg      = dxh::duwi::JsonValue::Parse("null");
    result           = world.runtime->ApplyRpsEvent(nullMsg);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(world.Dimmer() && world.Dimmer()->revision == revisionBefore);

    // All gates pass -> applied and changed.
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":10}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.skippedEvents, 0);
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(10));

    // kFailure / kDisconnected clear the bound view; kBound restores it.
    CHECK(world.runtime->ApplyRpsEvent(EventOfType(RpsEventType::kFailure)).ok());
    CHECK(!world.runtime->IsRpsBound());
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":12}])"));
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    CHECK(world.runtime->ApplyRpsEvent(EventOfType(RpsEventType::kDisconnected)).ok());
    CHECK(!world.runtime->IsRpsBound());
    CHECK(world.runtime->ApplyRpsEvent(EventOfType(RpsEventType::kBound)).ok());
    CHECK(world.runtime->IsRpsBound());
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":12}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(12));
}

void TestMalformedUnknownAndMappingErrors()
{
    RpsWorld world;
    BindRps(*world.runtime);
    const std::optional<EntityRecord> lampBefore   = world.Lamp();
    const std::optional<EntityRecord> dimmerBefore = world.Dimmer();
    CHECK(lampBefore.has_value());
    CHECK(dimmerBefore.has_value());
    if (!lampBefore || !dimmerBefore)
    {
        return;
    }
    const uint64_t lampRev   = lampBefore->revision;
    const uint64_t dimmerRev = dimmerBefore->revision;

    // Unknown id: warning/counter only, result stays ok.
    HostRuntimeRpsResult result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"ghost","switch":"on"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.itemsSeen, 1);
    CHECK_EQ_INT(result.stats.unknownIds, 1);
    CHECK_EQ_INT(result.stats.applied, 0);
    CHECK(!result.warnings.empty());
    CHECK(world.Lamp() && world.Lamp()->revision == lampRev);
    CHECK(world.Dimmer() && world.Dimmer()->revision == dimmerRev);

    // Non-object array items.
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([7,"x",null,[]])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.itemsSeen, 4);
    CHECK_EQ_INT(result.stats.malformedItems, 4);
    CHECK_EQ_INT(result.stats.applied, 0);
    CHECK(result.warnings.size() >= 4);

    // Missing / wrong type / empty id.
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"switch":"on"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":5,"switch":"on"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"","switch":"on"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);

    // msg that is neither an object nor an array.
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"("not-an-object")"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);
    CHECK_EQ_INT(result.stats.itemsSeen, 0);

    // A DeviceGroupValue with a deviceNo (wrong id key) is malformed.
    result = world.runtime->ApplyRpsEvent(GroupValue(R"([{"deviceNo":"dev-lamp","switch":"off"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);
    CHECK(world.Lamp() && world.Lamp()->state.onOff == std::optional<bool>(true));

    // Mapping error: out-of-range and wrong-type state values.
    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":150}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.mappingErrors, 1);
    CHECK_EQ_INT(result.stats.applied, 0);
    CHECK(!result.warnings.empty());
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(world.Dimmer() && world.Dimmer()->revision == dimmerRev);

    result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","switch":true}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.mappingErrors, 1);
    CHECK(world.Dimmer() && world.Dimmer()->state.onOff == std::optional<bool>(true));

    // Mixed array: one valid update, one unknown id, one non-object, one
    // mapping error.  Everything is counted; no crash/exception.
    result = world.runtime->ApplyRpsEvent(DeviceValue(
        R"([{"deviceNo":"dev-lamp","switch":"off"},{"deviceNo":"nope","switch":"on"},42,{"deviceNo":"dev-dimmer","light":150}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.itemsSeen, 4);
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    CHECK_EQ_INT(result.stats.unknownIds, 1);
    CHECK_EQ_INT(result.stats.malformedItems, 1);
    CHECK_EQ_INT(result.stats.mappingErrors, 1);
    CHECK(result.warnings.size() >= 3);
    CHECK(world.Lamp() && world.Lamp()->state.onOff == std::optional<bool>(false));
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(65));

    // Malformed after partial progress must not leave any of the good items lost.
    CHECK(!world.runtime->PersistencePending());
}

void TestAmbiguousDeviceIdIsSkipped()
{
    TestEnv env;
    DeviceSpec first;
    first.deviceNo          = "dup";
    first.deviceName        = "Dup A";
    first.terminalSequence  = "TERM-A";
    DeviceSpec second       = first;
    second.deviceName       = "Dup B";
    second.terminalSequence = "TERM-B";
    env.cloud.devices.body  = DevicesBody({ first, second });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());
    CHECK(runtime->SynchronizeOnce().ok());
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 2);
    BindRps(*runtime);

    const HostRuntimeRpsResult result = runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dup","switch":"off"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.ambiguousIds, 1);
    CHECK_EQ_INT(result.stats.applied, 0);
    CHECK(!result.warnings.empty());
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 2);
    for (const EntityRecord & record : runtime->Snapshot().records)
    {
        CHECK(record.state.onOff == std::optional<bool>(true));
        CHECK_EQ_INT(record.revision, 1);
    }
}

void TestPersistenceRestartAndStop()
{
    RpsWorld world;
    const std::optional<EntityRecord> before = world.Dimmer();
    CHECK(before.has_value());
    if (!before)
    {
        return;
    }
    const StableUid dimmerUid = before->stableUid;
    BindRps(*world.runtime);

    HostRuntimeRpsResult result =
        world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":42,"switch":"off"}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.changed, 1);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(42));
    CHECK(world.Dimmer() && world.Dimmer()->state.onOff == std::optional<bool>(false));

    // Stop(), then a new runtime gets a new hostEpoch from the same SQLite file.
    CHECK(world.runtime->Stop().ok());
    CHECK(!world.runtime->IsInitialized());
    CHECK(!world.runtime->IsRpsStarted());
    const HostRuntimeRpsResult afterStop = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":43}])"));
    CHECK(afterStop.status.code == HostRuntimeErrorCode::kNotInitialized);
    world.runtime.reset();

    std::unique_ptr<HostRuntime> restarted = world.env.MakeRuntime();
    CHECK(restarted->Initialize().ok());
    CHECK(!restarted->IsRpsStarted());
    CHECK(!restarted->IsRpsBound());
    const std::optional<EntityRecord> restored = restarted->FindBySource(DeviceSource(world.dimmer));
    CHECK(restored.has_value());
    CHECK(restored && restored->stableUid == dimmerUid);
    CHECK(restored && restored->state.onOff == std::optional<bool>(false));
    CHECK(restored && restored->state.brightnessPercent == std::optional<uint8_t>(42));
    CHECK(restored && restored->availability == Availability::kStale); // loaded records start stale

    // The bound view does not survive Stop/Initialize: a value event is ignored.
    result = restarted->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":43}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    CHECK(restarted->FindBySource(DeviceSource(world.dimmer)) &&
          restarted->FindBySource(DeviceSource(world.dimmer))->state.brightnessPercent == std::optional<uint8_t>(42));

    // After kBound the same push is accepted, becomes kFresh and persists.
    BindRps(*restarted);
    result = restarted->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":43}])"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    const std::optional<EntityRecord> updated = restarted->FindBySource(DeviceSource(world.dimmer));
    CHECK(updated.has_value());
    CHECK(updated && updated->state.brightnessPercent == std::optional<uint8_t>(43));
    CHECK(updated && updated->state.onOff == std::optional<bool>(false));
    CHECK(updated && updated->availability == Availability::kFresh);
    CHECK(updated && updated->stableUid == dimmerUid);
    CHECK(!restarted->PersistencePending());
    CHECK(restarted->Stop().ok());
    restarted.reset();
}

void TestPersistenceFailureAndRetry()
{
    RpsWorld world;
    BindRps(*world.runtime);
    const std::optional<EntityRecord> before = world.Dimmer();
    CHECK(before.has_value());
    if (!before)
    {
        return;
    }
    CHECK(world.events.empty());

    sqlite3 * rawDb = nullptr;
    CHECK_EQ_INT(sqlite3_open(world.env.db.path.c_str(), &rawDb), SQLITE_OK);
    const char * createTrigger = "CREATE TRIGGER dxh_rps_fail_entity_update BEFORE UPDATE ON entity "
                                 "BEGIN SELECT RAISE(ABORT, 'injected write failure'); END;";
    CHECK(sqlite3_exec(rawDb, createTrigger, nullptr, nullptr, nullptr) == SQLITE_OK);

    HostRuntimeRpsResult result = world.runtime->ApplyRpsEvent(DeviceValue(R"([{"deviceNo":"dev-dimmer","light":33}])"));
    CHECK(result.status.code == HostRuntimeErrorCode::kPersistenceFailed);
    CHECK(world.runtime->PersistencePending());
    CHECK(world.runtime->DirtyCount() > 0);
    CHECK_EQ_INT(world.events.size(), 0); // withheld until the SQLite batch commits
    CHECK(world.runtime->QueuedEventCount() > 0);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(33));
    CHECK(world.Dimmer() && world.Dimmer()->revision > before->revision);

    // The next sync/Flush must not touch the cloud while the dirty batch fails.
    const int deviceCallsBefore = world.env.cloud.deviceCalls;
    CHECK(world.runtime->FlushPendingWrites().code == HostRuntimeErrorCode::kPersistenceFailed);
    CHECK_EQ_INT(world.env.cloud.deviceCalls, deviceCallsBefore);

    CHECK(sqlite3_exec(rawDb, "DROP TRIGGER dxh_rps_fail_entity_update;", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK_EQ_INT(sqlite3_close(rawDb), SQLITE_OK);

    const HostRuntimeStatus flushed = world.runtime->FlushPendingWrites();
    CHECK(flushed.ok());
    CHECK(!world.runtime->PersistencePending());
    CHECK_EQ_INT(world.runtime->QueuedEventCount(), 0);
    CHECK(world.events.size() > 0);
    CHECK(world.events.back() && world.events.back()->state.brightnessPercent == std::optional<uint8_t>(33));

    // And it is durable across a restart.
    CHECK(world.runtime->Stop().ok());
    world.runtime.reset();
    std::unique_ptr<HostRuntime> restarted = world.env.MakeRuntime();
    CHECK(restarted->Initialize().ok());
    const std::optional<EntityRecord> restored = restarted->FindBySource(DeviceSource(world.dimmer));
    CHECK(restored && restored->state.brightnessPercent == std::optional<uint8_t>(33));
    CHECK(restarted->Stop().ok());
}

void TestRpsConfigBindCredentialsAndLifecycle()
{
    TestEnv env;

    dxh::platform::HostConfig host;
    host.hostSequence = kHostSequence;
    host.secretKey    = kHostSecret;

    dxh::platform::AppConfig app;
    dxh::platform::DuwiApiConfig api;
    api.appKey        = "APP-KEY-1";
    api.secretKey     = "APP-SECRET-1";
    api.appVersion    = "1.0.0";
    api.clientVersion = "1.0.0";
    api.clientModel   = "test-model";
    api.apiUrl        = "http://fake.invalid/smarthome/v1";
    app.duwiApiConfig = api;

    dxh::platform::DuwiRpsConfig rpsConfig;
    rpsConfig.appKey    = "RPS-APP-KEY";
    rpsConfig.secretKey = "RPS-SECRET";
    rpsConfig.rpsScheme = "wss";
    rpsConfig.rpsHost   = "rps.example.invalid:8443";
    app.duwiRpsConfig   = rpsConfig;

    dxh::platform::DuwiSqliteConfig sqliteConfig;
    sqliteConfig.path    = env.db.path;
    app.duwiSqliteConfig = sqliteConfig;

    HostRuntimeOptions options = dxh::host::MakeHostRuntimeOptions(host, app);
    CHECK_EQ_STR(options.stateStorePath, env.db.path);
    CHECK_EQ_STR(options.cloud.baseUrl, api.apiUrl);
    CHECK_EQ_STR(options.rps.url, "wss://rps.example.invalid:8443/");
    CHECK_EQ_STR(options.rps.appKey, "RPS-APP-KEY");
    CHECK_EQ_STR(options.rps.secretKey, "RPS-SECRET");
    CHECK(!options.rps.bindCredentials); // HostRuntime installs its own provider
    CHECK(!options.rps.onEvent);

    options.cloud.transport  = [&env](const dxh::duwi::HttpRequest & request) { return env.cloud.Handle(request); };
    options.cloud.nowMillis  = []() -> std::int64_t { return 1700000000000LL; };
    options.cloud.randomCode = []() { return std::string("Random12"); };

    // The CloudApi-backed bind-credentials provider returns nullopt before a
    // successful login and the SessionInfo accessToken + houseNo afterwards.
    {
        dxh::duwi::CloudApi cloudApi(options.cloud);
        const auto provider = dxh::host::MakeCloudRpsBindCredentialsProvider(cloudApi);
        CHECK(!provider().has_value());
        const dxh::duwi::HostLoginResult login = cloudApi.HostLogin();
        CHECK(login.ok());
        const std::optional<dxh::host::RpsBindCredentials> credentials = provider();
        CHECK(credentials.has_value());
        CHECK(credentials && credentials->accessToken == "ACCESS-TOKEN-1");
        CHECK(credentials && credentials->houseNo == "HOUSE-1");
    }

    // Wire the rest of the seams and use an unroutable loopback port so the
    // actual RpsClient start/stop path is exercised without any network peer.
    options.stableUidFactory      = [&env]() { return env.NextStableUid(); };
    options.hostEpochFactory      = [&env]() { return env.NextHostEpoch(); };
    options.rps.url               = "ws://127.0.0.1:1/";
    options.rps.keepAliveInterval = std::chrono::milliseconds(100);

    DeviceSpec lamp;
    lamp.deviceNo          = "dev-lamp";
    env.cloud.devices.body = DevicesBody({ lamp });

    // Login failure -> RpsClient must not be started.
    env.cloud.login.body                 = ApiErrorBody("11009", "invalid auth code");
    std::unique_ptr<HostRuntime> runtime = std::make_unique<HostRuntime>(options);
    CHECK(runtime->Initialize().ok());
    const HostRuntimeSyncResult loginFailure = runtime->SynchronizeOnce();
    CHECK(!loginFailure.ok());
    CHECK(!runtime->IsRpsStarted());

    // Login success -> the RpsClient is created and Start() accepted.
    env.cloud.login.body               = LoginSuccessBody();
    const HostRuntimeSyncResult synced = runtime->SynchronizeOnce();
    CHECK(synced.ok());
    CHECK(runtime->IsRpsStarted());

    // The client's events arrive on its own thread and are only queued.  The
    // refused loopback connection yields kFailure + kDisconnected; drain them
    // on the host thread.
    bool runFinished = false;
    for (int attempt = 0; attempt < 400 && !runFinished; ++attempt)
    {
        // The refused connection ends the run with kFailure + kDisconnected.
        // Wait for the run thread to finish before draining, so no terminal
        // event can arrive after the queue was emptied.
        runFinished = !runtime->IsRpsRunning() && runtime->PendingRpsEventCount() > 0;
        if (!runFinished)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    CHECK(runFinished);
    HostRuntimeRpsResult drained = runtime->DrainRpsEvents();
    CHECK(drained.ok());
    CHECK(drained.stats.eventsSeen >= 1);
    CHECK(!runtime->IsRpsBound());
    CHECK_EQ_INT(runtime->PendingRpsEventCount(), 0);

    CHECK(runtime->Stop().ok());
    CHECK(!runtime->IsRpsStarted());
    CHECK(!runtime->IsRpsRunning());
    CHECK(runtime->ApplyRpsEvent(EventOfType(RpsEventType::kBound)).status.code == HostRuntimeErrorCode::kNotInitialized);
}

} // namespace

int main()
{
    TestPartialDeviceAndGroupUpdates();
    TestBoundSuccessAndMessageGate();
    TestMalformedUnknownAndMappingErrors();
    TestAmbiguousDeviceIdIsSkipped();
    TestPersistenceRestartAndStop();
    TestPersistenceFailureAndRetry();
    TestRpsConfigBindCredentialsAndLifecycle();

    std::printf("host-runtime RPS tests: %d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
