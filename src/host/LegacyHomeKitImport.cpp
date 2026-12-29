/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "host/LegacyHomeKitImport.h"

#include <sqlite3.h>
#include <sys/stat.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dxh::host {

namespace {

constexpr int kMaxUidAttempts = 8;

StateStoreStatus MakeImportStatus(StateStoreErrorCode code, std::string detail)
{
    StateStoreStatus status;
    status.code   = code;
    status.detail = std::move(detail);
    return status;
}

struct SqliteStatement
{
    sqlite3_stmt * stmt = nullptr;

    SqliteStatement() = default;
    ~SqliteStatement()
    {
        if (stmt != nullptr)
        {
            sqlite3_finalize(stmt);
        }
    }
    SqliteStatement(const SqliteStatement &)             = delete;
    SqliteStatement & operator=(const SqliteStatement &) = delete;
};

struct SqliteConnection
{
    sqlite3 * db = nullptr;

    SqliteConnection() = default;
    ~SqliteConnection()
    {
        if (db != nullptr)
        {
            sqlite3_close(db);
        }
    }
    SqliteConnection(const SqliteConnection &)             = delete;
    SqliteConnection & operator=(const SqliteConnection &) = delete;
};

StateStoreErrorCode ClassifyLegacySqliteResult(int rc)
{
    switch (rc & 0xFF)
    {
    case SQLITE_NOTADB:
    case SQLITE_CORRUPT:
        return StateStoreErrorCode::kSchemaError;
    default:
        return StateStoreErrorCode::kSqliteError;
    }
}

StateStoreStatus LegacySqliteFailure(sqlite3 * db, int rc, std::string detail)
{
    StateStoreStatus status;
    status.code       = ClassifyLegacySqliteResult(rc);
    status.sqliteCode = rc;
    if (db != nullptr)
    {
        const int extended = sqlite3_extended_errcode(db);
        if (extended != SQLITE_OK)
        {
            status.sqliteCode = extended;
        }
        const char * message = sqlite3_errmsg(db);
        if (message != nullptr && *message != '\0')
        {
            if (!detail.empty())
            {
                detail += ": ";
            }
            detail += message;
        }
    }
    status.detail = std::move(detail);
    return status;
}

bool ColumnIsNull(sqlite3_stmt * stmt, int column)
{
    return sqlite3_column_type(stmt, column) == SQLITE_NULL;
}

bool ColumnText(sqlite3_stmt * stmt, int column, std::string & out)
{
    out.clear();
    if (ColumnIsNull(stmt, column))
    {
        return false;
    }
    const unsigned char * text = sqlite3_column_text(stmt, column);
    if (text == nullptr)
    {
        return false;
    }
    const int bytes = sqlite3_column_bytes(stmt, column);
    if (bytes < 0)
    {
        return false;
    }
    out.assign(reinterpret_cast<const char *>(text), static_cast<size_t>(bytes));
    return true;
}

void ColumnTextOrEmpty(sqlite3_stmt * stmt, int column, std::string & out)
{
    out.clear();
    if (ColumnIsNull(stmt, column))
    {
        return;
    }
    const unsigned char * text = sqlite3_column_text(stmt, column);
    if (text == nullptr)
    {
        return;
    }
    const int bytes = sqlite3_column_bytes(stmt, column);
    if (bytes > 0)
    {
        out.assign(reinterpret_cast<const char *>(text), static_cast<size_t>(bytes));
    }
}

bool ColumnInt64(sqlite3_stmt * stmt, int column, int64_t & out)
{
    if (sqlite3_column_type(stmt, column) != SQLITE_INTEGER)
    {
        return false;
    }
    out = static_cast<int64_t>(sqlite3_column_int64(stmt, column));
    return true;
}

bool SameFile(const std::string & left, const std::string & right)
{
    struct stat leftStat;
    struct stat rightStat;
    if (::stat(left.c_str(), &leftStat) != 0 || ::stat(right.c_str(), &rightStat) != 0)
    {
        return false;
    }
    return leftStat.st_dev == rightStat.st_dev && leftStat.st_ino == rightStat.st_ino;
}

struct LegacyDeviceRow
{
    int64_t hapId = 0;
    std::string deviceNo;
    std::string deviceName;
    std::string deviceTypeNo;
    std::string deviceSubTypeNo;
    std::string terminalSequence;
    std::string houseNo;
    uint32_t routeNum = 0;
};

struct LegacyGroupRow
{
    int64_t hapId = 0;
    std::string groupNo;
    std::string groupName;
    std::string groupType;
    std::string houseNo;
};

struct LegacySnapshot
{
    std::vector<LegacyDeviceRow> devices;
    std::vector<LegacyGroupRow> groups;
    uint64_t deviceRows        = 0;
    uint64_t groupRows         = 0;
    uint64_t bindingRows       = 0;
    uint64_t invalidDeviceRows = 0;
    uint64_t invalidGroupRows  = 0;
    bool groupTablePresent     = false;
    bool bindingTablePresent   = false;
    std::vector<std::string> warnings;
};

StateStoreStatus LegacyTableExists(sqlite3 * db, const char * name, bool & exists)
{
    SqliteStatement statement;
    int rc = sqlite3_prepare_v2(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = ?", -1,
                                &statement.stmt, nullptr);
    if (rc != SQLITE_OK)
    {
        return LegacySqliteFailure(db, rc, "cannot inspect the legacy schema");
    }
    sqlite3_bind_text(statement.stmt, 1, name, -1, SQLITE_STATIC);
    rc = sqlite3_step(statement.stmt);
    if (rc != SQLITE_ROW)
    {
        return LegacySqliteFailure(db, rc, std::string("cannot inspect the legacy schema for ") + name);
    }
    exists = sqlite3_column_int64(statement.stmt, 0) != 0;
    return {};
}

bool ParseLegacyDevice(sqlite3_stmt * stmt, LegacyDeviceRow & row, std::string & reason)
{
    int64_t value = 0;
    if (!ColumnInt64(stmt, 0, value) || value <= 0)
    {
        reason = "HapId is not a positive integer";
        return false;
    }
    row.hapId = value;
    if (!ColumnText(stmt, 1, row.deviceNo) || row.deviceNo.empty())
    {
        reason = "DeviceNo is empty or not text";
        return false;
    }
    ColumnTextOrEmpty(stmt, 2, row.deviceName);
    if (!ColumnText(stmt, 3, row.deviceTypeNo) || row.deviceTypeNo.empty())
    {
        reason = "DeviceTypeNo is empty or not text";
        return false;
    }
    ColumnTextOrEmpty(stmt, 4, row.deviceSubTypeNo);
    if (!ColumnText(stmt, 5, row.terminalSequence) || row.terminalSequence.empty())
    {
        reason = "TerminalSequence is empty or not text";
        return false;
    }
    value = 0;
    if (!ColumnInt64(stmt, 6, value) || value < 0 ||
        static_cast<uint64_t>(value) > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()))
    {
        reason = "RouteNum is outside the uint32 range";
        return false;
    }
    row.routeNum = static_cast<uint32_t>(value);
    if (!ColumnInt64(stmt, 7, value) || (value != 0 && value != 1))
    {
        reason = "IsOnline is not 0 or 1";
        return false;
    }
    if (!ColumnText(stmt, 8, row.houseNo) || row.houseNo.empty())
    {
        reason = "HouseNo is empty or not text";
        return false;
    }
    return true;
}

bool ParseLegacyGroup(sqlite3_stmt * stmt, LegacyGroupRow & row, std::string & reason)
{
    int64_t value = 0;
    if (!ColumnInt64(stmt, 0, value) || value <= 0)
    {
        reason = "HapId is not a positive integer";
        return false;
    }
    row.hapId = value;
    if (!ColumnText(stmt, 1, row.groupNo) || row.groupNo.empty())
    {
        reason = "DeviceGroupNo is empty or not text";
        return false;
    }
    ColumnTextOrEmpty(stmt, 2, row.groupName);
    if (!ColumnText(stmt, 3, row.groupType) || row.groupType.empty())
    {
        reason = "DeviceGroupType is empty or not text";
        return false;
    }
    if (!ColumnInt64(stmt, 4, value) || (value != 0 && value != 1))
    {
        reason = "IsOnline is not 0 or 1";
        return false;
    }
    if (!ColumnText(stmt, 5, row.houseNo) || row.houseNo.empty())
    {
        reason = "HouseNo is empty or not text";
        return false;
    }
    return true;
}

StateStoreStatus ReadLegacyDevices(sqlite3 * db, bool skipInvalidRows, LegacySnapshot & snapshot)
{
    SqliteStatement statement;
    const int rc = sqlite3_prepare_v2(db,
                                      "SELECT HapId, DeviceNo, DeviceName, DeviceTypeNo, DeviceSubTypeNo, "
                                      "TerminalSequence, RouteNum, IsOnline, HouseNo "
                                      "FROM t_hapdevice ORDER BY HapId",
                                      -1, &statement.stmt, nullptr);
    if (rc != SQLITE_OK)
    {
        return LegacySqliteFailure(db, rc, "cannot read t_hapdevice (required columns missing?)");
    }

    for (;;)
    {
        const int stepRc = sqlite3_step(statement.stmt);
        if (stepRc == SQLITE_DONE)
        {
            break;
        }
        if (stepRc != SQLITE_ROW)
        {
            return LegacySqliteFailure(db, stepRc, "cannot scan t_hapdevice");
        }
        snapshot.deviceRows += 1;
        LegacyDeviceRow row;
        std::string reason;
        if (!ParseLegacyDevice(statement.stmt, row, reason))
        {
            if (!skipInvalidRows)
            {
                return MakeImportStatus(StateStoreErrorCode::kCorruptData, "invalid legacy t_hapdevice row: " + reason);
            }
            snapshot.invalidDeviceRows += 1;
            snapshot.warnings.push_back("t_hapdevice row skipped: " + reason);
            continue;
        }
        snapshot.devices.push_back(std::move(row));
    }
    return {};
}

StateStoreStatus ReadLegacyGroups(sqlite3 * db, bool skipInvalidRows, LegacySnapshot & snapshot)
{
    SqliteStatement statement;
    const int rc = sqlite3_prepare_v2(db,
                                      "SELECT HapId, DeviceGroupNo, DeviceGroupName, DeviceGroupType, IsOnline, HouseNo "
                                      "FROM t_hapdevicegroup ORDER BY HapId",
                                      -1, &statement.stmt, nullptr);
    if (rc != SQLITE_OK)
    {
        return LegacySqliteFailure(db, rc, "cannot read t_hapdevicegroup (required columns missing?)");
    }

    for (;;)
    {
        const int stepRc = sqlite3_step(statement.stmt);
        if (stepRc == SQLITE_DONE)
        {
            break;
        }
        if (stepRc != SQLITE_ROW)
        {
            return LegacySqliteFailure(db, stepRc, "cannot scan t_hapdevicegroup");
        }
        snapshot.groupRows += 1;
        LegacyGroupRow row;
        std::string reason;
        if (!ParseLegacyGroup(statement.stmt, row, reason))
        {
            if (!skipInvalidRows)
            {
                return MakeImportStatus(StateStoreErrorCode::kCorruptData, "invalid legacy t_hapdevicegroup row: " + reason);
            }
            snapshot.invalidGroupRows += 1;
            snapshot.warnings.push_back("t_hapdevicegroup row skipped: " + reason);
            continue;
        }
        snapshot.groups.push_back(std::move(row));
    }
    return {};
}

StateStoreStatus ReadLegacyBindingCount(sqlite3 * db, LegacySnapshot & snapshot)
{
    SqliteStatement statement;
    int rc = sqlite3_prepare_v2(db, "SELECT count(*) FROM t_binding", -1, &statement.stmt, nullptr);
    if (rc != SQLITE_OK)
    {
        return LegacySqliteFailure(db, rc, "cannot count t_binding");
    }
    rc = sqlite3_step(statement.stmt);
    if (rc != SQLITE_ROW)
    {
        return LegacySqliteFailure(db, rc, "cannot count t_binding");
    }
    snapshot.bindingRows = static_cast<uint64_t>(sqlite3_column_int64(statement.stmt, 0));
    return {};
}

StateStoreStatus ReadLegacySnapshot(const std::string & path, bool skipInvalidRows, LegacySnapshot & snapshot)
{
    snapshot = LegacySnapshot{};
    SqliteConnection connection;
    const int openRc = sqlite3_open_v2(path.c_str(), &connection.db, SQLITE_OPEN_READONLY, nullptr);
    if (openRc != SQLITE_OK)
    {
        StateStoreStatus status;
        status.code       = StateStoreErrorCode::kOpenFailed;
        status.sqliteCode = openRc;
        status.detail     = "cannot open legacy HomeKit database read-only: " + path;
        if (connection.db != nullptr)
        {
            const char * message = sqlite3_errmsg(connection.db);
            if (message != nullptr)
            {
                status.detail += ": ";
                status.detail += message;
            }
        }
        return status;
    }
    sqlite3_extended_result_codes(connection.db, 1);

    bool hasDeviceTable = false;
    StateStoreStatus status = LegacyTableExists(connection.db, "t_hapdevice", hasDeviceTable);
    if (!status.ok())
    {
        return status;
    }
    if (!hasDeviceTable)
    {
        return MakeImportStatus(StateStoreErrorCode::kSchemaError,
                                "legacy HomeKit database has no t_hapdevice table");
    }

    status = ReadLegacyDevices(connection.db, skipInvalidRows, snapshot);
    if (!status.ok())
    {
        return status;
    }

    status = LegacyTableExists(connection.db, "t_hapdevicegroup", snapshot.groupTablePresent);
    if (!status.ok())
    {
        return status;
    }
    if (snapshot.groupTablePresent)
    {
        status = ReadLegacyGroups(connection.db, skipInvalidRows, snapshot);
        if (!status.ok())
        {
            return status;
        }
    }

    status = LegacyTableExists(connection.db, "t_binding", snapshot.bindingTablePresent);
    if (!status.ok())
    {
        return status;
    }
    if (snapshot.bindingTablePresent)
    {
        status = ReadLegacyBindingCount(connection.db, snapshot);
        if (!status.ok())
        {
            return status;
        }
    }
    return {};
}

enum class ImportDisposition : uint8_t
{
    kImported,
    kLinkedExisting,
    kAlreadyImported,
};

struct PendingImport
{
    model::EntityKind kind = model::EntityKind::kDevice;
    int64_t legacyId       = 0;
    model::SourceKey sourceKey;
    std::string name;
    std::string sourceTypeNo;
    std::string sourceSubTypeNo;
    std::optional<model::ProfileId> profile;
};

StateStoreStatus MakeFreshStableUid(StateStore & store, const LegacyStableUidFactory & factory, model::StableUid & out)
{
    for (int attempt = 0; attempt < kMaxUidAttempts; ++attempt)
    {
        const std::optional<model::StableUid> candidate = factory();
        if (!candidate.has_value())
        {
            return MakeImportStatus(StateStoreErrorCode::kUidGenerationFailed,
                                    "legacy import stableUid factory returned no value");
        }
        bool allZero = true;
        for (uint8_t byte : *candidate)
        {
            if (byte != 0)
            {
                allZero = false;
                break;
            }
        }
        if (allZero)
        {
            continue;
        }

        std::optional<model::EntityRecord> existing;
        StateStoreStatus status = store.LoadEntity(*candidate, existing);
        if (status.ok())
        {
            continue; // collision with an existing identity
        }
        if (status.code != StateStoreErrorCode::kNotFound)
        {
            return status;
        }
        out = *candidate;
        return {};
    }
    return MakeImportStatus(StateStoreErrorCode::kUidGenerationFailed,
                            "legacy import stableUid factory did not produce a fresh non-zero stableUid");
}

model::EntityRecord BuildLegacyEntityRecord(const PendingImport & item, const model::StableUid & uid)
{
    model::EntityRecord record;
    record.stableUid       = uid;
    record.kind            = item.kind;
    record.sourceKey       = item.sourceKey;
    record.present         = true;
    record.name            = item.name;
    record.profile         = item.profile.value_or(model::ProfileId::kUnknown);
    record.profileRevision = 1;
    // Never promote old data to fresh: the source must confirm it again.
    record.online         = model::OnlineState::kUnknown;
    record.availability   = model::Availability::kStale;
    record.sourceTypeNo   = item.sourceTypeNo;
    record.sourceSubTypeNo = item.sourceSubTypeNo;
    return record;
}

StateStoreStatus SaveEntityAndLedger(StateStore & store, const PendingImport & item, const model::StableUid & uid)
{
    StateStoreStatus status = store.SaveEntity(BuildLegacyEntityRecord(item, uid));
    if (!status.ok())
    {
        return status;
    }
    StoredLegacyHomeKitImport entry;
    entry.kind      = item.kind;
    entry.legacyId  = item.legacyId;
    entry.stableUid = uid;
    return store.SaveLegacyHomeKitImport(entry);
}

StateStoreStatus ImportLegacyRow(StateStore & store, const LegacyStableUidFactory & factory, const PendingImport & item,
                                 ImportDisposition & disposition)
{
    std::optional<StoredLegacyHomeKitImport> ledger;
    StateStoreStatus status = store.LoadLegacyHomeKitImport(item.kind, item.legacyId, ledger);
    if (!status.ok() && status.code != StateStoreErrorCode::kNotFound)
    {
        return status;
    }
    if (status.ok())
    {
        std::optional<model::EntityRecord> existing;
        StateStoreStatus entityStatus = store.LoadEntity(ledger->stableUid, existing);
        if (entityStatus.ok())
        {
            disposition = ImportDisposition::kAlreadyImported;
            return {};
        }
        if (entityStatus.code != StateStoreErrorCode::kNotFound)
        {
            return entityStatus;
        }

        // A ledger row without its entity should not happen: factory reset
        // removes both through the foreign key. If it ever does, keep the
        // recorded stableUid and rebuild the entity from this old row instead
        // of assigning a new identity.
        std::optional<model::EntityRecord> owner;
        status = store.LoadEntityBySourceKey(item.sourceKey, owner);
        if (status.ok())
        {
            return MakeImportStatus(
                StateStoreErrorCode::kCorruptData,
                "legacy import ledger points to a missing entity while its source key is owned by another stableUid");
        }
        if (status.code != StateStoreErrorCode::kNotFound)
        {
            return status;
        }
        status = SaveEntityAndLedger(store, item, ledger->stableUid);
        if (!status.ok())
        {
            return status;
        }
        disposition = ImportDisposition::kImported;
        return {};
    }

    // No ledger entry yet. An entity that already owns this source key is
    // authoritative and is never overwritten: link the old HapId to its
    // existing stableUid.
    std::optional<model::EntityRecord> existing;
    status = store.LoadEntityBySourceKey(item.sourceKey, existing);
    if (status.ok())
    {
        StoredLegacyHomeKitImport entry;
        entry.kind      = item.kind;
        entry.legacyId  = item.legacyId;
        entry.stableUid = existing->stableUid;
        status          = store.SaveLegacyHomeKitImport(entry);
        if (!status.ok())
        {
            return status;
        }
        disposition = ImportDisposition::kLinkedExisting;
        return {};
    }
    if (status.code != StateStoreErrorCode::kNotFound)
    {
        return status;
    }

    model::StableUid uid{};
    status = MakeFreshStableUid(store, factory, uid);
    if (!status.ok())
    {
        return status;
    }
    status = SaveEntityAndLedger(store, item, uid);
    if (!status.ok())
    {
        return status;
    }
    disposition = ImportDisposition::kImported;
    return {};
}

} // namespace

StateStoreStatus ImportLegacyHomeKitDatabase(StateStore & store, const std::string & legacyDatabasePath,
                                             const LegacyHomeKitImportOptions & options,
                                             LegacyHomeKitImportReport & report)
{
    report = LegacyHomeKitImportReport{};
    if (!store.IsOpen())
    {
        return MakeImportStatus(StateStoreErrorCode::kNotOpen, "StateStore is not open");
    }
    if (store.InTransaction())
    {
        return MakeImportStatus(StateStoreErrorCode::kTransactionError,
                                "legacy import needs its own transaction (StateStore is already in one)");
    }
    if (legacyDatabasePath.empty())
    {
        return MakeImportStatus(StateStoreErrorCode::kInvalidArgument, "legacy HomeKit database path is empty");
    }
    if (!options.stableUidFactory)
    {
        return MakeImportStatus(StateStoreErrorCode::kInvalidArgument,
                                "legacy import stableUidFactory is required");
    }
    if (SameFile(legacyDatabasePath, store.Path()))
    {
        return MakeImportStatus(StateStoreErrorCode::kInvalidArgument,
                                "legacy HomeKit database path is the StateStore database file");
    }

    LegacySnapshot snapshot;
    StateStoreStatus status = ReadLegacySnapshot(legacyDatabasePath, options.skipInvalidRows, snapshot);
    if (!status.ok())
    {
        return status;
    }

    report.deviceRows          = snapshot.deviceRows;
    report.groupRows           = snapshot.groupRows;
    report.bindingRows         = snapshot.bindingRows;
    report.groupTablePresent   = snapshot.groupTablePresent;
    report.bindingTablePresent = snapshot.bindingTablePresent;
    report.devicesSkippedInvalid = snapshot.invalidDeviceRows;
    report.groupsSkippedInvalid  = snapshot.invalidGroupRows;
    report.warnings              = snapshot.warnings;

    status = store.BeginTransaction();
    if (!status.ok())
    {
        return status;
    }

    auto rollback = [&store](StateStoreStatus failure) {
        const StateStoreStatus rollbackStatus = store.RollbackTransaction();
        if (!rollbackStatus.ok())
        {
            failure.detail += " (ROLLBACK also failed: " + rollbackStatus.detail + ")";
        }
        return failure;
    };

    for (const LegacyDeviceRow & row : snapshot.devices)
    {
        PendingImport item;
        item.kind                         = model::EntityKind::kDevice;
        item.legacyId                     = row.hapId;
        item.sourceKey.kind               = model::EntityKind::kDevice;
        item.sourceKey.houseNo            = row.houseNo;
        item.sourceKey.terminalSequence   = row.terminalSequence;
        item.sourceKey.routeNum           = row.routeNum;
        item.sourceKey.objectNo           = row.deviceNo;
        item.name                         = row.deviceName;
        item.sourceTypeNo                 = row.deviceTypeNo;
        item.sourceSubTypeNo              = row.deviceSubTypeNo;
        item.profile                      = model::MapDeviceProfile(row.deviceTypeNo, row.deviceSubTypeNo);
        if (!item.profile.has_value())
        {
            report.warnings.push_back("t_hapdevice HapId=" + std::to_string(row.hapId) + " has unsupported DeviceTypeNo='" +
                                      row.deviceTypeNo + "' DeviceSubTypeNo='" + row.deviceSubTypeNo +
                                      "'; imported with profileId=unknown");
        }

        ImportDisposition disposition = ImportDisposition::kImported;
        status = ImportLegacyRow(store, options.stableUidFactory, item, disposition);
        if (!status.ok())
        {
            return rollback(status);
        }
        switch (disposition)
        {
        case ImportDisposition::kImported:
            report.devicesImported += 1;
            if (!item.profile.has_value())
            {
                report.devicesUnknownProfile += 1;
            }
            break;
        case ImportDisposition::kLinkedExisting:
            report.devicesLinkedExisting += 1;
            break;
        case ImportDisposition::kAlreadyImported:
            report.devicesAlreadyImported += 1;
            break;
        }
    }

    for (const LegacyGroupRow & row : snapshot.groups)
    {
        PendingImport item;
        item.kind                       = model::EntityKind::kGroup;
        item.legacyId                   = row.hapId;
        item.sourceKey.kind             = model::EntityKind::kGroup;
        item.sourceKey.houseNo          = row.houseNo;
        item.sourceKey.terminalSequence = std::string();
        item.sourceKey.routeNum         = 0;
        item.sourceKey.objectNo         = row.groupNo;
        item.name                       = row.groupName;
        item.sourceTypeNo               = row.groupType;
        item.sourceSubTypeNo            = std::string();
        item.profile                    = model::MapGroupProfile(row.groupType);
        if (!item.profile.has_value())
        {
            report.warnings.push_back("t_hapdevicegroup HapId=" + std::to_string(row.hapId) +
                                      " has unsupported DeviceGroupType='" + row.groupType +
                                      "'; imported with profileId=unknown");
        }

        ImportDisposition disposition = ImportDisposition::kImported;
        status = ImportLegacyRow(store, options.stableUidFactory, item, disposition);
        if (!status.ok())
        {
            return rollback(status);
        }
        switch (disposition)
        {
        case ImportDisposition::kImported:
            report.groupsImported += 1;
            if (!item.profile.has_value())
            {
                report.groupsUnknownProfile += 1;
            }
            break;
        case ImportDisposition::kLinkedExisting:
            report.groupsLinkedExisting += 1;
            break;
        case ImportDisposition::kAlreadyImported:
            report.groupsAlreadyImported += 1;
            break;
        }
    }

    status = store.CommitTransaction();
    if (!status.ok())
    {
        return rollback(status);
    }
    return {};
}

StateStoreStatus RunLegacyHomeKitStartupImport(const std::string & stateStorePath,
                                               const std::string & legacyDatabasePath,
                                               const LegacyStableUidFactory & stableUidFactory,
                                               LegacyHomeKitImportReport & report)
{
    report = LegacyHomeKitImportReport{};
    if (legacyDatabasePath.empty())
    {
        // The env var is absent: do not open, create or touch the StateStore.
        return {};
    }
    if (stateStorePath.empty())
    {
        return MakeImportStatus(StateStoreErrorCode::kInvalidArgument,
                                "legacy import stateStorePath is empty");
    }
    if (!stableUidFactory)
    {
        return MakeImportStatus(StateStoreErrorCode::kInvalidArgument,
                                "legacy import stableUidFactory is required");
    }

    StateStore store;
    StateStoreStatus status = store.Open(stateStorePath);
    if (!status.ok())
    {
        return status;
    }

    LegacyHomeKitImportOptions options;
    options.stableUidFactory = stableUidFactory;
    status                   = ImportLegacyHomeKitDatabase(store, legacyDatabasePath, options, report);

    const StateStoreStatus closeStatus = store.Close();
    if (status.ok() && !closeStatus.ok())
    {
        return closeStatus;
    }
    return status;
}

} // namespace dxh::host
