/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Domain SQLite StateStore for the single-process HostRuntime
 * (docs/DESIGN.md section 2.3/2.5; the SQLite model of the v1 design
 * section 6.1). SDK-independent: only the sqlite3 C API is used.
 *
 * Scope: complete EntityRecord rows plus the durable endpoint publication
 * table (stableUid -> endpointId). Schema version 4 has:
 *   t_schema_migration      version, name, applied_at (one row per applied
 *                           step; named schema_migration before v4)
 *   t_entity                one row per EntityRecord; metadata stays relational
 *                           and EntityState is stored as canonical JSON in
 *                           state_json (state_version identifies its encoding;
 *                           an absent JSON member means the optional field is
 *                           absent, never 0)
 *   t_endpoint_publication  stableUid, endpointId, uniqueId, profile,
 *                           profileRevision, configurationVersion, active
 *   t_binding               DUWI cloud binding rows (schema v2)
 *   t_setup_pin             the device Matter setup passcode (schema v3; t_ prefix v4)
 *
 * Schema v4 only adds the `t_` prefix to every table and unique index; the
 * v1/v2/v3 steps keep their historical names so existing databases migrate
 * in place by renaming objects.
 *
 * Migration is versioned. Open() applies every missing step in one
 * BEGIN IMMEDIATE transaction, and only upgrades an existing database after
 * writing a consistent SQLite backup (see MigrationBackupPath()). A failed
 * migration rolls the transaction back, leaves the original database at its
 * old version and keeps the backup for manual recovery. A database already at
 * kSchemaVersion is neither migrated nor backed up again. t_schema_migration
 * must contain exactly one contiguous row per version (validated on Open).
 *
 * Session fields (hostEpoch / revision):
 *   EntityRecord::hostEpoch and EntityRecord::revision belong to one
 *   HostRuntime process session. EntityCatalog::Add assigns hostEpoch and
 *   revision=1; only a fresh hostEpoch makes a revision meaningful. Both are
 *   therefore NOT stored in the entity table: SaveEntity()/SaveEntities()
 *   ignore them and LoadEntity()/LoadEntities() return hostEpoch=="" and
 *   revision==0. After a restart the HostRuntime generates a new hostEpoch
 *   and re-adds the loaded records to a fresh EntityCatalog, which assigns
 *   the session values again. A revision must never be compared across two
 *   hostEpochs.
 *
 * Thread affinity:
 *   StateStore is NOT thread-safe and takes no locks. Every call (including
 *   reads and Close()) must come from the single Storage writer thread
 *   (docs/DESIGN.md section 2.3). It must not be used from the Matter thread
 *   or from a network callback.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "model/EntityTypes.h"

struct sqlite3;

namespace dxh::host {

enum class StateStoreErrorCode : uint8_t
{
    kNone = 0,
    kNotOpen,
    kAlreadyOpen,
    kOpenFailed,
    kSchemaError,
    kInvalidArgument,
    kNotFound,
    kConstraintViolation,
    kTransactionError,
    kCorruptData,
    kSqliteError,
    kBackupFailed,
    kUidGenerationFailed,
};

/// Stable, human-readable name for logs and test diagnostics.
const char * StateStoreErrorName(StateStoreErrorCode code);

struct StateStoreStatus
{
    StateStoreErrorCode code = StateStoreErrorCode::kNone;
    int sqliteCode           = 0; // extended SQLite result code; 0 when not from SQLite
    std::string detail;           // diagnostic text; never parsed

    bool ok() const { return code == StateStoreErrorCode::kNone; }
    explicit operator bool() const { return ok(); }
};

/// Durable publication of one bridged endpoint. It carries exactly what
/// bridge::EndpointIdAllocator::Restore() needs (stableUid, endpointId,
/// active) plus the metadata that must survive a restart.
///
/// `uniqueId` is the canonical 32 uppercase hex encoding of `stableUid`
/// (model::ToUniqueId) and must match it. endpointId is permanent for a
/// given stableUid: 3..0xFFFE, never reused for a different stableUid.
/// `active == false` is the tombstone that keeps the endpointId reserved.
struct StoredEndpointPublication
{
    model::StableUid stableUid{};
    uint16_t endpointId = 0;
    std::string uniqueId;
    model::ProfileId profile      = model::ProfileId::kUnknown;
    uint32_t profileRevision      = 1;
    uint32_t configurationVersion = 1;
    bool active                   = true;
};

/// The DUWI cloud binding row (schema v4 `t_binding` table; Go baseline
/// t_binding minimal subset): one row per hostSequence.  `hostControlMode`
/// is "" (unset, treated as auto), "auto" or "lan".
struct StoredBinding
{
    std::string hostSequence;
    std::string shortCode;
    std::string houseNo;
    std::string lanSecretKey;
    std::string hostControlMode;
    std::string createTime;
    std::string updateTime;
};

class StateStore
{
public:
    static constexpr int kSchemaVersion            = 4;
    static constexpr int kEntityStateSchemaVersion = 1;
    static constexpr uint16_t kMinEndpointId       = 3;
    static constexpr uint16_t kMaxEndpointId       = 0xFFFE;

    StateStore();
    ~StateStore();

    StateStore(const StateStore &)             = delete;
    StateStore & operator=(const StateStore &) = delete;

    /// Opens (creating when the file is new) the SQLite database at `path`,
    /// runs the schema migration, enables and verifies journal_mode=WAL and
    /// foreign_keys=ON, and validates the resulting schema.
    ///
    /// Returns kAlreadyOpen when already open, kOpenFailed when the file or
    /// a pragma cannot be set, kSchemaError for an unrecognised/newer schema
    /// or a non-empty database without our schema_migration/t_schema_migration
    /// table. On any
    /// failure the store stays closed. `:memory:` is not supported because
    /// WAL cannot be enabled for it.
    StateStoreStatus Open(const std::string & path);

    /// Closes the connection. Any uncommitted transaction is rolled back.
    /// Idempotent; a subsequent call on the closed store returns kNotOpen.
    StateStoreStatus Close();

    bool IsOpen() const { return mDb != nullptr; }

    /// Version applied to the currently open database; 0 while closed.
    int SchemaVersion() const { return mSchemaVersion; }

    /// Path passed to the last successful Open(); empty while closed.
    const std::string & Path() const { return mPath; }

    /// Reads back the per-connection pragmas applied by Open().
    StateStoreStatus ReadConnectionSettings(bool & walEnabled, bool & foreignKeysEnabled) const;

    // --- EntityRecord persistence -------------------------------------------------

    /// Upserts one complete EntityRecord in its own transaction. All
    /// persistent fields (identity, source key, presentation metadata and
    /// every EntityState optional) are written; hostEpoch/revision are
    /// ignored (see the file comment).
    StateStoreStatus SaveEntity(const model::EntityRecord & record);

    /// Same as SaveEntity() for each record. When no caller transaction is
    /// active the whole batch is one BEGIN IMMEDIATE ... COMMIT and any
    /// validation or constraint failure rolls the batch back. When the
    /// caller already called BeginTransaction(), statements join that
    /// transaction and the caller must RollbackTransaction() on failure.
    StateStoreStatus SaveEntities(const std::vector<model::EntityRecord> & records);

    /// Deletes one entity row (used when a synced entity disappears from the
    /// cloud snapshot).  Missing rows are not an error.
    StateStoreStatus DeleteEntity(const model::StableUid & stableUid);
    StateStoreStatus DeleteEntities(const std::vector<model::StableUid> & stableUids);

    /// Loads one record. Returns kNotFound when the stableUid has no row.
    /// `out` is reset on every non-kOk result. Loaded records have
    /// hostEpoch empty and revision 0.
    StateStoreStatus LoadEntity(const model::StableUid & stableUid, std::optional<model::EntityRecord> & out) const;

    /// Loads the full snapshot in stable order: ascending stable_uid as a
    /// 16-byte unsigned BLOB, identical to EntityCatalog::Snapshot()'s
    /// std::map order. Includes present=false tombstones.
    StateStoreStatus LoadEntities(std::vector<model::EntityRecord> & out) const;

    /// Finds the entity whose SourceKey equals `sourceKey` through the
    /// entity_source_key_unique index. Returns kNotFound when no row exists;
    /// `out` is reset on every non-kOk result. Loaded records have hostEpoch
    /// empty and revision 0, exactly like LoadEntity().
    StateStoreStatus LoadEntityBySourceKey(const model::SourceKey & sourceKey, std::optional<model::EntityRecord> & out) const;

    StateStoreStatus CountEntities(uint64_t & out) const;

    // --- endpoint publication -----------------------------------------------------

    /// Inserts or updates one publication. For an existing stableUid the
    /// endpointId is immutable (a different value is kInvalidArgument);
    /// profile/profileRevision/configurationVersion/active may change.
    /// An endpointId or uniqueId owned by another stableUid is rejected by
    /// the database unique constraints (kConstraintViolation).
    StateStoreStatus SaveEndpointPublication(const StoredEndpointPublication & publication);

    /// Same transaction contract as SaveEntities(). Any constraint failure
    /// rolls back the whole batch when no caller transaction is active.
    StateStoreStatus SaveEndpointPublications(const std::vector<StoredEndpointPublication> & publications);

    /// Returns kNotFound when no publication exists for `stableUid`.
    /// `out` is reset on every non-kOk result.
    StateStoreStatus LoadEndpointPublication(const model::StableUid & stableUid,
                                             std::optional<StoredEndpointPublication> & out) const;

    /// Loads all publications ordered by endpoint_id ascending (stable
    /// order). Retired rows (active=false) are included so the allocator can
    /// reserve their endpointIds again. Recovery is:
    ///   for (const auto & p : publications)
    ///       allocator.Restore(p.stableUid, p.endpointId, p.active);
    StateStoreStatus LoadEndpointPublications(std::vector<StoredEndpointPublication> & out) const;

    /// Retires (false) or re-activates (true) an existing publication without
    /// touching its endpointId. Returns kNotFound when the UID has no row.
    StateStoreStatus SetEndpointPublicationActive(const model::StableUid & stableUid, bool active);

    // --- DUWI cloud binding (schema v2) -------------------------------------------

    /// Upsert one binding row.  hostSequence must be non-empty and
    /// hostControlMode must be "", "auto" or "lan".  create_time is kept on
    /// update.  Returns kNotOpen when the store is closed.
    StateStoreStatus SaveBinding(const StoredBinding & binding);
    /// Reads the binding row for hostSequence; `out` is reset on every call.
    /// Returns kNotFound when there is no row for that host sequence.
    StateStoreStatus LoadBinding(const std::string & hostSequence, std::optional<StoredBinding> & out) const;
    /// Updates only host_control_mode (inserting a minimal row when absent).
    StateStoreStatus UpdateBindingHostControlMode(const std::string & hostSequence, const std::string & hostControlMode,
                                                  const std::string & updateTime);
    /// Deletes every binding row (terminal_unbind / terminal_clear).
    StateStoreStatus DeleteAllBindings();

    // --- Matter setup passcode (schema v3) ----------------------------------------

    /// Stores the device's Matter setup passcode.  The row is create-once: a
    /// second call fails with kConstraintViolation so the pairing PIN never
    /// changes after it was first persisted.  Only the storage range
    /// (1..99999998) is checked here; spec-invalid values are rejected by the
    /// caller (platform::IsValidSetupPasscode).
    StateStoreStatus SaveSetupPin(uint32_t passcode);

    /// Reads the persisted setup passcode.  Returns kNotFound until the first
    /// SaveSetupPin(); `out` is reset on every non-kOk result.
    StateStoreStatus LoadSetupPin(std::optional<uint32_t> & out) const;

    // --- explicit transactions ----------------------------------------------------

    /// Starts an explicit BEGIN IMMEDIATE transaction. While it is active,
    /// Save* calls join it without committing; use CommitTransaction() or
    /// RollbackTransaction() to finish. A nested Begin is kTransactionError.
    ///
    /// Atomic multi-row writes (for example a new EntityRecord plus its
    /// StoredEndpointPublication) look like:
    ///   BeginTransaction();
    ///   SaveEntity(record);
    ///   SaveEndpointPublication(publication);
    ///   CommitTransaction(); // or RollbackTransaction() on any failure
    StateStoreStatus BeginTransaction();
    StateStoreStatus CommitTransaction();
    StateStoreStatus RollbackTransaction();
    bool InTransaction() const;

    // --- maintenance --------------------------------------------------------------

    /// Destructive: deletes every entity and endpoint publication in one
    /// transaction and thereby discards the endpointId history.
    /// Only legal for an explicit Matter factory reset where every controller
    /// has forgotten the node; never use it for normal delete/retire flows.
    /// The t_setup_pin row is device identity and is NOT deleted.
    StateStoreStatus ResetForFactoryReset();

    // --- migration backup ---------------------------------------------------------

    /// Deterministic pre-migration snapshot path:
    /// "<databasePath>.backup-v<fromVersion>". The file is a self-contained
    /// SQLite database (WAL content included) written through sqlite3_backup.
    static std::string MigrationBackupPath(const std::string & databasePath, int fromVersion);

    /// Path of the pre-migration snapshot created by the most recent Open()
    /// attempt (successful or failed). Empty when that attempt created none
    /// (fresh database, already current, or failure before the backup).
    const std::string & LastMigrationBackupPath() const { return mLastMigrationBackupPath; }

private:
    StateStoreStatus ConfigureConnection();
    StateStoreStatus MigrateSchema();
    StateStoreStatus ValidateSchema() const;
    StateStoreStatus ValidateSchemaAtVersion(int version) const;
    StateStoreStatus CreateMigrationBackup(int fromVersion);
    StateStoreStatus UpsertEntityRow(const model::EntityRecord & record);
    StateStoreStatus UpsertPublicationRow(const StoredEndpointPublication & publication);
    StateStoreStatus UpdatePublicationActiveRow(const model::StableUid & stableUid, bool active);
    void ResetAfterFailedOpen();

    sqlite3 * mDb = nullptr;
    std::string mPath;
    int mSchemaVersion = 0;
    std::string mLastMigrationBackupPath;
};

} // namespace dxh::host
