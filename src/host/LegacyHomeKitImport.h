/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent import of the old Go HomeKit host's SQLite database into
 * the v2 domain StateStore.
 *
 * Evidence for the legacy format (not guessed):
 *   dxh.homekit.core/src/pkg/database/model/hapdevice.go       (t_hapdevice)
 *   dxh.homekit.core/src/pkg/database/model/hapdevicegroup.go  (t_hapdevicegroup)
 *   dxh.homekit.core/src/pkg/database/model/binding.go         (t_binding)
 *   dxh.homekit.core/src/pkg/database/database.go              (GORM AutoMigrate)
 * plus the baseline sample db/duwi.db.  The old database is opened READ ONLY
 * and is never modified.
 *
 * What is imported: entity identity (SourceKey), old HapId -> stableUid ledger,
 * display name and source type/subtype. A new stableUid is generated through
 * the injected factory. What is NOT imported: old `Value` state JSON, online
 * bit, RoomNo, HostSequence, binding/LAN secret/HostControlMode, HAP PIN and
 * pairing data. Imported records are therefore availability=stale,
 * online=unknown and have no EntityState values; nothing is invented.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "host/StateStore.h"
#include "model/EntityTypes.h"

namespace dxh::host {

/// Returns a fresh non-zero stableUid. Production callers pass
/// platform::GenerateStableUid (or HostRuntime's injected stableUidFactory);
/// tests pass a deterministic sequence. nullopt means the generator failed.
/// Zero or already-used values are retried a bounded number of times.
using LegacyStableUidFactory = std::function<std::optional<model::StableUid>()>;

struct LegacyHomeKitImportOptions
{
    LegacyStableUidFactory stableUidFactory;

    /// true (default): a malformed old row is skipped and recorded in the
    /// report; the rest of the import continues. false: the first malformed
    /// row fails the whole import with kCorruptData and rolls back.
    bool skipInvalidRows = true;
};

struct LegacyHomeKitImportReport
{
    uint64_t deviceRows = 0;  ///< every t_hapdevice row read
    uint64_t groupRows  = 0;  ///< every t_hapdevicegroup row read
    uint64_t bindingRows = 0; ///< counted only; binding data is not imported

    bool groupTablePresent   = false;
    bool bindingTablePresent = false;

    uint64_t devicesImported = 0;
    uint64_t groupsImported  = 0;

    /// No ledger row yet, but an entity with the same SourceKey already
    /// existed: the old HapId was linked to that existing stableUid. The
    /// existing entity was not modified.
    uint64_t devicesLinkedExisting = 0;
    uint64_t groupsLinkedExisting  = 0;

    /// The old HapId already has a ledger row and the entity still exists:
    /// a repeated import is a no-op.
    uint64_t devicesAlreadyImported = 0;
    uint64_t groupsAlreadyImported  = 0;

    uint64_t devicesSkippedInvalid = 0;
    uint64_t groupsSkippedInvalid  = 0;

    /// Imported records whose old type did not map to a v2 ProfileId. They
    /// keep their identity with profileId=kUnknown and are never published.
    uint64_t devicesUnknownProfile = 0;
    uint64_t groupsUnknownProfile  = 0;

    std::vector<std::string> warnings;
};

/// Imports the old Go HomeKit SQLite database at `legacyDatabasePath` into
/// `store`. `store` must be open and must not be in a caller transaction.
/// The old database must be a different file from the store database.
///
/// All writes (entities plus the HapId ledger) happen in one StateStore
/// transaction: any error rolls the whole import back and changes no row.
/// Repeating the same import is a no-op (see the *AlreadyImported counters).
///
/// Hard failures use StateStoreStatus codes:
///   kInvalidArgument      empty path, missing factory, same file, not open
///   kOpenFailed           the legacy file cannot be opened read-only
///   kSchemaError          not a legacy HomeKit database / a required column
///                         is missing (SQLite errors such as NOTADB included)
///   kCorruptData          malformed row in strict mode, or an inconsistent
///                         ledger/source-key state
///   kUidGenerationFailed  the stableUid factory failed or kept colliding
StateStoreStatus ImportLegacyHomeKitDatabase(StateStore & store, const std::string & legacyDatabasePath,
                                             const LegacyHomeKitImportOptions & options,
                                             LegacyHomeKitImportReport & report);

/// HostBridge startup hook for the optional DXH_LEGACY_HOMEKIT_DB auto
/// import. `legacyDatabasePath` empty is an explicit no-op: nothing is opened
/// and no StateStore file is created.
///
/// Non-empty: opens the SAME StateStore the HostRuntime is about to open at
/// stateStorePath (StateStore::Open runs the normal schema migration and
/// backup when needed), imports legacyDatabasePath with stableUidFactory,
/// then closes the store again. HostRuntime::Initialize() (which re-opens the
/// store and loads the snapshot) must run after this returns success.
/// The strict default import is used (skipInvalidRows=true).
///
/// `stableUidFactory` must be non-empty. A caller whose HostRuntimeOptions::
/// stableUidFactory is empty should pass the same platform::GenerateStableUid
/// fallback HostRuntime itself uses, so an imported uid and a later
/// cloud-assigned uid come from the same source and registry.
///
/// Multi-row writes stay one transaction (inside the import). A failure
/// returns the failing StateStoreStatus; the StateStore file may already
/// exist/be migrated, but no partial entity/ledger rows were committed.
StateStoreStatus RunLegacyHomeKitStartupImport(const std::string & stateStorePath,
                                               const std::string & legacyDatabasePath,
                                               const LegacyStableUidFactory & stableUidFactory,
                                               LegacyHomeKitImportReport & report);

} // namespace dxh::host
