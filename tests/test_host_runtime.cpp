/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for HostRuntime phase 1: the synchronous cloud snapshot
 * synchronization core.  No network and no real cloud: CloudApiOptions::
 * transport is injected with a tiny in-process fake that returns scripted
 * JSON envelopes, and SQLite is a real temporary file.
 *
 * Covered:
 *   - first HostLogin + GetDevices("1") + GetDeviceGroups("1"), mapped state,
 *     profile, name, online and snapshot/event delivery;
 *   - repeated SynchronizeOnce with unchanged input does not change a record,
 *     its revision or the snapshot revision (and HostLogin is called once);
 *   - name / online / state updates, partial state merge (missing fields do
 *     not clear existing values), disappearance -> present=false and
 *     reappearance under the same stableUid for devices and groups;
 *   - transport / protocol / API / mapping / profile-change failures keep the
 *     last valid record, persist availability=kStale and return an error;
 *   - stableUid allocation and persistence across restarts with a new
 *     hostEpoch; loaded records are stale until a fresh sync;
 *   - isUse != 1 filtering (including tombstoning an existing record);
 *   - pending entities with non-publishable state: stableUid reserved and
 *     persisted, not in Snapshot()/events, published later under the same
 *     stableUid;
 *   - persistence failure (real SQLite trigger) reports kPersistenceFailed,
 *     retains the dirty set, suppresses events until the retry succeeds, and
 *     FlushPendingWrites()/the next SynchronizeOnce() retry the batch;
 *   - event sink reentrancy (kBusy), snapshot inside a sink, sink replacement
 *     from inside a callback without losing remaining events;
 *   - MakeHostRuntimeOptions() wiring of HostConfig/AppConfig through
 *     dxh::platform::MakeCloudApiOptions().
 *
 * Manual build & run (from the repository root; C++17):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_host_runtime.cpp \
 *       src/host/HostRuntime.cpp src/host/LanUdpService.cpp \
 *       src/host/DeviceCommandBuilder.cpp src/host/RpsClient.cpp \
 *       src/host/EntityCatalog.cpp \
 *       src/host/StateStore.cpp src/host/DeviceStateMapper.cpp \
 *       src/model/EntityTypes.cpp src/model/UnitConversions.cpp \
 *       src/model/ProfileValidation.cpp \
 *       src/platform/SecureRandom.cpp src/platform/HostConfig.cpp \
 *       src/platform/AppConfig.cpp \
 *       src/duwi/CloudApi.cpp src/duwi/WebSocketClient.cpp \
 *       src/duwi/JsonValue.cpp \
 *       src/duwi/Signatures.cpp src/duwi/Json.cpp src/duwi/Crypto.cpp \
 *       src/duwi/HttpClient.cpp src/duwi/Url.cpp \
 *       src/duwi/NetInternal.cpp src/duwi/UdpPackage.cpp \
 *       -lsqlite3 -lssl -lcrypto -pthread \
 *       -o out/tests/dxh-host-runtime-tests
 *   ./out/tests/dxh-host-runtime-tests
 *
 * Requirements: SQLite 3 dev headers/library (-lsqlite3), OpenSSL
 * libssl+libcrypto (-lssl -lcrypto, used by CloudApi/HttpClient and
 * HostConfig/AppConfig decrypt), pthread (-pthread).  On this macOS host
 * (Homebrew OpenSSL/SQLite are not on the default search path) the command
 * needs these extra flags before the libraries:
 *   -I/opt/homebrew/opt/openssl/include -I/opt/homebrew/opt/sqlite/include \
 *   -L/opt/homebrew/opt/openssl/lib -L/opt/homebrew/opt/sqlite/lib \
 *   -Wl,-rpath,/opt/homebrew/opt/openssl/lib \
 *   -Wl,-rpath,/opt/homebrew/opt/sqlite/lib
 * On Linux install libssl-dev libsqlite3-dev and omit the Homebrew prefixes.
 * EndpointIdAllocator is not used by phase 1 (no endpoint publication yet)
 * and is intentionally not part of this command.
 *
 * The test prints "<n> checks, <m> failure(s)" and exits non-zero on failure.
 */

#include <sqlite3.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duwi/CloudApi.h"
#include "duwi/HttpClient.h"
#include "duwi/Json.h"
#include "host/HostRuntime.h"
#include "model/EntityTypes.h"
#include "model/ProfileValidation.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"

namespace {

using dxh::host::CatalogSnapshot;
using dxh::host::HostRuntime;
using dxh::host::HostRuntimeErrorCode;
using dxh::host::HostRuntimeOptions;
using dxh::host::HostRuntimeStatus;
using dxh::host::HostRuntimeSyncResult;
using dxh::host::UpdateResult;
using dxh::model::Availability;
using dxh::model::EntityKind;
using dxh::model::EntityRecord;
using dxh::model::EntityState;
using dxh::model::OnlineState;
using dxh::model::ProfileId;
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
        std::string pattern = "/tmp/dxh-host-runtime-XXXXXX";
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
// fake cloud transport: scripted JSON envelopes, keyed by request URL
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

SourceKey DeviceSource(const DeviceSpec & device)
{
    SourceKey key;
    key.kind             = EntityKind::kDevice;
    key.houseNo          = device.houseNo;
    key.terminalSequence = device.terminalSequence;
    key.routeNum         = static_cast<uint32_t>(device.routeNum);
    key.objectNo         = device.deviceNo;
    return key;
}

SourceKey GroupSource(const GroupSpec & group)
{
    SourceKey key;
    key.kind             = EntityKind::kGroup;
    key.houseNo          = group.houseNo;
    key.terminalSequence = std::string();
    key.routeNum         = 0;
    key.objectNo         = group.deviceGroupNo;
    return key;
}

// ---------------------------------------------------------------------------
// fixture: temp DB, scripted cloud, deterministic hostEpoch/stableUid queues
// ---------------------------------------------------------------------------

struct TestEnv
{
    TempFile db;
    FakeCloud cloud;
    std::deque<dxh::model::StableUid> uidPool;
    std::deque<std::string> epochs;

    TestEnv()
    {
        cloud.login.body   = LoginSuccessBody();
        cloud.devices.body = DevicesBody({});
        cloud.groups.body  = GroupsBody({});
        for (int index = 0; index < 64; ++index)
        {
            StableUid uid{};
            uid[0]  = 0xA5;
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

bool HasEventFor(const std::vector<std::shared_ptr<const EntityRecord>> & events, const StableUid & uid)
{
    for (const auto & record : events)
    {
        if (record && record->stableUid == uid)
        {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

void TestFirstSnapshotSyncAndRestart()
{
    TestEnv env;

    DeviceSpec lamp;
    lamp.deviceNo   = "dev-lamp";
    lamp.deviceName = "Lamp One";

    DeviceSpec dimmer;
    dimmer.deviceNo        = "dev-dimmer";
    dimmer.deviceName      = "Dimmable One";
    dimmer.deviceTypeNo    = "3-001";
    dimmer.deviceSubTypeNo = "3-001-001";
    dimmer.value           = "{\"switch\":\"on\",\"light\":65}";
    dimmer.isOnline        = false;

    GroupSpec group;
    group.deviceGroupNo   = "grp-light";
    group.deviceGroupName = "Group Light";
    group.deviceGroupType = "Light";
    group.value           = "{\"switch\":\"on\",\"light\":80,\"online\":true}";

    env.cloud.devices.body = DevicesBody({ lamp, dimmer });
    env.cloud.groups.body  = GroupsBody({ group });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(!runtime->IsInitialized());
    CHECK(runtime->Snapshot().records.empty());

    const HostRuntimeStatus initStatus = runtime->Initialize();
    CHECK(initStatus.ok());
    CHECK(runtime->IsInitialized());
    CHECK(runtime->Initialize().code == HostRuntimeErrorCode::kAlreadyInitialized);
    CHECK_EQ_STR(runtime->HostEpoch(), "epoch-1");
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 0);
    CHECK_EQ_INT(runtime->Snapshot().revision, 0);
    CHECK_EQ_STR(runtime->Snapshot().hostEpoch, "epoch-1");
    CHECK(runtime->PendingCount() == 0);

    std::vector<std::shared_ptr<const EntityRecord>> events;
    runtime->SetEventSink([&events](std::shared_ptr<const EntityRecord> record) { events.push_back(std::move(record)); });

    const HostRuntimeSyncResult first = runtime->SynchronizeOnce();
    CHECK(first.ok());
    CHECK(first.status.detail.empty());
    CHECK_EQ_INT(first.stats.devicesListed, 2);
    CHECK_EQ_INT(first.stats.groupsListed, 1);
    CHECK_EQ_INT(first.stats.created, 3);
    CHECK_EQ_INT(first.stats.devicesSkippedByIsUse, 0);
    CHECK_EQ_INT(env.cloud.loginCalls, 1);
    CHECK_EQ_INT(env.cloud.deviceCalls, 1);
    CHECK_EQ_INT(env.cloud.groupCalls, 1);

    const CatalogSnapshot snapshot = runtime->Snapshot();
    CHECK_EQ_STR(snapshot.hostEpoch, "epoch-1");
    CHECK_EQ_INT(snapshot.records.size(), 3);
    CHECK_EQ_INT(snapshot.revision, 3);
    CHECK_EQ_INT(first.snapshotRevision, snapshot.revision);
    CHECK_EQ_INT(events.size(), 3);
    for (const auto & record : events)
    {
        CHECK(record != nullptr);
        if (record)
        {
            CHECK_EQ_STR(record->hostEpoch, "epoch-1");
            CHECK_EQ_INT(record->revision, 1);
        }
    }

    const std::optional<EntityRecord> lampRecord = runtime->FindBySource(DeviceSource(lamp));
    CHECK(lampRecord.has_value());
    CHECK(lampRecord && lampRecord->stableUid != StableUid{});
    CHECK(lampRecord && lampRecord->profile == ProfileId::kOnOffLight);
    CHECK(lampRecord && lampRecord->name == "Lamp One");
    CHECK(lampRecord && lampRecord->online == OnlineState::kOnline);
    CHECK(lampRecord && lampRecord->state.onOff == std::optional<bool>(true));
    CHECK(lampRecord && !lampRecord->state.brightnessPercent.has_value());
    CHECK(lampRecord && lampRecord->present);
    CHECK(lampRecord && lampRecord->availability == Availability::kFresh);
    CHECK(lampRecord && lampRecord->sourceTypeNo == "1-001");
    CHECK(lampRecord && lampRecord->sourceSubTypeNo == "1-001-001");
    CHECK(lampRecord && lampRecord->kind == EntityKind::kDevice);
    CHECK_EQ_INT(lampRecord ? lampRecord->revision : 0, 1);
    CHECK(lampRecord && HasEventFor(events, lampRecord->stableUid));

    const std::optional<EntityRecord> dimmerRecord = runtime->FindBySource(DeviceSource(dimmer));
    CHECK(dimmerRecord.has_value());
    CHECK(dimmerRecord && dimmerRecord->profile == ProfileId::kDimmableLight);
    CHECK(dimmerRecord && dimmerRecord->name == "Dimmable One");
    CHECK(dimmerRecord && dimmerRecord->online == OnlineState::kOffline);
    CHECK(dimmerRecord && dimmerRecord->state.onOff == std::optional<bool>(true));
    CHECK(dimmerRecord && dimmerRecord->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(dimmerRecord && dimmerRecord->state.temperatureCentiC == std::nullopt);
    CHECK(dimmerRecord && dimmerRecord->availability == Availability::kFresh);

    const std::optional<EntityRecord> groupRecord = runtime->FindBySource(GroupSource(group));
    CHECK(groupRecord.has_value());
    CHECK(groupRecord && groupRecord->kind == EntityKind::kGroup);
    CHECK(groupRecord && groupRecord->profile == ProfileId::kDimmableLight);
    CHECK(groupRecord && groupRecord->name == "Group Light");
    CHECK(groupRecord && groupRecord->online == OnlineState::kOnline);
    CHECK(groupRecord && groupRecord->state.onOff == std::optional<bool>(true));
    CHECK(groupRecord && groupRecord->state.brightnessPercent == std::optional<uint8_t>(80));
    CHECK(groupRecord && groupRecord->availability == Availability::kFresh);

    if (!lampRecord || !dimmerRecord || !groupRecord)
    {
        return;
    }

    const StableUid lampUid   = lampRecord->stableUid;
    const StableUid dimmerUid = dimmerRecord->stableUid;
    const StableUid groupUid  = groupRecord->stableUid;
    CHECK(lampUid != dimmerUid);
    CHECK(lampUid != groupUid);
    CHECK(dimmerUid != groupUid);

    // Second identical sync: no record/revision change, no extra events, no
    // second HostLogin.
    const uint64_t revisionAfterFirst  = runtime->Snapshot().revision;
    const size_t eventsAfterFirst      = events.size();
    const HostRuntimeSyncResult second = runtime->SynchronizeOnce();
    CHECK(second.ok());
    CHECK_EQ_INT(second.stats.created, 0);
    CHECK_EQ_INT(second.stats.updated, 0);
    CHECK_EQ_INT(second.stats.unchanged, 3);
    CHECK_EQ_INT(second.snapshotRevision, revisionAfterFirst);
    CHECK_EQ_INT(runtime->Snapshot().revision, revisionAfterFirst);
    CHECK_EQ_INT(events.size(), eventsAfterFirst);
    CHECK_EQ_INT(env.cloud.loginCalls, 1);
    CHECK_EQ_INT(env.cloud.deviceCalls, 2);
    CHECK_EQ_INT(env.cloud.groupCalls, 2);
    CHECK(runtime->Find(lampUid).has_value());
    CHECK(runtime->Find(lampUid) && runtime->Find(lampUid)->revision == 1);

    // Stop, then a new runtime instance with a new hostEpoch on the same DB.
    CHECK(runtime->Stop().ok());
    CHECK(!runtime->IsInitialized());
    runtime.reset();

    const int loginCallsBeforeRestart      = env.cloud.loginCalls;
    std::unique_ptr<HostRuntime> restarted = env.MakeRuntime();
    int initCallbacks                      = 0;
    restarted->SetEventSink([&initCallbacks](std::shared_ptr<const EntityRecord>) { ++initCallbacks; });
    const HostRuntimeStatus restoreStatus = restarted->Initialize();
    CHECK(restoreStatus.ok());
    CHECK_EQ_STR(restarted->HostEpoch(), "epoch-2");
    CHECK_EQ_INT(initCallbacks, 0); // restore is a snapshot, not an event stream

    const CatalogSnapshot restored = restarted->Snapshot();
    CHECK_EQ_STR(restored.hostEpoch, "epoch-2");
    CHECK_EQ_INT(restored.records.size(), 3);
    CHECK_EQ_INT(restored.revision, 3);
    for (const EntityRecord & record : restored.records)
    {
        CHECK(record.availability == Availability::kStale);
        CHECK_EQ_INT(record.revision, 1); // catalog re-assigned it for the new epoch
        CHECK(record.present);
    }
    const std::optional<EntityRecord> restoredLamp = restarted->FindBySource(DeviceSource(lamp));
    CHECK(restoredLamp.has_value());
    CHECK(restoredLamp && restoredLamp->stableUid == lampUid);
    CHECK(restoredLamp && restoredLamp->name == "Lamp One");
    CHECK(restoredLamp && restoredLamp->availability == Availability::kStale);
    const std::optional<EntityRecord> restoredDimmer = restarted->FindBySource(DeviceSource(dimmer));
    CHECK(restoredDimmer && restoredDimmer->stableUid == dimmerUid);
    CHECK(restoredDimmer && restoredDimmer->state.brightnessPercent == std::optional<uint8_t>(65));
    const std::optional<EntityRecord> restoredGroup = restarted->FindBySource(GroupSource(group));
    CHECK(restoredGroup && restoredGroup->stableUid == groupUid);

    // A fresh sync makes the cached records fresh again and keeps every UID.
    int syncEvents = 0;
    restarted->SetEventSink([&syncEvents](std::shared_ptr<const EntityRecord>) { ++syncEvents; });
    const HostRuntimeSyncResult afterRestart = restarted->SynchronizeOnce();
    CHECK(afterRestart.ok());
    CHECK_EQ_INT(afterRestart.stats.created, 0);
    CHECK_EQ_INT(afterRestart.stats.updated, 3);
    CHECK_EQ_INT(afterRestart.stats.tombstoned, 0);
    CHECK_EQ_INT(env.cloud.loginCalls, loginCallsBeforeRestart + 1);
    CHECK_EQ_INT(syncEvents, 3); // availability stale -> fresh, one event per record
    CHECK(restarted->FindBySource(DeviceSource(lamp)) && restarted->FindBySource(DeviceSource(lamp))->stableUid == lampUid);
    CHECK(restarted->FindBySource(DeviceSource(dimmer)) && restarted->FindBySource(DeviceSource(dimmer))->stableUid == dimmerUid);
    CHECK(restarted->FindBySource(GroupSource(group)) && restarted->FindBySource(GroupSource(group))->stableUid == groupUid);
    CHECK(restarted->Find(lampUid) && restarted->Find(lampUid)->availability == Availability::kFresh);
    CHECK(restarted->FindBySource(DeviceSource(lamp)) &&
          restarted->FindBySource(DeviceSource(lamp))->state.onOff == std::optional<bool>(true));
    CHECK_EQ_INT(restarted->Snapshot().records.size(), 3);
}

void TestUpdatesMergeTombstonesAndResurrection()
{
    TestEnv env;
    DeviceSpec lamp;
    lamp.deviceNo = "dev-lamp";
    DeviceSpec dimmer;
    dimmer.deviceNo        = "dev-dimmer";
    dimmer.deviceName      = "Dimmer";
    dimmer.deviceTypeNo    = "3-001";
    dimmer.deviceSubTypeNo = "3-001-001";
    dimmer.value           = "{\"switch\":\"on\",\"light\":65}";
    GroupSpec group;
    group.deviceGroupNo   = "grp-1";
    group.deviceGroupName = "Group";
    group.deviceGroupType = "Light";

    env.cloud.devices.body = DevicesBody({ lamp, dimmer });
    env.cloud.groups.body  = GroupsBody({ group });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());
    int events = 0;
    runtime->SetEventSink([&events](std::shared_ptr<const EntityRecord>) { ++events; });
    CHECK(runtime->SynchronizeOnce().ok());

    const std::optional<EntityRecord> initialLamp = runtime->FindBySource(DeviceSource(lamp));
    CHECK(initialLamp.has_value());
    CHECK(initialLamp && initialLamp->state.onOff == std::optional<bool>(true));
    const StableUid lampUid                        = initialLamp ? initialLamp->stableUid : StableUid{};
    const std::optional<EntityRecord> initialGroup = runtime->FindBySource(GroupSource(group));
    const StableUid groupUid                       = initialGroup ? initialGroup->stableUid : StableUid{};
    CHECK(initialGroup.has_value());
    const uint64_t revBefore = runtime->Snapshot().revision;
    const int eventsBefore   = events;

    // Rename + state + online change on an existing entity, through the catalog.
    lamp.deviceName                     = "Lamp Renamed";
    lamp.value                          = "{\"switch\":\"off\"}";
    lamp.isOnline                       = false;
    env.cloud.devices.body              = DevicesBody({ lamp, dimmer });
    const HostRuntimeSyncResult renamed = runtime->SynchronizeOnce();
    CHECK(renamed.ok());
    CHECK_EQ_INT(renamed.stats.updated, 1);
    CHECK_EQ_INT(renamed.stats.unchanged, 2);
    CHECK(runtime->Snapshot().revision > revBefore);
    const std::optional<EntityRecord> renamedLamp = runtime->FindBySource(DeviceSource(lamp));
    CHECK(renamedLamp.has_value());
    CHECK(renamedLamp && renamedLamp->stableUid == lampUid);
    CHECK(renamedLamp && renamedLamp->name == "Lamp Renamed");
    CHECK(renamedLamp && renamedLamp->state.onOff == std::optional<bool>(false));
    CHECK(renamedLamp && renamedLamp->online == OnlineState::kOffline);
    CHECK(renamedLamp && renamedLamp->present);
    CHECK(renamedLamp && renamedLamp->availability == Availability::kFresh);
    CHECK(renamedLamp && renamedLamp->revision > 1);
    CHECK(events > eventsBefore);

    // Missing fields in a later value must not clear existing state.
    dimmer.value                        = "{\"switch\":\"off\"}"; // no "light" key
    env.cloud.devices.body              = DevicesBody({ lamp, dimmer });
    const HostRuntimeSyncResult partial = runtime->SynchronizeOnce();
    CHECK(partial.ok());
    const std::optional<EntityRecord> partialDimmer = runtime->FindBySource(DeviceSource(dimmer));
    CHECK(partialDimmer.has_value());
    CHECK(partialDimmer && partialDimmer->state.onOff == std::optional<bool>(false));
    CHECK(partialDimmer && partialDimmer->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(partialDimmer && partialDimmer->name == "Dimmer"); // empty name is not supplied

    // A whitespace-only name is still supplied and must be applied.
    dimmer.deviceName      = " ";
    env.cloud.devices.body = DevicesBody({ lamp, dimmer });
    CHECK(runtime->SynchronizeOnce().ok());
    CHECK(runtime->FindBySource(DeviceSource(dimmer)) && runtime->FindBySource(DeviceSource(dimmer))->name == " ");

    // Device disappears -> tombstone, stableUid retained.
    env.cloud.devices.body                  = DevicesBody({ dimmer });
    const HostRuntimeSyncResult disappeared = runtime->SynchronizeOnce();
    CHECK(disappeared.ok());
    CHECK_EQ_INT(disappeared.stats.tombstoned, 1);
    const std::optional<EntityRecord> goneLamp = runtime->FindBySource(DeviceSource(lamp));
    CHECK(goneLamp.has_value());
    CHECK(goneLamp && !goneLamp->present);
    CHECK(goneLamp && goneLamp->stableUid == lampUid);
    CHECK(goneLamp && goneLamp->availability == Availability::kStale);
    CHECK(goneLamp && goneLamp->state.onOff == std::optional<bool>(false));
    CHECK(goneLamp && goneLamp->name == "Lamp Renamed");
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 3); // tombstones stay in the snapshot
    CHECK(runtime->Find(lampUid).has_value());

    // Group disappears -> tombstone too.
    env.cloud.groups.body                 = GroupsBody({});
    const HostRuntimeSyncResult groupGone = runtime->SynchronizeOnce();
    CHECK(groupGone.ok());
    CHECK_EQ_INT(groupGone.stats.tombstoned, 1);
    CHECK(runtime->FindBySource(GroupSource(group)) && !runtime->FindBySource(GroupSource(group))->present);
    CHECK(runtime->FindBySource(GroupSource(group)) && runtime->FindBySource(GroupSource(group))->stableUid == groupUid);

    // Both reappear -> same stableUid, present again, fresh again.
    lamp.deviceName                        = "Lamp Renamed";
    lamp.value                             = "{\"switch\":\"on\"}";
    lamp.isOnline                          = true;
    env.cloud.devices.body                 = DevicesBody({ lamp, dimmer });
    env.cloud.groups.body                  = GroupsBody({ group });
    const HostRuntimeSyncResult reappeared = runtime->SynchronizeOnce();
    CHECK(reappeared.ok());
    CHECK_EQ_INT(reappeared.stats.restored, 2);
    CHECK_EQ_INT(reappeared.stats.created, 0);
    const std::optional<EntityRecord> backLamp = runtime->FindBySource(DeviceSource(lamp));
    CHECK(backLamp.has_value());
    CHECK(backLamp && backLamp->stableUid == lampUid);
    CHECK(backLamp && backLamp->present);
    CHECK(backLamp && backLamp->availability == Availability::kFresh);
    CHECK(backLamp && backLamp->state.onOff == std::optional<bool>(true));
    CHECK(backLamp && backLamp->name == "Lamp Renamed");
    const std::optional<EntityRecord> backGroup = runtime->FindBySource(GroupSource(group));
    CHECK(backGroup.has_value());
    CHECK(backGroup && backGroup->stableUid == groupUid);
    CHECK(backGroup && backGroup->present);
    CHECK(backGroup && backGroup->availability == Availability::kFresh);

    // An unchanged sync after the resurrection must not bump anything.
    const uint64_t revAfterReappear       = runtime->Snapshot().revision;
    const int eventsAfterReappear         = events;
    const HostRuntimeSyncResult unchanged = runtime->SynchronizeOnce();
    CHECK(unchanged.ok());
    CHECK_EQ_INT(unchanged.stats.updated, 0);
    CHECK_EQ_INT(unchanged.stats.unchanged, 3);
    CHECK_EQ_INT(runtime->Snapshot().revision, revAfterReappear);
    CHECK_EQ_INT(events, eventsAfterReappear);
}

void TestTombstonePersistsAcrossRestart()
{
    TestEnv env;
    DeviceSpec lamp;
    lamp.deviceNo          = "dev-lamp";
    env.cloud.devices.body = DevicesBody({ lamp });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());
    CHECK(runtime->SynchronizeOnce().ok());
    const std::optional<EntityRecord> before = runtime->FindBySource(DeviceSource(lamp));
    CHECK(before.has_value());
    const StableUid uid = before ? before->stableUid : StableUid{};

    env.cloud.devices.body           = DevicesBody({});
    const HostRuntimeSyncResult gone = runtime->SynchronizeOnce();
    CHECK(gone.ok());
    CHECK_EQ_INT(gone.stats.tombstoned, 1);
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && !runtime->FindBySource(DeviceSource(lamp))->present);
    CHECK(runtime->Stop().ok());
    runtime.reset();

    std::unique_ptr<HostRuntime> restarted = env.MakeRuntime();
    CHECK(restarted->Initialize().ok());
    const std::optional<EntityRecord> restored = restarted->FindBySource(DeviceSource(lamp));
    CHECK(restored.has_value());
    CHECK(restored && restored->stableUid == uid);
    CHECK(restored && !restored->present);
    CHECK(restored && restored->availability == Availability::kStale);
    CHECK(restarted->Snapshot().records.size() == 1);
    CHECK(restarted->Snapshot().records[0].stableUid == uid);
    CHECK(!restarted->Snapshot().records[0].present);

    // Reappearing after a restart still uses the original stableUid.
    env.cloud.devices.body                    = DevicesBody({ lamp });
    const HostRuntimeSyncResult restoredAgain = restarted->SynchronizeOnce();
    CHECK(restoredAgain.ok());
    CHECK_EQ_INT(restoredAgain.stats.restored, 1);
    CHECK(restarted->FindBySource(DeviceSource(lamp)) && restarted->FindBySource(DeviceSource(lamp))->stableUid == uid);
    CHECK(restarted->FindBySource(DeviceSource(lamp)) && restarted->FindBySource(DeviceSource(lamp))->present);
}

void TestCloudFailuresKeepLastValidState()
{
    TestEnv env;
    DeviceSpec lamp;
    lamp.deviceNo   = "dev-lamp";
    lamp.deviceName = "Lamp One";
    DeviceSpec dimmer;
    dimmer.deviceNo        = "dev-dimmer";
    dimmer.deviceName      = "Dimmer";
    dimmer.deviceTypeNo    = "3-001";
    dimmer.deviceSubTypeNo = "3-001-001";
    dimmer.value           = "{\"switch\":\"on\",\"light\":65}";
    GroupSpec group;
    group.deviceGroupNo   = "grp-1";
    group.deviceGroupName = "Group";
    group.deviceGroupType = "Light";

    env.cloud.devices.body = DevicesBody({ lamp, dimmer });
    env.cloud.groups.body  = GroupsBody({ group });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());
    int events = 0;
    runtime->SetEventSink([&events](std::shared_ptr<const EntityRecord>) { ++events; });
    CHECK(runtime->SynchronizeOnce().ok());
    const std::optional<EntityRecord> lampRecord = runtime->FindBySource(DeviceSource(lamp));
    CHECK(lampRecord.has_value());
    const StableUid lampUid      = lampRecord ? lampRecord->stableUid : StableUid{};
    const int eventsAfterSuccess = events;

    // Transport failure on GetDevices.
    env.cloud.devices.transportError             = true;
    const HostRuntimeSyncResult transportFailure = runtime->SynchronizeOnce();
    CHECK(!transportFailure.ok());
    CHECK(transportFailure.status.code == HostRuntimeErrorCode::kDevicesFetchFailed);
    CHECK(transportFailure.status.cloudError.kind == dxh::duwi::CloudErrorKind::kTransport);
    CHECK_EQ_INT(env.cloud.loginCalls, 1);
    CHECK_EQ_INT(env.cloud.deviceCalls, 2);
    CHECK_EQ_INT(env.cloud.groupCalls, 1); // device failure stops before groups
    CHECK(runtime->Snapshot().records.size() == 3);
    for (const EntityRecord & record : runtime->Snapshot().records)
    {
        CHECK(record.present);
        CHECK(record.availability == Availability::kStale);
    }
    const std::optional<EntityRecord> staleLamp = runtime->FindBySource(DeviceSource(lamp));
    CHECK(staleLamp && staleLamp->name == "Lamp One");
    CHECK(staleLamp && staleLamp->stableUid == lampUid);
    CHECK(staleLamp && staleLamp->state.onOff == std::optional<bool>(true));
    CHECK(staleLamp && staleLamp->availability == Availability::kStale);
    CHECK(staleLamp && staleLamp->present);
    CHECK(events > eventsAfterSuccess); // availability updates are real changes
    CHECK(!runtime->PersistencePending());

    // Recovery returns to fresh and does not duplicate anything.
    env.cloud.devices.transportError      = false;
    const HostRuntimeSyncResult recovered = runtime->SynchronizeOnce();
    CHECK(recovered.ok());
    CHECK_EQ_INT(recovered.stats.created, 0);
    CHECK_EQ_INT(recovered.stats.updated, 3); // availability stale -> fresh
    CHECK_EQ_INT(recovered.stats.unchanged, 0);
    CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
          runtime->FindBySource(DeviceSource(lamp))->availability == Availability::kFresh);

    // Protocol error (body is not JSON).
    env.cloud.devices.body                      = "this is not json";
    const HostRuntimeSyncResult protocolFailure = runtime->SynchronizeOnce();
    CHECK(!protocolFailure.ok());
    CHECK(protocolFailure.status.code == HostRuntimeErrorCode::kDevicesFetchFailed);
    CHECK(protocolFailure.status.cloudError.kind == dxh::duwi::CloudErrorKind::kProtocol);
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && runtime->FindBySource(DeviceSource(lamp))->name == "Lamp One");
    CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
          runtime->FindBySource(DeviceSource(lamp))->availability == Availability::kStale);

    // API business error.
    env.cloud.devices.body                 = ApiErrorBody("13001", "house not authorized");
    const HostRuntimeSyncResult apiFailure = runtime->SynchronizeOnce();
    CHECK(!apiFailure.ok());
    CHECK(apiFailure.status.code == HostRuntimeErrorCode::kDevicesFetchFailed);
    CHECK(apiFailure.status.cloudError.kind == dxh::duwi::CloudErrorKind::kApi);
    CHECK_EQ_STR(apiFailure.status.cloudError.code, "13001");
    CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
          runtime->FindBySource(DeviceSource(lamp))->availability == Availability::kStale);

    // Recover, then fail GetDeviceGroups after a device name change: nothing
    // from the successful device list may be applied.
    env.cloud.devices.body = DevicesBody({ lamp, dimmer });
    CHECK(runtime->SynchronizeOnce().ok());
    CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
          runtime->FindBySource(DeviceSource(lamp))->availability == Availability::kFresh);

    lamp.deviceName                          = "SHOULD NOT APPLY";
    env.cloud.devices.body                   = DevicesBody({ lamp, dimmer });
    env.cloud.groups.transportError          = true;
    const HostRuntimeSyncResult groupFailure = runtime->SynchronizeOnce();
    CHECK(!groupFailure.ok());
    CHECK(groupFailure.status.code == HostRuntimeErrorCode::kGroupsFetchFailed);
    CHECK(groupFailure.status.cloudError.kind == dxh::duwi::CloudErrorKind::kTransport);
    const std::optional<EntityRecord> unchangedLamp = runtime->FindBySource(DeviceSource(lamp));
    CHECK(unchangedLamp && unchangedLamp->name == "Lamp One");
    CHECK(unchangedLamp && unchangedLamp->present);
    CHECK(unchangedLamp && unchangedLamp->availability == Availability::kStale);
    CHECK(runtime->FindBySource(GroupSource(group)) &&
          runtime->FindBySource(GroupSource(group))->present); // no partial tombstone either
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 3);

    // Recovering applies the pending name change and makes everything fresh.
    env.cloud.groups.transportError           = false;
    const HostRuntimeSyncResult finalRecovery = runtime->SynchronizeOnce();
    CHECK(finalRecovery.ok());
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && runtime->FindBySource(DeviceSource(lamp))->name == "SHOULD NOT APPLY");
    CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
          runtime->FindBySource(DeviceSource(lamp))->availability == Availability::kFresh);
}

void TestLoginFailureRetriedNextSync()
{
    TestEnv env;
    DeviceSpec lamp;
    lamp.deviceNo          = "dev-lamp";
    env.cloud.devices.body = DevicesBody({ lamp });
    env.cloud.login.body   = ApiErrorBody("11009", "invalid auth code");

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());
    const HostRuntimeSyncResult loginFailure = runtime->SynchronizeOnce();
    CHECK(!loginFailure.ok());
    CHECK(loginFailure.status.code == HostRuntimeErrorCode::kLoginFailed);
    CHECK(loginFailure.status.cloudError.kind == dxh::duwi::CloudErrorKind::kApi);
    CHECK_EQ_STR(loginFailure.status.cloudError.code, "11009");
    CHECK_EQ_INT(env.cloud.loginCalls, 1);
    CHECK_EQ_INT(env.cloud.deviceCalls, 0);
    CHECK(runtime->Snapshot().records.empty());

    env.cloud.login.body                = LoginSuccessBody();
    const HostRuntimeSyncResult success = runtime->SynchronizeOnce();
    CHECK(success.ok());
    CHECK_EQ_INT(env.cloud.loginCalls, 2);
    CHECK_EQ_INT(env.cloud.deviceCalls, 1);
    CHECK_EQ_INT(env.cloud.groupCalls, 1);
    CHECK(runtime->FindBySource(DeviceSource(lamp)).has_value());

    // A successful session is not logged in again.
    const HostRuntimeSyncResult again = runtime->SynchronizeOnce();
    CHECK(again.ok());
    CHECK_EQ_INT(env.cloud.loginCalls, 2);
}

void TestIsUseFilterAndPendingPublication()
{
    TestEnv env;
    DeviceSpec used;
    used.deviceNo   = "dev-used";
    used.deviceName = "Used Lamp";
    DeviceSpec unused;
    unused.deviceNo   = "dev-unused";
    unused.deviceName = "Unused Lamp";
    unused.isUse      = 0;
    DeviceSpec pending;
    pending.deviceNo        = "dev-pending";
    pending.deviceName      = "Pending Dimmer";
    pending.deviceTypeNo    = "3-001";
    pending.deviceSubTypeNo = "3-001-001";
    pending.value           = "{\"switch\":\"on\"}"; // light missing -> not publishable
    env.cloud.devices.body  = DevicesBody({ used, unused, pending });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());
    std::vector<std::shared_ptr<const EntityRecord>> events;
    runtime->SetEventSink([&events](std::shared_ptr<const EntityRecord> record) { events.push_back(std::move(record)); });

    const HostRuntimeSyncResult first = runtime->SynchronizeOnce();
    CHECK(first.ok());
    CHECK_EQ_INT(first.stats.devicesListed, 3);
    CHECK_EQ_INT(first.stats.devicesSkippedByIsUse, 1);
    CHECK_EQ_INT(first.stats.created, 1);
    CHECK_EQ_INT(first.stats.pendingCreated, 1);
    CHECK_EQ_INT(first.stats.pendingTotal, 1);
    CHECK_EQ_INT(first.stats.groupsListed, 0);

    const std::optional<EntityRecord> usedRecord = runtime->FindBySource(DeviceSource(used));
    CHECK(usedRecord.has_value());
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 1); // pending/unused are not published
    CHECK(!runtime->FindBySource(DeviceSource(unused)).has_value());
    const std::optional<EntityRecord> pendingRecord = runtime->FindBySource(DeviceSource(pending));
    CHECK(pendingRecord.has_value());
    CHECK(pendingRecord && pendingRecord->profile == ProfileId::kDimmableLight);
    CHECK(pendingRecord && pendingRecord->state.onOff == std::optional<bool>(true));
    CHECK(pendingRecord && !pendingRecord->state.brightnessPercent.has_value());
    CHECK(pendingRecord && pendingRecord->state.brightnessPercent != std::optional<uint8_t>(0)); // no 0 fill
    CHECK(pendingRecord && pendingRecord->present);
    CHECK(pendingRecord && pendingRecord->availability == Availability::kFresh);
    CHECK(pendingRecord && pendingRecord->revision == 0); // not in catalog
    CHECK(pendingRecord && pendingRecord->stableUid != StableUid{});
    CHECK(pendingRecord && pendingRecord->stableUid != (usedRecord ? usedRecord->stableUid : StableUid{}));
    CHECK_EQ_INT(runtime->PendingCount(), 1);
    CHECK_EQ_INT(runtime->PendingRecords().size(), 1);
    CHECK(runtime->PendingRecords()[0].stableUid == (pendingRecord ? pendingRecord->stableUid : StableUid{}));
    CHECK_EQ_INT(events.size(), 1);
    CHECK(events.size() == 1 && usedRecord && events[0]->stableUid == usedRecord->stableUid);
    CHECK(pendingRecord && !HasEventFor(events, pendingRecord->stableUid));

    const StableUid usedUid    = usedRecord ? usedRecord->stableUid : StableUid{};
    const StableUid pendingUid = pendingRecord ? pendingRecord->stableUid : StableUid{};
    CHECK(pendingUid != StableUid{});

    // Restart: both the published record and the pending identity persist.
    CHECK(runtime->Stop().ok());
    runtime.reset();
    std::unique_ptr<HostRuntime> restarted = env.MakeRuntime();
    CHECK(restarted->Initialize().ok());
    CHECK_EQ_INT(restarted->Snapshot().records.size(), 1);
    CHECK_EQ_INT(restarted->PendingCount(), 1);
    const std::optional<EntityRecord> restoredPending = restarted->FindBySource(DeviceSource(pending));
    CHECK(restoredPending.has_value());
    CHECK(restoredPending && restoredPending->stableUid == pendingUid);
    CHECK(restoredPending && restoredPending->availability == Availability::kStale);
    CHECK(restoredPending && restoredPending->state.onOff == std::optional<bool>(true));
    CHECK(restoredPending && !restoredPending->state.brightnessPercent.has_value());
    CHECK(restarted->FindBySource(DeviceSource(used)) && restarted->FindBySource(DeviceSource(used))->stableUid == usedUid);

    // Same input after restart: still pending, same UID, no duplicate entity.
    CHECK(restarted->SynchronizeOnce().ok());
    CHECK_EQ_INT(restarted->PendingCount(), 1);
    CHECK_EQ_INT(restarted->Snapshot().records.size(), 1);
    CHECK(restarted->FindBySource(DeviceSource(pending)) &&
          restarted->FindBySource(DeviceSource(pending))->stableUid == pendingUid);

    // The pending state becomes publishable -> same stableUid enters the catalog.
    int publishEvents = 0;
    restarted->SetEventSink([&publishEvents](std::shared_ptr<const EntityRecord>) { ++publishEvents; });
    pending.value                         = "{\"switch\":\"on\",\"light\":50}";
    env.cloud.devices.body                = DevicesBody({ used, unused, pending });
    const HostRuntimeSyncResult published = restarted->SynchronizeOnce();
    CHECK(published.ok());
    CHECK_EQ_INT(published.stats.publishedPending, 1);
    CHECK_EQ_INT(published.stats.created, 0);
    CHECK_EQ_INT(restarted->PendingCount(), 0);
    CHECK_EQ_INT(restarted->Snapshot().records.size(), 2);
    const std::optional<EntityRecord> nowPublished = restarted->FindBySource(DeviceSource(pending));
    CHECK(nowPublished.has_value());
    CHECK(nowPublished && nowPublished->stableUid == pendingUid);
    CHECK(nowPublished && nowPublished->profile == ProfileId::kDimmableLight);
    CHECK(nowPublished && nowPublished->state.onOff == std::optional<bool>(true));
    CHECK(nowPublished && nowPublished->state.brightnessPercent == std::optional<uint8_t>(50));
    CHECK(nowPublished && nowPublished->present);
    CHECK(nowPublished && nowPublished->availability == Availability::kFresh);
    CHECK(publishEvents > 0);

    // Once published, removing the optional field again does not unpublish it.
    pending.value          = "{\"switch\":\"off\"}";
    env.cloud.devices.body = DevicesBody({ used, unused, pending });
    CHECK(restarted->SynchronizeOnce().ok());
    const std::optional<EntityRecord> stillPublished = restarted->FindBySource(DeviceSource(pending));
    CHECK(stillPublished && stillPublished->present);
    CHECK(stillPublished && stillPublished->state.onOff == std::optional<bool>(false));
    CHECK(stillPublished && stillPublished->state.brightnessPercent == std::optional<uint8_t>(50));

    // isUse changing to 0 on an existing device tombstones it (same UID); a
    // later isUse=1 brings it back.
    used.isUse                               = 0;
    env.cloud.devices.body                   = DevicesBody({ used, unused, pending });
    const HostRuntimeSyncResult filteredAway = restarted->SynchronizeOnce();
    CHECK(filteredAway.ok());
    CHECK_EQ_INT(filteredAway.stats.devicesSkippedByIsUse, 2);
    CHECK_EQ_INT(filteredAway.stats.tombstoned, 1);
    const std::optional<EntityRecord> goneUsed = restarted->FindBySource(DeviceSource(used));
    CHECK(goneUsed && !goneUsed->present);
    CHECK(goneUsed && goneUsed->stableUid == usedUid);
    CHECK(restarted->FindBySource(DeviceSource(used)) &&
          restarted->FindBySource(DeviceSource(used))->availability == Availability::kStale);
    CHECK(restarted->Snapshot().records.size() == 2); // still present as tombstone
    CHECK_EQ_INT(restarted->PendingCount(), 0);

    used.isUse                           = 1;
    env.cloud.devices.body               = DevicesBody({ used, unused, pending });
    const HostRuntimeSyncResult returned = restarted->SynchronizeOnce();
    CHECK(returned.ok());
    CHECK_EQ_INT(returned.stats.restored, 1);
    CHECK(restarted->FindBySource(DeviceSource(used)) && restarted->FindBySource(DeviceSource(used))->stableUid == usedUid);
    CHECK(restarted->FindBySource(DeviceSource(used)) && restarted->FindBySource(DeviceSource(used))->present);
    CHECK(restarted->FindBySource(DeviceSource(used)) &&
          restarted->FindBySource(DeviceSource(used))->availability == Availability::kFresh);
}

void TestMappingAndIdentityFailures()
{
    TestEnv env;
    DeviceSpec lamp;
    lamp.deviceNo   = "dev-lamp";
    lamp.deviceName = "Lamp One";
    DeviceSpec color;
    color.deviceNo         = "dev-color";
    color.deviceName       = "Color Temperature Light";
    color.deviceTypeNo     = "3-002";
    color.deviceSubTypeNo  = "3-002-001";
    color.value            = "{\"switch\":\"on\",\"color_temp\":2700}";
    env.cloud.devices.body = DevicesBody({ lamp, color });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());
    CHECK(runtime->SynchronizeOnce().ok());
    const std::optional<EntityRecord> lampBefore = runtime->FindBySource(DeviceSource(lamp));
    CHECK(lampBefore.has_value());
    const StableUid lampUid  = lampBefore ? lampBefore->stableUid : StableUid{};
    const uint64_t revBefore = runtime->Snapshot().revision;

    // Out-of-range value in one device aborts the whole snapshot before any
    // change is applied (the valid lamp rename in the same list is not applied).
    lamp.deviceName                            = "MUST NOT APPLY";
    color.value                                = "{\"switch\":\"on\",\"color_temp\":0}";
    env.cloud.devices.body                     = DevicesBody({ lamp, color });
    const HostRuntimeSyncResult mappingFailure = runtime->SynchronizeOnce();
    CHECK(!mappingFailure.ok());
    CHECK(mappingFailure.status.code == HostRuntimeErrorCode::kStateMappingFailed);
    CHECK(mappingFailure.status.detail.find("color_temp") != std::string::npos);
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && runtime->FindBySource(DeviceSource(lamp))->name == "Lamp One");
    CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
          runtime->FindBySource(DeviceSource(lamp))->availability == Availability::kStale);
    CHECK(runtime->FindBySource(DeviceSource(color)) &&
          runtime->FindBySource(DeviceSource(color))->state.colorTemperatureKelvin == std::optional<uint32_t>(2700));
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 2);
    CHECK(runtime->Snapshot().revision > revBefore); // stale transitions only

    // Recovery: fix the value; the same stableUid and the rename apply.
    color.value                           = "{\"switch\":\"on\",\"color_temp\":2700}";
    env.cloud.devices.body                = DevicesBody({ lamp, color });
    const HostRuntimeSyncResult recovered = runtime->SynchronizeOnce();
    CHECK(recovered.ok());
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && runtime->FindBySource(DeviceSource(lamp))->name == "MUST NOT APPLY");
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && runtime->FindBySource(DeviceSource(lamp))->stableUid == lampUid);

    // Unknown device type is recorded as unsupported and skipped: not a new
    // entity, not a failure and not a deletion; the rest of the snapshot
    // still applies.
    DeviceSpec unknown;
    unknown.deviceNo        = "dev-unknown";
    unknown.deviceName      = "Unknown";
    unknown.deviceTypeNo    = "99-999";
    unknown.deviceSubTypeNo = "99-999-001";
    env.cloud.devices.body  = DevicesBody({ lamp, color, unknown });
    const HostRuntimeSyncResult unknownSkipped = runtime->SynchronizeOnce();
    CHECK(unknownSkipped.ok());
    CHECK_EQ_INT(unknownSkipped.stats.devicesSkippedUnsupported, 1);
    bool unknownWarned = false;
    for (const std::string & warning : unknownSkipped.warnings)
    {
        if (warning.find("99-999") != std::string::npos)
        {
            unknownWarned = true;
        }
    }
    CHECK(unknownWarned);
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 2);
    CHECK(!runtime->FindBySource(DeviceSource(unknown)).has_value());
    CHECK_EQ_INT(runtime->PendingCount(), 0);

    // Unknown group type uses the same unsupported-skip policy.
    GroupSpec unknownGroup;
    unknownGroup.deviceGroupNo   = "grp-unknown";
    unknownGroup.deviceGroupType = "UnknownGroup";
    env.cloud.groups.body        = GroupsBody({ unknownGroup });
    const HostRuntimeSyncResult unknownGroupSkipped = runtime->SynchronizeOnce();
    CHECK(unknownGroupSkipped.ok());
    CHECK_EQ_INT(unknownGroupSkipped.stats.groupsSkippedUnsupported, 1);
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 2);
    env.cloud.groups.body = GroupsBody({});

    // Duplicate source keys are rejected before mutation.
    DeviceSpec duplicate                         = lamp;
    duplicate.deviceName                         = "Duplicate";
    env.cloud.devices.body                       = DevicesBody({ lamp, color, duplicate });
    const HostRuntimeSyncResult duplicateFailure = runtime->SynchronizeOnce();
    CHECK(!duplicateFailure.ok());
    CHECK(duplicateFailure.status.code == HostRuntimeErrorCode::kDuplicateSourceKey);
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 2);
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && runtime->FindBySource(DeviceSource(lamp))->name == "MUST NOT APPLY");

    // Empty objectNo is rejected rather than becoming a shared source key.
    DeviceSpec nameless                    = lamp;
    nameless.deviceNo                      = "";
    env.cloud.devices.body                 = DevicesBody({ lamp, color, nameless });
    const HostRuntimeSyncResult invalidKey = runtime->SynchronizeOnce();
    CHECK(!invalidKey.ok());
    CHECK(invalidKey.status.code == HostRuntimeErrorCode::kInvalidSourceKey);

    // A changed profile for an existing stable source is rejected, not
    // silently turned into a new device type under the same stableUid.
    DeviceSpec changedProfile                  = lamp;
    changedProfile.deviceTypeNo                = "1-003"; // Switch instead of OnOffLight
    changedProfile.deviceSubTypeNo             = "1-003-001";
    changedProfile.value                       = "{\"switch\":\"on\"}";
    env.cloud.devices.body                     = DevicesBody({ changedProfile, color });
    const HostRuntimeSyncResult profileFailure = runtime->SynchronizeOnce();
    CHECK(!profileFailure.ok());
    CHECK(profileFailure.status.code == HostRuntimeErrorCode::kProfileChanged);
    CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
          runtime->FindBySource(DeviceSource(lamp))->profile == ProfileId::kOnOffLight);
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && runtime->FindBySource(DeviceSource(lamp))->stableUid == lampUid);
    CHECK_EQ_INT(runtime->Snapshot().records.size(), 2);

    // Recover again.
    env.cloud.devices.body = DevicesBody({ lamp, color });
    CHECK(runtime->SynchronizeOnce().ok());
    CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
          runtime->FindBySource(DeviceSource(lamp))->availability == Availability::kFresh);
}

void TestPersistenceFailureAndRetry()
{
    TestEnv env;
    DeviceSpec lamp;
    lamp.deviceNo          = "dev-lamp";
    lamp.deviceName        = "Lamp One";
    env.cloud.devices.body = DevicesBody({ lamp });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());
    std::vector<std::shared_ptr<const EntityRecord>> events;
    runtime->SetEventSink([&events](std::shared_ptr<const EntityRecord> record) { events.push_back(std::move(record)); });
    CHECK(runtime->SynchronizeOnce().ok());
    CHECK_EQ_INT(events.size(), 1);
    CHECK(!runtime->PersistencePending());

    sqlite3 * rawDb = nullptr;
    CHECK_EQ_INT(sqlite3_open(env.db.path.c_str(), &rawDb), SQLITE_OK);
    const char * createTrigger = "CREATE TRIGGER dxh_test_fail_entity_update BEFORE UPDATE ON entity "
                                 "BEGIN SELECT RAISE(ABORT, 'injected write failure'); END;";
    char * errorText           = nullptr;
    CHECK(sqlite3_exec(rawDb, createTrigger, nullptr, nullptr, &errorText) == SQLITE_OK);
    if (errorText != nullptr)
    {
        std::fprintf(stderr, "sqlite trigger error: %s\n", errorText);
        sqlite3_free(errorText);
    }

    // A name change now reaches the catalog but the SQLite batch fails.
    lamp.deviceName                    = "After Failed Write";
    env.cloud.devices.body             = DevicesBody({ lamp });
    const HostRuntimeSyncResult failed = runtime->SynchronizeOnce();
    CHECK(!failed.ok());
    CHECK(failed.status.code == HostRuntimeErrorCode::kPersistenceFailed);
    CHECK(runtime->PersistencePending());
    CHECK(runtime->DirtyCount() > 0);
    CHECK_EQ_INT(events.size(), 1); // events were NOT delivered before the commit
    CHECK(runtime->QueuedEventCount() > 0);
    CHECK(runtime->Snapshot().records.size() == 1);
    CHECK(runtime->Snapshot().records[0].name == "After Failed Write"); // in-memory change is visible
    CHECK(runtime->FindBySource(DeviceSource(lamp)) && runtime->FindBySource(DeviceSource(lamp))->name == "After Failed Write");

    // Stop() retries the flush and refuses to stop while it still fails.
    const HostRuntimeStatus blockedStop = runtime->Stop();
    CHECK(blockedStop.code == HostRuntimeErrorCode::kPersistenceFailed);
    CHECK(runtime->IsInitialized());
    CHECK(runtime->PersistencePending());

    // Retrying while the failure is still injected returns the same error and
    // must not make any cloud call.
    const int deviceCallsBeforeRetry            = env.cloud.deviceCalls;
    const int loginCallsBeforeRetry             = env.cloud.loginCalls;
    const HostRuntimeSyncResult retryStillFails = runtime->SynchronizeOnce();
    CHECK(retryStillFails.status.code == HostRuntimeErrorCode::kPersistenceFailed);
    CHECK_EQ_INT(env.cloud.deviceCalls, deviceCallsBeforeRetry);
    CHECK_EQ_INT(env.cloud.loginCalls, loginCallsBeforeRetry);
    CHECK_EQ_INT(events.size(), 1);
    CHECK(runtime->PersistencePending());

    // Remove the fault; the explicit flush stores the dirty record and then
    // delivers the queued records that were held back.
    CHECK(sqlite3_exec(rawDb, "DROP TRIGGER dxh_test_fail_entity_update;", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK_EQ_INT(sqlite3_close(rawDb), SQLITE_OK);
    const HostRuntimeStatus flushed = runtime->FlushPendingWrites();
    CHECK(flushed.ok());
    CHECK(!runtime->PersistencePending());
    CHECK_EQ_INT(runtime->QueuedEventCount(), 0);
    CHECK(events.size() > 1);
    CHECK(events.back() != nullptr);
    CHECK(events.back() && events.back()->name == "After Failed Write");

    // Restart from SQLite: the flushed name is durable and the UID is stable.
    const StableUid uid =
        runtime->FindBySource(DeviceSource(lamp)) ? runtime->FindBySource(DeviceSource(lamp))->stableUid : StableUid{};
    CHECK(runtime->Stop().ok());
    runtime.reset();
    std::unique_ptr<HostRuntime> restarted = env.MakeRuntime();
    CHECK(restarted->Initialize().ok());
    const std::optional<EntityRecord> loaded = restarted->FindBySource(DeviceSource(lamp));
    CHECK(loaded.has_value());
    CHECK(loaded && loaded->name == "After Failed Write");
    CHECK(loaded && loaded->stableUid == uid);

    // A retry through the next SynchronizeOnce (not only FlushPendingWrites)
    // also works: fail on an update, drop the trigger, sync again.
    sqlite3 * rawDb2 = nullptr;
    CHECK_EQ_INT(sqlite3_open(env.db.path.c_str(), &rawDb2), SQLITE_OK);
    CHECK(sqlite3_exec(rawDb2, createTrigger, nullptr, nullptr, nullptr) == SQLITE_OK);
    lamp.deviceName        = "Retried On Next Sync";
    env.cloud.devices.body = DevicesBody({ lamp });
    int newEvents          = 0;
    restarted->SetEventSink([&newEvents](std::shared_ptr<const EntityRecord>) { ++newEvents; });
    const HostRuntimeSyncResult failedAgain = restarted->SynchronizeOnce();
    CHECK(failedAgain.status.code == HostRuntimeErrorCode::kPersistenceFailed);
    CHECK_EQ_INT(newEvents, 0);
    CHECK(restarted->PersistencePending());
    CHECK(sqlite3_exec(rawDb2, "DROP TRIGGER dxh_test_fail_entity_update;", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK_EQ_INT(sqlite3_close(rawDb2), SQLITE_OK);
    const int deviceCallsBefore         = env.cloud.deviceCalls;
    const HostRuntimeSyncResult retried = restarted->SynchronizeOnce();
    CHECK(retried.ok());
    CHECK_EQ_INT(restarted->DirtyCount(), 0);
    CHECK(newEvents > 0);
    CHECK_EQ_INT(env.cloud.deviceCalls, deviceCallsBefore + 1);
    CHECK(restarted->FindBySource(DeviceSource(lamp)) &&
          restarted->FindBySource(DeviceSource(lamp))->name == "Retried On Next Sync");
}

void TestEventSinkReentrancyAndReplacement()
{
    TestEnv env;
    DeviceSpec lamp;
    lamp.deviceNo          = "dev-lamp";
    lamp.deviceName        = "Lamp One";
    env.cloud.devices.body = DevicesBody({ lamp });

    std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
    CHECK(runtime->Initialize().ok());

    HostRuntime * raw       = runtime.get();
    int sinkCalls           = 0;
    bool busyObserved       = false;
    bool snapshotSeenInSink = false;
    runtime->SetEventSink([&](std::shared_ptr<const EntityRecord> record) {
        ++sinkCalls;
        if (!busyObserved)
        {
            const HostRuntimeSyncResult reentrant = raw->SynchronizeOnce();
            busyObserved                          = reentrant.status.code == HostRuntimeErrorCode::kBusy;
            const CatalogSnapshot snapshot        = raw->Snapshot();
            snapshotSeenInSink =
                snapshot.records.size() == 1 && record != nullptr && snapshot.records[0].stableUid == record->stableUid;
            const HostRuntimeStatus busyFlush = raw->FlushPendingWrites();
            CHECK(busyFlush.code == HostRuntimeErrorCode::kBusy);
        }
    });

    const HostRuntimeSyncResult first = runtime->SynchronizeOnce();
    CHECK(first.ok());
    CHECK_EQ_INT(sinkCalls, 1);
    CHECK(busyObserved);
    CHECK(snapshotSeenInSink);

    // Replacing the sink from inside a callback must not lose the events that
    // are already queued behind it.  Rename + state change produce two events.
    int replacementCalls = 0;
    bool replaced        = false;
    runtime->SetEventSink([&](std::shared_ptr<const EntityRecord>) {
        ++sinkCalls;
        if (!replaced)
        {
            replaced = true;
            raw->SetEventSink([&replacementCalls](std::shared_ptr<const EntityRecord>) { ++replacementCalls; });
        }
    });

    lamp.deviceName                    = "Renamed Lamp";
    lamp.value                         = "{\"switch\":\"off\"}";
    env.cloud.devices.body             = DevicesBody({ lamp });
    const HostRuntimeSyncResult second = runtime->SynchronizeOnce();
    CHECK(second.ok());
    CHECK_EQ_INT(second.stats.updated, 1);
    CHECK(replaced);
    CHECK_EQ_INT(sinkCalls, 2);
    CHECK_EQ_INT(replacementCalls, 1);
    CHECK_EQ_INT(runtime->QueuedEventCount(), 0);

    // Setting a sink after events were queued delivers the backlog.
    raw->SetEventSink({});
    lamp.deviceName                         = "Backlog";
    env.cloud.devices.body                  = DevicesBody({ lamp });
    const HostRuntimeSyncResult backlogSync = runtime->SynchronizeOnce();
    CHECK(backlogSync.ok());
    CHECK(runtime->QueuedEventCount() > 0);
    int backlogCalls = 0;
    raw->SetEventSink([&backlogCalls](std::shared_ptr<const EntityRecord>) { ++backlogCalls; });
    CHECK(backlogCalls > 0);
    CHECK_EQ_INT(runtime->QueuedEventCount(), 0);
}

void TestRandomFactories()
{
    // hostEpoch generation failure: Initialize fails and can be retried.
    {
        TestEnv env;
        env.epochs.clear();
        DeviceSpec lamp;
        lamp.deviceNo                        = "dev-lamp";
        env.cloud.devices.body               = DevicesBody({ lamp });
        std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
        const HostRuntimeStatus failed       = runtime->Initialize();
        CHECK(failed.code == HostRuntimeErrorCode::kRandomFailed);
        CHECK(!runtime->IsInitialized());
        CHECK(runtime->Snapshot().records.empty());

        env.epochs.push_back("epoch-from-factory");
        const HostRuntimeStatus ok = runtime->Initialize();
        CHECK(ok.ok());
        CHECK_EQ_STR(runtime->HostEpoch(), "epoch-from-factory");
    }

    // A zero stableUid from the factory is retried; a used UID is skipped.
    {
        TestEnv env;
        env.uidPool.clear();
        StableUid zero{};
        env.uidPool.push_back(zero);
        StableUid first{};
        first[0] = 0x11;
        env.uidPool.push_back(first);
        StableUid second{};
        second[0] = 0x22;
        env.uidPool.push_back(second);
        StableUid third{};
        third[0] = 0x33;
        env.uidPool.push_back(third);

        DeviceSpec lamp;
        lamp.deviceNo = "dev-lamp";
        DeviceSpec other;
        other.deviceNo         = "dev-other";
        env.cloud.devices.body = DevicesBody({ lamp });

        std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
        CHECK(runtime->Initialize().ok());
        CHECK(runtime->SynchronizeOnce().ok());
        const std::optional<EntityRecord> record = runtime->FindBySource(DeviceSource(lamp));
        CHECK(record.has_value());
        CHECK(record && record->stableUid == first);

        // The factory now returns an already used UID first: it must be
        // skipped and the next one used.
        env.uidPool.clear();
        env.uidPool.push_back(first);
        env.uidPool.push_back(third);
        env.cloud.devices.body = DevicesBody({ lamp, other });
        CHECK(runtime->SynchronizeOnce().ok());
        const std::optional<EntityRecord> otherRecord = runtime->FindBySource(DeviceSource(other));
        CHECK(otherRecord.has_value());
        CHECK(otherRecord && otherRecord->stableUid == third);
        CHECK(otherRecord && otherRecord->stableUid != first);
    }

    // Factory exhaustion is a random failure before any record is added.
    {
        TestEnv env;
        env.uidPool.clear();
        DeviceSpec lamp;
        lamp.deviceNo                        = "dev-lamp";
        env.cloud.devices.body               = DevicesBody({ lamp });
        std::unique_ptr<HostRuntime> runtime = env.MakeRuntime();
        CHECK(runtime->Initialize().ok());
        const HostRuntimeSyncResult failed = runtime->SynchronizeOnce();
        CHECK(!failed.ok());
        CHECK(failed.status.code == HostRuntimeErrorCode::kRandomFailed);
        CHECK_EQ_INT(runtime->Snapshot().records.size(), 0);
        CHECK_EQ_INT(runtime->PendingCount(), 0);
        CHECK_EQ_INT(env.cloud.deviceCalls, 1);
    }
}

void TestMakeHostRuntimeOptionsFromConfig()
{
    TestEnv env;
    dxh::platform::HostConfig host;
    host.shortCode    = "1";
    host.hostSequence = kHostSequence;
    host.secretKey    = kHostSecret;
    host.productModel = "test-model";

    dxh::platform::AppConfig app;
    dxh::platform::DuwiApiConfig api;
    api.appKey        = "APP-KEY-1";
    api.secretKey     = "APP-SECRET-1";
    api.appVersion    = "1.0.0";
    api.clientVersion = "1.0.0";
    api.clientModel   = "test-model";
    api.apiUrl        = "http://fake.invalid/smarthome/v1";
    app.duwiApiConfig = api;
    dxh::platform::DuwiSqliteConfig sqliteConfig;
    sqliteConfig.path    = env.db.path;
    app.duwiSqliteConfig = sqliteConfig;

    HostRuntimeOptions options = dxh::host::MakeHostRuntimeOptions(host, app);
    CHECK_EQ_STR(options.stateStorePath, env.db.path);
    CHECK_EQ_STR(options.cloud.baseUrl, api.apiUrl);
    CHECK_EQ_STR(options.cloud.appKey, api.appKey);
    CHECK_EQ_STR(options.cloud.appSecret, api.secretKey);
    CHECK_EQ_STR(options.cloud.appVersion, api.appVersion);
    CHECK_EQ_STR(options.cloud.clientVersion, api.clientVersion);
    CHECK_EQ_STR(options.cloud.clientModel, api.clientModel);
    CHECK_EQ_STR(options.cloud.hostSequence, host.hostSequence);
    CHECK_EQ_STR(options.cloud.hostSecretKey, host.secretKey);
    CHECK_EQ_STR(options.routeNum, "1");

    const HostRuntimeOptions explicitPath = dxh::host::MakeHostRuntimeOptions(host, app, "/tmp/explicit-host-runtime.sqlite");
    CHECK_EQ_STR(explicitPath.stateStorePath, "/tmp/explicit-host-runtime.sqlite");

    // Go baseline semantics: path is a directory and schema is the DB file
    // name; trailing slashes are normalized and an empty schema keeps the
    // legacy verbatim-file behavior checked above.
    {
        dxh::platform::AppConfig sqliteApp = app;
        dxh::platform::DuwiSqliteConfig dirConfig;
        dirConfig.path        = "db/";
        dirConfig.schema      = "duwi.db";
        sqliteApp.duwiSqliteConfig = dirConfig;
        CHECK_EQ_STR(dxh::host::MakeHostRuntimeOptions(host, sqliteApp).stateStorePath, "db/duwi.db");
        dirConfig.path = "db";
        sqliteApp.duwiSqliteConfig = dirConfig;
        CHECK_EQ_STR(dxh::host::MakeHostRuntimeOptions(host, sqliteApp).stateStorePath, "db/duwi.db");
    }

    // Initialize() creates the configured SQLite directory and database file.
    {
        TempFile base;
        const std::filesystem::path nestedDir = base.path + ".dir";
        std::error_code ec;
        std::filesystem::remove_all(nestedDir, ec);

        dxh::platform::AppConfig sqliteApp = app;
        dxh::platform::DuwiSqliteConfig dirConfig;
        dirConfig.path   = nestedDir.string();
        dirConfig.schema = "state.db";
        sqliteApp.duwiSqliteConfig = dirConfig;
        HostRuntimeOptions dirOptions = dxh::host::MakeHostRuntimeOptions(host, sqliteApp);
        dirOptions.cloud.transport    = [&env](const dxh::duwi::HttpRequest & request) { return env.cloud.Handle(request); };
        dirOptions.cloud.nowMillis    = []() -> std::int64_t { return 1700000000000LL; };
        dirOptions.cloud.randomCode   = []() { return std::string("Random12"); };
        dirOptions.stableUidFactory   = [&env]() { return env.NextStableUid(); };
        dirOptions.hostEpochFactory   = [&env]() { return env.NextHostEpoch(); };
        HostRuntime dirRuntime(std::move(dirOptions));
        CHECK(dirRuntime.Initialize().ok());
        CHECK(std::filesystem::is_regular_file(nestedDir / "state.db"));
        CHECK(dirRuntime.Stop().ok());
        std::filesystem::remove_all(nestedDir, ec);
    }

    // The config-built options are usable end to end once the test seams are
    // injected by the caller.
    options.cloud.transport  = [&env](const dxh::duwi::HttpRequest & request) { return env.cloud.Handle(request); };
    options.cloud.nowMillis  = []() -> std::int64_t { return 1700000000000LL; };
    options.cloud.randomCode = []() { return std::string("Random12"); };
    options.stableUidFactory = [&env]() { return env.NextStableUid(); };
    options.hostEpochFactory = [&env]() { return env.NextHostEpoch(); };

    DeviceSpec lamp;
    lamp.deviceNo                        = "dev-lamp";
    env.cloud.devices.body               = DevicesBody({ lamp });
    std::unique_ptr<HostRuntime> runtime = std::make_unique<HostRuntime>(options);
    CHECK(runtime->Initialize().ok());
    CHECK(runtime->SynchronizeOnce().ok());
    CHECK(runtime->FindBySource(DeviceSource(lamp)).has_value());

    // Missing duwiApiConfig means no baseUrl: Initialize fails fast.
    dxh::platform::AppConfig emptyApp;
    HostRuntimeOptions emptyOptions = dxh::host::MakeHostRuntimeOptions(host, emptyApp, env.db.path);
    CHECK(emptyOptions.cloud.baseUrl.empty());
    HostRuntime badRuntime(std::move(emptyOptions));
    CHECK(badRuntime.Initialize().code == HostRuntimeErrorCode::kInvalidOptions);
}

} // namespace

int main()
{
    TestFirstSnapshotSyncAndRestart();
    TestUpdatesMergeTombstonesAndResurrection();
    TestTombstonePersistsAcrossRestart();
    TestCloudFailuresKeepLastValidState();
    TestLoginFailureRetriedNextSync();
    TestIsUseFilterAndPendingPublication();
    TestMappingAndIdentityFailures();
    TestPersistenceFailureAndRetry();
    TestEventSinkReentrancyAndReplacement();
    TestRandomFactories();
    TestMakeHostRuntimeOptionsFromConfig();

    std::printf("host-runtime tests: %d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
