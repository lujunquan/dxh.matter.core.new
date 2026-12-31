/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for HostRuntime phase 3: consuming DUWI LAN UDP device
 * status updates through the delivered LanUdpService.  No cloud is contacted:
 * the CloudApi transport is a scripted in-process fake.  Most value events are
 * injected through the public ApplyLanEvent() seam; the real LanUdpService
 * start/stop and receive-thread queue are exercised with a loopback UDP frame
 * sent to an ephemeral 127.0.0.1 port (acceptPlaintextJson=true, a documented
 * test-only LAN option).
 *
 * Covered:
 *   - Go device-command payload shape: DuwiCommand {type,data{sequence,route,
 *     property}} -> DeviceStatusSyncEvent{DeviceNo=sequence-route, Property}
 *     -> MapDeviceValue(record.profile, property) -> EntityCatalog::ApplyState
 *     merge; omitted fields keep their old values, unknown keys are ignored,
 *     availability becomes kFresh, revisions/events/persistence follow the
 *     catalog;
 *   - all Go IsDeviceCommandType types are accepted by the type gate; non
 *     device commands (sys.reply, terminal.host) are skipped;
 *   - filters: local non-loopback source IPv4 (getifaddrs), DeviceID ==
 *     sendDeviceId (default FFFFFFFFFFFF), Go heartbeat (msgType 2 + empty
 *     payload), empty payload, missing/unusable JSON, malformed command shape
 *     (data/sequence/route/property), unknown ids, ambiguous ids, mapping
 *     errors and unknown state keys: all only counters + warnings, no crash;
 *   - events after Stop() return kNotInitialized; state, stableUid, event sink
 *     and SQLite persistence survive Stop()+Initialize() (new hostEpoch);
 *     loaded records are kStale until the next accepted update;
 *   - injected SQLite update failure returns kPersistenceFailed, keeps the
 *     dirty set and withholds the queued entity event until a successful
 *     FlushPendingWrites();
 *   - LAN lifecycle: optional options.lan; LanUdpService starts only after a
 *     successful HostLogin when CloudApi SessionInfo().lanSecretKey is
 *     non-empty; login failure or an empty login lanSecretKey do not start it;
 *     the callback thread only queues events and DrainLanEvents() applies them
 *     on the host thread; Stop() stops/joins and clears the port.
 *
 * Manual build & run (from the repository root; C++17, verified on macOS):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_host_runtime_lan.cpp \
 *       src/host/HostRuntime.cpp src/host/LanUdpService.cpp \
 *       src/host/DeviceCommandBuilder.cpp src/host/RpsClient.cpp \
 *       src/host/EntityCatalog.cpp \
 *       src/host/StateStore.cpp src/host/DeviceStateMapper.cpp \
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
 *       -o out/tests/dxh-host-runtime-lan-tests
 *   ./out/tests/dxh-host-runtime-lan-tests
 *
 * Requirements: SQLite 3 dev headers/library (-lsqlite3), OpenSSL
 * libssl+libcrypto (-lssl -lcrypto), pthread (-pthread).  On Linux install
 * libssl-dev libsqlite3-dev and drop the Homebrew prefix/-rpath flags.  The
 * only network use is a local loopback UDP frame sent to the service's
 * 127.0.0.1 ephemeral port; no external host is contacted and all keys,
 * tokens, IDs and sequence numbers are fake test values.
 *
 * The test prints "<n> checks, <m> failure(s)" and exits non-zero on failure.
 */

#include <sqlite3.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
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
#include "duwi/Crypto.h"
#include "duwi/HttpClient.h"
#include "duwi/Json.h"
#include "duwi/UdpPackage.h"
#include "host/HostRuntime.h"
#include "host/LanUdpService.h"
#include "model/EntityTypes.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"
#include "TestSupport.h"
#include "HostRuntimeTestFixture.h"

namespace {

using dxh::host::HostRuntime;
using dxh::host::HostRuntimeErrorCode;
using dxh::host::HostRuntimeLanResult;
using dxh::host::HostRuntimeOptions;
using dxh::host::HostRuntimeStatus;
using dxh::host::HostRuntimeSyncResult;
using dxh::host::LanUdpEvent;
using dxh::host::LanUdpMessageType;
using dxh::host::LanUdpServiceOptions;
using dxh::model::EntityKind;
using dxh::model::EntityRecord;
using dxh::model::OnlineState;
using dxh::model::StableUid;

// ---------------------------------------------------------------------------
// LAN event helpers: Go DuwiCommand -> DeviceStatusSyncEvent shape
// ---------------------------------------------------------------------------

std::string LanCommand(const char * type, const char * sequence, long long route, const std::string & propertyJson)
{
    using dxh::duwi::JsonQuote;
    return "{\"traceId\":\"trace-1\",\"version\":\"1.0\",\"type\":" + JsonQuote(type) +
        ",\"data\":{\"sequence\":" + JsonQuote(sequence) + ",\"route\":" + std::to_string(route) + ",\"property\":" + propertyJson +
        "}}";
}

LanUdpEvent MakeLanEvent(const std::string & json)
{
    LanUdpEvent event;
    event.sourceAddress       = "192.0.2.10"; // TEST-NET-1, not a local host address
    event.sourcePort          = 50000;
    event.messageId           = "1A2B";
    event.deviceId            = "A1B2C3D4E5F6"; // a peer host, not FFFFFFFFFFFF
    event.version             = 0;
    event.msgType             = static_cast<std::uint8_t>(LanUdpMessageType::kRequest);
    event.reserved            = 0;
    event.payloadLenByteCount = 0;
    event.payload             = dxh::duwi::Bytes(json.begin(), json.end());
    event.plaintext           = dxh::duwi::Bytes(json.begin(), json.end());
    event.json                = dxh::duwi::JsonValue::Parse(json);
    event.encrypted           = false;
    event.ackRequested        = false;
    event.heartbeat           = false;
    return event;
}

struct LanWorld
{
    TestEnv env{ false };
    DeviceSpec lamp;
    DeviceSpec dimmer;
    std::unique_ptr<HostRuntime> runtime;
    std::vector<std::shared_ptr<const EntityRecord>> events;

    LanWorld()
    {
        lamp.deviceNo   = "SEQ-1-1";
        lamp.deviceName = "Lamp One";

        dimmer.deviceNo        = "SEQ-1-2";
        dimmer.deviceName      = "Dimmer One";
        dimmer.deviceTypeNo    = "3-001";
        dimmer.deviceSubTypeNo = "3-001-001";
        dimmer.value           = "{\"switch\":\"on\",\"light\":65}";

        env.cloud.devices.body = DevicesBody({ lamp, dimmer });
        env.cloud.groups.body  = GroupsBody({});

        runtime = env.MakeRuntime();
        CHECK(runtime->Initialize().ok());
        runtime->SetEventSink([this](std::shared_ptr<const EntityRecord> record) { events.push_back(std::move(record)); });
        CHECK(runtime->SynchronizeOnce().ok());
        events.clear(); // ignore the initial Add events
    }

    std::optional<EntityRecord> Lamp() const { return runtime->FindBySource(DeviceSource(lamp)); }
    std::optional<EntityRecord> Dimmer() const { return runtime->FindBySource(DeviceSource(dimmer)); }
};

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

void TestLanDeviceStateUpdates()
{
    LanWorld world;
    const std::optional<EntityRecord> lampBefore   = world.Lamp();
    const std::optional<EntityRecord> dimmerBefore = world.Dimmer();
    CHECK(lampBefore.has_value());
    CHECK(dimmerBefore.has_value());
    if (!lampBefore || !dimmerBefore)
    {
        return;
    }
    const StableUid lampUid   = lampBefore->stableUid;
    const StableUid dimmerUid = dimmerBefore->stableUid;
    const uint64_t dimmerRev  = dimmerBefore->revision;
    const uint64_t lampRev    = lampBefore->revision;

    // Reentrant ApplyLanEvent from inside the entity sink must be kBusy.
    bool sawBusyFromSink = false;
    world.runtime->SetEventSink([&world, &sawBusyFromSink](std::shared_ptr<const EntityRecord> record) {
        world.events.push_back(std::move(record));
        if (!sawBusyFromSink)
        {
            const HostRuntimeLanResult busy =
                world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.power", "SEQ-1", 1, R"({"switch":"on"})")));
            sawBusyFromSink = busy.status.code == HostRuntimeErrorCode::kBusy;
        }
    });

    HostRuntimeLanResult result =
        world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.light", "SEQ-1", 2, R"({"light":40})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.eventsSeen, 1);
    CHECK_EQ_INT(result.stats.commandsSeen, 1);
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
    CHECK(dimmer && dimmer->availability == dxh::model::Availability::kFresh);
    CHECK(dimmer && dimmer->online == OnlineState::kOnline); // LAN status does not touch online
    CHECK(dimmer && dimmer->name == "Dimmer One");
    CHECK(dimmer && dimmer->revision == dimmerRev + 1);
    CHECK(world.events.back() && world.events.back()->stableUid == dimmerUid);
    CHECK(world.events.back() && world.events.back()->state.brightnessPercent == std::optional<uint8_t>(40));
    CHECK(world.events.back() && world.events.back()->revision == (dimmer ? dimmer->revision : 0));
    CHECK(!world.runtime->PersistencePending());
    CHECK_EQ_INT(world.runtime->QueuedEventCount(), 0);

    // Another Go IsDeviceCommandType ("device.power"), with msgType 0 and
    // ackRequested=true.  Go does not auto-ACK; the state still applies.
    LanUdpEvent ackRequest  = MakeLanEvent(LanCommand("device.power", "SEQ-1", 1, R"({"switch":"off"})"));
    ackRequest.msgType      = static_cast<std::uint8_t>(LanUdpMessageType::kRequestAck);
    ackRequest.ackRequested = true;
    result                  = world.runtime->ApplyLanEvent(ackRequest);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.commandsSeen, 1);
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    std::optional<EntityRecord> lamp = world.Lamp();
    CHECK(lamp.has_value());
    CHECK(lamp && lamp->stableUid == lampUid);
    CHECK(lamp && lamp->state.onOff == std::optional<bool>(false));
    CHECK(lamp && lamp->state.brightnessPercent == std::nullopt);
    CHECK(lamp && lamp->revision == lampRev + 1);

    // Partial update: only switch, light is preserved.
    result = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.light", "SEQ-1", 2, R"({"switch":"off"})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    dimmer = world.Dimmer();
    CHECK(dimmer && dimmer->state.onOff == std::optional<bool>(false));
    CHECK(dimmer && dimmer->state.brightnessPercent == std::optional<uint8_t>(40));

    // Empty property / unknown state keys: mapper returns no changes, the
    // existing state is kept and no revision is allocated.
    const uint64_t lampRevBefore = world.Lamp() ? world.Lamp()->revision : 0;
    result                       = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.power", "SEQ-1", 1, R"({})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.commandsSeen, 1);
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.unchanged, 1);
    CHECK_EQ_INT(result.stats.changed, 0);
    result = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.power", "SEQ-1", 1, R"({"bogus":7})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.unchanged, 1);
    CHECK(world.Lamp() && world.Lamp()->revision == lampRevBefore);
    CHECK(world.Lamp() && world.Lamp()->state.onOff == std::optional<bool>(false));
}

void TestLanFiltersAndGate()
{
    LanWorld world;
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
    const std::string valid  = LanCommand("device.power", "SEQ-1", 1, R"({"switch":"off"})");

    // Self-IP filter: use one of this host's non-loopback IPv4 addresses.
    const std::vector<std::string> localAddresses = dxh::host::CollectLocalIpv4Addresses();
    if (!localAddresses.empty())
    {
        LanUdpEvent selfEvent             = MakeLanEvent(valid);
        selfEvent.sourceAddress           = localAddresses[0];
        const HostRuntimeLanResult result = world.runtime->ApplyLanEvent(selfEvent);
        CHECK(result.ok());
        CHECK_EQ_INT(result.stats.filteredSelfIp, 1);
        CHECK_EQ_INT(result.stats.skippedEvents, 1);
        CHECK_EQ_INT(result.stats.commandsSeen, 0);
        CHECK_EQ_INT(result.stats.applied, 0);
        CHECK(!result.warnings.empty());
    }

    // DeviceID == sendDeviceId (default FFFFFFFFFFFF) is dropped.
    LanUdpEvent sendDeviceIdEvent = MakeLanEvent(valid);
    sendDeviceIdEvent.deviceId    = "FFFFFFFFFFFF";
    HostRuntimeLanResult result   = world.runtime->ApplyLanEvent(sendDeviceIdEvent);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.filteredDeviceId, 1);
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    CHECK_EQ_INT(result.stats.commandsSeen, 0);

    // Go heartbeat: msgType 2 + empty payload (heartbeat flag set by the service).
    LanUdpEvent heartbeat = MakeLanEvent(valid);
    heartbeat.heartbeat   = true;
    heartbeat.msgType     = static_cast<std::uint8_t>(LanUdpMessageType::kReply);
    heartbeat.payload.clear();
    heartbeat.plaintext.reset();
    heartbeat.json.reset();
    result = world.runtime->ApplyLanEvent(heartbeat);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.heartbeatEvents, 1);
    CHECK_EQ_INT(result.stats.emptyPayloadEvents, 1);
    CHECK_EQ_INT(result.stats.skippedEvents, 1);

    // msgType 2 + empty payload is classified as heartbeat even without the flag.
    LanUdpEvent replyEmpty = MakeLanEvent(valid);
    replyEmpty.msgType     = static_cast<std::uint8_t>(LanUdpMessageType::kReply);
    replyEmpty.payload.clear();
    replyEmpty.plaintext.reset();
    replyEmpty.json.reset();
    result = world.runtime->ApplyLanEvent(replyEmpty);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.heartbeatEvents, 1);
    CHECK_EQ_INT(result.stats.applied, 0);

    // msgType 0 + empty payload is Go's heartbeat *request*, not a heartbeat
    // reply, but it is still an empty payload and is ignored.
    LanUdpEvent heartbeatRequest = MakeLanEvent(valid);
    heartbeatRequest.msgType     = static_cast<std::uint8_t>(LanUdpMessageType::kRequestAck);
    heartbeatRequest.payload.clear();
    heartbeatRequest.plaintext.reset();
    heartbeatRequest.json.reset();
    result = world.runtime->ApplyLanEvent(heartbeatRequest);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.heartbeatEvents, 0);
    CHECK_EQ_INT(result.stats.emptyPayloadEvents, 1);
    CHECK_EQ_INT(result.stats.skippedEvents, 1);

    // Payload present but no parsed JSON (e.g. decrypt/json failure dropped by
    // the service; injected directly here).
    LanUdpEvent noJson = MakeLanEvent(valid);
    noJson.json.reset();
    result = world.runtime->ApplyLanEvent(noJson);
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    CHECK(!result.warnings.empty());
    CHECK_EQ_INT(result.stats.applied, 0);

    // JSON value that is not an object.
    result = world.runtime->ApplyLanEvent(MakeLanEvent("[]"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);
    CHECK_EQ_INT(result.stats.skippedEvents, 1);

    // Missing or non-string "type".
    result = world.runtime->ApplyLanEvent(MakeLanEvent(R"({"data":{"sequence":"SEQ-1","route":1,"property":{}}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    result = world.runtime->ApplyLanEvent(MakeLanEvent(R"({"type":7,"data":{}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);

    // A non-device command type is skipped (no terminal/system handling here).
    result = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("sys.reply", "SEQ-1", 1, R"({})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.commandsSeen, 0);
    CHECK_EQ_INT(result.stats.skippedEvents, 1);
    result = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("terminal.host", "SEQ-1", 1, R"({})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.commandsSeen, 0);
    CHECK_EQ_INT(result.stats.skippedEvents, 1);

    // None of the above may have touched state or revisions.
    CHECK(world.Lamp() && world.Lamp()->state.onOff == std::optional<bool>(true));
    CHECK(world.Lamp() && world.Lamp()->revision == lampRev);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(world.Dimmer() && world.Dimmer()->revision == dimmerRev);
}

void TestLanMalformedCommandsAndUnknownIds()
{
    LanWorld world;
    const std::optional<EntityRecord> lampBefore   = world.Lamp();
    const std::optional<EntityRecord> dimmerBefore = world.Dimmer();
    CHECK(lampBefore.has_value());
    CHECK(dimmerBefore.has_value());
    if (!lampBefore || !dimmerBefore)
    {
        return;
    }

    // Valid device command type, but unusable data shapes.
    HostRuntimeLanResult result = world.runtime->ApplyLanEvent(MakeLanEvent(R"({"type":"device.light"})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.commandsSeen, 1);
    CHECK_EQ_INT(result.stats.malformedItems, 1);
    CHECK_EQ_INT(result.stats.applied, 0);

    result = world.runtime->ApplyLanEvent(MakeLanEvent(R"({"type":"device.light","data":[]})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.commandsSeen, 1);
    CHECK_EQ_INT(result.stats.malformedItems, 1);

    result = world.runtime->ApplyLanEvent(MakeLanEvent(R"({"type":"device.light","data":{"route":2,"property":{"light":10}}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1); // missing sequence

    result = world.runtime->ApplyLanEvent(
        MakeLanEvent(R"({"type":"device.light","data":{"sequence":"","route":2,"property":{"light":10}}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1); // empty sequence

    result = world.runtime->ApplyLanEvent(
        MakeLanEvent(R"({"type":"device.light","data":{"sequence":5,"route":2,"property":{"light":10}}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1); // wrong sequence type

    result = world.runtime->ApplyLanEvent(
        MakeLanEvent(R"({"type":"device.light","data":{"sequence":"SEQ-1","route":"2","property":{"light":10}}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1); // wrong route type

    result = world.runtime->ApplyLanEvent(
        MakeLanEvent(R"({"type":"device.light","data":{"sequence":"SEQ-1","property":{"light":10}}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1); // missing route

    result = world.runtime->ApplyLanEvent(
        MakeLanEvent(R"({"type":"device.light","data":{"sequence":"SEQ-1","route":-1,"property":{"light":10}}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1); // negative route

    result = world.runtime->ApplyLanEvent(
        MakeLanEvent(R"({"type":"device.light","data":{"sequence":"SEQ-1","route":2}})")); // missing property
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);

    result = world.runtime->ApplyLanEvent(
        MakeLanEvent(R"({"type":"device.light","data":{"sequence":"SEQ-1","route":2,"property":[1]}})"));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.malformedItems, 1);

    // Unknown sequence-route id: only counters/warning.
    result = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.light", "NOPE", 2, R"({"light":10})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.commandsSeen, 1);
    CHECK_EQ_INT(result.stats.unknownIds, 1);
    CHECK_EQ_INT(result.stats.applied, 0);
    CHECK(!result.warnings.empty());

    // Mapping errors: out-of-range and wrong-type state values.
    result = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.light", "SEQ-1", 2, R"({"light":150})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.mappingErrors, 1);
    CHECK_EQ_INT(result.stats.applied, 0);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(65));

    result = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.light", "SEQ-1", 2, R"({"switch":true})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.mappingErrors, 1);
    CHECK(world.Dimmer() && world.Dimmer()->state.onOff == std::optional<bool>(true));

    // Valid command with only an unknown state key: merge is a no-op.
    const uint64_t dimmerRev = world.Dimmer() ? world.Dimmer()->revision : 0;
    result = world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.light", "SEQ-1", 2, R"({"whoops":1})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.unchanged, 1);
    CHECK(world.Dimmer() && world.Dimmer()->revision == dimmerRev);

    // Nothing above changed state or revision.
    CHECK(world.Lamp() && world.Lamp()->state.onOff == std::optional<bool>(true));
    CHECK(world.Lamp() && world.Lamp()->revision == lampBefore->revision);
    CHECK(world.Dimmer() && world.Dimmer()->state.brightnessPercent == std::optional<uint8_t>(65));
    CHECK(world.Dimmer() && world.Dimmer()->revision == dimmerBefore->revision);
    CHECK(!world.runtime->PersistencePending());
}

void TestLanAmbiguousDeviceNo()
{
    TestEnv env{ false };
    DeviceSpec first;
    first.deviceNo          = "SEQ-9-9";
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

    const HostRuntimeLanResult result =
        runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.power", "SEQ-9", 9, R"({"switch":"off"})")));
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

void TestLanPersistenceRestartAndStop()
{
    LanWorld world;
    const std::optional<EntityRecord> before = world.Lamp();
    CHECK(before.has_value());
    if (!before)
    {
        return;
    }
    const StableUid lampUid = before->stableUid;

    HostRuntimeLanResult result =
        world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.power", "SEQ-1", 1, R"({"switch":"off"})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK(world.Lamp() && world.Lamp()->state.onOff == std::optional<bool>(false));

    CHECK(world.runtime->Stop().ok());
    CHECK(!world.runtime->IsInitialized());
    CHECK(!world.runtime->IsLanStarted());
    const HostRuntimeLanResult afterStop =
        world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.power", "SEQ-1", 1, R"({"switch":"on"})")));
    CHECK(afterStop.status.code == HostRuntimeErrorCode::kNotInitialized);
    world.runtime.reset();

    std::unique_ptr<HostRuntime> restarted = world.env.MakeRuntime();
    CHECK(restarted->Initialize().ok());
    CHECK(!restarted->IsLanStarted());
    const std::optional<EntityRecord> restored = restarted->FindBySource(DeviceSource(world.lamp));
    CHECK(restored.has_value());
    CHECK(restored && restored->stableUid == lampUid);
    CHECK(restored && restored->state.onOff == std::optional<bool>(false));
    CHECK(restored && restored->availability == dxh::model::Availability::kStale); // loaded records start stale

    // LAN is not bound-state gated: an accepted event makes the loaded record
    // fresh again and updates the state through the same mapper path.
    result = restarted->ApplyLanEvent(MakeLanEvent(LanCommand("device.light", "SEQ-1", 2, R"({"light":42})")));
    CHECK(result.ok());
    CHECK_EQ_INT(result.stats.applied, 1);
    CHECK_EQ_INT(result.stats.changed, 1);
    const std::optional<EntityRecord> updatedDimmer = restarted->FindBySource(DeviceSource(world.dimmer));
    CHECK(updatedDimmer.has_value());
    CHECK(updatedDimmer && updatedDimmer->state.brightnessPercent == std::optional<uint8_t>(42));
    CHECK(updatedDimmer && updatedDimmer->availability == dxh::model::Availability::kFresh);
    CHECK(restarted->FindBySource(DeviceSource(world.lamp)) &&
          restarted->FindBySource(DeviceSource(world.lamp))->state.onOff == std::optional<bool>(false));
    CHECK(restarted->Stop().ok());
    restarted.reset();
}

void TestLanPersistenceFailureAndRetry()
{
    LanWorld world;
    const std::optional<EntityRecord> before = world.Lamp();
    CHECK(before.has_value());
    if (!before)
    {
        return;
    }
    CHECK(world.events.empty());

    sqlite3 * rawDb = nullptr;
    CHECK_EQ_INT(sqlite3_open(world.env.db.path.c_str(), &rawDb), SQLITE_OK);
    const char * createTrigger = "CREATE TRIGGER dxh_lan_fail_entity_update BEFORE UPDATE ON t_entity "
                                 "BEGIN SELECT RAISE(ABORT, 'injected write failure'); END;";
    CHECK(sqlite3_exec(rawDb, createTrigger, nullptr, nullptr, nullptr) == SQLITE_OK);

    HostRuntimeLanResult result =
        world.runtime->ApplyLanEvent(MakeLanEvent(LanCommand("device.power", "SEQ-1", 1, R"({"switch":"off"})")));
    CHECK(result.status.code == HostRuntimeErrorCode::kPersistenceFailed);
    CHECK(world.runtime->PersistencePending());
    CHECK(world.runtime->DirtyCount() > 0);
    CHECK_EQ_INT(world.events.size(), 0); // withheld until the SQLite batch commits
    CHECK(world.runtime->QueuedEventCount() > 0);
    CHECK(world.Lamp() && world.Lamp()->state.onOff == std::optional<bool>(false));
    CHECK(world.Lamp() && world.Lamp()->revision > before->revision);

    CHECK(sqlite3_exec(rawDb, "DROP TRIGGER dxh_lan_fail_entity_update;", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK_EQ_INT(sqlite3_close(rawDb), SQLITE_OK);

    const HostRuntimeStatus flushed = world.runtime->FlushPendingWrites();
    CHECK(flushed.ok());
    CHECK(!world.runtime->PersistencePending());
    CHECK_EQ_INT(world.runtime->QueuedEventCount(), 0);
    CHECK(world.events.size() > 0);
    CHECK(world.events.back() && world.events.back()->state.onOff == std::optional<bool>(false));

    CHECK(world.runtime->Stop().ok());
    world.runtime.reset();
    std::unique_ptr<HostRuntime> restarted = world.env.MakeRuntime();
    CHECK(restarted->Initialize().ok());
    const std::optional<EntityRecord> restored = restarted->FindBySource(DeviceSource(world.lamp));
    CHECK(restored && restored->state.onOff == std::optional<bool>(false));
    CHECK(restarted->Stop().ok());
}

void TestLanOptionsLifecycleAndQueue()
{
    // LanUdpServiceOptions defaults are the Go UDP_GROUP_IP / UDP_GROUP_PORT /
    // UDP_SEND_DEVICE_ID values.
    const LanUdpServiceOptions defaults;
    CHECK_EQ_STR(defaults.multicastAddress, "239.0.0.188");
    CHECK_EQ_INT(defaults.bindPort, 54283);
    CHECK_EQ_STR(defaults.sendDeviceId, "FFFFFFFFFFFF");

    TestEnv env{ false };
    DeviceSpec lamp;
    lamp.deviceNo          = "SEQ-1-1";
    lamp.deviceName        = "Lamp One";
    env.cloud.devices.body = DevicesBody({ lamp });

    HostRuntimeOptions options = env.Options();
    CHECK(!options.lan.has_value()); // LAN is opt-in

    // The CloudApi-backed lanSecretKey provider returns empty before HostLogin
    // and the SessionInfo lanSecretKey afterwards.
    {
        dxh::duwi::CloudApi cloudApi(options.cloud);
        const dxh::host::LanUdpSecretKeyProvider provider = dxh::host::MakeCloudLanSecretKeyProvider(cloudApi);
        CHECK(provider().empty());
        CHECK(cloudApi.HostLogin().ok());
        CHECK_EQ_STR(provider(), "LAN-SECRET-1");
    }

    // Loopback-only LAN listener on an ephemeral port; plaintext JSON is the
    // documented test-only LanUdpService option.
    options.lan                      = LanUdpServiceOptions{};
    options.lan->bindAddress         = "127.0.0.1";
    options.lan->bindPort            = 0;
    options.lan->joinMulticastGroup  = false;
    options.lan->acceptPlaintextJson = true;
    options.lan->pollTimeout         = std::chrono::milliseconds(20);

    std::unique_ptr<HostRuntime> runtime = std::make_unique<HostRuntime>(options);
    CHECK(runtime->Initialize().ok());
    CHECK(!runtime->IsLanStarted()); // not logged in yet, even though lan is configured

    // Login failure must not start the LAN service.
    env.cloud.login.body                     = ApiErrorBody("11009", "invalid auth code");
    const HostRuntimeSyncResult loginFailure = runtime->SynchronizeOnce();
    CHECK(!loginFailure.ok());
    CHECK(!runtime->IsLanStarted());
    CHECK(!runtime->IsLanRunning());

    // Login success with a non-empty lanSecretKey starts the listener.
    env.cloud.login.body               = LoginSuccessBody();
    const HostRuntimeSyncResult synced = runtime->SynchronizeOnce();
    CHECK(synced.ok());
    CHECK(runtime->IsLanStarted());
    CHECK(runtime->IsLanRunning());
    const std::uint16_t boundPort = runtime->LanBoundPort();
    CHECK(boundPort != 0);

    // Send a real plaintext frame to 127.0.0.1:<ephemeral> on the receive
    // thread; the callback must only enqueue and DrainLanEvents() must apply it.
    const std::string commandJson = LanCommand("device.power", "SEQ-1", 1, R"({"switch":"off"})");
    const dxh::duwi::Bytes payload(commandJson.begin(), commandJson.end());
    dxh::duwi::UdpPackage package = dxh::duwi::MakeUdpPackage("A1B2C3D4E5F6", payload, false);
    dxh::duwi::Bytes frame;
    std::string encodeError;
    CHECK(dxh::duwi::SerializeUdpPackage(package, frame, &encodeError));

    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    if (fd >= 0)
    {
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        destination.sin_port   = htons(boundPort);
        CHECK(::inet_pton(AF_INET, "127.0.0.1", &destination.sin_addr) == 1);
        const ssize_t sent =
            ::sendto(fd, frame.data(), frame.size(), 0, reinterpret_cast<const sockaddr *>(&destination), sizeof(destination));
        CHECK_EQ_INT(sent, static_cast<long long>(frame.size()));
        ::close(fd);
    }

    bool eventQueued = false;
    for (int attempt = 0; attempt < 400 && !eventQueued; ++attempt)
    {
        eventQueued = runtime->PendingLanEventCount() > 0;
        if (!eventQueued)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    CHECK(eventQueued);
    if (eventQueued)
    {
        const HostRuntimeLanResult drained = runtime->DrainLanEvents();
        CHECK(drained.ok());
        CHECK(drained.stats.eventsSeen >= 1);
        CHECK(drained.stats.commandsSeen >= 1);
        CHECK(drained.stats.applied >= 1);
        CHECK(drained.stats.filteredSelfIp == 0); // loopback is not a non-loopback self address
        CHECK(runtime->FindBySource(DeviceSource(lamp)).has_value());
        CHECK(runtime->FindBySource(DeviceSource(lamp)) &&
              runtime->FindBySource(DeviceSource(lamp))->state.onOff == std::optional<bool>(false));
        CHECK_EQ_INT(runtime->PendingLanEventCount(), 0);
    }

    CHECK(runtime->Stop().ok());
    CHECK(!runtime->IsLanStarted());
    CHECK(!runtime->IsLanRunning());
    CHECK_EQ_INT(runtime->LanBoundPort(), 0);
    CHECK_EQ_INT(runtime->PendingLanEventCount(), 0); // Stop clears the undrained queue

    // A login response without lanSecretKey must not start LAN either.
    TestEnv noKeyEnv{ false };
    DeviceSpec noKeyLamp;
    noKeyLamp.deviceNo                        = "SEQ-2-1";
    noKeyEnv.cloud.devices.body               = DevicesBody({ noKeyLamp });
    noKeyEnv.cloud.login.body                 = LoginSuccessBodyWithKey("");
    HostRuntimeOptions noKeyOptions           = noKeyEnv.Options();
    noKeyOptions.lan                          = LanUdpServiceOptions{};
    noKeyOptions.lan->bindAddress             = "127.0.0.1";
    noKeyOptions.lan->bindPort                = 0;
    noKeyOptions.lan->joinMulticastGroup      = false;
    std::unique_ptr<HostRuntime> noKeyRuntime = std::make_unique<HostRuntime>(noKeyOptions);
    CHECK(noKeyRuntime->Initialize().ok());
    const HostRuntimeSyncResult noKeySync = noKeyRuntime->SynchronizeOnce();
    CHECK(noKeySync.ok());
    CHECK(!noKeyRuntime->IsLanStarted());
    CHECK(!noKeyRuntime->IsLanRunning());
    CHECK(noKeyRuntime->Stop().ok());
}

} // namespace

int main()
{
    TestLanDeviceStateUpdates();
    TestLanFiltersAndGate();
    TestLanMalformedCommandsAndUnknownIds();
    TestLanAmbiguousDeviceNo();
    TestLanPersistenceRestartAndStop();
    TestLanPersistenceFailureAndRetry();
    TestLanOptionsLifecycleAndQueue();

    std::printf("host-runtime LAN tests: %d checks, %d failures\n", gChecks.load(), gFailures.load());
    return gFailures == 0 ? 0 : 1;
}
