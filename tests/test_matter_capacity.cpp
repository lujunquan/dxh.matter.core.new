/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the v2 255-endpoint capacity pre-work:
 *   - EndpointIdAllocator boundary behavior used by BridgeEndpointManager
 *     (255 active, ids beyond 257 up to 0xFFFE, tombstones, restore),
 *   - parsing the existing FNV-derived 32-hex UniqueID as a StableUid without
 *     changing the UniqueID output,
 *   - EndpointPublicationJournal pending-list / callback semantics.
 *
 * This does NOT exercise connectedhomeip: the Matter endpoint stack, the SDK
 * Descriptor/PartsList, memory usage and the 255-endpoint runtime matrix are
 * still unverified here.
 */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "bridge/EndpointIdAllocator.h"
#include "bridge/EndpointPublicationJournal.h"
#include "bridge/StableId.h"
#include "model/EntityTypes.h"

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

using dxh::bridge::EndpointIdAllocator;
using dxh::bridge::EndpointPublicationChange;
using dxh::bridge::EndpointPublicationJournal;

dxh::model::StableUid TestUid(uint32_t number)
{
    dxh::model::StableUid uid{};
    uid[0]  = 0xA5;
    uid[12] = static_cast<uint8_t>((number >> 24) & 0xFF);
    uid[13] = static_cast<uint8_t>((number >> 16) & 0xFF);
    uid[14] = static_cast<uint8_t>((number >> 8) & 0xFF);
    uid[15] = static_cast<uint8_t>(number & 0xFF);
    return uid;
}

void TestUniqueIdIdentityIsUnchanged()
{
    // Golden values of MakeStableUniqueId as shipped before the capacity work.
    // The allocation rework must not change the exposed UniqueID at all.
    struct Golden
    {
        const char * physicalId;
        const char * uniqueId;
    };
    const Golden goldens[] = {
        { "duwi-lamp-001", "B94A1285DBA121A796F14435D72B9F79" },
        { "duwi-lamp-002", "B94A1385DBA1235AB57EBB6906FD99C6" },
        { "duwi-sensor-001", "D62698E37A13F37B4A9C3EB5F1CFB179" },
        { "duwi-curtain-001", "B8A9F77B524477F586B4976FCF2936C3" },
    };

    for (const Golden & golden : goldens)
    {
        const std::string text = dxh::bridge::MakeStableUniqueId("duwi", golden.physicalId);
        CHECK(text == golden.uniqueId);

        const auto parsed = dxh::model::StableUidFromUniqueId(text);
        CHECK(parsed.has_value());
        if (parsed)
        {
            CHECK(dxh::model::ToUniqueId(*parsed) == text);
            CHECK(!std::all_of(parsed->begin(), parsed->end(), [](uint8_t value) { return value == 0; }));
        }
    }

    CHECK(!dxh::model::StableUidFromUniqueId("B94A1285DBA121A796F14435D72B9F7").has_value());
}

void TestCapacityAndTombstonesPast257()
{
    EndpointIdAllocator allocator;

    // Simulate a persisted map restored with ids well beyond 257.
    for (uint32_t i = 0; i < 255; ++i)
    {
        CHECK(allocator.Restore(TestUid(i), static_cast<uint16_t>(300 + i), true) == EndpointIdAllocator::RestoreResult::kOk);
    }
    CHECK(allocator.ActiveCount() == 255);
    CHECK(allocator.NextEndpointId() == 555);

    const auto full = allocator.Acquire(TestUid(1000));
    CHECK(full.error == EndpointIdAllocator::Error::kCapacityExhausted);
    CHECK(allocator.ActiveCount() == 255);
    CHECK(allocator.Lookup(TestUid(1000)) == std::nullopt);
    CHECK(allocator.NextEndpointId() == 555);

    // An already active uid returns its id without consuming capacity.
    const auto existing = allocator.Acquire(TestUid(10));
    CHECK(existing.error == EndpointIdAllocator::Error::kNone);
    CHECK(existing.endpointId == 310);
    CHECK(!existing.isNew);
    CHECK(allocator.ActiveCount() == 255);

    // Removing one frees a slot but not its id: another uid must get 555.
    CHECK(allocator.Release(TestUid(10)));
    CHECK(allocator.ActiveCount() == 254);
    CHECK(allocator.Lookup(TestUid(10)).value_or(0) == 310);
    CHECK(!allocator.IsActive(TestUid(10)));

    const auto next = allocator.Acquire(TestUid(1000));
    CHECK(next.error == EndpointIdAllocator::Error::kNone);
    CHECK(next.isNew);
    CHECK(next.endpointId == 555);
    CHECK(allocator.ActiveCount() == 255);

    CHECK(allocator.Acquire(TestUid(1001)).error == EndpointIdAllocator::Error::kCapacityExhausted);

    // The same uid returns to its original endpointId; a different one never
    // inherits the freed id.
    CHECK(allocator.Release(TestUid(1000)));
    const auto sameUid = allocator.Acquire(TestUid(1000));
    CHECK(sameUid.error == EndpointIdAllocator::Error::kNone);
    CHECK(sameUid.endpointId == 555);
    CHECK(!sameUid.isNew);
    CHECK(allocator.Release(TestUid(1000)));
    const auto differentUid = allocator.Acquire(TestUid(1001));
    CHECK(differentUid.error == EndpointIdAllocator::Error::kNone);
    CHECK(differentUid.isNew);
    CHECK(differentUid.endpointId == 556);
}

void TestIdSpaceEndsAt0xFFFE()
{
    EndpointIdAllocator tiny(3, 0xFFFD, 0xFFFE);
    const auto first = tiny.Acquire(TestUid(1));
    CHECK(first.error == EndpointIdAllocator::Error::kNone);
    CHECK(first.endpointId == 0xFFFD);
    const auto last = tiny.Acquire(TestUid(2));
    CHECK(last.error == EndpointIdAllocator::Error::kNone);
    CHECK(last.endpointId == 0xFFFE);
    CHECK(tiny.NextEndpointId() == 0xFFFF);

    CHECK(tiny.Acquire(TestUid(3)).error == EndpointIdAllocator::Error::kIdSpaceExhausted);

    // Releasing the last id must not let a different uid reuse it...
    CHECK(tiny.Release(TestUid(2)));
    CHECK(tiny.Acquire(TestUid(4)).error == EndpointIdAllocator::Error::kIdSpaceExhausted);
    // ...but the same uid returns to 0xFFFE (tombstone reuse).
    const auto sameUid = tiny.Acquire(TestUid(2));
    CHECK(sameUid.error == EndpointIdAllocator::Error::kNone);
    CHECK(sameUid.endpointId == 0xFFFE);
    CHECK(!sameUid.isNew);

    // Restore() rejects 0xFFFF and ids outside 3..0xFFFE.
    EndpointIdAllocator restored;
    CHECK(restored.Restore(TestUid(1), 0xFFFF, true) == EndpointIdAllocator::RestoreResult::kInvalidId);
    CHECK(restored.Restore(TestUid(1), 0, true) == EndpointIdAllocator::RestoreResult::kInvalidId);
    CHECK(restored.Restore(TestUid(1), 2, true) == EndpointIdAllocator::RestoreResult::kInvalidId);
    CHECK(restored.Restore(TestUid(1), 0xFFFE, true) == EndpointIdAllocator::RestoreResult::kOk);
    CHECK(restored.NextEndpointId() == 0xFFFF);
    CHECK(restored.Acquire(TestUid(2)).error == EndpointIdAllocator::Error::kIdSpaceExhausted);
    CHECK(restored.ActiveCount() == 1);
}

void TestRestoreValidationLeavesAllocatorUnchanged()
{
    EndpointIdAllocator allocator;
    CHECK(allocator.Restore(TestUid(1), 300, true) == EndpointIdAllocator::RestoreResult::kOk);
    CHECK(allocator.NextEndpointId() == 301);

    const dxh::model::StableUid zero{};
    CHECK(allocator.Restore(zero, 301, true) == EndpointIdAllocator::RestoreResult::kInvalidUid);
    CHECK(allocator.Restore(TestUid(1), 301, true) == EndpointIdAllocator::RestoreResult::kDuplicateUid);
    CHECK(allocator.Restore(TestUid(2), 300, true) == EndpointIdAllocator::RestoreResult::kDuplicateId);
    CHECK(allocator.Restore(TestUid(2), 2, true) == EndpointIdAllocator::RestoreResult::kInvalidId);

    // No rejected call changed anything: the next valid restore continues at 301.
    CHECK(allocator.Lookup(TestUid(2)) == std::nullopt);
    CHECK(allocator.ActiveCount() == 1);
    CHECK(allocator.NextEndpointId() == 301);
    CHECK(allocator.Restore(TestUid(2), 301, true) == EndpointIdAllocator::RestoreResult::kOk);

    // Restoring more active rows than the active budget is refused without
    // consuming the row.
    EndpointIdAllocator small(1);
    CHECK(small.Restore(TestUid(1), 300, true) == EndpointIdAllocator::RestoreResult::kOk);
    CHECK(small.Restore(TestUid(2), 301, true) == EndpointIdAllocator::RestoreResult::kCapacityExceeded);
    CHECK(small.Lookup(TestUid(2)) == std::nullopt);
    CHECK(small.ActiveCount() == 1);
    CHECK(small.Restore(TestUid(2), 301, false) == EndpointIdAllocator::RestoreResult::kOk);
    CHECK(small.Lookup(TestUid(2)).value_or(0) == 301);
}

void TestPublicationJournal()
{
    EndpointPublicationJournal journal;
    CHECK(journal.PendingCount() == 0);
    CHECK(journal.TakePending().empty());

    journal.RecordActivated(TestUid(1), 300);
    journal.RecordRetired(TestUid(1), 300);
    CHECK(journal.PendingCount() == 2);

    std::vector<EndpointPublicationChange> callbackChanges;
    journal.SetCallback([&callbackChanges](const EndpointPublicationChange & change) { callbackChanges.push_back(change); });

    journal.RecordActivated(TestUid(2), 301);
    CHECK(callbackChanges.size() == 1);
    CHECK(callbackChanges[0].endpointId == 301);
    CHECK(callbackChanges[0].active);

    const std::vector<EndpointPublicationChange> pending = journal.TakePending();
    CHECK(pending.size() == 3);
    CHECK(pending[0].endpointId == 300 && pending[0].active);
    CHECK(pending[1].endpointId == 300 && !pending[1].active);
    CHECK(pending[2].endpointId == 301 && pending[2].active);
    CHECK(journal.PendingCount() == 0);
    CHECK(journal.TakePending().empty());

    // A callback is allowed to drain the pending list itself.
    size_t drained = 0;
    journal.SetCallback([&journal, &drained](const EndpointPublicationChange &) { drained = journal.TakePending().size(); });
    journal.RecordRetired(TestUid(2), 301);
    CHECK(drained == 1);
    CHECK(journal.PendingCount() == 0);

    journal.SetCallback(nullptr);
    journal.RecordActivated(TestUid(3), 302);
    CHECK(journal.PendingCount() == 1);
}

} // namespace

int main()
{
    TestUniqueIdIdentityIsUnchanged();
    TestCapacityAndTombstonesPast257();
    TestIdSpaceEndsAt0xFFFE();
    TestRestoreValidationLeavesAllocatorUnchanged();
    TestPublicationJournal();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
