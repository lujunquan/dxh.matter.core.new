/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "host/StateStore.h"

#include <sqlite3.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

#include "duwi/JsonValue.h"
#include "platform/Log.h"
#include "platform/SetupPasscode.h"

namespace dxh::host {

namespace {

// The entity column order is shared by the SQL column list, the INSERT
// placeholder list and this enum; keep all three in sync.
enum EntityColumn : int
{
    kEntityStableUid = 0,
    kEntityKind,
    kEntitySourceKind,
    kEntityHouseNo,
    kEntityTerminalSequence,
    kEntityRouteNum,
    kEntityObjectNo,
    kEntityPresent,
    kEntityName,
    kEntityProfileId,
    kEntityProfileRevision,
    kEntityOnline,
    kEntityAvailability,
    kEntitySourceTypeNo,
    kEntitySourceSubTypeNo,
    kEntityModel,
    kEntityFirmware,
    kEntityStateVersion,
    kEntityStateJson,
    kEntityHostSequence,
    kEntitySyncHostSequences,
};

constexpr const char * kEntityColumns[] = {
    "stable_uid",
    "kind",
    "source_kind",
    "house_no",
    "terminal_sequence",
    "route_num",
    "object_no",
    "present",
    "name",
    "profile_id",
    "profile_revision",
    "online",
    "availability",
    "source_type_no",
    "source_sub_type_no",
    "model",
    "firmware",
    "state_version",
    "state_json",
    "host_sequence",
    "sync_host_sequences",
};

constexpr size_t kEntityColumnCount = sizeof(kEntityColumns) / sizeof(kEntityColumns[0]);

static_assert(static_cast<size_t>(kEntitySyncHostSequences) + 1 == kEntityColumnCount,
              "entity column enum and kEntityColumns are out of sync");

enum PublicationColumn : int
{
    kPublicationStableUid = 0,
    kPublicationEndpointId,
    kPublicationUniqueId,
    kPublicationProfileId,
    kPublicationProfileRevision,
    kPublicationConfigurationVersion,
    kPublicationActive,
};

constexpr const char * kPublicationColumns[] = {
    "stable_uid", "endpoint_id", "unique_id", "profile_id", "profile_revision", "configuration_version", "active",
};

constexpr size_t kPublicationColumnCount = sizeof(kPublicationColumns) / sizeof(kPublicationColumns[0]);

static_assert(static_cast<size_t>(kPublicationActive) + 1 == kPublicationColumnCount,
              "publication column enum and kPublicationColumns are out of sync");

constexpr const char * kInitialSchemaSql = R"SQL(
CREATE TABLE schema_migration (
    version INTEGER NOT NULL PRIMARY KEY,
    name TEXT NOT NULL,
    applied_at TEXT NOT NULL
);

CREATE TABLE entity (
    stable_uid BLOB NOT NULL PRIMARY KEY
        CHECK (typeof(stable_uid) = 'blob' AND length(stable_uid) = 16),
    kind INTEGER NOT NULL CHECK (kind IN (1, 2)),
    source_kind INTEGER NOT NULL CHECK (source_kind IN (1, 2)),
    house_no TEXT NOT NULL,
    terminal_sequence TEXT NOT NULL,
    route_num INTEGER NOT NULL CHECK (route_num BETWEEN 0 AND 4294967295),
    object_no TEXT NOT NULL,
    present INTEGER NOT NULL CHECK (present IN (0, 1)),
    name TEXT NOT NULL,
    profile_id INTEGER NOT NULL CHECK (profile_id BETWEEN 0 AND 65535),
    profile_revision INTEGER NOT NULL CHECK (profile_revision BETWEEN 0 AND 4294967295),
    online INTEGER NOT NULL CHECK (online BETWEEN 0 AND 255),
    availability INTEGER NOT NULL CHECK (availability IN (0, 1)),
    source_type_no TEXT NOT NULL,
    source_sub_type_no TEXT NOT NULL,
    model TEXT NOT NULL,
    firmware TEXT NOT NULL,
    state_version INTEGER NOT NULL CHECK (state_version >= 1),
    state_json TEXT NOT NULL
);

CREATE UNIQUE INDEX entity_source_key_unique
    ON entity (source_kind, house_no, terminal_sequence, route_num, object_no);

CREATE TABLE endpoint_publication (
    stable_uid BLOB NOT NULL PRIMARY KEY
        CHECK (typeof(stable_uid) = 'blob' AND length(stable_uid) = 16),
    endpoint_id INTEGER NOT NULL CHECK (endpoint_id BETWEEN 3 AND 65534),
    unique_id TEXT NOT NULL CHECK (length(unique_id) = 32),
    profile_id INTEGER NOT NULL CHECK (profile_id BETWEEN 0 AND 65535),
    profile_revision INTEGER NOT NULL CHECK (profile_revision BETWEEN 0 AND 4294967295),
    configuration_version INTEGER NOT NULL CHECK (configuration_version BETWEEN 0 AND 4294967295),
    active INTEGER NOT NULL CHECK (active IN (0, 1))
);

CREATE UNIQUE INDEX endpoint_publication_endpoint_id_unique
    ON endpoint_publication (endpoint_id);
CREATE UNIQUE INDEX endpoint_publication_unique_id_unique
    ON endpoint_publication (unique_id);
)SQL";

// Schema version 2: DUWI cloud binding row + LAN routing metadata on entity
// (owning hostSequence for devices, comma-separated member host sequences for
// groups).  Existing rows migrate with empty defaults.
constexpr const char * kBindingAndRoutingMetaSchemaSql = R"SQL(
ALTER TABLE entity ADD COLUMN host_sequence TEXT NOT NULL DEFAULT '';
ALTER TABLE entity ADD COLUMN sync_host_sequences TEXT NOT NULL DEFAULT '';

CREATE TABLE binding (
    host_sequence TEXT NOT NULL PRIMARY KEY,
    short_code TEXT NOT NULL,
    house_no TEXT NOT NULL,
    lan_secret_key TEXT NOT NULL,
    host_control_mode TEXT NOT NULL CHECK (host_control_mode IN ('', 'auto', 'lan')),
    create_time TEXT NOT NULL,
    update_time TEXT NOT NULL
);
)SQL";

// Schema version 3: the device Matter setup passcode.  One fixed row (id = 1)
// created on the first start; the bootstrap stores a random passcode there
// and every later start reuses it, so the pairing PIN never changes.
constexpr const char * kSetupPinSchemaSql = R"SQL(
CREATE TABLE setup_pin (
    id INTEGER NOT NULL PRIMARY KEY CHECK (id = 1),
    passcode INTEGER NOT NULL CHECK (passcode BETWEEN 1 AND 99999998)
);
)SQL";

// Schema version 4: all business and schema tables carry a t_ prefix.  The
// unique index names follow the same convention.  The migration only renames
// existing objects, so no row is copied or lost.
constexpr const char * kTablePrefixSchemaSql = R"SQL(
ALTER TABLE schema_migration RENAME TO t_schema_migration;

ALTER TABLE entity RENAME TO t_entity;
DROP INDEX entity_source_key_unique;
CREATE UNIQUE INDEX t_entity_source_key_unique
    ON t_entity (source_kind, house_no, terminal_sequence, route_num, object_no);

ALTER TABLE endpoint_publication RENAME TO t_endpoint_publication;
DROP INDEX endpoint_publication_endpoint_id_unique;
DROP INDEX endpoint_publication_unique_id_unique;
CREATE UNIQUE INDEX t_endpoint_publication_endpoint_id_unique
    ON t_endpoint_publication (endpoint_id);
CREATE UNIQUE INDEX t_endpoint_publication_unique_id_unique
    ON t_endpoint_publication (unique_id);

ALTER TABLE binding RENAME TO t_binding;
ALTER TABLE setup_pin RENAME TO t_setup_pin;
)SQL";

struct SchemaMigrationStep
{
    int version;
    const char * name;
    const char * sql;
};

constexpr SchemaMigrationStep kSchemaMigrationSteps[] = {
    { 1, "initial", kInitialSchemaSql },
    { 2, "binding_and_routing_meta", kBindingAndRoutingMetaSchemaSql },
    { 3, "setup_pin", kSetupPinSchemaSql },
    { 4, "table_name_prefix", kTablePrefixSchemaSql },
};

constexpr size_t kSchemaMigrationStepCount = sizeof(kSchemaMigrationSteps) / sizeof(kSchemaMigrationSteps[0]);

constexpr const char * kLegacyRequiredIndexNamesSql =
    "SELECT count(*) FROM sqlite_master WHERE type = 'index' AND name IN "
    "('entity_source_key_unique', 'endpoint_publication_endpoint_id_unique', 'endpoint_publication_unique_id_unique')";

constexpr const char * kRequiredIndexNamesSql =
    "SELECT count(*) FROM sqlite_master WHERE type = 'index' AND name IN "
    "('t_entity_source_key_unique', 't_endpoint_publication_endpoint_id_unique', "
    "'t_endpoint_publication_unique_id_unique')";

constexpr const char * kLegacySchemaMigrationTable = "schema_migration";
constexpr const char * kSchemaMigrationTable       = "t_schema_migration";
constexpr const char * kLegacyEntityTable          = "entity";
constexpr const char * kEntityTable                = "t_entity";
constexpr const char * kLegacyPublicationTable     = "endpoint_publication";
constexpr const char * kPublicationTable           = "t_endpoint_publication";
constexpr const char * kLegacyBindingTable         = "binding";
constexpr const char * kBindingTable               = "t_binding";
constexpr const char * kLegacySetupPinTable        = "setup_pin";
constexpr const char * kSetupPinTable              = "t_setup_pin";

const char * SchemaMigrationTableForVersion(int version)
{
    return version >= 4 ? kSchemaMigrationTable : kLegacySchemaMigrationTable;
}

const char * EntityTableForVersion(int version)
{
    return version >= 4 ? kEntityTable : kLegacyEntityTable;
}

const char * PublicationTableForVersion(int version)
{
    return version >= 4 ? kPublicationTable : kLegacyPublicationTable;
}

const char * BindingTableForVersion(int version)
{
    return version >= 4 ? kBindingTable : kLegacyBindingTable;
}

const char * SetupPinTableForVersion(int version)
{
    return version >= 4 ? kSetupPinTable : kLegacySetupPinTable;
}

StateStoreStatus MakeStatus(StateStoreErrorCode code, std::string detail)
{
    StateStoreStatus status;
    status.code   = code;
    status.detail = std::move(detail);
    return status;
}

StateStoreStatus NotOpenStatus()
{
    return MakeStatus(StateStoreErrorCode::kNotOpen, "StateStore is not open");
}

StateStoreErrorCode ClassifySqliteResult(int rc)
{
    switch (rc & 0xFF)
    {
    case SQLITE_CONSTRAINT:
        return StateStoreErrorCode::kConstraintViolation;
    case SQLITE_NOTADB:
        return StateStoreErrorCode::kSchemaError;
    case SQLITE_MISMATCH:
        return StateStoreErrorCode::kCorruptData;
    default:
        return StateStoreErrorCode::kSqliteError;
    }
}

StateStoreStatus SqliteFailure(sqlite3 * db, int rc)
{
    StateStoreStatus status;
    status.code       = ClassifySqliteResult(rc);
    status.sqliteCode = rc;
    if (db != nullptr)
    {
        const int extended = sqlite3_extended_errcode(db);
        if (extended != SQLITE_OK)
        {
            status.sqliteCode = extended;
        }
        const char * message = sqlite3_errmsg(db);
        if (message != nullptr)
        {
            status.detail = message;
        }
    }
    return status;
}

StateStoreStatus ExecSql(sqlite3 * db, const char * sql)
{
    char * message = nullptr;
    const int rc   = sqlite3_exec(db, sql, nullptr, nullptr, &message);
    if (rc == SQLITE_OK)
    {
        return {};
    }
    StateStoreStatus status = SqliteFailure(db, rc);
    if (message != nullptr)
    {
        status.detail = message;
        sqlite3_free(message);
    }
    return status;
}

StateStoreStatus PrepareSql(sqlite3 * db, const char * sql, sqlite3_stmt ** out)
{
    const int rc = sqlite3_prepare_v2(db, sql, -1, out, nullptr);
    if (rc != SQLITE_OK)
    {
        return SqliteFailure(db, rc);
    }
    return {};
}

class StatementHolder
{
public:
    explicit StatementHolder(sqlite3_stmt * stmt) : mStmt(stmt) {}
    ~StatementHolder()
    {
        if (mStmt != nullptr)
        {
            sqlite3_finalize(mStmt);
        }
    }
    StatementHolder(const StatementHolder &)             = delete;
    StatementHolder & operator=(const StatementHolder &) = delete;

private:
    sqlite3_stmt * mStmt;
};

void RollbackIfActive(sqlite3 * db)
{
    if (db != nullptr && sqlite3_get_autocommit(db) == 0)
    {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
}

/// Runs `work` in one BEGIN IMMEDIATE ... COMMIT transaction when the caller
/// has not opened a transaction yet. In a caller transaction it just runs
/// `work` and leaves BEGIN/COMMIT/ROLLBACK to the caller.
template <typename Work>
StateStoreStatus RunInTransaction(sqlite3 * db, Work && work)
{
    const bool ownTransaction = sqlite3_get_autocommit(db) != 0;
    if (ownTransaction)
    {
        StateStoreStatus begin = ExecSql(db, "BEGIN IMMEDIATE");
        if (!begin.ok())
        {
            return begin;
        }
    }

    StateStoreStatus status = work();

    if (!ownTransaction)
    {
        return status;
    }
    if (!status.ok())
    {
        RollbackIfActive(db);
        return status;
    }
    status = ExecSql(db, "COMMIT");
    if (!status.ok())
    {
        RollbackIfActive(db);
    }
    return status;
}

std::string JoinColumnNames(const char * const * columns, size_t count)
{
    std::string text;
    for (size_t i = 0; i < count; ++i)
    {
        if (i != 0)
        {
            text += ", ";
        }
        text += columns[i];
    }
    return text;
}

const std::string & EntitySelectAllSql()
{
    static const std::string sql =
        "SELECT " + JoinColumnNames(kEntityColumns, kEntityColumnCount) + " FROM t_entity ORDER BY stable_uid ASC";
    return sql;
}

const std::string & EntitySelectOneSql()
{
    static const std::string sql =
        "SELECT " + JoinColumnNames(kEntityColumns, kEntityColumnCount) + " FROM t_entity WHERE stable_uid = ?";
    return sql;
}

const std::string & EntitySelectBySourceKeySql()
{
    static const std::string sql = "SELECT " + JoinColumnNames(kEntityColumns, kEntityColumnCount) +
        " FROM t_entity WHERE source_kind = ? AND house_no = ? AND terminal_sequence = ? AND "
        "route_num = ? AND object_no = ?";
    return sql;
}

const std::string & EntityUpsertSql()
{
    static const std::string sql = [] {
        std::string text = "INSERT INTO t_entity (" + JoinColumnNames(kEntityColumns, kEntityColumnCount) + ") VALUES (";
        for (size_t i = 0; i < kEntityColumnCount; ++i)
        {
            text += i == 0 ? "?" : ", ?";
        }
        text += ") ON CONFLICT(stable_uid) DO UPDATE SET ";
        for (size_t i = 1; i < kEntityColumnCount; ++i)
        {
            if (i != 1)
            {
                text += ", ";
            }
            text += kEntityColumns[i];
            text += " = excluded.";
            text += kEntityColumns[i];
        }
        return text;
    }();
    return sql;
}

const std::string & PublicationSelectAllSql()
{
    static const std::string sql = "SELECT " + JoinColumnNames(kPublicationColumns, kPublicationColumnCount) +
        " FROM t_endpoint_publication ORDER BY endpoint_id ASC";
    return sql;
}

const std::string & PublicationSelectOneSql()
{
    static const std::string sql = "SELECT " + JoinColumnNames(kPublicationColumns, kPublicationColumnCount) +
        " FROM t_endpoint_publication WHERE stable_uid = ?";
    return sql;
}

const std::string & PublicationUpsertSql()
{
    static const std::string sql = [] {
        std::string text =
            "INSERT INTO t_endpoint_publication (" + JoinColumnNames(kPublicationColumns, kPublicationColumnCount) + ") VALUES (";
        for (size_t i = 0; i < kPublicationColumnCount; ++i)
        {
            text += i == 0 ? "?" : ", ?";
        }
        text += ") ON CONFLICT(stable_uid) DO UPDATE SET profile_id = excluded.profile_id, "
                "profile_revision = excluded.profile_revision, configuration_version = excluded.configuration_version, "
                "active = excluded.active";
        return text;
    }();
    return sql;
}

bool IsZeroUid(const model::StableUid & uid)
{
    return std::all_of(uid.begin(), uid.end(), [](uint8_t byte) { return byte == 0; });
}

bool IsKnownProfile(model::ProfileId profile)
{
    // kOnOffGroup is the last enumerator in EntityTypes.h.
    return static_cast<uint16_t>(profile) <= static_cast<uint16_t>(model::ProfileId::kOnOffGroup);
}

StateStoreStatus ValidateEntityState(const model::EntityState & state)
{
    if (state.windowMotion.has_value() &&
        static_cast<uint8_t>(*state.windowMotion) > static_cast<uint8_t>(model::WindowMotion::kStopped))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "state.windowMotion is not a valid WindowMotion");
    }
    if (state.airQuality.has_value() &&
        static_cast<uint8_t>(*state.airQuality) > static_cast<uint8_t>(model::AirQualityLevel::kPoor))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "state.airQuality is not a valid AirQualityLevel");
    }
    if (state.hvacMode.has_value() && static_cast<uint8_t>(*state.hvacMode) > static_cast<uint8_t>(model::HvacMode::kDry))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "state.hvacMode is not a valid HvacMode");
    }
    if (state.ventilationMode.has_value() &&
        static_cast<uint8_t>(*state.ventilationMode) > static_cast<uint8_t>(model::VentilationMode::kIndoorLoop))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "state.ventilationMode is not a valid VentilationMode");
    }

    // JSON has no NaN/Infinity representation, so a NaN double would silently
    // lose the "present but NaN" distinction. Reject non-finite values instead.
    if ((state.illuminanceLux.has_value() && !std::isfinite(*state.illuminanceLux)) ||
        (state.co2Ppm.has_value() && !std::isfinite(*state.co2Ppm)) ||
        (state.tvocUgM3.has_value() && !std::isfinite(*state.tvocUgM3)) ||
        (state.pm25UgM3.has_value() && !std::isfinite(*state.pm25UgM3)) ||
        (state.pm10UgM3.has_value() && !std::isfinite(*state.pm10UgM3)) ||
        (state.iaqValue.has_value() && !std::isfinite(*state.iaqValue)))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "a real-valued EntityState field is not finite");
    }
    return {};
}

// --- EntityState JSON encoding -------------------------------------------------
//
// The entity table keeps the catalog/identity metadata as relational columns
// and stores the profile-dependent EntityState as one canonical JSON object in
// state_json. Only present optional fields are emitted; an absent member means
// "unknown/not supplied" (never 0/false). Types are strict: booleans are JSON
// booleans, integers are JSON integer tokens in their original type range,
// doubles are finite JSON numbers, enums use their stable numeric values.

constexpr const char * kStateOnOff                   = "on_off";
constexpr const char * kStateBrightnessPercent       = "brightness_percent";
constexpr const char * kStateColorTemperatureKelvin  = "color_temperature_kelvin";
constexpr const char * kStateColorHueDegrees         = "color_hue_degrees";
constexpr const char * kStateColorSaturationPercent  = "color_saturation_percent";
constexpr const char * kStateLiftPercent             = "lift_percent";
constexpr const char * kStateTargetLiftPercent       = "target_lift_percent";
constexpr const char * kStateTiltDegrees             = "tilt_degrees";
constexpr const char * kStateTargetTiltDegrees       = "target_tilt_degrees";
constexpr const char * kStateWindowMotion            = "window_motion";
constexpr const char * kStateTemperatureCentiC       = "temperature_centi_c";
constexpr const char * kStateTargetTemperatureCentiC = "target_temperature_centi_c";
constexpr const char * kStateHumidityBasisPoints     = "humidity_basis_points";
constexpr const char * kStateIlluminanceLux          = "illuminance_lux";
constexpr const char * kStateCo2Ppm                  = "co2_ppm";
constexpr const char * kStateTvocUgM3                = "tvoc_ug_m3";
constexpr const char * kStatePm25UgM3                = "pm25_ug_m3";
constexpr const char * kStatePm10UgM3                = "pm10_ug_m3";
constexpr const char * kStateIaqValue                = "iaq_value";
constexpr const char * kStateAirQuality              = "air_quality";
constexpr const char * kStateOccupied                = "occupied";
constexpr const char * kStateMotionDetected          = "motion_detected";
constexpr const char * kStateHvacMode                = "hvac_mode";
constexpr const char * kStateVentilationMode         = "ventilation_mode";

void AddBoolMember(duwi::JsonValue::Object & members, const char * key, const std::optional<bool> & value)
{
    if (value.has_value())
    {
        members.emplace_back(key, duwi::JsonValue(*value));
    }
}

template <typename T>
void AddIntegerMember(duwi::JsonValue::Object & members, const char * key, const std::optional<T> & value)
{
    if (value.has_value())
    {
        members.emplace_back(key, duwi::JsonValue(static_cast<std::int64_t>(*value)));
    }
}

template <typename Enum>
void AddEnumMember(duwi::JsonValue::Object & members, const char * key, const std::optional<Enum> & value)
{
    if (value.has_value())
    {
        members.emplace_back(key, duwi::JsonValue(static_cast<std::int64_t>(static_cast<std::underlying_type_t<Enum>>(*value))));
    }
}

void AddDoubleMember(duwi::JsonValue::Object & members, const char * key, const std::optional<double> & value)
{
    if (value.has_value())
    {
        members.emplace_back(key, duwi::JsonValue(*value));
    }
}

std::string EncodeEntityState(const model::EntityState & state)
{
    duwi::JsonValue::Object members;
    AddBoolMember(members, kStateOnOff, state.onOff);
    AddIntegerMember(members, kStateBrightnessPercent, state.brightnessPercent);
    AddIntegerMember(members, kStateColorTemperatureKelvin, state.colorTemperatureKelvin);
    if (state.color.has_value())
    {
        members.emplace_back(kStateColorHueDegrees, duwi::JsonValue(static_cast<std::int64_t>(state.color->hueDegrees)));
        members.emplace_back(kStateColorSaturationPercent,
                             duwi::JsonValue(static_cast<std::int64_t>(state.color->saturationPercent)));
    }
    AddIntegerMember(members, kStateLiftPercent, state.liftPercent);
    AddIntegerMember(members, kStateTargetLiftPercent, state.targetLiftPercent);
    AddIntegerMember(members, kStateTiltDegrees, state.tiltDegrees);
    AddIntegerMember(members, kStateTargetTiltDegrees, state.targetTiltDegrees);
    AddEnumMember(members, kStateWindowMotion, state.windowMotion);
    AddIntegerMember(members, kStateTemperatureCentiC, state.temperatureCentiC);
    AddIntegerMember(members, kStateTargetTemperatureCentiC, state.targetTemperatureCentiC);
    AddIntegerMember(members, kStateHumidityBasisPoints, state.humidityBasisPoints);
    AddDoubleMember(members, kStateIlluminanceLux, state.illuminanceLux);
    AddDoubleMember(members, kStateCo2Ppm, state.co2Ppm);
    AddDoubleMember(members, kStateTvocUgM3, state.tvocUgM3);
    AddDoubleMember(members, kStatePm25UgM3, state.pm25UgM3);
    AddDoubleMember(members, kStatePm10UgM3, state.pm10UgM3);
    AddDoubleMember(members, kStateIaqValue, state.iaqValue);
    AddEnumMember(members, kStateAirQuality, state.airQuality);
    AddBoolMember(members, kStateOccupied, state.occupied);
    AddBoolMember(members, kStateMotionDetected, state.motionDetected);
    AddEnumMember(members, kStateHvacMode, state.hvacMode);
    AddEnumMember(members, kStateVentilationMode, state.ventilationMode);
    return duwi::JsonValue(std::move(members)).Serialize();
}

bool ReadJsonInteger(const duwi::JsonValue & value, std::int64_t minValue, std::int64_t maxValue, std::int64_t & out)
{
    if (!value.IsNumber())
    {
        return false;
    }
    const std::string & token = value.NumberText();
    if (token.find_first_of(".eE") != std::string::npos)
    {
        return false;
    }
    const std::optional<std::int64_t> parsed = value.TryInt64();
    if (!parsed.has_value() || *parsed < minValue || *parsed > maxValue)
    {
        return false;
    }
    out = *parsed;
    return true;
}

template <typename T>
bool ReadJsonIntegerField(const duwi::JsonValue & value, std::optional<T> & out)
{
    if (out.has_value())
    {
        return false; // duplicate member
    }
    std::int64_t parsed = 0;
    if (!ReadJsonInteger(value, static_cast<std::int64_t>(std::numeric_limits<T>::min()),
                         static_cast<std::int64_t>(std::numeric_limits<T>::max()), parsed))
    {
        return false;
    }
    out = static_cast<T>(parsed);
    return true;
}

bool ReadJsonBoolField(const duwi::JsonValue & value, std::optional<bool> & out)
{
    if (out.has_value() || !value.IsBool())
    {
        return false;
    }
    out = value.AsBool();
    return true;
}

bool ReadJsonDoubleField(const duwi::JsonValue & value, std::optional<double> & out)
{
    if (out.has_value() || !value.IsNumber())
    {
        return false;
    }
    const std::optional<double> parsed = value.TryDouble();
    if (!parsed.has_value() || !std::isfinite(*parsed))
    {
        return false;
    }
    out = *parsed;
    return true;
}

template <typename Enum>
bool ReadJsonEnumField(const duwi::JsonValue & value, std::uint8_t maxValue, std::optional<Enum> & out)
{
    if (out.has_value())
    {
        return false; // duplicate member
    }
    std::int64_t parsed = 0;
    if (!ReadJsonInteger(value, 0, static_cast<std::int64_t>(maxValue), parsed))
    {
        return false;
    }
    out = static_cast<Enum>(static_cast<std::uint8_t>(parsed));
    return true;
}

bool DecodeEntityState(const std::string & text, model::EntityState & out)
{
    std::string error;
    const std::optional<duwi::JsonValue> parsed = duwi::JsonValue::Parse(text, &error);
    if (!parsed.has_value() || !parsed->IsObject())
    {
        return false;
    }

    model::EntityState state;
    std::optional<std::uint16_t> colorHue;
    std::optional<std::uint8_t> colorSaturation;

    for (const duwi::JsonValue::Object::value_type & member : parsed->Members())
    {
        const std::string & key       = member.first;
        const duwi::JsonValue & value = member.second;
        if (key == kStateOnOff)
        {
            if (!ReadJsonBoolField(value, state.onOff))
            {
                return false;
            }
        }
        else if (key == kStateBrightnessPercent)
        {
            if (!ReadJsonIntegerField(value, state.brightnessPercent))
            {
                return false;
            }
        }
        else if (key == kStateColorTemperatureKelvin)
        {
            if (!ReadJsonIntegerField(value, state.colorTemperatureKelvin))
            {
                return false;
            }
        }
        else if (key == kStateColorHueDegrees)
        {
            if (!ReadJsonIntegerField(value, colorHue))
            {
                return false;
            }
        }
        else if (key == kStateColorSaturationPercent)
        {
            if (!ReadJsonIntegerField(value, colorSaturation))
            {
                return false;
            }
        }
        else if (key == kStateLiftPercent)
        {
            if (!ReadJsonIntegerField(value, state.liftPercent))
            {
                return false;
            }
        }
        else if (key == kStateTargetLiftPercent)
        {
            if (!ReadJsonIntegerField(value, state.targetLiftPercent))
            {
                return false;
            }
        }
        else if (key == kStateTiltDegrees)
        {
            if (!ReadJsonIntegerField(value, state.tiltDegrees))
            {
                return false;
            }
        }
        else if (key == kStateTargetTiltDegrees)
        {
            if (!ReadJsonIntegerField(value, state.targetTiltDegrees))
            {
                return false;
            }
        }
        else if (key == kStateWindowMotion)
        {
            if (!ReadJsonEnumField(value, static_cast<std::uint8_t>(model::WindowMotion::kStopped), state.windowMotion))
            {
                return false;
            }
        }
        else if (key == kStateTemperatureCentiC)
        {
            if (!ReadJsonIntegerField(value, state.temperatureCentiC))
            {
                return false;
            }
        }
        else if (key == kStateTargetTemperatureCentiC)
        {
            if (!ReadJsonIntegerField(value, state.targetTemperatureCentiC))
            {
                return false;
            }
        }
        else if (key == kStateHumidityBasisPoints)
        {
            if (!ReadJsonIntegerField(value, state.humidityBasisPoints))
            {
                return false;
            }
        }
        else if (key == kStateIlluminanceLux)
        {
            if (!ReadJsonDoubleField(value, state.illuminanceLux))
            {
                return false;
            }
        }
        else if (key == kStateCo2Ppm)
        {
            if (!ReadJsonDoubleField(value, state.co2Ppm))
            {
                return false;
            }
        }
        else if (key == kStateTvocUgM3)
        {
            if (!ReadJsonDoubleField(value, state.tvocUgM3))
            {
                return false;
            }
        }
        else if (key == kStatePm25UgM3)
        {
            if (!ReadJsonDoubleField(value, state.pm25UgM3))
            {
                return false;
            }
        }
        else if (key == kStatePm10UgM3)
        {
            if (!ReadJsonDoubleField(value, state.pm10UgM3))
            {
                return false;
            }
        }
        else if (key == kStateIaqValue)
        {
            if (!ReadJsonDoubleField(value, state.iaqValue))
            {
                return false;
            }
        }
        else if (key == kStateAirQuality)
        {
            if (!ReadJsonEnumField(value, static_cast<std::uint8_t>(model::AirQualityLevel::kPoor), state.airQuality))
            {
                return false;
            }
        }
        else if (key == kStateOccupied)
        {
            if (!ReadJsonBoolField(value, state.occupied))
            {
                return false;
            }
        }
        else if (key == kStateMotionDetected)
        {
            if (!ReadJsonBoolField(value, state.motionDetected))
            {
                return false;
            }
        }
        else if (key == kStateHvacMode)
        {
            if (!ReadJsonEnumField(value, static_cast<std::uint8_t>(model::HvacMode::kDry), state.hvacMode))
            {
                return false;
            }
        }
        else if (key == kStateVentilationMode)
        {
            if (!ReadJsonEnumField(value, static_cast<std::uint8_t>(model::VentilationMode::kIndoorLoop), state.ventilationMode))
            {
                return false;
            }
        }
        else
        {
            return false; // unknown member
        }
    }

    if (colorHue.has_value() != colorSaturation.has_value())
    {
        return false;
    }
    if (colorHue.has_value())
    {
        model::HsvColor color;
        color.hueDegrees        = *colorHue;
        color.saturationPercent = *colorSaturation;
        state.color             = color;
    }

    out = std::move(state);
    return true;
}

StateStoreStatus ValidateEntityRecord(const model::EntityRecord & record)
{
    if (IsZeroUid(record.stableUid))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "entity stableUid must not be all zero");
    }
    if (record.kind != model::EntityKind::kDevice && record.kind != model::EntityKind::kGroup)
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "entity kind is not a valid EntityKind");
    }
    if (record.sourceKey.kind != model::EntityKind::kDevice && record.sourceKey.kind != model::EntityKind::kGroup)
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "sourceKey.kind is not a valid EntityKind");
    }
    if (!IsKnownProfile(record.profile))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "entity profile is not a valid ProfileId");
    }
    if (record.online != model::OnlineState::kUnknown && record.online != model::OnlineState::kOffline &&
        record.online != model::OnlineState::kOnline)
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "entity online is not a valid OnlineState");
    }
    if (record.availability != model::Availability::kStale && record.availability != model::Availability::kFresh)
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "entity availability is not a valid Availability");
    }
    return ValidateEntityState(record.state);
}

StateStoreStatus ValidatePublication(const StoredEndpointPublication & publication)
{
    if (IsZeroUid(publication.stableUid))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "publication stableUid must not be all zero");
    }
    if (publication.endpointId < StateStore::kMinEndpointId || publication.endpointId > StateStore::kMaxEndpointId)
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "publication endpointId is outside 3..65534");
    }
    if (publication.uniqueId != model::ToUniqueId(publication.stableUid))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument,
                          "publication uniqueId must be the 32 uppercase hex encoding of stableUid");
    }
    if (!IsKnownProfile(publication.profile))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "publication profile is not a valid ProfileId");
    }
    return {};
}

StateStoreStatus CorruptEntityStatus(const StateStoreStatus & validation)
{
    StateStoreStatus status;
    status.code   = StateStoreErrorCode::kCorruptData;
    status.detail = "stored entity row is invalid: " + validation.detail;
    DXH_LOG_ERROR("store: corrupt entity row: %s", status.detail.c_str());
    return status;
}

StateStoreStatus CorruptPublicationStatus(const StateStoreStatus & validation)
{
    StateStoreStatus status;
    status.code   = StateStoreErrorCode::kCorruptData;
    status.detail = "stored endpoint publication row is invalid: " + validation.detail;
    DXH_LOG_ERROR("store: corrupt endpoint publication row: %s", status.detail.c_str());
    return status;
}

void BindText(sqlite3_stmt * stmt, int index, const std::string & value)
{
    sqlite3_bind_text(stmt, index, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
}

void BindEntityRow(sqlite3_stmt * stmt, const model::EntityRecord & record)
{
    sqlite3_bind_blob(stmt, kEntityStableUid + 1, record.stableUid.data(), static_cast<int>(record.stableUid.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, kEntityKind + 1, static_cast<sqlite3_int64>(record.kind));
    sqlite3_bind_int64(stmt, kEntitySourceKind + 1, static_cast<sqlite3_int64>(record.sourceKey.kind));
    BindText(stmt, kEntityHouseNo + 1, record.sourceKey.houseNo);
    BindText(stmt, kEntityTerminalSequence + 1, record.sourceKey.terminalSequence);
    sqlite3_bind_int64(stmt, kEntityRouteNum + 1, static_cast<sqlite3_int64>(record.sourceKey.routeNum));
    BindText(stmt, kEntityObjectNo + 1, record.sourceKey.objectNo);
    sqlite3_bind_int64(stmt, kEntityPresent + 1, record.present ? 1 : 0);
    BindText(stmt, kEntityName + 1, record.name);
    sqlite3_bind_int64(stmt, kEntityProfileId + 1, static_cast<sqlite3_int64>(record.profile));
    sqlite3_bind_int64(stmt, kEntityProfileRevision + 1, static_cast<sqlite3_int64>(record.profileRevision));
    sqlite3_bind_int64(stmt, kEntityOnline + 1, static_cast<sqlite3_int64>(record.online));
    sqlite3_bind_int64(stmt, kEntityAvailability + 1, static_cast<sqlite3_int64>(record.availability));
    BindText(stmt, kEntitySourceTypeNo + 1, record.sourceTypeNo);
    BindText(stmt, kEntitySourceSubTypeNo + 1, record.sourceSubTypeNo);
    BindText(stmt, kEntityModel + 1, record.model);
    BindText(stmt, kEntityFirmware + 1, record.firmware);
    sqlite3_bind_int64(stmt, kEntityStateVersion + 1, static_cast<sqlite3_int64>(StateStore::kEntityStateSchemaVersion));
    BindText(stmt, kEntityStateJson + 1, EncodeEntityState(record.state));
    BindText(stmt, kEntityHostSequence + 1, record.hostSequence);
    std::string joinedHosts;
    for (const std::string & host : record.syncHostSequences)
    {
        if (!joinedHosts.empty())
        {
            joinedHosts.push_back(',');
        }
        joinedHosts += host;
    }
    BindText(stmt, kEntitySyncHostSequences + 1, joinedHosts);
}

void BindPublicationRow(sqlite3_stmt * stmt, const StoredEndpointPublication & publication)
{
    sqlite3_bind_blob(stmt, kPublicationStableUid + 1, publication.stableUid.data(), static_cast<int>(publication.stableUid.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, kPublicationEndpointId + 1, static_cast<sqlite3_int64>(publication.endpointId));
    BindText(stmt, kPublicationUniqueId + 1, publication.uniqueId);
    sqlite3_bind_int64(stmt, kPublicationProfileId + 1, static_cast<sqlite3_int64>(publication.profile));
    sqlite3_bind_int64(stmt, kPublicationProfileRevision + 1, static_cast<sqlite3_int64>(publication.profileRevision));
    sqlite3_bind_int64(stmt, kPublicationConfigurationVersion + 1, static_cast<sqlite3_int64>(publication.configurationVersion));
    sqlite3_bind_int64(stmt, kPublicationActive + 1, publication.active ? 1 : 0);
}

bool ReadUid(sqlite3_stmt * stmt, int column, model::StableUid & out)
{
    if (sqlite3_column_type(stmt, column) != SQLITE_BLOB)
    {
        return false;
    }
    if (sqlite3_column_bytes(stmt, column) != static_cast<int>(out.size()))
    {
        return false;
    }
    const void * blob = sqlite3_column_blob(stmt, column);
    if (blob == nullptr)
    {
        return false;
    }
    std::memcpy(out.data(), blob, out.size());
    return true;
}

bool ReadText(sqlite3_stmt * stmt, int column, std::string & out)
{
    if (sqlite3_column_type(stmt, column) != SQLITE_TEXT)
    {
        return false;
    }
    const int bytes = sqlite3_column_bytes(stmt, column);
    if (bytes == 0)
    {
        out.clear();
        return true;
    }
    const unsigned char * text = sqlite3_column_text(stmt, column);
    if (text == nullptr || bytes < 0)
    {
        return false;
    }
    out.assign(reinterpret_cast<const char *>(text), static_cast<size_t>(bytes));
    return true;
}

bool ReadInteger(sqlite3_stmt * stmt, int column, sqlite3_int64 & out)
{
    if (sqlite3_column_type(stmt, column) != SQLITE_INTEGER)
    {
        return false;
    }
    out = sqlite3_column_int64(stmt, column);
    return true;
}

template <typename T>
bool ReadUnsigned(sqlite3_stmt * stmt, int column, T & out)
{
    sqlite3_int64 value = 0;
    if (!ReadInteger(stmt, column, value))
    {
        return false;
    }
    if (value < 0 || static_cast<unsigned long long>(value) > static_cast<unsigned long long>(std::numeric_limits<T>::max()))
    {
        return false;
    }
    out = static_cast<T>(value);
    return true;
}

template <typename T>
bool ReadSigned(sqlite3_stmt * stmt, int column, T & out)
{
    sqlite3_int64 value = 0;
    if (!ReadInteger(stmt, column, value))
    {
        return false;
    }
    if (value < static_cast<sqlite3_int64>(std::numeric_limits<T>::min()) ||
        value > static_cast<sqlite3_int64>(std::numeric_limits<T>::max()))
    {
        return false;
    }
    out = static_cast<T>(value);
    return true;
}

bool ReadEntityRow(sqlite3_stmt * stmt, model::EntityRecord & record)
{
    model::EntityRecord result;
    sqlite3_int64 integer = 0;

    if (!ReadUid(stmt, kEntityStableUid, result.stableUid))
    {
        return false;
    }

    if (!ReadInteger(stmt, kEntityKind, integer) || integer < 1 || integer > 2)
    {
        return false;
    }
    result.kind = static_cast<model::EntityKind>(static_cast<uint8_t>(integer));
    if (!ReadInteger(stmt, kEntitySourceKind, integer) || integer < 1 || integer > 2)
    {
        return false;
    }
    result.sourceKey.kind = static_cast<model::EntityKind>(static_cast<uint8_t>(integer));

    if (!ReadText(stmt, kEntityHouseNo, result.sourceKey.houseNo) ||
        !ReadText(stmt, kEntityTerminalSequence, result.sourceKey.terminalSequence) ||
        !ReadUnsigned(stmt, kEntityRouteNum, result.sourceKey.routeNum) ||
        !ReadText(stmt, kEntityObjectNo, result.sourceKey.objectNo))
    {
        return false;
    }

    if (!ReadInteger(stmt, kEntityPresent, integer) || (integer != 0 && integer != 1))
    {
        return false;
    }
    result.present = integer != 0;

    if (!ReadText(stmt, kEntityName, result.name))
    {
        return false;
    }

    uint16_t profileId = 0;
    if (!ReadUnsigned(stmt, kEntityProfileId, profileId))
    {
        return false;
    }
    result.profile = static_cast<model::ProfileId>(profileId);
    if (!ReadUnsigned(stmt, kEntityProfileRevision, result.profileRevision))
    {
        return false;
    }

    uint8_t online = 0;
    if (!ReadUnsigned(stmt, kEntityOnline, online))
    {
        return false;
    }
    result.online        = static_cast<model::OnlineState>(online);
    uint8_t availability = 0;
    if (!ReadUnsigned(stmt, kEntityAvailability, availability))
    {
        return false;
    }
    result.availability = static_cast<model::Availability>(availability);

    if (!ReadText(stmt, kEntitySourceTypeNo, result.sourceTypeNo) ||
        !ReadText(stmt, kEntitySourceSubTypeNo, result.sourceSubTypeNo) || !ReadText(stmt, kEntityModel, result.model) ||
        !ReadText(stmt, kEntityFirmware, result.firmware))
    {
        return false;
    }

    std::string joinedHosts;
    if (!ReadText(stmt, kEntityHostSequence, result.hostSequence) || !ReadText(stmt, kEntitySyncHostSequences, joinedHosts))
    {
        return false;
    }
    if (!joinedHosts.empty())
    {
        std::size_t start = 0;
        while (start <= joinedHosts.size())
        {
            const std::size_t comma = joinedHosts.find(',', start);
            const std::string host  = joinedHosts.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!host.empty())
            {
                result.syncHostSequences.push_back(host);
            }
            if (comma == std::string::npos)
            {
                break;
            }
            start = comma + 1;
        }
    }

    sqlite3_int64 stateVersion = 0;
    if (!ReadInteger(stmt, kEntityStateVersion, stateVersion) ||
        stateVersion != static_cast<sqlite3_int64>(StateStore::kEntityStateSchemaVersion))
    {
        return false;
    }
    std::string stateJson;
    if (!ReadText(stmt, kEntityStateJson, stateJson) || !DecodeEntityState(stateJson, result.state))
    {
        return false;
    }

    record = std::move(result);
    return true;
}

bool ReadPublicationRow(sqlite3_stmt * stmt, StoredEndpointPublication & publication)
{
    StoredEndpointPublication result;

    if (!ReadUid(stmt, kPublicationStableUid, result.stableUid))
    {
        return false;
    }
    sqlite3_int64 endpointId = 0;
    if (!ReadInteger(stmt, kPublicationEndpointId, endpointId) || endpointId < StateStore::kMinEndpointId ||
        endpointId > StateStore::kMaxEndpointId || !ReadText(stmt, kPublicationUniqueId, result.uniqueId))
    {
        return false;
    }
    result.endpointId = static_cast<uint16_t>(endpointId);

    uint16_t profileId = 0;
    if (!ReadUnsigned(stmt, kPublicationProfileId, profileId) ||
        !ReadUnsigned(stmt, kPublicationProfileRevision, result.profileRevision) ||
        !ReadUnsigned(stmt, kPublicationConfigurationVersion, result.configurationVersion))
    {
        return false;
    }
    result.profile = static_cast<model::ProfileId>(profileId);

    sqlite3_int64 active = 0;
    if (!ReadInteger(stmt, kPublicationActive, active) || (active != 0 && active != 1))
    {
        return false;
    }
    result.active = active != 0;

    publication = std::move(result);
    return true;
}

const char * ExpectedSchemaMigrationName(int version)
{
    for (const SchemaMigrationStep & step : kSchemaMigrationSteps)
    {
        if (step.version == version)
        {
            return step.name;
        }
    }
    return nullptr;
}

struct AppliedSchemaMigration
{
    int version = 0;
    std::string name;
};

StateStoreStatus SchemaErrorStatus(std::string detail)
{
    return MakeStatus(StateStoreErrorCode::kSchemaError, std::move(detail));
}

/// Reads the migration history and checks that the applied versions are
/// exactly 1..N in order, that none is newer than this binary supports and
/// that each row carries the expected migration name.  Schema v4 renamed the
/// history table to t_schema_migration; older databases still use
/// schema_migration until the v4 step runs.  Every caller (migration and
/// validation) goes through this one comparator so a partially applied or
/// fabricated history cannot be mistaken for a valid schema.
StateStoreStatus ReadAppliedSchemaMigrations(sqlite3 * db, std::vector<AppliedSchemaMigration> & rows)
{
    rows.clear();
    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(db,
                                         "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND "
                                         "name = 't_schema_migration'",
                                         &stmt);
    if (!status.ok())
    {
        return SchemaErrorStatus("cannot inspect schema migration table: " + status.detail);
    }
    sqlite3_int64 hasNewTable = 0;
    {
        StatementHolder holder(stmt);
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW)
        {
            return SqliteFailure(db, rc);
        }
        hasNewTable = sqlite3_column_int64(stmt, 0);
    }
    const char * tableName = hasNewTable > 0 ? kSchemaMigrationTable : kLegacySchemaMigrationTable;
    const std::string readSql = std::string("SELECT version, name FROM ") + tableName + " ORDER BY version";
    stmt                      = nullptr;
    status                    = PrepareSql(db, readSql.c_str(), &stmt);
    if (!status.ok())
    {
        return SchemaErrorStatus(std::string("cannot read ") + tableName + ": " + status.detail);
    }
    {
        StatementHolder holder(stmt);
        for (;;)
        {
            const int rc = sqlite3_step(stmt);
            if (rc == SQLITE_DONE)
            {
                break;
            }
            if (rc != SQLITE_ROW)
            {
                return SqliteFailure(db, rc);
            }
            if (sqlite3_column_type(stmt, 0) != SQLITE_INTEGER)
            {
                return SchemaErrorStatus(std::string(tableName) + ".version is not an integer");
            }
            const sqlite3_int64 version = sqlite3_column_int64(stmt, 0);
            if (version < 1 || version > static_cast<sqlite3_int64>(std::numeric_limits<int>::max()))
            {
                return SchemaErrorStatus(std::string(tableName) + ".version " + std::to_string(version) + " is invalid");
            }
            AppliedSchemaMigration row;
            row.version = static_cast<int>(version);
            if (!ReadText(stmt, 1, row.name))
            {
                return SchemaErrorStatus(std::string(tableName) + ".name is not text");
            }
            rows.push_back(std::move(row));
        }
    }

    if (rows.empty())
    {
        return SchemaErrorStatus(std::string(tableName) + " exists but has no version row; refusing to guess the schema");
    }

    const int newest = rows.back().version;
    if (newest > StateStore::kSchemaVersion)
    {
        return SchemaErrorStatus("database schema version " + std::to_string(newest) + " is newer than supported version " +
                                 std::to_string(StateStore::kSchemaVersion));
    }

    for (size_t i = 0; i < rows.size(); ++i)
    {
        const int expectedVersion = static_cast<int>(i) + 1;
        if (rows[i].version != expectedVersion)
        {
            return SchemaErrorStatus(std::string(tableName) + " versions are not a contiguous 1..N sequence (row " + std::to_string(i) +
                                     " has version " + std::to_string(rows[i].version) + ")");
        }
        const char * expectedName = ExpectedSchemaMigrationName(expectedVersion);
        if (expectedName == nullptr || rows[i].name != expectedName)
        {
            return SchemaErrorStatus(std::string(tableName) + " version " + std::to_string(expectedVersion) + " has unexpected name '" +
                                     rows[i].name + "'");
        }
    }
    return {};
}

StateStoreStatus ReadScalar(sqlite3 * db, const char * sql, sqlite3_int64 & out)
{
    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(db, sql, &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE)
    {
        return MakeStatus(StateStoreErrorCode::kSqliteError, "scalar query returned no row");
    }
    if (rc != SQLITE_ROW)
    {
        return SqliteFailure(db, rc);
    }
    out = sqlite3_column_int64(stmt, 0);
    return {};
}

} // namespace

const char * StateStoreErrorName(StateStoreErrorCode code)
{
    switch (code)
    {
    case StateStoreErrorCode::kNone:
        return "ok";
    case StateStoreErrorCode::kNotOpen:
        return "not-open";
    case StateStoreErrorCode::kAlreadyOpen:
        return "already-open";
    case StateStoreErrorCode::kOpenFailed:
        return "open-failed";
    case StateStoreErrorCode::kSchemaError:
        return "schema-error";
    case StateStoreErrorCode::kInvalidArgument:
        return "invalid-argument";
    case StateStoreErrorCode::kNotFound:
        return "not-found";
    case StateStoreErrorCode::kConstraintViolation:
        return "constraint-violation";
    case StateStoreErrorCode::kTransactionError:
        return "transaction-error";
    case StateStoreErrorCode::kCorruptData:
        return "corrupt-data";
    case StateStoreErrorCode::kSqliteError:
        return "sqlite-error";
    case StateStoreErrorCode::kBackupFailed:
        return "backup-failed";
    case StateStoreErrorCode::kUidGenerationFailed:
        return "uid-generation-failed";
    }
    return "unknown";
}

StateStore::StateStore() = default;

StateStore::~StateStore()
{
    if (mDb != nullptr)
    {
        RollbackIfActive(mDb);
        sqlite3_close_v2(mDb);
        mDb = nullptr;
    }
}

StateStoreStatus StateStore::Open(const std::string & path)
{
    if (mDb != nullptr)
    {
        DXH_LOG_WARN("store: open called twice path=%s", path.c_str());
        return MakeStatus(StateStoreErrorCode::kAlreadyOpen, "StateStore is already open");
    }
    mLastMigrationBackupPath.clear();
    if (path.empty())
    {
        DXH_LOG_ERROR("store: open failed: database path is empty");
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "database path is empty");
    }

    sqlite3 * db     = nullptr;
    const int openRc = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (openRc != SQLITE_OK)
    {
        StateStoreStatus status;
        status.code       = StateStoreErrorCode::kOpenFailed;
        status.sqliteCode = openRc;
        if (db != nullptr)
        {
            const char * message = sqlite3_errmsg(db);
            if (message != nullptr)
            {
                status.detail = message;
            }
            sqlite3_close(db);
        }
        if (status.detail.empty())
        {
            status.detail = "sqlite3_open_v2 failed";
        }
        DXH_LOG_ERROR("store: open failed path=%s code=%s detail=%s", path.c_str(),
                      StateStoreErrorName(status.code), status.detail.c_str());
        return status;
    }

    mDb            = db;
    mPath          = path;
    mSchemaVersion = 0;
    sqlite3_extended_result_codes(mDb, 1);

    StateStoreStatus status = ConfigureConnection();
    if (!status.ok())
    {
        DXH_LOG_ERROR("store: configure failed path=%s code=%s detail=%s", path.c_str(),
                      StateStoreErrorName(status.code), status.detail.c_str());
        ResetAfterFailedOpen();
        return status;
    }
    status = MigrateSchema();
    if (!status.ok())
    {
        DXH_LOG_ERROR("store: migration failed path=%s code=%s detail=%s", path.c_str(),
                      StateStoreErrorName(status.code), status.detail.c_str());
        ResetAfterFailedOpen();
        return status;
    }
    status = ValidateSchema();
    if (!status.ok())
    {
        DXH_LOG_ERROR("store: schema validation failed path=%s code=%s detail=%s", path.c_str(),
                      StateStoreErrorName(status.code), status.detail.c_str());
        ResetAfterFailedOpen();
        return status;
    }

    mSchemaVersion = kSchemaVersion;
    DXH_LOG_INFO("store: opened path=%s schema=%d", path.c_str(), kSchemaVersion);
    return {};
}

StateStoreStatus StateStore::Close()
{
    if (mDb == nullptr)
    {
        return {};
    }
    RollbackIfActive(mDb);
    const int rc = sqlite3_close(mDb);
    if (rc != SQLITE_OK)
    {
        return SqliteFailure(mDb, rc);
    }
    mDb = nullptr;
    mPath.clear();
    mSchemaVersion = 0;
    mLastMigrationBackupPath.clear();
    return {};
}

void StateStore::ResetAfterFailedOpen()
{
    if (mDb != nullptr)
    {
        RollbackIfActive(mDb);
        sqlite3_close(mDb);
        mDb = nullptr;
    }
    mPath.clear();
    mSchemaVersion = 0;
}

StateStoreStatus StateStore::ConfigureConnection()
{
    StateStoreStatus status = ExecSql(mDb, "PRAGMA foreign_keys = ON");
    if (!status.ok())
    {
        return status;
    }

    sqlite3_stmt * stmt = nullptr;
    status              = PrepareSql(mDb, "PRAGMA journal_mode = WAL", &stmt);
    if (!status.ok())
    {
        return status;
    }
    std::string mode;
    {
        StatementHolder holder(stmt);
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW)
        {
            return rc == SQLITE_DONE ? MakeStatus(StateStoreErrorCode::kOpenFailed, "PRAGMA journal_mode = WAL returned no row")
                                     : SqliteFailure(mDb, rc);
        }
        const unsigned char * text = sqlite3_column_text(stmt, 0);
        if (text != nullptr)
        {
            mode = reinterpret_cast<const char *>(text);
        }
    }
    if (mode != "wal")
    {
        return MakeStatus(StateStoreErrorCode::kOpenFailed,
                          "could not enable WAL journal mode (PRAGMA journal_mode returned \"" + mode + "\")");
    }

    bool walEnabled         = false;
    bool foreignKeysEnabled = false;
    status                  = ReadConnectionSettings(walEnabled, foreignKeysEnabled);
    if (!status.ok())
    {
        return status;
    }
    if (!walEnabled || !foreignKeysEnabled)
    {
        return MakeStatus(StateStoreErrorCode::kOpenFailed,
                          "SQLite connection settings did not stick (WAL=" + std::string(walEnabled ? "on" : "off") +
                              ", foreign_keys=" + (foreignKeysEnabled ? "on" : "off") + ")");
    }
    return {};
}

StateStoreStatus StateStore::ReadConnectionSettings(bool & walEnabled, bool & foreignKeysEnabled) const
{
    walEnabled         = false;
    foreignKeysEnabled = false;
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, "PRAGMA journal_mode", &stmt);
    if (!status.ok())
    {
        return status;
    }
    {
        StatementHolder holder(stmt);
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW)
        {
            return rc == SQLITE_DONE ? MakeStatus(StateStoreErrorCode::kSqliteError, "PRAGMA journal_mode returned no row")
                                     : SqliteFailure(mDb, rc);
        }
        const unsigned char * text = sqlite3_column_text(stmt, 0);
        walEnabled                 = text != nullptr && std::string(reinterpret_cast<const char *>(text)) == "wal";
    }

    stmt   = nullptr;
    status = PrepareSql(mDb, "PRAGMA foreign_keys", &stmt);
    if (!status.ok())
    {
        return status;
    }
    {
        StatementHolder holder(stmt);
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW)
        {
            return rc == SQLITE_DONE ? MakeStatus(StateStoreErrorCode::kSqliteError, "PRAGMA foreign_keys returned no row")
                                     : SqliteFailure(mDb, rc);
        }
        foreignKeysEnabled = sqlite3_column_int(stmt, 0) != 0;
    }
    return {};
}

namespace {

void FsyncFileBestEffort(const std::string & path)
{
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
    {
        return;
    }
    (void) ::fsync(fd);
    (void) ::close(fd);
}

void FsyncParentDirectoryBestEffort(const std::string & path)
{
    const std::string::size_type slash = path.find_last_of('/');
    const std::string directory =
        slash == std::string::npos ? std::string(".") : (slash == 0 ? std::string("/") : path.substr(0, slash));
    const int fd = ::open(directory.c_str(), O_RDONLY);
    if (fd < 0)
    {
        return;
    }
    (void) ::fsync(fd);
    (void) ::close(fd);
}

/// Re-opens a freshly written backup read-only and proves it is a complete
/// SQLite database at the expected schema version. The backup is not trusted
/// just because sqlite3_backup returned OK.
StateStoreStatus VerifyMigrationBackup(const std::string & backupPath, int expectedVersion)
{
    sqlite3 * db = nullptr;
    // The snapshot copies the database header, including journal_mode=WAL,
    // as a single file. Opening such a file read-only requires existing
    // -wal/-shm sidecars, so verify our own temporary copy read-write and
    // let SQLite recreate (and clean up) them.
    const int openRc = sqlite3_open_v2(backupPath.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    StateStoreStatus result;
    if (openRc != SQLITE_OK)
    {
        result.code       = StateStoreErrorCode::kBackupFailed;
        result.sqliteCode = openRc;
        result.detail     = "cannot reopen migration backup for verification";
        if (db != nullptr)
        {
            sqlite3_close(db);
        }
        return result;
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(db, "PRAGMA integrity_check", &stmt);
    if (!status.ok())
    {
        result.code   = StateStoreErrorCode::kBackupFailed;
        result.detail = "cannot run PRAGMA integrity_check on migration backup: " + status.detail;
    }
    else
    {
        StatementHolder holder(stmt);
        const int rc = sqlite3_step(stmt);
        std::string text;
        if (rc != SQLITE_ROW || !ReadText(stmt, 0, text) || text != "ok")
        {
            result.code   = StateStoreErrorCode::kBackupFailed;
            result.detail = "migration backup failed PRAGMA integrity_check";
        }
    }

    if (result.ok())
    {
        const char * tableName = SchemaMigrationTableForVersion(expectedVersion);
        const std::string sql  = std::string("SELECT COALESCE(MAX(version), 0) FROM ") + tableName;
        stmt                   = nullptr;
        status                 = PrepareSql(db, sql.c_str(), &stmt);
        if (!status.ok())
        {
            result.code   = StateStoreErrorCode::kBackupFailed;
            result.detail = std::string("cannot read ") + tableName + " from migration backup: " + status.detail;
        }
        else
        {
            StatementHolder holder(stmt);
            const int rc = sqlite3_step(stmt);
            if (rc != SQLITE_ROW || sqlite3_column_int64(stmt, 0) != expectedVersion)
            {
                result.code   = StateStoreErrorCode::kBackupFailed;
                result.detail = "migration backup has an unexpected schema version";
            }
        }
    }

    sqlite3_close(db);
    return result;
}

} // namespace

std::string StateStore::MigrationBackupPath(const std::string & databasePath, int fromVersion)
{
    return databasePath + ".backup-v" + std::to_string(fromVersion);
}

StateStoreStatus StateStore::CreateMigrationBackup(int fromVersion)
{
    const std::string backupPath = MigrationBackupPath(mPath, fromVersion);
    const std::string tempPath   = backupPath + ".tmp";

    std::remove(tempPath.c_str());

    sqlite3 * backupDb = nullptr;
    const int openRc   = sqlite3_open_v2(tempPath.c_str(), &backupDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (openRc != SQLITE_OK)
    {
        StateStoreStatus status;
        status.code       = StateStoreErrorCode::kBackupFailed;
        status.sqliteCode = openRc;
        status.detail     = "cannot create migration backup at " + backupPath;
        if (backupDb != nullptr)
        {
            sqlite3_close(backupDb);
        }
        std::remove(tempPath.c_str());
        return status;
    }

    StateStoreStatus result;
    sqlite3_backup * copy = sqlite3_backup_init(backupDb, "main", mDb, "main");
    if (copy == nullptr)
    {
        result        = SqliteFailure(backupDb, sqlite3_extended_errcode(backupDb));
        result.code   = StateStoreErrorCode::kBackupFailed;
        result.detail = "sqlite3_backup_init failed while saving " + backupPath + ": " + result.detail;
    }
    else
    {
        const int stepRc   = sqlite3_backup_step(copy, -1);
        const int finishRc = sqlite3_backup_finish(copy);
        if (stepRc != SQLITE_DONE || finishRc != SQLITE_OK)
        {
            const int rc  = finishRc != SQLITE_OK ? finishRc : stepRc;
            result        = SqliteFailure(backupDb, rc);
            result.code   = StateStoreErrorCode::kBackupFailed;
            result.detail = "sqlite3_backup failed while saving " + backupPath + ": " + result.detail;
        }
    }
    sqlite3_close(backupDb);

    if (result.ok())
    {
        result = VerifyMigrationBackup(tempPath, fromVersion);
    }
    if (result.ok())
    {
        // The snapshot has the same data as the database; keep it no more
        // permissive than a private file.
        (void) ::chmod(tempPath.c_str(), S_IRUSR | S_IWUSR);
        FsyncFileBestEffort(tempPath);
        if (std::rename(tempPath.c_str(), backupPath.c_str()) != 0)
        {
            result = MakeStatus(StateStoreErrorCode::kBackupFailed, "cannot move migration backup into place at " + backupPath);
        }
        else
        {
            FsyncParentDirectoryBestEffort(backupPath);
        }
    }

    if (!result.ok())
    {
        std::remove(tempPath.c_str());
        return result;
    }
    mLastMigrationBackupPath = backupPath;
    return {};
}

StateStoreStatus StateStore::MigrateSchema()
{
    sqlite3_stmt * stmt = nullptr;
    StateStoreStatus status =
        PrepareSql(mDb,
                   "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND "
                   "name IN ('schema_migration', 't_schema_migration')",
                   &stmt);
    if (!status.ok())
    {
        return status;
    }

    sqlite3_int64 hasMigrationTable = 0;
    {
        StatementHolder holder(stmt);
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW)
        {
            return SqliteFailure(mDb, rc);
        }
        hasMigrationTable = sqlite3_column_int64(stmt, 0);
    }
    if (hasMigrationTable > 1)
    {
        return MakeStatus(StateStoreErrorCode::kSchemaError,
                          "both schema_migration and t_schema_migration exist; refusing to guess the schema");
    }

    int version = 0;
    if (hasMigrationTable == 0)
    {
        stmt   = nullptr;
        status = PrepareSql(mDb, "SELECT count(*) FROM sqlite_master WHERE name NOT LIKE 'sqlite_%'", &stmt);
        if (!status.ok())
        {
            return status;
        }
        sqlite3_int64 objectCount = 0;
        {
            StatementHolder holder(stmt);
            const int rc = sqlite3_step(stmt);
            if (rc != SQLITE_ROW)
            {
                return SqliteFailure(mDb, rc);
            }
            objectCount = sqlite3_column_int64(stmt, 0);
        }
        if (objectCount != 0)
        {
            return MakeStatus(StateStoreErrorCode::kSchemaError,
                              "database has objects but no schema_migration table; refusing to modify it");
        }
    }
    else
    {
        std::vector<AppliedSchemaMigration> applied;
        status = ReadAppliedSchemaMigrations(mDb, applied);
        if (!status.ok())
        {
            return status;
        }
        version = applied.back().version;
    }

    if (version > kSchemaVersion)
    {
        return MakeStatus(StateStoreErrorCode::kSchemaError,
                          "database schema version " + std::to_string(version) + " is newer than supported version " +
                              std::to_string(kSchemaVersion));
    }
    if (version == kSchemaVersion)
    {
        return {};
    }

    // An existing database must really match the version it claims before we
    // change it or create a backup from it.
    if (version > 0)
    {
        status = ValidateSchemaAtVersion(version);
        if (!status.ok())
        {
            return status;
        }
        status = CreateMigrationBackup(version);
        if (!status.ok())
        {
            return status;
        }
    }

    status = ExecSql(mDb, "BEGIN IMMEDIATE");
    if (!status.ok())
    {
        return status;
    }

    bool appliedAny = false;
    for (size_t i = 0; i < kSchemaMigrationStepCount; ++i)
    {
        const SchemaMigrationStep & step = kSchemaMigrationSteps[i];
        if (step.version <= version)
        {
            continue;
        }
        status = ExecSql(mDb, step.sql);
        if (status.ok())
        {
            // Step 4 renames schema_migration to t_schema_migration; its own
            // history row must therefore be inserted into the renamed table.
            const std::string insertSql = std::string("INSERT INTO ") + SchemaMigrationTableForVersion(step.version) +
                " (version, name, applied_at) VALUES (?, ?, strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))";
            stmt   = nullptr;
            status = PrepareSql(mDb, insertSql.c_str(), &stmt);
        }
        if (status.ok())
        {
            StatementHolder holder(stmt);
            sqlite3_bind_int(stmt, 1, step.version);
            sqlite3_bind_text(stmt, 2, step.name, -1, SQLITE_STATIC);
            const int rc = sqlite3_step(stmt);
            if (rc != SQLITE_DONE)
            {
                status = SqliteFailure(mDb, rc);
            }
            else
            {
                appliedAny = true;
            }
        }
        if (!status.ok())
        {
            break;
        }
    }

    if (status.ok() && !appliedAny)
    {
        status = MakeStatus(StateStoreErrorCode::kSchemaError,
                            "no migration step from schema version " + std::to_string(version) + " to " +
                                std::to_string(kSchemaVersion));
    }
    if (status.ok())
    {
        // Validate inside the transaction so a bad step never commits.
        status = ValidateSchemaAtVersion(kSchemaVersion);
    }
    if (!status.ok())
    {
        RollbackIfActive(mDb);
        return status;
    }

    status = ExecSql(mDb, "COMMIT");
    if (!status.ok())
    {
        RollbackIfActive(mDb);
    }
    return status;
}

StateStoreStatus StateStore::ValidateSchema() const
{
    return ValidateSchemaAtVersion(kSchemaVersion);
}

StateStoreStatus StateStore::ValidateSchemaAtVersion(int version) const
{
    if (version < 1 || version > kSchemaVersion)
    {
        return MakeStatus(StateStoreErrorCode::kSchemaError,
                          "cannot validate unsupported schema version " + std::to_string(version));
    }

    std::vector<AppliedSchemaMigration> applied;
    StateStoreStatus status = ReadAppliedSchemaMigrations(mDb, applied);
    if (!status.ok())
    {
        return status;
    }
    if (applied.back().version != version)
    {
        return MakeStatus(StateStoreErrorCode::kSchemaError,
                          "schema version " + std::to_string(applied.back().version) + " does not match supported version " +
                              std::to_string(version));
    }

    // Preparing the real SELECT statements proves that every required table
    // and column still exists.  Entity columns added by a later migration
    // are only probed when the version being validated has them, and table
    // names use the legacy names before schema v4 and the t_ names after it.
    std::string entityProbe = "SELECT ";
    for (size_t index = 0; index < kEntityColumnCount; ++index)
    {
        if (version < 2 && index >= static_cast<size_t>(kEntityHostSequence))
        {
            break;
        }
        if (index != 0)
        {
            entityProbe += ", ";
        }
        entityProbe += kEntityColumns[index];
    }
    entityProbe += std::string(" FROM ") + EntityTableForVersion(version) + " LIMIT 0";

    const std::string publicationProbe = "SELECT " +
        JoinColumnNames(kPublicationColumns, kPublicationColumnCount) + " FROM " + PublicationTableForVersion(version) +
        " ORDER BY endpoint_id ASC";
    std::vector<std::string> probes = {
        entityProbe,
        publicationProbe,
    };
    if (version >= 2)
    {
        probes.push_back(std::string("SELECT host_sequence, short_code, house_no, lan_secret_key, host_control_mode, "
                                     "create_time, update_time FROM ") +
                         BindingTableForVersion(version) + " LIMIT 0");
    }
    if (version >= 3)
    {
        probes.push_back(std::string("SELECT id, passcode FROM ") + SetupPinTableForVersion(version) + " LIMIT 0");
    }
    for (const std::string & sql : probes)
    {
        sqlite3_stmt * stmt = nullptr;
        status              = PrepareSql(mDb, sql.c_str(), &stmt);
        if (!status.ok())
        {
            StateStoreStatus schemaError;
            schemaError.code       = StateStoreErrorCode::kSchemaError;
            schemaError.sqliteCode = status.sqliteCode;
            schemaError.detail     = "schema validation failed: " + status.detail;
            return schemaError;
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_int64 indexCount = 0;
    status                   = ReadScalar(mDb, version >= 4 ? kRequiredIndexNamesSql : kLegacyRequiredIndexNamesSql, indexCount);
    if (!status.ok())
    {
        return MakeStatus(StateStoreErrorCode::kSchemaError, "schema validation failed: " + status.detail);
    }
    if (indexCount != 3)
    {
        return MakeStatus(StateStoreErrorCode::kSchemaError,
                          "required unique indexes are missing (found " + std::to_string(indexCount) + " of 3)");
    }

    return {};
}

StateStoreStatus StateStore::SaveEntity(const model::EntityRecord & record)
{
    return SaveEntities(std::vector<model::EntityRecord>{ record });
}

StateStoreStatus StateStore::SaveEntities(const std::vector<model::EntityRecord> & records)
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    for (const model::EntityRecord & record : records)
    {
        StateStoreStatus validation = ValidateEntityRecord(record);
        if (!validation.ok())
        {
            return validation;
        }
    }
    if (records.empty())
    {
        return {};
    }

    return RunInTransaction(mDb, [&] {
        StateStoreStatus status;
        for (const model::EntityRecord & record : records)
        {
            status = UpsertEntityRow(record);
            if (!status.ok())
            {
                break;
            }
        }
        return status;
    });
}

StateStoreStatus StateStore::DeleteEntity(const model::StableUid & stableUid)
{
    return DeleteEntities(std::vector<model::StableUid>{ stableUid });
}

StateStoreStatus StateStore::DeleteEntities(const std::vector<model::StableUid> & stableUids)
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (stableUids.empty())
    {
        return {};
    }
    return RunInTransaction(mDb, [&] {
        sqlite3_stmt * stmt     = nullptr;
        StateStoreStatus status = PrepareSql(mDb, "DELETE FROM t_entity WHERE stable_uid = ?", &stmt);
        if (!status.ok())
        {
            return status;
        }
        StatementHolder holder(stmt);
        for (const model::StableUid & uid : stableUids)
        {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_blob(stmt, 1, uid.data(), static_cast<int>(uid.size()), SQLITE_TRANSIENT);
            const int rc = sqlite3_step(stmt);
            if (rc != SQLITE_DONE)
            {
                return SqliteFailure(mDb, rc);
            }
        }
        return StateStoreStatus{};
    });
}

StateStoreStatus StateStore::UpsertEntityRow(const model::EntityRecord & record)
{
    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, EntityUpsertSql().c_str(), &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    BindEntityRow(stmt, record);
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE)
    {
        return SqliteFailure(mDb, rc);
    }
    return {};
}

StateStoreStatus StateStore::LoadEntity(const model::StableUid & stableUid, std::optional<model::EntityRecord> & out) const
{
    out.reset();
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, EntitySelectOneSql().c_str(), &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    sqlite3_bind_blob(stmt, 1, stableUid.data(), static_cast<int>(stableUid.size()), SQLITE_TRANSIENT);

    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE)
    {
        return MakeStatus(StateStoreErrorCode::kNotFound, "no entity row for this stableUid");
    }
    if (rc != SQLITE_ROW)
    {
        return SqliteFailure(mDb, rc);
    }

    model::EntityRecord record;
    if (!ReadEntityRow(stmt, record))
    {
        return MakeStatus(StateStoreErrorCode::kCorruptData, "stored entity row has a missing or mis-typed column");
    }
    StateStoreStatus validation = ValidateEntityRecord(record);
    if (!validation.ok())
    {
        return CorruptEntityStatus(validation);
    }
    out = std::move(record);
    return {};
}

StateStoreStatus StateStore::LoadEntities(std::vector<model::EntityRecord> & out) const
{
    out.clear();
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, EntitySelectAllSql().c_str(), &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);

    std::vector<model::EntityRecord> records;
    for (;;)
    {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE)
        {
            break;
        }
        if (rc != SQLITE_ROW)
        {
            return SqliteFailure(mDb, rc);
        }
        model::EntityRecord record;
        if (!ReadEntityRow(stmt, record))
        {
            return MakeStatus(StateStoreErrorCode::kCorruptData, "stored entity row has a missing or mis-typed column");
        }
        StateStoreStatus validation = ValidateEntityRecord(record);
        if (!validation.ok())
        {
            return CorruptEntityStatus(validation);
        }
        records.push_back(std::move(record));
    }
    out = std::move(records);
    return {};
}

StateStoreStatus StateStore::LoadEntityBySourceKey(const model::SourceKey & sourceKey,
                                                   std::optional<model::EntityRecord> & out) const
{
    out.reset();
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (sourceKey.kind != model::EntityKind::kDevice && sourceKey.kind != model::EntityKind::kGroup)
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "sourceKey.kind is not a valid EntityKind");
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, EntitySelectBySourceKeySql().c_str(), &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(sourceKey.kind));
    BindText(stmt, 2, sourceKey.houseNo);
    BindText(stmt, 3, sourceKey.terminalSequence);
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(sourceKey.routeNum));
    BindText(stmt, 5, sourceKey.objectNo);

    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE)
    {
        return MakeStatus(StateStoreErrorCode::kNotFound, "no entity row for this sourceKey");
    }
    if (rc != SQLITE_ROW)
    {
        return SqliteFailure(mDb, rc);
    }

    model::EntityRecord record;
    if (!ReadEntityRow(stmt, record))
    {
        return MakeStatus(StateStoreErrorCode::kCorruptData, "stored entity row has a missing or mis-typed column");
    }
    StateStoreStatus validation = ValidateEntityRecord(record);
    if (!validation.ok())
    {
        return CorruptEntityStatus(validation);
    }
    out = std::move(record);
    return {};
}

StateStoreStatus StateStore::CountEntities(uint64_t & out) const
{
    out = 0;
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, "SELECT count(*) FROM t_entity", &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW)
    {
        return SqliteFailure(mDb, rc);
    }
    const sqlite3_int64 count = sqlite3_column_int64(stmt, 0);
    if (count < 0)
    {
        return MakeStatus(StateStoreErrorCode::kCorruptData, "entity count is negative");
    }
    out = static_cast<uint64_t>(count);
    return {};
}

StateStoreStatus StateStore::SaveEndpointPublication(const StoredEndpointPublication & publication)
{
    return SaveEndpointPublications(std::vector<StoredEndpointPublication>{ publication });
}

StateStoreStatus StateStore::SaveEndpointPublications(const std::vector<StoredEndpointPublication> & publications)
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    for (const StoredEndpointPublication & publication : publications)
    {
        StateStoreStatus validation = ValidatePublication(publication);
        if (!validation.ok())
        {
            return validation;
        }
    }
    if (publications.empty())
    {
        return {};
    }

    return RunInTransaction(mDb, [&] {
        StateStoreStatus status;
        for (const StoredEndpointPublication & publication : publications)
        {
            status = UpsertPublicationRow(publication);
            if (!status.ok())
            {
                break;
            }
        }
        return status;
    });
}

StateStoreStatus StateStore::UpsertPublicationRow(const StoredEndpointPublication & publication)
{
    // endpointId and uniqueId are immutable once a stableUid has a row.
    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, "SELECT endpoint_id FROM t_endpoint_publication WHERE stable_uid = ?", &stmt);
    if (!status.ok())
    {
        return status;
    }
    {
        StatementHolder holder(stmt);
        sqlite3_bind_blob(stmt, 1, publication.stableUid.data(), static_cast<int>(publication.stableUid.size()), SQLITE_TRANSIENT);
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW)
        {
            const sqlite3_int64 existing = sqlite3_column_int64(stmt, 0);
            if (existing != static_cast<sqlite3_int64>(publication.endpointId))
            {
                return MakeStatus(StateStoreErrorCode::kInvalidArgument,
                                  "endpointId is immutable for an existing stableUid (stored " + std::to_string(existing) +
                                      ", got " + std::to_string(publication.endpointId) + ")");
            }
        }
        else if (rc != SQLITE_DONE)
        {
            return SqliteFailure(mDb, rc);
        }
    }

    stmt   = nullptr;
    status = PrepareSql(mDb, PublicationUpsertSql().c_str(), &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    BindPublicationRow(stmt, publication);
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE)
    {
        return SqliteFailure(mDb, rc);
    }
    return {};
}

StateStoreStatus StateStore::LoadEndpointPublication(const model::StableUid & stableUid,
                                                     std::optional<StoredEndpointPublication> & out) const
{
    out.reset();
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, PublicationSelectOneSql().c_str(), &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    sqlite3_bind_blob(stmt, 1, stableUid.data(), static_cast<int>(stableUid.size()), SQLITE_TRANSIENT);

    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE)
    {
        return MakeStatus(StateStoreErrorCode::kNotFound, "no endpoint publication for this stableUid");
    }
    if (rc != SQLITE_ROW)
    {
        return SqliteFailure(mDb, rc);
    }

    StoredEndpointPublication publication;
    if (!ReadPublicationRow(stmt, publication))
    {
        return MakeStatus(StateStoreErrorCode::kCorruptData, "stored endpoint publication row has a missing or mis-typed column");
    }
    StateStoreStatus validation = ValidatePublication(publication);
    if (!validation.ok())
    {
        return CorruptPublicationStatus(validation);
    }
    out = std::move(publication);
    return {};
}

StateStoreStatus StateStore::LoadEndpointPublications(std::vector<StoredEndpointPublication> & out) const
{
    out.clear();
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, PublicationSelectAllSql().c_str(), &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);

    std::vector<StoredEndpointPublication> publications;
    for (;;)
    {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE)
        {
            break;
        }
        if (rc != SQLITE_ROW)
        {
            return SqliteFailure(mDb, rc);
        }
        StoredEndpointPublication publication;
        if (!ReadPublicationRow(stmt, publication))
        {
            return MakeStatus(StateStoreErrorCode::kCorruptData,
                              "stored endpoint publication row has a missing or mis-typed column");
        }
        StateStoreStatus validation = ValidatePublication(publication);
        if (!validation.ok())
        {
            return CorruptPublicationStatus(validation);
        }
        publications.push_back(std::move(publication));
    }
    out = std::move(publications);
    return {};
}

StateStoreStatus StateStore::SetEndpointPublicationActive(const model::StableUid & stableUid, bool active)
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    return RunInTransaction(mDb, [&] { return UpdatePublicationActiveRow(stableUid, active); });
}

StateStoreStatus StateStore::UpdatePublicationActiveRow(const model::StableUid & stableUid, bool active)
{
    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, "UPDATE t_endpoint_publication SET active = ? WHERE stable_uid = ?", &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    sqlite3_bind_int(stmt, 1, active ? 1 : 0);
    sqlite3_bind_blob(stmt, 2, stableUid.data(), static_cast<int>(stableUid.size()), SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE)
    {
        return SqliteFailure(mDb, rc);
    }
    if (sqlite3_changes(mDb) == 0)
    {
        return MakeStatus(StateStoreErrorCode::kNotFound, "no endpoint publication for this stableUid");
    }
    return {};
}

namespace {

bool IsValidBindingControlMode(const std::string & mode)
{
    return mode.empty() || mode == "auto" || mode == "lan";
}

} // namespace

StateStoreStatus StateStore::SaveBinding(const StoredBinding & binding)
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (binding.hostSequence.empty())
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "binding hostSequence must not be empty");
    }
    if (!IsValidBindingControlMode(binding.hostControlMode))
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "binding hostControlMode must be '', 'auto' or 'lan'");
    }
    return RunInTransaction(mDb, [&] {
        sqlite3_stmt * stmt     = nullptr;
        StateStoreStatus status = PrepareSql(mDb,
                                             "INSERT INTO t_binding (host_sequence, short_code, house_no, lan_secret_key, "
                                             "host_control_mode, create_time, update_time) VALUES (?, ?, ?, ?, ?, ?, ?) "
                                             "ON CONFLICT(host_sequence) DO UPDATE SET short_code = excluded.short_code, "
                                             "house_no = excluded.house_no, lan_secret_key = excluded.lan_secret_key, "
                                             "host_control_mode = excluded.host_control_mode, update_time = excluded.update_time",
                                             &stmt);
        if (!status.ok())
        {
            return status;
        }
        StatementHolder holder(stmt);
        BindText(stmt, 1, binding.hostSequence);
        BindText(stmt, 2, binding.shortCode);
        BindText(stmt, 3, binding.houseNo);
        BindText(stmt, 4, binding.lanSecretKey);
        BindText(stmt, 5, binding.hostControlMode);
        BindText(stmt, 6, binding.createTime);
        BindText(stmt, 7, binding.updateTime);
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
        {
            return SqliteFailure(mDb, rc);
        }
        return status;
    });
}

StateStoreStatus StateStore::LoadBinding(const std::string & hostSequence, std::optional<StoredBinding> & out) const
{
    out.reset();
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (hostSequence.empty())
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "binding hostSequence must not be empty");
    }
    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb,
                                         "SELECT host_sequence, short_code, house_no, lan_secret_key, host_control_mode, "
                                         "create_time, update_time FROM t_binding WHERE host_sequence = ?",
                                         &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);
    BindText(stmt, 1, hostSequence);
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE)
    {
        return MakeStatus(StateStoreErrorCode::kNotFound, "binding row not found");
    }
    if (rc != SQLITE_ROW)
    {
        return SqliteFailure(mDb, rc);
    }
    StoredBinding row;
    if (!ReadText(stmt, 0, row.hostSequence) || !ReadText(stmt, 1, row.shortCode) || !ReadText(stmt, 2, row.houseNo) ||
        !ReadText(stmt, 3, row.lanSecretKey) || !ReadText(stmt, 4, row.hostControlMode) || !ReadText(stmt, 5, row.createTime) ||
        !ReadText(stmt, 6, row.updateTime))
    {
        return MakeStatus(StateStoreErrorCode::kCorruptData, "binding row has an unexpected column type");
    }
    out = std::move(row);
    return {};
}

StateStoreStatus StateStore::UpdateBindingHostControlMode(const std::string & hostSequence, const std::string & hostControlMode,
                                                          const std::string & updateTime)
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (hostSequence.empty())
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "binding hostSequence must not be empty");
    }
    if (hostControlMode != "auto" && hostControlMode != "lan")
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "binding hostControlMode must be 'auto' or 'lan'");
    }
    return RunInTransaction(mDb, [&] {
        sqlite3_stmt * stmt = nullptr;
        StateStoreStatus status =
            PrepareSql(mDb,
                       "INSERT INTO t_binding (host_sequence, short_code, house_no, lan_secret_key, "
                       "host_control_mode, create_time, update_time) VALUES (?, '', '', '', ?, ?, ?) "
                       "ON CONFLICT(host_sequence) DO UPDATE SET host_control_mode = excluded.host_control_mode, "
                       "update_time = excluded.update_time",
                       &stmt);
        if (!status.ok())
        {
            return status;
        }
        StatementHolder holder(stmt);
        BindText(stmt, 1, hostSequence);
        BindText(stmt, 2, hostControlMode);
        BindText(stmt, 3, updateTime);
        BindText(stmt, 4, updateTime);
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
        {
            return SqliteFailure(mDb, rc);
        }
        return status;
    });
}

StateStoreStatus StateStore::DeleteAllBindings()
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    return RunInTransaction(mDb, [&] { return ExecSql(mDb, "DELETE FROM t_binding"); });
}

StateStoreStatus StateStore::SaveSetupPin(uint32_t passcode)
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (passcode < platform::kSetupPasscodeMinValue || passcode > platform::kSetupPasscodeMaxValue)
    {
        return MakeStatus(StateStoreErrorCode::kInvalidArgument, "setup PIN is outside the Matter passcode range");
    }
    // Create-once: a plain INSERT, so the fixed id = 1 PRIMARY KEY turns a
    // second write into kConstraintViolation and the stored PIN never changes.
    return RunInTransaction(mDb, [&] {
        sqlite3_stmt * stmt     = nullptr;
        StateStoreStatus status = PrepareSql(mDb, "INSERT INTO t_setup_pin (id, passcode) VALUES (1, ?)", &stmt);
        if (!status.ok())
        {
            return status;
        }
        StatementHolder holder(stmt);
        sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(passcode));
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE)
        {
            return SqliteFailure(mDb, rc);
        }
        return status;
    });
}

StateStoreStatus StateStore::LoadSetupPin(std::optional<uint32_t> & out) const
{
    out.reset();
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }

    sqlite3_stmt * stmt     = nullptr;
    StateStoreStatus status = PrepareSql(mDb, "SELECT passcode FROM t_setup_pin WHERE id = 1", &stmt);
    if (!status.ok())
    {
        return status;
    }
    StatementHolder holder(stmt);

    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE)
    {
        return MakeStatus(StateStoreErrorCode::kNotFound, "setup PIN has not been created");
    }
    if (rc != SQLITE_ROW)
    {
        return SqliteFailure(mDb, rc);
    }
    if (sqlite3_column_type(stmt, 0) != SQLITE_INTEGER)
    {
        return MakeStatus(StateStoreErrorCode::kCorruptData, "stored setup PIN is not an integer");
    }
    const sqlite3_int64 passcode = sqlite3_column_int64(stmt, 0);
    if (passcode < static_cast<sqlite3_int64>(platform::kSetupPasscodeMinValue) ||
        passcode > static_cast<sqlite3_int64>(platform::kSetupPasscodeMaxValue))
    {
        return MakeStatus(StateStoreErrorCode::kCorruptData, "stored setup PIN is outside the Matter passcode range");
    }
    out = static_cast<uint32_t>(passcode);
    return {};
}

StateStoreStatus StateStore::BeginTransaction()
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (sqlite3_get_autocommit(mDb) == 0)
    {
        return MakeStatus(StateStoreErrorCode::kTransactionError, "a transaction is already active");
    }
    return ExecSql(mDb, "BEGIN IMMEDIATE");
}

StateStoreStatus StateStore::CommitTransaction()
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (sqlite3_get_autocommit(mDb) != 0)
    {
        return MakeStatus(StateStoreErrorCode::kTransactionError, "no active transaction to commit");
    }
    return ExecSql(mDb, "COMMIT");
}

StateStoreStatus StateStore::RollbackTransaction()
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    if (sqlite3_get_autocommit(mDb) != 0)
    {
        return MakeStatus(StateStoreErrorCode::kTransactionError, "no active transaction to roll back");
    }
    return ExecSql(mDb, "ROLLBACK");
}

bool StateStore::InTransaction() const
{
    return mDb != nullptr && sqlite3_get_autocommit(mDb) == 0;
}

StateStoreStatus StateStore::ResetForFactoryReset()
{
    if (mDb == nullptr)
    {
        return NotOpenStatus();
    }
    return RunInTransaction(mDb, [&] {
        StateStoreStatus status = ExecSql(mDb, "DELETE FROM t_entity");
        if (status.ok())
        {
            status = ExecSql(mDb, "DELETE FROM t_endpoint_publication");
        }
        return status;
    });
}

} // namespace dxh::host
