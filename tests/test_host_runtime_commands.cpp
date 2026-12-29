/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for HostRuntime phase 4: command submission and results.
 * The CloudApi HTTP transport is the same scripted in-process fake used by the
 * other HostRuntime suites (no network, no cloud, no real credentials).
 *
 * Covered:
 *   - ExecuteCommand() for a device and a device group: DeviceCommandBuilder
 *     output -> CloudApi batch body
 *     {houseNo, deviceNo|deviceGroupNo, commands[]} (field order and command
 *     order), requestId passthrough / atomic generation, accepted result;
 *   - multiple commands in Go order (switch, light, color_temp);
 *   - accepted is a HOST acceptance only: EntityState, revision, availability,
 *     present and the entity event sink are unchanged (no catalog mutation);
 *   - builder errors -> kUnsupported (unsupported profile/action) or kRejected
 *     (missing field, out of range, invalid value); no HTTP request is made;
 *   - unknown stableUid, pending record, tombstone and not-initialized runtime
 *     are distinct statuses; no HTTP request is made in those cases;
 *   - CloudApi business error -> kRejected (cloudError.kind==kApi + code),
 *     transport and protocol errors -> kIndeterminate; state/revision/events
 *     stay unchanged; requestId is preserved;
 *   - SubmitCommand() asynchronous worker: validation on the host thread,
 *     CloudApi call on the worker, completion callback only from
 *     DrainCommandCompletions() on the host thread; FIFO ordering; validation
 *     errors are delivered through the same completion queue;
 *   - Stop() while one command is blocked in the CloudApi transport and a
 *     second is queued: Stop joins the worker, both complete, completions are
 *     still retrievable after Stop, Submit after Stop returns empty.
 *
 * Manual build & run (from the repository root; C++17, verified on macOS):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_host_runtime_commands.cpp \
 *       src/host/HostRuntime.cpp src/host/DeviceCommandBuilder.cpp \
 *       src/host/LanUdpService.cpp src/host/RpsClient.cpp \
 *       src/host/EntityCatalog.cpp src/host/StateStore.cpp \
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
 *       -o out/tests/dxh-host-runtime-commands-tests
 *   ./out/tests/dxh-host-runtime-commands-tests
 *
 * Requirements: SQLite 3 dev headers/library (-lsqlite3), OpenSSL
 * libssl+libcrypto (-lssl -lcrypto), pthread (-pthread).  On Linux install
 * libssl-dev libsqlite3-dev and drop the Homebrew prefix/-rpath flags.  No
 * network socket is opened by this suite.
 *
 * The test prints "<n> checks, <m> failure(s)" and exits non-zero on failure.
 */

#include <sqlite3.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "duwi/CloudApi.h"
#include "duwi/HttpClient.h"
#include "duwi/Json.h"
#include "host/DeviceCommandBuilder.h"
#include "host/HostRuntime.h"
#include "model/EntityTypes.h"

namespace {

using dxh::duwi::JsonValue;
using dxh::host::DeviceCommandRequest;
using dxh::host::HostCommandRequest;
using dxh::host::HostCommandResult;
using dxh::host::HostCommandStatus;
using dxh::host::HostCommandStatusName;
using dxh::host::HostRuntime;
using dxh::host::HostRuntimeOptions;
using dxh::host::HostRuntimeStatus;
using dxh::host::HostRuntimeSyncResult;
using dxh::model::EntityRecord;
using dxh::model::SourceKey;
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
        std::string pattern = "/tmp/dxh-host-runtime-cmd-XXXXXX";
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
// fake cloud, with command endpoints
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
    FakeReply deviceCommand;
    FakeReply groupCommand;

    int loginCalls         = 0;
    int deviceCalls        = 0;
    int groupCalls         = 0;
    int deviceCommandCalls = 0;
    int groupCommandCalls  = 0;
    std::vector<std::string> deviceCommandBodies;
    std::vector<std::string> groupCommandBodies;

    /// Optional per-request hook for the device batch endpoint (used to block
    /// a command worker while Stop() is tested).  The body was already saved.
    std::function<dxh::duwi::HttpResult(const dxh::duwi::HttpRequest &)> deviceCommandOverride;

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
        else if (request.url.find("/deviceGroup/batchCommandOperate") != std::string::npos)
        {
            ++groupCommandCalls;
            groupCommandBodies.push_back(request.body);
            reply = groupCommand;
        }
        else if (request.url.find("/device/batchCommandOperate") != std::string::npos)
        {
            ++deviceCommandCalls;
            deviceCommandBodies.push_back(request.body);
            if (deviceCommandOverride)
            {
                return deviceCommandOverride(request);
            }
            reply = deviceCommand;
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

std::string CommandSuccessBody()
{
    return "{\"code\":\"10000\",\"message\":\"success\",\"data\":null}";
}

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

SourceKey DeviceSource(const DeviceSpec & device)
{
    SourceKey key;
    key.kind             = dxh::model::EntityKind::kDevice;
    key.houseNo          = device.houseNo;
    key.terminalSequence = device.terminalSequence;
    key.routeNum         = static_cast<uint32_t>(device.routeNum);
    key.objectNo         = device.deviceNo;
    return key;
}

SourceKey GroupSource(const GroupSpec & group)
{
    SourceKey key;
    key.kind             = dxh::model::EntityKind::kGroup;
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
        cloud.login.body         = LoginSuccessBody();
        cloud.devices.body       = DevicesBody({});
        cloud.groups.body        = GroupsBody({});
        cloud.deviceCommand.body = CommandSuccessBody();
        cloud.groupCommand.body  = CommandSuccessBody();
        for (int index = 0; index < 64; ++index)
        {
            StableUid uid{};
            uid[0]  = 0x43;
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
        options.networkNormal       = true; // auto mode routes commands to the cloud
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

struct CommandsWorld
{
    TestEnv env;
    DeviceSpec lamp;
    DeviceSpec dimmer;
    DeviceSpec color;
    DeviceSpec sensor;
    GroupSpec group;
    std::unique_ptr<HostRuntime> runtime;
    std::vector<std::shared_ptr<const EntityRecord>> events;

    CommandsWorld()
    {
        lamp.deviceNo   = "dev-lamp";
        lamp.deviceName = "Lamp One";

        dimmer.deviceNo        = "dev-dimmer";
        dimmer.deviceName      = "Dimmer One";
        dimmer.deviceTypeNo    = "3-001";
        dimmer.deviceSubTypeNo = "3-001-001";
        dimmer.value           = "{\"switch\":\"on\",\"light\":65}";

        color.deviceNo        = "dev-color";
        color.deviceName      = "Color Temperature Light";
        color.deviceTypeNo    = "3-003";
        color.deviceSubTypeNo = "3-003-001";
        color.value           = "{\"switch\":\"on\",\"light\":50,\"color_temp\":2700}";

        sensor.deviceNo        = "dev-sensor";
        sensor.deviceName      = "Temperature Sensor";
        sensor.deviceTypeNo    = "7-001";
        sensor.deviceSubTypeNo = "7-001-001";
        sensor.value           = "{\"temp_value\":21.5}";

        group.deviceGroupNo   = "grp-light";
        group.deviceGroupName = "Group Light";
        group.deviceGroupType = "Light";
        group.value           = "{\"switch\":\"on\",\"light\":80,\"online\":true}";

        env.cloud.devices.body = DevicesBody({ lamp, dimmer, color, sensor });
        env.cloud.groups.body  = GroupsBody({ group });

        runtime = env.MakeRuntime();
        CHECK(runtime->Initialize().ok());
        runtime->SetEventSink([this](std::shared_ptr<const EntityRecord> record) { events.push_back(std::move(record)); });
        CHECK(runtime->SynchronizeOnce().ok());
        events.clear();
    }

    std::optional<EntityRecord> Lamp() const { return runtime->FindBySource(DeviceSource(lamp)); }
    std::optional<EntityRecord> Dimmer() const { return runtime->FindBySource(DeviceSource(dimmer)); }
    std::optional<EntityRecord> Color() const { return runtime->FindBySource(DeviceSource(color)); }
    std::optional<EntityRecord> Sensor() const { return runtime->FindBySource(DeviceSource(sensor)); }
    std::optional<EntityRecord> Group() const { return runtime->FindBySource(GroupSource(group)); }
};

HostCommandRequest MakeCommandRequest(const EntityRecord & record, const DeviceCommandRequest & command,
                                      const std::string & requestId = std::string())
{
    HostCommandRequest request;
    request.requestId = requestId;
    request.stableUid = record.stableUid;
    request.command   = command;
    return request;
}

const JsonValue & CommandField(const JsonValue & command, const char * name)
{
    return command[std::string_view(name)];
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

void TestCommandWireBodiesAndAcceptedDoesNotChangeState()
{
    CommandsWorld world;
    const std::optional<EntityRecord> dimmerBefore = world.Dimmer();
    const std::optional<EntityRecord> colorBefore  = world.Color();
    const std::optional<EntityRecord> groupBefore  = world.Group();
    CHECK(dimmerBefore.has_value());
    CHECK(colorBefore.has_value());
    CHECK(groupBefore.has_value());
    if (!dimmerBefore || !colorBefore || !groupBefore)
    {
        return;
    }
    const uint64_t revisionBefore = world.runtime->Snapshot().revision;

    DeviceCommandRequest dimmerRequest;
    dimmerRequest.onOff             = true;
    dimmerRequest.brightnessPercent = 40;
    const HostCommandResult deviceResult =
        world.runtime->ExecuteCommand(MakeCommandRequest(*dimmerBefore, dimmerRequest, "req-device-1"));
    CHECK(deviceResult.ok());
    CHECK(deviceResult.status == HostCommandStatus::kAccepted);
    CHECK_EQ_STR(HostCommandStatusName(deviceResult.status), "accepted");
    CHECK_EQ_STR(deviceResult.requestId, "req-device-1");
    CHECK(deviceResult.stableUid == dimmerBefore->stableUid);
    CHECK(deviceResult.cloudError.ok());
    CHECK(deviceResult.detail.empty());
    CHECK_EQ_INT(deviceResult.commandCount, 2);
    CHECK_EQ_INT(deviceResult.commands.size(), 2);
    CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 1);
    CHECK_EQ_INT(world.env.cloud.groupCommandCalls, 0);
    CHECK_EQ_INT(world.env.cloud.deviceCommandBodies.size(), 1);

    if (!world.env.cloud.deviceCommandBodies.empty())
    {
        const std::optional<JsonValue> parsed = JsonValue::Parse(world.env.cloud.deviceCommandBodies.back());
        CHECK(parsed.has_value());
        if (parsed && parsed->IsObject())
        {
            CHECK(parsed->Find("houseNo") != nullptr && parsed->Find("houseNo")->AsString() == "HOUSE-1");
            CHECK(parsed->Find("deviceNo") != nullptr && parsed->Find("deviceNo")->AsString() == "dev-dimmer");
            CHECK(parsed->Find("deviceGroupNo") == nullptr);
            const JsonValue * commands = parsed->Find("commands");
            CHECK(commands != nullptr && commands->IsArray());
            if (commands != nullptr && commands->IsArray())
            {
                CHECK_EQ_INT(commands->Size(), 2);
                if (commands->Size() == 2)
                {
                    CHECK_EQ_STR(CommandField(commands->Items()[0], "code").AsString(), "switch");
                    CHECK_EQ_STR(CommandField(commands->Items()[0], "value").AsString(), "on");
                    CHECK_EQ_STR(CommandField(commands->Items()[1], "code").AsString(), "light");
                    CHECK(CommandField(commands->Items()[1], "value").AsDouble(0.0) == 40.0);
                }
            }
        }
    }

    // The host accepted the request, but no entity state/revision/availability
    // or event may change here.
    const std::optional<EntityRecord> dimmerAfter = world.Dimmer();
    CHECK(dimmerAfter.has_value());
    CHECK(dimmerAfter && dimmerAfter->state == dimmerBefore->state);
    CHECK(dimmerAfter && dimmerAfter->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(dimmerAfter && dimmerAfter->revision == dimmerBefore->revision);
    CHECK(dimmerAfter && dimmerAfter->availability == dimmerBefore->availability);
    CHECK(dimmerAfter && dimmerAfter->present == dimmerBefore->present);
    CHECK_EQ_INT(world.runtime->Snapshot().revision, revisionBefore);
    CHECK(world.events.empty());
    CHECK(!world.runtime->PersistencePending());
    CHECK_EQ_INT(world.runtime->QueuedEventCount(), 0);

    // Device group: DeviceGroupBatchCommandOperate and the group body field.
    DeviceCommandRequest groupRequest;
    groupRequest.onOff                  = false;
    groupRequest.brightnessPercent      = 70;
    const HostCommandResult groupResult = world.runtime->ExecuteCommand(MakeCommandRequest(*groupBefore, groupRequest));
    CHECK(groupResult.ok());
    CHECK(!groupResult.requestId.empty());
    CHECK(groupResult.requestId.rfind("cmd-", 0) == 0);
    CHECK_EQ_INT(groupResult.commandCount, 2);
    CHECK_EQ_INT(world.env.cloud.groupCommandCalls, 1);
    CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 1);
    CHECK_EQ_INT(world.env.cloud.groupCommandBodies.size(), 1);
    if (!world.env.cloud.groupCommandBodies.empty())
    {
        const std::optional<JsonValue> parsed = JsonValue::Parse(world.env.cloud.groupCommandBodies.back());
        CHECK(parsed.has_value());
        if (parsed && parsed->IsObject())
        {
            CHECK(parsed->Find("houseNo") != nullptr && parsed->Find("houseNo")->AsString() == "HOUSE-1");
            CHECK(parsed->Find("deviceGroupNo") != nullptr && parsed->Find("deviceGroupNo")->AsString() == "grp-light");
            CHECK(parsed->Find("deviceNo") == nullptr);
            const JsonValue * commands = parsed->Find("commands");
            CHECK(commands != nullptr && commands->IsArray());
            if (commands != nullptr && commands->IsArray() && commands->Size() == 2)
            {
                CHECK_EQ_STR(CommandField(commands->Items()[0], "code").AsString(), "switch");
                CHECK_EQ_STR(CommandField(commands->Items()[0], "value").AsString(), "off");
                CHECK_EQ_STR(CommandField(commands->Items()[1], "code").AsString(), "light");
                CHECK(CommandField(commands->Items()[1], "value").AsDouble(0.0) == 70.0);
            }
        }
    }
    const std::optional<EntityRecord> groupAfter = world.Group();
    CHECK(groupAfter && groupAfter->state == groupBefore->state);
    CHECK(groupAfter && groupAfter->revision == groupBefore->revision);
    CHECK(groupAfter && groupAfter->availability == groupBefore->availability);

    // Multiple commands are emitted in the builder/Go order.
    DeviceCommandRequest colorRequest;
    colorRequest.onOff                  = true;
    colorRequest.brightnessPercent      = 33;
    colorRequest.colorTemperatureKelvin = 4000;
    const HostCommandResult colorResult =
        world.runtime->ExecuteCommand(MakeCommandRequest(*colorBefore, colorRequest, "req-color"));
    CHECK(colorResult.ok());
    CHECK_EQ_INT(colorResult.commandCount, 3);
    CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 2);
    if (!world.env.cloud.deviceCommandBodies.empty())
    {
        const std::optional<JsonValue> parsed = JsonValue::Parse(world.env.cloud.deviceCommandBodies.back());
        CHECK(parsed.has_value());
        if (parsed && parsed->IsObject())
        {
            CHECK(parsed->Find("deviceNo") != nullptr && parsed->Find("deviceNo")->AsString() == "dev-color");
            const JsonValue * commands = parsed->Find("commands");
            CHECK(commands != nullptr && commands->IsArray());
            if (commands != nullptr && commands->IsArray() && commands->Size() == 3)
            {
                CHECK_EQ_STR(CommandField(commands->Items()[0], "code").AsString(), "switch");
                CHECK_EQ_STR(CommandField(commands->Items()[1], "code").AsString(), "light");
                CHECK_EQ_STR(CommandField(commands->Items()[2], "code").AsString(), "color_temp");
                CHECK(CommandField(commands->Items()[1], "value").AsDouble(0.0) == 33.0);
                CHECK(CommandField(commands->Items()[2], "value").AsDouble(0.0) == 4000.0);
            }
        }
    }
    const std::optional<EntityRecord> colorAfter = world.Color();
    CHECK(colorAfter && colorAfter->state == colorBefore->state);
    CHECK(colorAfter && colorAfter->revision == colorBefore->revision);
    CHECK_EQ_INT(world.runtime->Snapshot().revision, revisionBefore);
    CHECK(world.events.empty());
}

void TestBuilderValidationRejections()
{
    CommandsWorld world;
    const std::optional<EntityRecord> lamp   = world.Lamp();
    const std::optional<EntityRecord> dimmer = world.Dimmer();
    const std::optional<EntityRecord> color  = world.Color();
    const std::optional<EntityRecord> sensor = world.Sensor();
    CHECK(lamp.has_value());
    CHECK(dimmer.has_value());
    CHECK(color.has_value());
    CHECK(sensor.has_value());
    if (!lamp || !dimmer || !color || !sensor)
    {
        return;
    }

    // OnOffLight does not support brightness -> builder kUnsupportedAction.
    DeviceCommandRequest unsupportedAction;
    unsupportedAction.brightnessPercent = 50;
    HostCommandResult result =
        world.runtime->ExecuteCommand(MakeCommandRequest(*lamp, unsupportedAction, "req-unsupported-action"));
    CHECK(!result.ok());
    CHECK(result.status == HostCommandStatus::kUnsupported);
    CHECK_EQ_STR(result.requestId, "req-unsupported-action");
    CHECK_EQ_INT(result.commandCount, 0);
    CHECK(result.commands.empty());
    CHECK(!result.detail.empty());
    CHECK(result.detail.find("brightnessPercent") != std::string::npos);
    CHECK(result.cloudError.ok());

    // Empty request -> builder kMissingField -> rejected.
    const DeviceCommandRequest emptyRequest;
    result = world.runtime->ExecuteCommand(MakeCommandRequest(*dimmer, emptyRequest, "req-empty"));
    CHECK(!result.ok());
    CHECK(result.status == HostCommandStatus::kRejected);
    CHECK_EQ_INT(result.commandCount, 0);
    CHECK(!result.detail.empty());

    // Out-of-range brightness -> builder kOutOfRange -> rejected.
    DeviceCommandRequest outOfRange;
    outOfRange.brightnessPercent = 150;
    result                       = world.runtime->ExecuteCommand(MakeCommandRequest(*dimmer, outOfRange));
    CHECK(result.status == HostCommandStatus::kRejected);
    CHECK(!result.detail.empty());

    // Kelvin 0 is not a valid colour temperature request.
    DeviceCommandRequest badKelvin;
    badKelvin.colorTemperatureKelvin = 0;
    result                           = world.runtime->ExecuteCommand(MakeCommandRequest(*color, badKelvin));
    CHECK(result.status == HostCommandStatus::kRejected);
    CHECK_EQ_INT(result.commandCount, 0);

    // Sensor profiles have no controllable actions -> unsupported profile.
    DeviceCommandRequest sensorRequest;
    sensorRequest.onOff = true;
    result              = world.runtime->ExecuteCommand(MakeCommandRequest(*sensor, sensorRequest));
    CHECK(result.status == HostCommandStatus::kUnsupported);
    CHECK(!result.detail.empty());

    // Group validation: DimmableLight group does not accept colour temperature.
    const std::optional<EntityRecord> group = world.Group();
    CHECK(group.has_value());
    if (group)
    {
        DeviceCommandRequest groupBad;
        groupBad.colorTemperatureKelvin = 2700;
        result                          = world.runtime->ExecuteCommand(MakeCommandRequest(*group, groupBad));
        CHECK(result.status == HostCommandStatus::kUnsupported);
    }

    // No builder-rejected request may reach the HTTP transport.
    CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 0);
    CHECK_EQ_INT(world.env.cloud.groupCommandCalls, 0);
    CHECK(world.events.empty());
    CHECK(!world.runtime->PersistencePending());
}

void TestUnknownPendingTombstoneAndNotInitialized()
{
    // Not initialized: no state/catalog access, no HTTP call.
    {
        TestEnv env;
        std::unique_ptr<HostRuntime> cold = env.MakeRuntime();
        HostCommandRequest request;
        request.command.onOff          = true;
        const HostCommandResult result = cold->ExecuteCommand(request);
        CHECK(result.status == HostCommandStatus::kNotInitialized);
        CHECK(!result.ok());
        CHECK(!result.requestId.empty());
        CHECK_EQ_INT(env.cloud.deviceCommandCalls, 0);
    }

    {
        CommandsWorld world;
        HostCommandRequest unknown;
        unknown.stableUid[0]                  = 0x77;
        unknown.command.onOff                 = true;
        const HostCommandResult unknownResult = world.runtime->ExecuteCommand(unknown);
        CHECK(unknownResult.status == HostCommandStatus::kUnknownUid);
        CHECK(!unknownResult.ok());
        CHECK(!unknownResult.requestId.empty());
        CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 0);

        // A tombstoned record must not be a command target.
        const std::optional<EntityRecord> lampBefore = world.Lamp();
        CHECK(lampBefore.has_value());
        if (!lampBefore)
        {
            return;
        }
        const StableUid lampUid      = lampBefore->stableUid;
        world.env.cloud.devices.body = DevicesBody({ world.dimmer, world.color, world.sensor });
        CHECK(world.runtime->SynchronizeOnce().ok());
        const std::optional<EntityRecord> gone = world.Lamp();
        CHECK(gone.has_value());
        CHECK(gone && gone->stableUid == lampUid);
        CHECK(gone && !gone->present);
        DeviceCommandRequest lampRequest;
        lampRequest.onOff = true;
        const HostCommandResult tombstoneResult =
            world.runtime->ExecuteCommand(MakeCommandRequest(*gone, lampRequest, "req-tombstone"));
        CHECK(tombstoneResult.status == HostCommandStatus::kNotPresent);
        CHECK(!tombstoneResult.ok());
        CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 0);
    }

    // Pending (not in the catalog) is distinct from unknown and tombstone.
    {
        TestEnv env;
        DeviceSpec pending;
        pending.deviceNo                     = "dev-pending";
        pending.deviceName                   = "Pending Dimmer";
        pending.deviceTypeNo                 = "3-001";
        pending.deviceSubTypeNo              = "3-001-001";
        pending.value                        = "{\"switch\":\"on\"}"; // missing light -> pending
        env.cloud.devices.body               = DevicesBody({ pending });
        std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
        CHECK(runtime->Initialize().ok());
        CHECK(runtime->SynchronizeOnce().ok());
        CHECK_EQ_INT(runtime->PendingCount(), 1);
        CHECK_EQ_INT(runtime->Snapshot().records.size(), 0);

        const std::vector<EntityRecord> pendingRecords = runtime->PendingRecords();
        CHECK_EQ_INT(pendingRecords.size(), 1);
        if (!pendingRecords.empty())
        {
            HostCommandRequest request;
            request.requestId              = "req-pending";
            request.stableUid              = pendingRecords[0].stableUid;
            request.command.onOff          = true;
            const HostCommandResult result = runtime->ExecuteCommand(request);
            CHECK(result.status == HostCommandStatus::kNotPublishable);
            CHECK(!result.ok());
            CHECK_EQ_STR(result.requestId, "req-pending");
        }
        CHECK_EQ_INT(env.cloud.deviceCommandCalls, 0);
    }
}

void TestCloudFailuresAndRequestIds()
{
    CommandsWorld world;
    const std::optional<EntityRecord> dimmer = world.Dimmer();
    CHECK(dimmer.has_value());
    if (!dimmer)
    {
        return;
    }
    const uint64_t revisionBefore = world.runtime->Snapshot().revision;
    DeviceCommandRequest requestCommand;
    requestCommand.onOff             = false;
    requestCommand.brightnessPercent = 15;
    HostCommandRequest request       = MakeCommandRequest(*dimmer, requestCommand, "req-business-failure");

    // Cloud business error -> rejected, with the cloud code preserved.
    world.env.cloud.deviceCommand.body = ApiErrorBody("16001", "device not exists");
    HostCommandResult result           = world.runtime->ExecuteCommand(request);
    CHECK(!result.ok());
    CHECK(result.status == HostCommandStatus::kRejected);
    CHECK(result.cloudError.kind == dxh::duwi::CloudErrorKind::kApi);
    CHECK_EQ_STR(result.cloudError.code, "16001");
    CHECK_EQ_STR(result.cloudError.message, "device not exists");
    CHECK_EQ_INT(result.commandCount, 2);
    CHECK(!result.detail.empty());
    CHECK_EQ_STR(result.requestId, "req-business-failure");

    // Transport error -> indeterminate (the request may have been delivered).
    world.env.cloud.deviceCommand                = FakeReply{};
    world.env.cloud.deviceCommand.transportError = true;
    result                                       = world.runtime->ExecuteCommand(request);
    CHECK(!result.ok());
    CHECK(result.status == HostCommandStatus::kIndeterminate);
    CHECK(result.cloudError.kind == dxh::duwi::CloudErrorKind::kTransport);
    CHECK_EQ_INT(result.commandCount, 2);

    // Protocol error (invalid JSON envelope) -> indeterminate too.
    world.env.cloud.deviceCommand      = FakeReply{};
    world.env.cloud.deviceCommand.body = "this is not json";
    result                             = world.runtime->ExecuteCommand(request);
    CHECK(!result.ok());
    CHECK(result.status == HostCommandStatus::kIndeterminate);
    CHECK(result.cloudError.kind == dxh::duwi::CloudErrorKind::kProtocol);

    // Success afterwards is still accepted and still does not mutate state.
    world.env.cloud.deviceCommand      = FakeReply{};
    world.env.cloud.deviceCommand.body = CommandSuccessBody();
    result                             = world.runtime->ExecuteCommand(request);
    CHECK(result.ok());
    CHECK(result.status == HostCommandStatus::kAccepted);
    CHECK_EQ_STR(result.requestId, "req-business-failure");

    // An empty requestId is generated atomically; two calls are distinct.
    HostCommandRequest autoRequest     = MakeCommandRequest(*dimmer, requestCommand);
    const HostCommandResult firstAuto  = world.runtime->ExecuteCommand(autoRequest);
    const HostCommandResult secondAuto = world.runtime->ExecuteCommand(autoRequest);
    CHECK(firstAuto.ok());
    CHECK(secondAuto.ok());
    CHECK(!firstAuto.requestId.empty());
    CHECK(!secondAuto.requestId.empty());
    CHECK(firstAuto.requestId != secondAuto.requestId);
    CHECK(firstAuto.requestId.rfind("cmd-", 0) == 0);

    // Failure/success paths never changed the entity, revision, availability
    // or the event sink.
    const std::optional<EntityRecord> after = world.Dimmer();
    CHECK(after.has_value());
    CHECK(after && after->state == dimmer->state);
    CHECK(after && after->revision == dimmer->revision);
    CHECK(after && after->availability == dimmer->availability);
    CHECK_EQ_INT(world.runtime->Snapshot().revision, revisionBefore);
    CHECK(world.events.empty());
    CHECK(!world.runtime->PersistencePending());
}

void TestAsyncSubmitAndDrain()
{
    CommandsWorld world;
    const std::optional<EntityRecord> dimmer = world.Dimmer();
    CHECK(dimmer.has_value());
    if (!dimmer)
    {
        return;
    }
    const uint64_t revisionBefore = world.runtime->Snapshot().revision;

    DeviceCommandRequest command;
    command.onOff             = true;
    command.brightnessPercent = 42;

    std::vector<HostCommandResult> results;
    const std::string requestId =
        world.runtime->SubmitCommand(MakeCommandRequest(*dimmer, command, "async-1"),
                                     [&results](const HostCommandResult & result) { results.push_back(result); });
    CHECK_EQ_STR(requestId, "async-1");
    CHECK_EQ_INT(results.size(), 0); // callback never runs on the worker thread

    std::size_t drained = 0;
    for (int attempt = 0; attempt < 1000 && drained == 0; ++attempt)
    {
        drained = world.runtime->DrainCommandCompletions();
        if (drained == 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    CHECK_EQ_INT(drained, 1);
    CHECK_EQ_INT(results.size(), 1);
    if (!results.empty())
    {
        CHECK(results[0].ok());
        CHECK(results[0].status == HostCommandStatus::kAccepted);
        CHECK_EQ_STR(results[0].requestId, "async-1");
        CHECK_EQ_INT(results[0].commandCount, 2);
    }
    CHECK_EQ_INT(world.runtime->PendingCommandCount(), 0);
    CHECK_EQ_INT(world.runtime->DrainCommandCompletions(), 0); // not delivered twice
    CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 1);

    // Two queued submissions run FIFO; callbacks are delivered on the host
    // thread in that order.
    std::vector<std::string> order;
    const std::string firstId =
        world.runtime->SubmitCommand(MakeCommandRequest(*dimmer, command, "async-a"),
                                     [&order](const HostCommandResult & result) { order.push_back(result.requestId); });
    const std::string secondId =
        world.runtime->SubmitCommand(MakeCommandRequest(*dimmer, command, "async-b"),
                                     [&order](const HostCommandResult & result) { order.push_back(result.requestId); });
    CHECK_EQ_STR(firstId, "async-a");
    CHECK_EQ_STR(secondId, "async-b");

    for (int attempt = 0; attempt < 1000 && order.size() < 2; ++attempt)
    {
        world.runtime->DrainCommandCompletions();
        if (order.size() < 2)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    CHECK_EQ_INT(order.size(), 2);
    if (order.size() == 2)
    {
        CHECK_EQ_STR(order[0], "async-a");
        CHECK_EQ_STR(order[1], "async-b");
    }
    CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 3);
    CHECK_EQ_INT(world.runtime->PendingCommandCount(), 0);

    // A validation failure goes through the same completion queue (host
    // thread), consumes no HTTP call and is distinguishable.
    const std::optional<EntityRecord> lamp = world.Lamp();
    CHECK(lamp.has_value());
    if (lamp)
    {
        DeviceCommandRequest unsupported;
        unsupported.brightnessPercent = 10;
        std::vector<HostCommandResult> errors;
        const std::string errorId =
            world.runtime->SubmitCommand(MakeCommandRequest(*lamp, unsupported, "async-unsupported"),
                                         [&errors](const HostCommandResult & result) { errors.push_back(result); });
        CHECK_EQ_STR(errorId, "async-unsupported");
        for (int attempt = 0; attempt < 1000 && errors.empty(); ++attempt)
        {
            world.runtime->DrainCommandCompletions();
            if (errors.empty())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        CHECK_EQ_INT(errors.size(), 1);
        if (!errors.empty())
        {
            CHECK(errors[0].status == HostCommandStatus::kUnsupported);
            CHECK_EQ_STR(errors[0].requestId, "async-unsupported");
        }
    }
    CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 3); // no extra request

    // Async commands also never mutate state/revision or emit entity events.
    const std::optional<EntityRecord> after = world.Dimmer();
    CHECK(after && after->state == dimmer->state);
    CHECK(after && after->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(after && after->revision == dimmer->revision);
    CHECK_EQ_INT(world.runtime->Snapshot().revision, revisionBefore);
    CHECK(world.events.empty());
    CHECK(!world.runtime->PersistencePending());
}

void TestSubmitWhileWorkerBlockedThenStop()
{
    CommandsWorld world;
    const std::optional<EntityRecord> dimmer = world.Dimmer();
    CHECK(dimmer.has_value());
    if (!dimmer)
    {
        return;
    }
    const uint64_t revisionBefore = world.runtime->Snapshot().revision;

    std::mutex gateMutex;
    std::condition_variable gateCondition;
    bool entered = false;
    bool release = false;
    int handled  = 0;

    world.env.cloud.deviceCommandOverride = [&](const dxh::duwi::HttpRequest & request) -> dxh::duwi::HttpResult {
        (void) request;
        {
            std::unique_lock<std::mutex> lock(gateMutex);
            ++handled;
            entered = true;
            gateCondition.notify_all();
            gateCondition.wait(lock, [&release] { return release; });
        }
        dxh::duwi::HttpResult result;
        result.response.statusCode   = 200;
        result.response.reasonPhrase = "OK";
        result.response.body         = CommandSuccessBody();
        return result;
    };

    DeviceCommandRequest command;
    command.onOff             = false;
    command.brightnessPercent = 10;

    std::vector<HostCommandResult> results;
    const std::string firstId =
        world.runtime->SubmitCommand(MakeCommandRequest(*dimmer, command, "async-stop-1"),
                                     [&results](const HostCommandResult & result) { results.push_back(result); });
    CHECK_EQ_STR(firstId, "async-stop-1");

    {
        std::unique_lock<std::mutex> lock(gateMutex);
        gateCondition.wait_for(lock, std::chrono::seconds(2), [&entered] { return entered; });
        CHECK(entered);
    }

    // While the first is in-flight, a second submission queues behind it.
    const std::string secondId =
        world.runtime->SubmitCommand(MakeCommandRequest(*dimmer, command, "async-stop-2"),
                                     [&results](const HostCommandResult & result) { results.push_back(result); });
    CHECK_EQ_STR(secondId, "async-stop-2");
    CHECK(world.runtime->PendingCommandCount() >= 2);
    CHECK_EQ_INT(results.size(), 0);

    // Stop() must wait for the worker (and its queued work), not just detach
    // it.  Release the blocked transport from another thread.
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::lock_guard<std::mutex> lock(gateMutex);
        release = true;
        gateCondition.notify_all();
    });
    const HostRuntimeStatus stopStatus = world.runtime->Stop();
    releaser.join();
    CHECK(stopStatus.ok());
    CHECK(!world.runtime->IsInitialized());
    CHECK_EQ_INT(handled, 2);
    CHECK_EQ_INT(world.env.cloud.deviceCommandCalls, 2);

    // Both completed results remain queued after Stop for the host to drain.
    CHECK_EQ_INT(world.runtime->PendingCommandCount(), 2);
    CHECK_EQ_INT(results.size(), 0);
    CHECK(world.runtime->SubmitCommand(MakeCommandRequest(*dimmer, command, "after-stop"), {}).empty());
    CHECK_EQ_INT(world.runtime->DrainCommandCompletions(), 2);
    CHECK_EQ_INT(results.size(), 2);
    if (results.size() == 2)
    {
        CHECK(results[0].ok());
        CHECK(results[1].ok());
        CHECK_EQ_STR(results[0].requestId, "async-stop-1");
        CHECK_EQ_STR(results[1].requestId, "async-stop-2");
    }
    CHECK_EQ_INT(world.runtime->PendingCommandCount(), 0);
    CHECK_EQ_INT(world.runtime->DrainCommandCompletions(), 0);
    CHECK(world.events.empty());
    CHECK_EQ_INT(world.runtime->Snapshot().revision, 0); // stopped: Snapshot() is empty
    CHECK_EQ_INT(revisionBefore, 5);                     // 4 devices + 1 group were in the catalog
}

} // namespace

int main()
{
    TestCommandWireBodiesAndAcceptedDoesNotChangeState();
    TestBuilderValidationRejections();
    TestUnknownPendingTombstoneAndNotInitialized();
    TestCloudFailuresAndRequestIds();
    TestAsyncSubmitAndDrain();
    TestSubmitWhileWorkerBlockedThenStop();

    std::printf("host-runtime command tests: %d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
