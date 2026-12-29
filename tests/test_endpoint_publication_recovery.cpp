/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only regression for the v2 composition-root first phase's durable
 * endpoint publication seam (SDK-free; no connectedhomeip header):
 *
 *   - HostRuntime's public LoadEndpointPublications /
 *     SaveEndpointPublication / SetEndpointPublicationActive wrappers over
 *     the real StateStore (the table is the truth);
 *   - the documented recovery order: LoadEndpointPublications() -> restore
 *     every row (active AND inactive) into the endpoint allocator -> only
 *     then Acquire() for the stableUids, exactly what
 *     BridgeEndpointManager::RestoreEndpointPublication() + AddDevice() do;
 *   - a restart (new HostRuntime, new hostEpoch on the same SQLite file)
 *     gives the same stableUid the same endpointId;
 *   - a retired row keeps its endpointId reserved and a different stableUid
 *     never gets that id.
 *
 * BridgeEndpointManager itself needs the Matter SDK, so this test exercises
 * the same restore/acquire sequence through the SDK-independent
 * EndpointIdAllocator (src/bridge/EndpointIdAllocator.cpp) that the manager
 * wraps.
 *
 * Run with:
 *   tests/run_endpoint_publication_recovery_test.sh
 * (it is NOT wired into tests/run_host_tests.sh, whose file is owned by the
 * test engineer; the script is the standalone entry point).
 */

#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "bridge/EndpointIdAllocator.h"
#include "host/HostRuntime.h"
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
using dxh::host::HostRuntime;
using dxh::host::HostRuntimeOptions;
using dxh::host::HostRuntimeStatus;
using dxh::host::StateStoreErrorCode;
using dxh::host::StateStoreStatus;
using dxh::host::StoredEndpointPublication;
using dxh::model::ProfileId;
using dxh::model::StableUid;

// ---------------------------------------------------------------------------
// temporary SQLite file (same pattern as tests/test_host_runtime.cpp)
// ---------------------------------------------------------------------------

struct TempFile
{
    std::string path;

    TempFile()
    {
        std::string pattern = "/tmp/dxh-endpoint-publication-XXXXXX";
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
// fixtures
// ---------------------------------------------------------------------------

StableUid MakeUid(uint8_t number)
{
    StableUid uid{};
    uid[0]  = 0xD0; // non-zero stableUid (all-zero is rejected)
    uid[15] = number;
    return uid;
}

StoredEndpointPublication MakePublication(const StableUid & uid, uint16_t endpointId, bool active)
{
    StoredEndpointPublication publication;
    publication.stableUid            = uid;
    publication.endpointId           = endpointId;
    publication.uniqueId             = dxh::model::ToUniqueId(uid);
    publication.profile              = ProfileId::kOnOffLight;
    publication.profileRevision      = 2;
    publication.configurationVersion = 5;
    publication.active               = active;
    return publication;
}

HostRuntimeOptions MakeOptions(const std::string & stateStorePath, const char * hostEpoch)
{
    HostRuntimeOptions options;
    options.stateStorePath = stateStorePath;
    // Initialize() only needs a non-empty baseUrl; this suite never calls
    // SynchronizeOnce(), so no transport/network is involved.
    options.cloud.baseUrl    = "http://fake.invalid/smarthome/v1";
    options.hostEpochFactory = [hostEpoch]() -> std::optional<std::string> { return std::string(hostEpoch); };
    return options;
}

bool SamePublication(const StoredEndpointPublication & left, const StoredEndpointPublication & right)
{
    return left.stableUid == right.stableUid && left.endpointId == right.endpointId && left.uniqueId == right.uniqueId &&
        left.profile == right.profile && left.profileRevision == right.profileRevision &&
        left.configurationVersion == right.configurationVersion && left.active == right.active;
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

void TestPublicationCallsRequireInitializedRuntime()
{
    TempFile db;
    HostRuntime runtime(MakeOptions(db.path, "epoch-not-initialized"));

    std::vector<StoredEndpointPublication> rows = { MakePublication(MakeUid(1), 3, true) };
    StateStoreStatus status                     = runtime.LoadEndpointPublications(rows);
    CHECK(!status.ok());
    CHECK(status.code == StateStoreErrorCode::kNotOpen);
    CHECK(rows.empty()); // cleared on every call

    status = runtime.SaveEndpointPublication(MakePublication(MakeUid(1), 3, true));
    CHECK(status.code == StateStoreErrorCode::kNotOpen);

    status = runtime.SetEndpointPublicationActive(MakeUid(1), false);
    CHECK(status.code == StateStoreErrorCode::kNotOpen);
}

void TestPublicationRoundTripAndConflicts()
{
    TempFile db;
    HostRuntime runtime(MakeOptions(db.path, "epoch-round-trip"));
    CHECK(runtime.Initialize().ok());

    const StableUid uid1                = MakeUid(1);
    const StableUid uid2                = MakeUid(2);
    const StableUid uid3                = MakeUid(3);
    const StoredEndpointPublication one = MakePublication(uid1, 3, true);

    std::vector<StoredEndpointPublication> rows;
    CHECK(runtime.LoadEndpointPublications(rows).ok());
    CHECK(rows.empty());

    CHECK(runtime.SaveEndpointPublication(one).ok());
    CHECK(runtime.LoadEndpointPublications(rows).ok());
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(SamePublication(rows[0], one));
    }

    // endpointId is immutable for an existing stableUid.
    StoredEndpointPublication moved = one;
    moved.endpointId                = 4;
    CHECK(runtime.SaveEndpointPublication(moved).code == StateStoreErrorCode::kInvalidArgument);

    // Another stableUid cannot take an endpointId already owned by uid1.
    CHECK(runtime.SaveEndpointPublication(MakePublication(uid2, 3, true)).code == StateStoreErrorCode::kConstraintViolation);

    // Invalid rows are rejected by the StateStore validation; nothing is written.
    StoredEndpointPublication badProfile = MakePublication(uid2, 5, true);
    badProfile.profile                   = static_cast<ProfileId>(0xFFFF);
    CHECK(runtime.SaveEndpointPublication(badProfile).code == StateStoreErrorCode::kInvalidArgument);

    StoredEndpointPublication badUniqueId = MakePublication(uid2, 5, true);
    badUniqueId.uniqueId                  = dxh::model::ToUniqueId(uid3);
    CHECK(runtime.SaveEndpointPublication(badUniqueId).code == StateStoreErrorCode::kInvalidArgument);

    // Retire/activate toggles preserve endpointId.
    CHECK(runtime.SetEndpointPublicationActive(uid1, false).ok());
    CHECK(runtime.LoadEndpointPublications(rows).ok());
    CHECK(rows.size() == 1 && !rows[0].active && rows[0].endpointId == 3);

    CHECK(runtime.SetEndpointPublicationActive(uid1, true).ok());
    CHECK(runtime.LoadEndpointPublications(rows).ok());
    CHECK(rows.size() == 1 && rows[0].active && rows[0].endpointId == 3);

    CHECK(runtime.SetEndpointPublicationActive(uid3, true).code == StateStoreErrorCode::kNotFound);

    // A retired row stays in the table (so the allocator can reserve its id).
    CHECK(runtime.SaveEndpointPublication(MakePublication(uid2, 5, false)).ok());
    CHECK(runtime.LoadEndpointPublications(rows).ok());
    CHECK(rows.size() == 2);
    // Ordered by endpointId ascending: uid1@3 then uid2@5.
    if (rows.size() == 2)
    {
        CHECK(rows[0].stableUid == uid1 && rows[0].endpointId == 3 && rows[0].active);
        CHECK(rows[1].stableUid == uid2 && rows[1].endpointId == 5 && !rows[1].active);
    }

    CHECK(runtime.Stop().ok());
    CHECK(runtime.LoadEndpointPublications(rows).code == StateStoreErrorCode::kNotOpen);
    CHECK(rows.empty());
}

void TestRestartRecoveryIntoAllocator()
{
    TempFile db;
    const StableUid uid1 = MakeUid(1);
    const StableUid uid2 = MakeUid(2);
    const StableUid uid3 = MakeUid(3);

    {
        HostRuntime runtime(MakeOptions(db.path, "epoch-first"));
        CHECK(runtime.Initialize().ok());
        CHECK(runtime.SaveEndpointPublication(MakePublication(uid1, 3, true)).ok());
        CHECK(runtime.SaveEndpointPublication(MakePublication(uid2, 7, true)).ok());
        CHECK(runtime.SaveEndpointPublication(MakePublication(uid3, 9, false)).ok());
        CHECK(runtime.Stop().ok());
    }

    // "restart": a new HostRuntime session (new hostEpoch) on the same store.
    HostRuntime restarted(MakeOptions(db.path, "epoch-restart"));
    CHECK(restarted.Initialize().ok());

    std::vector<StoredEndpointPublication> rows;
    CHECK(restarted.LoadEndpointPublications(rows).ok());
    CHECK(rows.size() == 3);
    if (rows.size() != 3)
    {
        return;
    }
    CHECK(rows[0].stableUid == uid1 && rows[0].endpointId == 3 && rows[0].active);
    CHECK(rows[1].stableUid == uid2 && rows[1].endpointId == 7 && rows[1].active);
    CHECK(rows[2].stableUid == uid3 && rows[2].endpointId == 9 && !rows[2].active);

    // The composition root restores every row into the allocator BEFORE the
    // first snapshot creates endpoints (BridgeEndpointManager::
    // RestoreEndpointPublication followed by AddDevice -> Acquire).
    EndpointIdAllocator allocator;
    for (const StoredEndpointPublication & row : rows)
    {
        CHECK(allocator.Restore(row.stableUid, row.endpointId, row.active) == EndpointIdAllocator::RestoreResult::kOk);
    }
    CHECK(allocator.ActiveCount() == 2);

    // Same stableUid -> same endpointId after restart.
    const EndpointIdAllocator::AcquireResult first = allocator.Acquire(uid1);
    CHECK(first.error == EndpointIdAllocator::Error::kNone);
    CHECK(first.endpointId == 3);
    CHECK(!first.isNew);

    // A retired row gets its reserved endpointId back (and becomes active).
    const EndpointIdAllocator::AcquireResult retired = allocator.Acquire(uid3);
    CHECK(retired.error == EndpointIdAllocator::Error::kNone);
    CHECK(retired.endpointId == 9);
    CHECK(allocator.IsActive(uid3));

    // A fresh stableUid must never reuse an existing/retired endpointId.
    const EndpointIdAllocator::AcquireResult fresh = allocator.Acquire(MakeUid(4));
    CHECK(fresh.error == EndpointIdAllocator::Error::kNone);
    CHECK(fresh.endpointId == 10); // next after the largest restored id (9)
    CHECK(fresh.isNew);

    CHECK(restarted.Stop().ok());
}

void TestRestoreRejectsDuplicateRows()
{
    EndpointIdAllocator allocator;
    const StableUid uid1 = MakeUid(1);
    const StableUid uid2 = MakeUid(2);

    CHECK(allocator.Restore(uid1, 4, true) == EndpointIdAllocator::RestoreResult::kOk);
    CHECK(allocator.Restore(uid1, 5, true) == EndpointIdAllocator::RestoreResult::kDuplicateUid);
    CHECK(allocator.Restore(uid2, 4, true) == EndpointIdAllocator::RestoreResult::kDuplicateId);
    CHECK(allocator.Restore(uid2, 2, true) == EndpointIdAllocator::RestoreResult::kInvalidId);
    CHECK(allocator.ActiveCount() == 1);
    CHECK(allocator.AssignedCount() == 1);
}

} // namespace

int main()
{
    TestPublicationCallsRequireInitializedRuntime();
    TestPublicationRoundTripAndConflicts();
    TestRestartRecoveryIntoAllocator();
    TestRestoreRejectsDuplicateRows();

    std::printf("endpoint publication recovery tests: %d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
