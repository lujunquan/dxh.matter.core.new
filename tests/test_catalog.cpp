/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-independent EntityCatalog state owner.
 */

#include <cstdio>
#include <utility>
#include <string>

#include "host/EntityCatalog.h"
#include "model/ProfileValidation.h"
#include "TestSupport.h"

namespace {




using dxh::host::EntityCatalog;
using dxh::host::UpdateResult;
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
    key.kind = dxh::model::EntityKind::kDevice;
    key.houseNo = "house-1";
    key.terminalSequence = "";
    key.routeNum = 0;
    key.objectNo = objectNo;
    return key;
}

EntityRecord MakeLamp(uint8_t number, const char * objectNo)
{
    EntityRecord record;
    record.stableUid = Uid(number);
    record.profile = ProfileId::kDimmableLight;
    record.sourceKey = DeviceKey(objectNo);
    record.name = "Lamp";
    record.state.onOff = true;
    record.state.brightnessPercent = 42;
    return record;
}

void TestAddFindAndDuplicateChecks()
{
    EntityCatalog catalog("epoch-1");
    int events = 0;
    std::shared_ptr<const EntityRecord> lastEvent;
    catalog.SetEventSink([&](std::shared_ptr<const EntityRecord> record) {
        ++events;
        lastEvent = std::move(record);
    });

    CHECK(catalog.Add(MakeLamp(1, "dev-1")));
    CHECK(catalog.Size() == 1);
    CHECK(events == 1);
    CHECK(lastEvent != nullptr);
    CHECK(lastEvent && lastEvent->revision == 1);
    CHECK(lastEvent && lastEvent->hostEpoch == "epoch-1");

    const auto found = catalog.Find(Uid(1));
    CHECK(found.has_value());
    CHECK(found && found->name == "Lamp");
    CHECK(!catalog.Add(MakeLamp(1, "dev-other")));
    CHECK(catalog.Size() == 1);

    // Duplicate source key with a different stableUid is refused.
    CHECK(!catalog.Add(MakeLamp(2, "dev-1")));

    // Unknown profile and zero uid are invalid.
    EntityRecord unknownProfile = MakeLamp(3, "dev-3");
    unknownProfile.profile = ProfileId::kUnknown;
    CHECK(!catalog.Add(unknownProfile));
    EntityRecord zeroUid = MakeLamp(4, "dev-4");
    zeroUid.stableUid = {};
    CHECK(!catalog.Add(zeroUid));

    EntityRecord missingOnOff = MakeLamp(5, "dev-5");
    missingOnOff.state.onOff.reset();
    CHECK(!catalog.Add(missingOnOff));

    EntityRecord badBrightness = MakeLamp(6, "dev-6");
    badBrightness.state.brightnessPercent = 200;
    CHECK(!catalog.Add(badBrightness));
    CHECK(dxh::model::ValidateState(badBrightness.profile, badBrightness.state).code ==
          dxh::model::StateValidationCode::kOutOfRange);
    CHECK(dxh::model::ValidateState(badBrightness.profile, badBrightness.state).reason != nullptr);

    EntityRecord badTemperature = MakeLamp(7, "dev-7");
    badTemperature.state.temperatureCentiC = 400000;
    CHECK(!catalog.Add(badTemperature));
    EntityRecord badKelvin = MakeLamp(8, "dev-8");
    badKelvin.state.colorTemperatureKelvin = 0;
    CHECK(!catalog.Add(badKelvin));
}

void TestPartialUpdatesAndRevisions()
{
    EntityCatalog catalog("epoch-1");
    int events = 0;
    catalog.SetEventSink([&](std::shared_ptr<const EntityRecord>) { ++events; });

    CHECK(catalog.Add(MakeLamp(1, "dev-1")));
    const auto initial = catalog.Find(Uid(1));
    CHECK(initial && initial->revision == 1);
    CHECK(catalog.SnapshotRevision() == 1);

    EntityState patch;
    patch.temperatureCentiC = 2500;
    CHECK(catalog.ApplyState(Uid(1), patch) == UpdateResult::kChanged);
    CHECK(catalog.SnapshotRevision() == 2);
    auto updated = catalog.Find(Uid(1));
    CHECK(updated && updated->revision == 2);
    CHECK(updated && updated->state.temperatureCentiC.value_or(0) == 2500);
    CHECK(updated && updated->state.onOff.value_or(false));
    CHECK(updated && updated->state.brightnessPercent.value_or(0) == 42);

    const int eventsBeforeNoop = events;
    CHECK(catalog.ApplyState(Uid(1), EntityState{}) == UpdateResult::kNoChange);
    CHECK(catalog.ApplyState(Uid(1), patch) == UpdateResult::kNoChange);
    CHECK(events == eventsBeforeNoop);
    CHECK(catalog.Find(Uid(1))->revision == 2);

    CHECK(catalog.SetName(Uid(1), "Lamp") == UpdateResult::kNoChange);
    CHECK(catalog.SetName(Uid(1), "Desk Lamp") == UpdateResult::kChanged);
    CHECK(catalog.Find(Uid(1))->name == "Desk Lamp");
    CHECK(catalog.Find(Uid(1))->revision == 3);

    CHECK(catalog.SetOnline(Uid(1), OnlineState::kOnline) == UpdateResult::kChanged);
    CHECK(catalog.SetOnline(Uid(1), OnlineState::kOnline) == UpdateResult::kNoChange);
    CHECK(catalog.SetAvailability(Uid(1), dxh::model::Availability::kFresh) == UpdateResult::kChanged);
    CHECK(catalog.SetPresent(Uid(1), false) == UpdateResult::kChanged);
    CHECK(catalog.Find(Uid(1))->revision == 6);
    CHECK(catalog.SnapshotRevision() == 6);
    CHECK(!catalog.Find(Uid(1))->present);
    CHECK(catalog.Find(Uid(1))->state.onOff.value_or(false));
    CHECK(catalog.ApplyState(Uid(99), patch) == UpdateResult::kUnknown);
    CHECK(catalog.SetName(Uid(99), "nope") == UpdateResult::kUnknown);
}

void TestSourceLookupAndSnapshot()
{
    EntityCatalog catalog("epoch-2");
    CHECK(catalog.Add(MakeLamp(1, "dev-1")));
    EntityRecord second = MakeLamp(2, "dev-2");
    second.profile = ProfileId::kTemperatureSensor;
    second.state = EntityState{};
    second.state.temperatureCentiC = 2300;
    CHECK(catalog.Add(second));

    const auto bySource = catalog.FindBySource(DeviceKey("dev-2"));
    CHECK(bySource.has_value());
    CHECK(bySource && bySource->stableUid == Uid(2));
    CHECK(!catalog.FindBySource(DeviceKey("missing")).has_value());

    // Two devices with the same terminal serial + route are the same sync
    // identity even if their objectNo/deviceNo differs.
    EntityRecord lan = MakeLamp(3, "TERM-1");
    lan.sourceKey.terminalSequence = "TERM-A";
    lan.sourceKey.routeNum         = 1;
    CHECK(catalog.Add(lan));
    EntityRecord sameIdentity = MakeLamp(4, "TERM-1-renamed");
    sameIdentity.sourceKey.terminalSequence = "TERM-A";
    sameIdentity.sourceKey.routeNum         = 1;
    CHECK(!catalog.Add(sameIdentity)); // duplicate sync identity
    const auto byIdentity = catalog.FindByIdentity(sameIdentity.sourceKey);
    CHECK(byIdentity.has_value() && byIdentity->stableUid == Uid(3));

    const auto snapshot = catalog.Snapshot();
    CHECK(snapshot.hostEpoch == "epoch-2");
    CHECK(snapshot.revision == 3);
    CHECK(snapshot.records.size() == 3);
    CHECK(snapshot.records[0].stableUid == Uid(1));
    CHECK(snapshot.records[1].stableUid == Uid(2));
    CHECK(snapshot.records[0].hostEpoch == "epoch-2");
}

} // namespace

int main()
{
    TestAddFindAndDuplicateChecks();
    TestPartialUpdatesAndRevisions();
    TestSourceLookupAndSnapshot();

    std::printf("%d checks, %d failure(s)\n", gChecks.load(), gFailures.load());
    return gFailures == 0 ? 0 : 1;
}
