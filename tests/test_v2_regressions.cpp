/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Formal SDK-independent regression tests for the v2 domain audit findings
 * F-01..F-04 (docs/test/FEATURE_MATRIX.md §9). They were converted from the
 * non-gating tests/review probes after the fixes landed:
 *   F-01  KelvinToMatterMired / MatterMiredToKelvin reject values above
 *         Matter's ColorTemperatureMireds max 65279;
 *   F-02  EntityCatalog::Snapshot() returns hostEpoch + snapshot revision and
 *         the global snapshot revision is >= every included record revision;
 *   F-03  EntityCatalog::Add refuses profiles whose mandatory non-null state
 *         fields are missing (model::IsStatePublishable);
 *   F-04  EndpointIdAllocator refuses the zero stableUid.
 *   F-11  EventQueue is bounded (capacity default 4096; Post returns false when
 *         full without dropping queued events).
 *   F-12  ValidateState returns {code, reason} and rejects out-of-range values
 *         for present fields; EntityCatalog::Add refuses them.
 *
 * Wired into tests/run_host_tests.sh. No connectedhomeip dependency.
 */

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <string>

#include "bridge/EndpointIdAllocator.h"
#include "host/EntityCatalog.h"
#include "host/EventQueue.h"
#include "model/EntityTypes.h"
#include "model/ProfileValidation.h"
#include "model/UnitConversions.h"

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

using dxh::host::EntityCatalog;
using dxh::host::UpdateResult;
using dxh::model::Availability;
using dxh::model::EntityKind;
using dxh::model::EntityRecord;
using dxh::model::EntityState;
using dxh::model::OnlineState;
using dxh::model::ProfileId;
using dxh::model::SourceKey;
using dxh::model::StableUid;

StableUid Uid(uint8_t number)
{
    StableUid uid{};
    uid[15] = number;
    return uid;
}

SourceKey DeviceKey(const char * objectNo)
{
    SourceKey key;
    key.kind         = EntityKind::kDevice;
    key.houseNo      = "house-1";
    key.terminalSequence = "terminal-1";
    key.routeNum     = 1;
    key.objectNo     = objectNo;
    return key;
}

EntityRecord MakeOnOffLight(uint8_t number, const char * objectNo)
{
    EntityRecord record;
    record.stableUid         = Uid(number);
    record.profile           = ProfileId::kOnOffLight;
    record.sourceKey         = DeviceKey(objectNo);
    record.name              = "Lamp";
    record.state.onOff       = true;
    return record;
}

// F-01: the locked 1.6.1 data model constrains ColorTemperatureMireds to
// 1..65279 (data_model/1.6.1/clusters/ColorControl.xml, max=65279).
void TestMiredBounds()
{
    for (const uint32_t kelvin : { 1u, 10u, 15u })
    {
        CHECK(!dxh::model::KelvinToMatterMired(kelvin).has_value());
    }

    // 1e6/16 = 62500 <= 65279 is the smallest valid Kelvin boundary of these.
    const auto boundary = dxh::model::KelvinToMatterMired(16);
    CHECK(boundary.has_value());
    CHECK(boundary.value_or(0) == 62500);

    const auto common = dxh::model::KelvinToMatterMired(6500);
    CHECK(common.has_value());
    CHECK(common.value_or(0) == 154);

    CHECK(dxh::model::MatterMiredToKelvin(65279).has_value());
    CHECK(!dxh::model::MatterMiredToKelvin(65280).has_value());
    CHECK(!dxh::model::MatterMiredToKelvin(0).has_value());
    CHECK(!dxh::model::KelvinToMatterMired(0).has_value());

    // 100000 K = 10 mired is valid; the old 65280 boundary is not.
    const auto veryCool = dxh::model::KelvinToMatterMired(100000);
    CHECK(veryCool.has_value());
    CHECK(veryCool.value_or(0) == 10);
}

// F-04: a zero stableUid is not an identity and must never acquire an endpoint.
void TestZeroUidRejected()
{
    dxh::bridge::EndpointIdAllocator allocator;
    const StableUid zero{};

    const auto acquired = allocator.Acquire(zero);
    CHECK(acquired.error == dxh::bridge::EndpointIdAllocator::Error::kInvalidUid);
    CHECK(acquired.endpointId == 0);
    CHECK(allocator.ActiveCount() == 0);
    CHECK(!allocator.Lookup(zero).has_value());

    CHECK(allocator.Restore(zero, 3, true) == dxh::bridge::EndpointIdAllocator::RestoreResult::kInvalidUid);
    CHECK(allocator.Restore(zero, 3, false) == dxh::bridge::EndpointIdAllocator::RestoreResult::kInvalidUid);
    CHECK(allocator.ActiveCount() == 0);

    // The rejection must not consume the first id: a valid UID still gets 3.
    const auto valid = allocator.Acquire(Uid(1));
    CHECK(valid.error == dxh::bridge::EndpointIdAllocator::Error::kNone);
    CHECK(valid.endpointId == 3);
    CHECK(allocator.ActiveCount() == 1);
}

// F-02: snapshot has a global revision, includes tombstones and every record's
// revision is bounded by that snapshot revision.
void TestSnapshotRevision()
{
    EntityCatalog catalog("epoch-snapshot");
    CHECK(catalog.SnapshotRevision() == 0);

    const auto empty = catalog.Snapshot();
    CHECK(empty.hostEpoch == "epoch-snapshot");
    CHECK(empty.revision == 0);
    CHECK(empty.records.empty());

    CHECK(catalog.Add(MakeOnOffLight(1, "dev-1")));
    CHECK(catalog.SnapshotRevision() == 1);
    auto snapshot = catalog.Snapshot();
    CHECK(snapshot.revision == 1);
    CHECK(snapshot.records.size() == 1);
    CHECK(snapshot.records[0].revision == 1);

    EntityState patch;
    patch.onOff = false;
    CHECK(catalog.ApplyState(Uid(1), patch) == UpdateResult::kChanged);
    snapshot = catalog.Snapshot();
    CHECK(snapshot.revision == 2);
    CHECK(snapshot.revision >= snapshot.records[0].revision);

    // No-op mutations must not move the global snapshot revision.
    CHECK(catalog.ApplyState(Uid(1), patch) == UpdateResult::kNoChange);
    CHECK(catalog.SetName(Uid(1), "Lamp") == UpdateResult::kNoChange);
    CHECK(catalog.SnapshotRevision() == 2);
    CHECK(catalog.Snapshot().revision == 2);

    CHECK(catalog.Add(MakeOnOffLight(2, "dev-2")));
    CHECK(catalog.SnapshotRevision() == 3);
    snapshot = catalog.Snapshot();
    CHECK(snapshot.records.size() == 2);
    CHECK(snapshot.revision == 3);
    for (const auto & record : snapshot.records)
    {
        CHECK(record.revision <= snapshot.revision);
        CHECK(record.hostEpoch == "epoch-snapshot");
    }

    // A tombstone is part of the snapshot (so a consumer can retire it).
    CHECK(catalog.SetPresent(Uid(2), false) == UpdateResult::kChanged);
    snapshot = catalog.Snapshot();
    CHECK(snapshot.revision == 4);
    CHECK(snapshot.records.size() == 2);
    CHECK(!snapshot.records[1].present);

    for (int i = 0; i < 5; ++i)
    {
        EntityState step;
        step.temperatureCentiC = 2000 + i;
        CHECK(catalog.ApplyState(Uid(1), step) == UpdateResult::kChanged);
    }
    snapshot = catalog.Snapshot();
    CHECK(catalog.SnapshotRevision() == 9);
    CHECK(snapshot.revision == 9);
    for (const auto & record : snapshot.records)
    {
        CHECK(record.revision <= snapshot.revision);
    }
}

// F-03: missing mandatory non-null state fields prevent an endpoint from being
// published; an explicit false/0 value is valid.
void TestPublishValidation()
{
    using dxh::model::IsStatePublishable;

    const EntityState empty;
    CHECK(!IsStatePublishable(ProfileId::kUnknown, empty));
    CHECK(!IsStatePublishable(ProfileId::kOnOffLight, empty));
    CHECK(!IsStatePublishable(ProfileId::kDimmableLight, empty));
    CHECK(!IsStatePublishable(ProfileId::kTemperatureSensor, empty));
    CHECK(!IsStatePublishable(ProfileId::kAirQualitySensor, empty));

    EntityState off;
    off.onOff = false;
    CHECK(IsStatePublishable(ProfileId::kOnOffLight, off));
    CHECK(IsStatePublishable(ProfileId::kSwitch, off));
    CHECK(!IsStatePublishable(ProfileId::kDimmableLight, off));

    EntityState dimmed = off;
    dimmed.brightnessPercent = 80;
    CHECK(IsStatePublishable(ProfileId::kDimmableLight, dimmed));

    EntityState temp;
    temp.temperatureCentiC = 2150;
    CHECK(IsStatePublishable(ProfileId::kTemperatureSensor, temp));
    CHECK(!IsStatePublishable(ProfileId::kHumiditySensor, temp));

    EntityState air;
    air.airQuality = dxh::model::AirQualityLevel::kGood;
    CHECK(IsStatePublishable(ProfileId::kAirQualitySensor, air));

    // Virtual action endpoints do not require sensor/load state.
    CHECK(IsStatePublishable(ProfileId::kRemoteSwitch, empty));
    CHECK(IsStatePublishable(ProfileId::kRemoteLight, empty));
    CHECK(IsStatePublishable(ProfileId::kRemoteWindow, empty));

    EntityCatalog catalog("epoch-validation");
    EntityRecord missing = MakeOnOffLight(1, "dev-1");
    missing.state.onOff.reset();
    CHECK(!catalog.Add(missing));
    CHECK(catalog.Size() == 0);
    CHECK(catalog.SnapshotRevision() == 0);

    EntityRecord valid = MakeOnOffLight(1, "dev-1");
    CHECK(catalog.Add(valid));
    CHECK(catalog.Size() == 1);
    CHECK(catalog.SnapshotRevision() == 1);
}

// F-12: ValidateState returns structured codes/reasons for present but invalid
// values, in addition to requiring mandatory fields; EntityCatalog refuses them.
void TestValidationRanges()
{
    using dxh::model::IsStatePublishable;
    using dxh::model::StateValidationCode;
    using dxh::model::ValidateState;

    const EntityState empty;
    const auto unknown     = ValidateState(ProfileId::kUnknown, empty);
    CHECK(unknown.code == StateValidationCode::kUnknownProfile);
    CHECK(unknown.reason != nullptr);
    const auto missing = ValidateState(ProfileId::kOnOffLight, empty);
    CHECK(missing.code == StateValidationCode::kMissingRequiredState);
    CHECK(missing.reason != nullptr);

    // Missing mandatory state is rejected and never published.
    EntityCatalog catalog("epoch-range");
    EntityRecord missingLamp = MakeOnOffLight(1, "dev-range-missing");
    missingLamp.state.onOff.reset();
    CHECK(!catalog.Add(missingLamp));
    CHECK(catalog.SnapshotRevision() == 0);

    // Brightness must be 0..100; 100 is the valid upper boundary.
    EntityState dimmed;
    dimmed.onOff             = true;
    dimmed.brightnessPercent = 100;
    CHECK(ValidateState(ProfileId::kDimmableLight, dimmed).ok());
    dimmed.brightnessPercent = 200;
    const auto badBrightness = ValidateState(ProfileId::kDimmableLight, dimmed);
    CHECK(badBrightness.code == StateValidationCode::kOutOfRange);
    CHECK(badBrightness.reason != nullptr);
    CHECK(!IsStatePublishable(ProfileId::kDimmableLight, dimmed));

    EntityRecord badBrightnessRecord = MakeOnOffLight(2, "dev-range-brightness");
    badBrightnessRecord.profile      = ProfileId::kDimmableLight;
    badBrightnessRecord.state.brightnessPercent = 200;
    CHECK(!catalog.Add(badBrightnessRecord));
    CHECK(catalog.SnapshotRevision() == 0);

    // Temperature has a Matter int16 range (-27315..32766 centi-C).
    EntityState temperature;
    temperature.temperatureCentiC = dxh::model::kMatterTemperatureMaxCentiC;
    CHECK(ValidateState(ProfileId::kTemperatureSensor, temperature).ok());
    temperature.temperatureCentiC = dxh::model::kMatterTemperatureMaxCentiC + 1;
    CHECK(ValidateState(ProfileId::kTemperatureSensor, temperature).code == StateValidationCode::kOutOfRange);
    temperature.temperatureCentiC = dxh::model::kMatterTemperatureMinCentiC - 1;
    CHECK(ValidateState(ProfileId::kTemperatureSensor, temperature).code == StateValidationCode::kOutOfRange);

    // Color temperature must be convertible to a legal Matter mired value.
    EntityState ct;
    ct.onOff                 = true;
    ct.colorTemperatureKelvin = 16;
    CHECK(ValidateState(ProfileId::kColorTemperatureOnlyLight, ct).ok());
    ct.colorTemperatureKelvin = 0;
    CHECK(ValidateState(ProfileId::kColorTemperatureOnlyLight, ct).code == StateValidationCode::kOutOfRange);

    // Humidity 0..10000, lift 0..100, tilt -90..90.
    EntityState humidity;
    humidity.humidityBasisPoints = 10000;
    CHECK(ValidateState(ProfileId::kHumiditySensor, humidity).ok());
    humidity.humidityBasisPoints = 10001;
    CHECK(ValidateState(ProfileId::kHumiditySensor, humidity).code == StateValidationCode::kOutOfRange);

    EntityState covering;
    covering.liftPercent = 100;
    CHECK(ValidateState(ProfileId::kWindowCoveringPosition, covering).ok());
    covering.liftPercent = 101;
    CHECK(ValidateState(ProfileId::kWindowCoveringPosition, covering).code == StateValidationCode::kOutOfRange);

    covering.liftPercent = 50;
    covering.tiltDegrees = 90;
    CHECK(ValidateState(ProfileId::kWindowCoveringHorizontalTilt, covering).ok());
    covering.tiltDegrees = 91;
    CHECK(ValidateState(ProfileId::kWindowCoveringHorizontalTilt, covering).code == StateValidationCode::kOutOfRange);

    // A valid state still passes Add and increments the snapshot revision.
    EntityRecord validDimmed = MakeOnOffLight(3, "dev-range-valid");
    validDimmed.profile      = ProfileId::kDimmableLight;
    validDimmed.state.brightnessPercent = 42;
    CHECK(catalog.Add(validDimmed));
    CHECK(catalog.Size() == 1);
    CHECK(catalog.SnapshotRevision() == 1);
}

// F-11: EventQueue is bounded and rejects new posts without dropping queued ones.
void TestEventQueueCapacity()
{
    dxh::host::EventQueue queue(1);
    CHECK(queue.Capacity() == 1);
    CHECK(queue.Start());

    std::promise<void> entered;
    std::promise<void> release;
    std::promise<void> secondDone;
    auto enteredFuture = entered.get_future();
    auto releaseFuture = release.get_future();
    auto secondFuture  = secondDone.get_future();
    bool secondRan     = false;
    bool rejectedRan   = false;

    CHECK(queue.Post([&] {
        entered.set_value();
        releaseFuture.wait();
    }));
    CHECK(enteredFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(queue.PendingCount() == 0); // the worker is busy and has popped the first event

    CHECK(queue.Post([&] {
        secondRan = true;
        secondDone.set_value();
    }));
    CHECK(queue.PendingCount() == 1);

    // Full queue: Post returns false, the accepted event is still queued and no
    // event is silently discarded.
    CHECK(!queue.Post([&] { rejectedRan = true; }));
    CHECK(queue.PendingCount() == 1);

    release.set_value();
    CHECK(secondFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(queue.WaitForIdle(std::chrono::seconds(5)));
    CHECK(secondRan);
    CHECK(!rejectedRan);
    queue.Stop();
    CHECK(queue.Capacity() == 1);

    dxh::host::EventQueue defaultQueue;
    CHECK(defaultQueue.Capacity() == 4096);

    bool threw = false;
    try
    {
        dxh::host::EventQueue invalid(0);
    }
    catch (const std::invalid_argument &)
    {
        threw = true;
    }
    CHECK(threw);
}

} // namespace

int main()
{
    TestMiredBounds();
    TestZeroUidRejected();
    TestSnapshotRevision();
    TestPublishValidation();
    TestValidationRanges();
    TestEventQueueCapacity();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}