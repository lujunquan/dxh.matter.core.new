/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the domain SQLite StateStore (entity records and
 * durable endpoint publications). Uses real temporary SQLite files.
 *
 * Manual build & run (macOS; Homebrew sqlite3 is not in the default path):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -Isrc \
 *       tests/test_state_store.cpp src/model/EntityTypes.cpp src/model/UnitConversions.cpp src/model/ProfileValidation.cpp \
 *       src/host/StateStore.cpp src/duwi/JsonValue.cpp src/host/EntityCatalog.cpp src/bridge/EndpointIdAllocator.cpp \
 *       -I/opt/homebrew/opt/sqlite/include -L/opt/homebrew/opt/sqlite/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/sqlite/lib -lsqlite3 \
 *       -o out/tests/test_state_store
 *   ./out/tests/test_state_store
 *
 * Manual build & run (Linux, sudo apt-get install libsqlite3-dev):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -Isrc \
 *       tests/test_state_store.cpp src/model/EntityTypes.cpp src/model/UnitConversions.cpp src/model/ProfileValidation.cpp \
 *       src/host/StateStore.cpp src/duwi/JsonValue.cpp src/host/EntityCatalog.cpp src/bridge/EndpointIdAllocator.cpp \
 *       -lsqlite3 -o out/tests/test_state_store
 *   ./out/tests/test_state_store
 *
 * On macOS without Homebrew sqlite the SDK sqlite3.h and -lsqlite3 work too
 * (omit the -I/-L/-rpath flags).
 */

#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "bridge/EndpointIdAllocator.h"
#include "host/EntityCatalog.h"
#include "host/StateStore.h"
#include "model/EntityTypes.h"
#include "TestSupport.h"

namespace {



void CheckStatus(const dxh::host::StateStoreStatus & status, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!status.ok())
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s (code=%s, sqlite=%d, detail=%s)\n", file, line, expression,
                     dxh::host::StateStoreErrorName(status.code), status.sqliteCode, status.detail.c_str());
    }
}

void CheckError(const dxh::host::StateStoreStatus & status, dxh::host::StateStoreErrorCode expected, const char * expression,
                const char * file, int line)
{
    ++gChecks;
    if (status.code != expected)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s (expected=%s, got=%s, sqlite=%d, detail=%s)\n", file, line, expression,
                     dxh::host::StateStoreErrorName(expected), dxh::host::StateStoreErrorName(status.code), status.sqliteCode,
                     status.detail.c_str());
    }
}

#define CHECK_OK(expr) CheckStatus((expr), #expr, __FILE__, __LINE__)
#define CHECK_ERROR(expr, expected) CheckError((expr), (expected), #expr, __FILE__, __LINE__)

using dxh::host::StateStore;
using dxh::host::StateStoreErrorCode;
using dxh::host::StateStoreStatus;
using dxh::host::StoredEndpointPublication;
using dxh::model::EntityKind;
using dxh::model::EntityRecord;
using dxh::model::EntityState;
using dxh::model::OnlineState;
using dxh::model::ProfileId;
using dxh::model::StableUid;

struct TempFile
{
    std::string path;

    TempFile()
    {
        std::string pattern = "/tmp/dxh-state-store-XXXXXX";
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

struct RawDatabase
{
    sqlite3 * db = nullptr;
    int lastRc   = SQLITE_OK;
    std::string lastError;

    explicit RawDatabase(const std::string & path)
    {
        lastRc = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
        if (lastRc != SQLITE_OK && db != nullptr)
        {
            lastError = sqlite3_errmsg(db);
        }
    }
    ~RawDatabase()
    {
        if (db != nullptr)
        {
            sqlite3_close(db);
        }
    }
    RawDatabase(const RawDatabase &)             = delete;
    RawDatabase & operator=(const RawDatabase &) = delete;

    int Exec(const std::string & sql)
    {
        char * message = nullptr;
        lastRc         = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message);
        if (message != nullptr)
        {
            lastError = message;
            sqlite3_free(message);
        }
        else
        {
            lastError = lastRc == SQLITE_OK ? "" : sqlite3_errmsg(db);
        }
        return lastRc;
    }

    long long Scalar(const std::string & sql)
    {
        sqlite3_stmt * stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        {
            return -1;
        }
        long long value = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW)
        {
            value = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
        return value;
    }

    std::string Text(const std::string & sql)
    {
        sqlite3_stmt * stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        {
            return {};
        }
        std::string value;
        if (sqlite3_step(stmt) == SQLITE_ROW)
        {
            const unsigned char * text = sqlite3_column_text(stmt, 0);
            if (text != nullptr)
            {
                value.assign(reinterpret_cast<const char *>(text), static_cast<size_t>(sqlite3_column_bytes(stmt, 0)));
            }
        }
        sqlite3_finalize(stmt);
        return value;
    }
};

StableUid Uid(uint8_t number)
{
    StableUid uid{};
    uid[15] = number;
    return uid;
}

/// Converts a UID to a SQLite blob literal, e.g. X'0000...01'.
std::string HexBlobLiteral(const StableUid & uid)
{
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string text      = "X'";
    for (uint8_t byte : uid)
    {
        text.push_back(kHex[byte >> 4]);
        text.push_back(kHex[byte & 0x0F]);
    }
    text.push_back('\'');
    return text;
}

EntityRecord MakeMinimalRecord(uint8_t number)
{
    EntityRecord record;
    record.stableUid                  = Uid(number);
    record.kind                       = EntityKind::kDevice;
    record.sourceKey.kind             = EntityKind::kDevice;
    record.sourceKey.houseNo          = "house-1";
    record.sourceKey.terminalSequence = "terminal-1";
    record.sourceKey.routeNum         = 1;
    record.sourceKey.objectNo         = "object-" + std::to_string(number);
    record.name                       = "Minimal " + std::to_string(number);
    record.profile                    = ProfileId::kOnOffLight;
    return record;
}

EntityRecord MakeFullRecord(uint8_t number)
{
    EntityRecord record                  = MakeMinimalRecord(number);
    record.hostEpoch                     = "epoch-session-one";
    record.revision                      = 77;
    record.kind                          = EntityKind::kDevice;
    record.sourceKey.kind                = EntityKind::kDevice;
    record.sourceKey.houseNo             = "house-alpha";
    record.sourceKey.terminalSequence    = "terminal-7";
    record.sourceKey.routeNum            = 0x12345678u;
    record.sourceKey.objectNo            = "device-" + std::to_string(number);
    record.present                       = true;
    record.name                          = "Kitchen Multi Sensor " + std::to_string(number);
    record.profile                       = ProfileId::kMultiParameterSensor;
    record.profileRevision               = 9;
    record.online                        = OnlineState::kOnline;
    record.availability                  = dxh::model::Availability::kFresh;
    record.state.onOff                   = true;
    record.state.brightnessPercent       = 63;
    record.state.colorTemperatureKelvin  = 2700;
    record.state.color                   = dxh::model::HsvColor{ 359, 100 };
    record.state.liftPercent             = 40;
    record.state.targetLiftPercent       = 65;
    record.state.tiltDegrees             = -35;
    record.state.targetTiltDegrees       = 12;
    record.state.windowMotion            = dxh::model::WindowMotion::kStopped;
    record.state.temperatureCentiC       = -1234;
    record.state.targetTemperatureCentiC = 2150;
    record.state.humidityBasisPoints     = 4567;
    record.state.illuminanceLux          = 123.5;
    record.state.co2Ppm                  = 456.75;
    record.state.tvocUgM3                = 0.25;
    record.state.pm25UgM3                = 7.5;
    record.state.pm10UgM3                = 11.125;
    record.state.iaqValue                = 1.5;
    record.state.airQuality              = dxh::model::AirQualityLevel::kGood;
    record.state.occupied                = true;
    record.state.motionDetected          = false;
    record.state.hvacMode                = dxh::model::HvacMode::kAuto;
    record.state.ventilationMode         = dxh::model::VentilationMode::kAuto;
    record.sourceTypeNo                  = "5-001";
    record.sourceSubTypeNo               = "sub-2";
    record.model                         = "DUWI-Multi-9000";
    record.firmware                      = "1.2.3-test";
    return record;
}

EntityState MakeZeroValuedState()
{
    EntityState state;
    state.onOff                   = false;
    state.brightnessPercent       = 0;
    state.colorTemperatureKelvin  = 0;
    state.color                   = dxh::model::HsvColor{ 0, 0 };
    state.liftPercent             = 0;
    state.targetLiftPercent       = 0;
    state.tiltDegrees             = 0;
    state.targetTiltDegrees       = 0;
    state.windowMotion            = dxh::model::WindowMotion::kClosing;
    state.temperatureCentiC       = 0;
    state.targetTemperatureCentiC = 0;
    state.humidityBasisPoints     = 0;
    state.illuminanceLux          = 0.0;
    state.co2Ppm                  = 0.0;
    state.tvocUgM3                = 0.0;
    state.pm25UgM3                = 0.0;
    state.pm10UgM3                = 0.0;
    state.iaqValue                = 0.0;
    state.airQuality              = dxh::model::AirQualityLevel::kUnknown;
    state.occupied                = false;
    state.motionDetected          = false;
    state.hvacMode                = dxh::model::HvacMode::kOff;
    state.ventilationMode         = dxh::model::VentilationMode::kManual;
    return state;
}

bool HasAllStateFields(const EntityState & state)
{
    return state.onOff.has_value() && state.brightnessPercent.has_value() && state.colorTemperatureKelvin.has_value() &&
        state.color.has_value() && state.liftPercent.has_value() && state.targetLiftPercent.has_value() &&
        state.tiltDegrees.has_value() && state.targetTiltDegrees.has_value() && state.windowMotion.has_value() &&
        state.temperatureCentiC.has_value() && state.targetTemperatureCentiC.has_value() && state.humidityBasisPoints.has_value() &&
        state.illuminanceLux.has_value() && state.co2Ppm.has_value() && state.tvocUgM3.has_value() && state.pm25UgM3.has_value() &&
        state.pm10UgM3.has_value() && state.iaqValue.has_value() && state.airQuality.has_value() && state.occupied.has_value() &&
        state.motionDetected.has_value() && state.hvacMode.has_value() && state.ventilationMode.has_value();
}

bool SameRecord(const EntityRecord & left, const EntityRecord & right)
{
    return left.hostEpoch == right.hostEpoch && left.revision == right.revision && left.stableUid == right.stableUid &&
        left.kind == right.kind && left.sourceKey == right.sourceKey && left.present == right.present && left.name == right.name &&
        left.profile == right.profile && left.profileRevision == right.profileRevision && left.online == right.online &&
        left.availability == right.availability && left.state == right.state && left.sourceTypeNo == right.sourceTypeNo &&
        left.sourceSubTypeNo == right.sourceSubTypeNo && left.model == right.model && left.firmware == right.firmware;
}

/// What StateStore::Load* must return: the record without its session fields.
EntityRecord WithoutSessionFields(EntityRecord record)
{
    record.hostEpoch.clear();
    record.revision = 0;
    return record;
}

StoredEndpointPublication MakePublication(uint8_t number, uint16_t endpointId, bool active)
{
    StoredEndpointPublication publication;
    publication.stableUid            = Uid(number);
    publication.endpointId           = endpointId;
    publication.uniqueId             = dxh::model::ToUniqueId(publication.stableUid);
    publication.profile              = ProfileId::kOnOffLight;
    publication.profileRevision      = 3;
    publication.configurationVersion = 5;
    publication.active               = active;
    return publication;
}

bool SamePublication(const StoredEndpointPublication & left, const StoredEndpointPublication & right)
{
    return left.stableUid == right.stableUid && left.endpointId == right.endpointId && left.uniqueId == right.uniqueId &&
        left.profile == right.profile && left.profileRevision == right.profileRevision &&
        left.configurationVersion == right.configurationVersion && left.active == right.active;
}

// --- tests -------------------------------------------------------------------

void TestEmptyDatabaseMigrationAndPragmas()
{
    TempFile file;
    StateStore store;
    CHECK(!store.IsOpen());
    CHECK(store.SchemaVersion() == 0);

    CHECK_OK(store.Open(file.path));
    CHECK(store.IsOpen());
    CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);

    bool walEnabled         = false;
    bool foreignKeysEnabled = false;
    CHECK_OK(store.ReadConnectionSettings(walEnabled, foreignKeysEnabled));
    CHECK(walEnabled);
    CHECK(foreignKeysEnabled);

    std::vector<EntityRecord> entities;
    CHECK_OK(store.LoadEntities(entities));
    CHECK(entities.empty());
    std::vector<StoredEndpointPublication> publications;
    CHECK_OK(store.LoadEndpointPublications(publications));
    CHECK(publications.empty());
    uint64_t count = 999;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 0);

    CHECK_ERROR(store.Open(file.path), StateStoreErrorCode::kAlreadyOpen);

    CHECK_OK(store.Close());
    CHECK(!store.IsOpen());
    CHECK(store.SchemaVersion() == 0);
    CHECK_OK(store.Close()); // idempotent
    CHECK(store.SchemaVersion() == 0);

    // Re-open a migrated database: no duplicate migration row, same version.
    CHECK_OK(store.Open(file.path));
    CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
    CHECK(store.SchemaVersion() == 4);
    CHECK_OK(store.Close());

    RawDatabase raw(file.path);
    CHECK(raw.db != nullptr);
    CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration") == 4);
    CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 1 AND name = 'initial'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 2 AND name = 'binding_and_routing_meta'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 3 AND name = 'setup_pin'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 4 AND name = 'table_name_prefix'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                     "('t_schema_migration', 't_entity', 't_endpoint_publication', "
                     "'t_binding', 't_setup_pin')") == 5);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                     "('schema_migration', 'entity', 'endpoint_publication', 'binding', 'setup_pin')") == 0);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'index' AND name IN "
                     "('t_entity_source_key_unique', 't_endpoint_publication_endpoint_id_unique', "
                     "'t_endpoint_publication_unique_id_unique')") == 3);
    // EntityState is one JSON value column, not a wide set of state columns.
    CHECK(raw.Scalar("SELECT count(*) FROM pragma_table_info('t_entity') WHERE name = 'state_json'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM pragma_table_info('t_entity') WHERE name = 'state_version'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM pragma_table_info('t_entity') WHERE name IN "
                     "('on_off', 'brightness_percent', 'color_temperature_kelvin', "
                     "'color_hue_degrees', 'color_saturation_percent', 'lift_percent', "
                     "'target_lift_percent', 'tilt_degrees', 'target_tilt_degrees', "
                     "'window_motion', 'temperature_centi_c', 'target_temperature_centi_c', "
                     "'humidity_basis_points', 'illuminance_lux', 'co2_ppm', 'tvoc_ug_m3', "
                     "'pm25_ug_m3', 'pm10_ug_m3', 'iaq_value', 'air_quality', 'occupied', "
                     "'motion_detected', 'hvac_mode', 'ventilation_mode')") == 0);
    // WAL is a persistent database property.
    CHECK(raw.Scalar("SELECT count(*) FROM pragma_journal_mode WHERE journal_mode = 'wal'") == 1);
}

void TestEntityRoundTripAllFields()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    EntityRecord record = MakeFullRecord(1);
    CHECK_OK(store.SaveEntity(record));

    std::optional<EntityRecord> loaded;
    CHECK_OK(store.LoadEntity(record.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(SameRecord(WithoutSessionFields(record), *loaded));
        // Session fields are not durable: the fresh session re-assigns them.
        CHECK(loaded->hostEpoch.empty());
        CHECK(loaded->revision == 0);
        CHECK(HasAllStateFields(loaded->state));
    }

    {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        CHECK(raw.Scalar("SELECT state_version FROM t_entity WHERE stable_uid = " + HexBlobLiteral(record.stableUid)) == 1);
        const std::string stateJson =
            raw.Text("SELECT state_json FROM t_entity WHERE stable_uid = " + HexBlobLiteral(record.stableUid));
        CHECK(!stateJson.empty());
        CHECK(stateJson.front() == '{');
        CHECK(stateJson.back() == '}');
        CHECK(stateJson.find("\"on_off\":true") != std::string::npos);
        CHECK(stateJson.find("\"color_hue_degrees\":359") != std::string::npos);
        CHECK(stateJson.find("\"color_saturation_percent\":100") != std::string::npos);
        CHECK(stateJson.find("\"illuminance_lux\":123.5") != std::string::npos);
    }

    uint64_t count = 0;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);

    // record.kind and sourceKey.kind are separate EntityRecord fields.
    EntityRecord splitKinds   = MakeMinimalRecord(2);
    splitKinds.kind           = EntityKind::kGroup;
    splitKinds.sourceKey.kind = EntityKind::kDevice;
    CHECK_OK(store.SaveEntity(splitKinds));
    CHECK_OK(store.LoadEntity(splitKinds.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(loaded->kind == EntityKind::kGroup);
        CHECK(loaded->sourceKey.kind == EntityKind::kDevice);
        CHECK(SameRecord(WithoutSessionFields(splitKinds), *loaded));
    }
}

void TestEntityOptionalAbsenceAndZeroValues()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    // An absent optional stays absent: it must not turn into 0/false.
    EntityRecord minimal = MakeMinimalRecord(3);
    minimal.hostEpoch    = "session-77";
    minimal.revision     = 3;
    CHECK_OK(store.SaveEntity(minimal));
    std::optional<EntityRecord> loaded;
    CHECK_OK(store.LoadEntity(minimal.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(SameRecord(WithoutSessionFields(minimal), *loaded));
        CHECK(loaded->state == EntityState{});
        CHECK(!loaded->state.onOff.has_value());
        CHECK(!loaded->state.brightnessPercent.has_value());
        CHECK(!loaded->state.temperatureCentiC.has_value());
        CHECK(!loaded->state.illuminanceLux.has_value());
        CHECK(!loaded->state.hvacMode.has_value());
    }
    {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        CHECK(raw.Text("SELECT state_json FROM t_entity WHERE stable_uid = " + HexBlobLiteral(minimal.stableUid)) == "{}");
    }

    // A present-but-zero value stays present (NULL and 0 are different).
    EntityRecord zeroValued = MakeMinimalRecord(4);
    zeroValued.state        = MakeZeroValuedState();
    CHECK_OK(store.SaveEntity(zeroValued));
    CHECK_OK(store.LoadEntity(zeroValued.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(HasAllStateFields(loaded->state));
        CHECK(loaded->state == zeroValued.state);
        CHECK(loaded->state.onOff.has_value() && !*loaded->state.onOff);
        CHECK(loaded->state.brightnessPercent.has_value() && *loaded->state.brightnessPercent == 0);
        CHECK(loaded->state.color.has_value());
        if (loaded->state.color.has_value())
        {
            CHECK(loaded->state.color->hueDegrees == 0);
            CHECK(loaded->state.color->saturationPercent == 0);
        }
        CHECK(loaded->state.temperatureCentiC.has_value() && *loaded->state.temperatureCentiC == 0);
        CHECK(loaded->state.illuminanceLux.has_value() && *loaded->state.illuminanceLux == 0.0);
        CHECK(loaded->state.airQuality.has_value() && *loaded->state.airQuality == dxh::model::AirQualityLevel::kUnknown);
    }

    // present=false tombstones round-trip with their full contents too.
    EntityRecord tombstone = MakeFullRecord(5);
    tombstone.present      = false;
    tombstone.name         = "Removed lamp";
    tombstone.online       = OnlineState::kOffline;
    CHECK_OK(store.SaveEntity(tombstone));
    CHECK_OK(store.LoadEntity(tombstone.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(!loaded->present);
        CHECK(SameRecord(WithoutSessionFields(tombstone), *loaded));
    }

    // A group record round-trips kind and sourceKey as well.
    EntityRecord group   = MakeMinimalRecord(6);
    group.kind           = EntityKind::kGroup;
    group.sourceKey.kind = EntityKind::kGroup;
    group.sourceKey.terminalSequence.clear();
    group.sourceKey.routeNum = 0;
    group.profile            = ProfileId::kOnOffGroup;
    CHECK_OK(store.SaveEntity(group));
    CHECK_OK(store.LoadEntity(group.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(SameRecord(WithoutSessionFields(group), *loaded));
    }
}

void TestUpsertOverwriteAndSourceKeyConstraint()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    EntityRecord first = MakeFullRecord(7);
    CHECK_OK(store.SaveEntity(first));

    EntityRecord replacement                  = MakeMinimalRecord(7);
    replacement.name                          = "Replaced name";
    replacement.profile                       = ProfileId::kThermostat;
    replacement.profileRevision               = 42;
    replacement.online                        = OnlineState::kOffline;
    replacement.availability                  = dxh::model::Availability::kStale;
    replacement.present                       = true;
    replacement.sourceTypeNo                  = "7-777";
    replacement.sourceSubTypeNo               = "sub-9";
    replacement.model                         = "MODEL-B";
    replacement.firmware                      = "fw-9.9";
    replacement.sourceKey.houseNo             = "house-beta";
    replacement.sourceKey.terminalSequence    = "terminal-99";
    replacement.sourceKey.routeNum            = 29;
    replacement.sourceKey.objectNo            = "object-77";
    replacement.state.hvacMode                = dxh::model::HvacMode::kHeat;
    replacement.state.temperatureCentiC       = -500;
    replacement.state.targetTemperatureCentiC = 2200;

    CHECK_OK(store.SaveEntity(replacement));
    std::optional<EntityRecord> loaded;
    CHECK_OK(store.LoadEntity(replacement.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(SameRecord(WithoutSessionFields(replacement), *loaded));
        // State fields that were present in the first version are now NULL,
        // not zero.
        CHECK(!loaded->state.onOff.has_value());
        CHECK(!loaded->state.brightnessPercent.has_value());
        CHECK(!loaded->state.color.has_value());
        CHECK(!loaded->state.colorTemperatureKelvin.has_value());
        CHECK(!loaded->state.illuminanceLux.has_value());
    }

    uint64_t count = 0;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1); // upsert did not add a second row

    // Re-saving the identical record is harmless.
    CHECK_OK(store.SaveEntity(replacement));
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);

    // Another stableUid cannot take an already used source key.
    EntityRecord conflicting = MakeMinimalRecord(8);
    conflicting.sourceKey    = replacement.sourceKey;
    CHECK_ERROR(store.SaveEntity(conflicting), StateStoreErrorCode::kConstraintViolation);
    std::optional<EntityRecord> missing;
    CHECK_ERROR(store.LoadEntity(conflicting.stableUid, missing), StateStoreErrorCode::kNotFound);
    CHECK(!missing.has_value());
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);
    CHECK_OK(store.LoadEntity(replacement.stableUid, loaded));
    CHECK(loaded.has_value() && SameRecord(WithoutSessionFields(replacement), *loaded));

    // Updating the source key of the same stableUid is allowed.
    replacement.sourceKey.objectNo = "object-78";
    CHECK_OK(store.SaveEntity(replacement));
    CHECK_OK(store.LoadEntity(replacement.stableUid, loaded));
    CHECK(loaded.has_value() && loaded->sourceKey.objectNo == "object-78");
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);
}

void TestSnapshotOrdering()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    const uint8_t numbers[] = { 9, 2, 7, 1, 5, 12, 3 };
    std::vector<EntityRecord> input;
    for (uint8_t number : numbers)
    {
        EntityRecord record = MakeMinimalRecord(number);
        record.state.onOff  = (number % 2) == 0;
        input.push_back(record);
    }
    input[2].present = false; // a tombstone stays in the snapshot

    for (const EntityRecord & record : input)
    {
        CHECK_OK(store.SaveEntity(record));
    }

    std::vector<EntityRecord> loaded;
    CHECK_OK(store.LoadEntities(loaded));
    CHECK(loaded.size() == input.size());

    std::vector<EntityRecord> expected = input;
    std::sort(expected.begin(), expected.end(),
              [](const EntityRecord & left, const EntityRecord & right) { return left.stableUid < right.stableUid; });

    bool sameOrder = loaded.size() == expected.size();
    for (size_t i = 0; sameOrder && i < loaded.size(); ++i)
    {
        sameOrder = SameRecord(WithoutSessionFields(expected[i]), loaded[i]);
    }
    CHECK(sameOrder);
    if (loaded.size() == input.size())
    {
        CHECK(loaded.front().stableUid == Uid(1));
        CHECK(loaded.back().stableUid == Uid(12));
    }

    // One tombstoned record is among the loaded rows.
    int tombstones = 0;
    for (const EntityRecord & record : loaded)
    {
        if (!record.present)
        {
            ++tombstones;
        }
    }
    CHECK(tombstones == 1);

    // Loading into a non-empty vector replaces it, and the order is stable
    // across repeated calls.
    CHECK_OK(store.LoadEntities(loaded));
    std::vector<EntityRecord> again;
    CHECK_OK(store.LoadEntities(again));
    CHECK(again.size() == loaded.size());
    bool repeatable = again.size() == loaded.size();
    for (size_t i = 0; repeatable && i < again.size(); ++i)
    {
        repeatable = SameRecord(again[i], loaded[i]);
    }
    CHECK(repeatable);
}

void TestEndpointPublicationUniquenessAndRecovery()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    StoredEndpointPublication first   = MakePublication(11, 3, true);
    first.profile                     = ProfileId::kThermostat;
    first.profileRevision             = 4;
    first.configurationVersion        = 7;
    StoredEndpointPublication second  = MakePublication(12, 4, true);
    StoredEndpointPublication retired = MakePublication(13, 5, false);

    CHECK_OK(store.SaveEndpointPublications(std::vector<StoredEndpointPublication>{ first, second, retired }));

    std::vector<StoredEndpointPublication> loaded;
    CHECK_OK(store.LoadEndpointPublications(loaded));
    CHECK(loaded.size() == 3);
    if (loaded.size() == 3)
    {
        CHECK(SamePublication(first, loaded[0]));
        CHECK(SamePublication(second, loaded[1]));
        CHECK(SamePublication(retired, loaded[2]));
        CHECK(loaded[0].endpointId == 3);
        CHECK(loaded[1].endpointId == 4);
        CHECK(loaded[2].endpointId == 5);
        CHECK(!loaded[2].active);
    }

    std::optional<StoredEndpointPublication> one;
    CHECK_OK(store.LoadEndpointPublication(first.stableUid, one));
    CHECK(one.has_value());
    if (one.has_value())
    {
        CHECK(SamePublication(first, *one));
        CHECK(one->uniqueId == dxh::model::ToUniqueId(first.stableUid));
        CHECK(one->uniqueId.size() == 32);
    }

    // Same endpointId for another stableUid: database unique constraint.
    StoredEndpointPublication conflictingId = MakePublication(14, 3, true);
    CHECK_ERROR(store.SaveEndpointPublication(conflictingId), StateStoreErrorCode::kConstraintViolation);
    std::optional<StoredEndpointPublication> absentRow;
    CHECK_ERROR(store.LoadEndpointPublication(conflictingId.stableUid, absentRow), StateStoreErrorCode::kNotFound);
    CHECK(!absentRow.has_value());

    // endpointId is immutable for an existing stableUid.
    StoredEndpointPublication moved = first;
    moved.endpointId                = 9;
    CHECK_ERROR(store.SaveEndpointPublication(moved), StateStoreErrorCode::kInvalidArgument);
    CHECK_OK(store.LoadEndpointPublication(first.stableUid, one));
    CHECK(one.has_value() && one->endpointId == 3);

    // The non-key publication metadata may change in place.
    StoredEndpointPublication updated = first;
    updated.profile                   = ProfileId::kColorLight;
    updated.profileRevision           = 5;
    updated.configurationVersion      = 8;
    updated.active                    = false;
    CHECK_OK(store.SaveEndpointPublication(updated));
    CHECK_OK(store.LoadEndpointPublication(first.stableUid, one));
    CHECK(one.has_value() && SamePublication(updated, *one));

    // Re-activation (same UID) keeps the persistent endpointId.
    CHECK_OK(store.SetEndpointPublicationActive(first.stableUid, true));
    CHECK_OK(store.LoadEndpointPublication(first.stableUid, one));
    CHECK(one.has_value() && one->active && one->endpointId == 3);
    CHECK_ERROR(store.SetEndpointPublicationActive(Uid(99), true), StateStoreErrorCode::kNotFound);

    // A conflicting batch is all-or-nothing: nothing of it is persisted.
    StoredEndpointPublication batchA = MakePublication(15, 6, true);
    StoredEndpointPublication batchB = MakePublication(16, 6, true);
    CHECK_ERROR(store.SaveEndpointPublications(std::vector<StoredEndpointPublication>{ batchA, batchB }),
                StateStoreErrorCode::kConstraintViolation);
    CHECK_ERROR(store.LoadEndpointPublication(batchA.stableUid, absentRow), StateStoreErrorCode::kNotFound);
    CHECK_ERROR(store.LoadEndpointPublication(batchB.stableUid, absentRow), StateStoreErrorCode::kNotFound);

    StoredEndpointPublication fresh = MakePublication(17, 6, true);
    StoredEndpointPublication clash = MakePublication(18, 3, true);
    CHECK_ERROR(store.SaveEndpointPublications(std::vector<StoredEndpointPublication>{ fresh, clash }),
                StateStoreErrorCode::kConstraintViolation);
    CHECK_ERROR(store.LoadEndpointPublication(fresh.stableUid, absentRow), StateStoreErrorCode::kNotFound);

    CHECK_OK(store.LoadEndpointPublications(loaded));
    CHECK(loaded.size() == 3);

    // The guarantee is a real SQLite UNIQUE constraint, not just C++ checks:
    // a raw INSERT with a duplicate endpoint_id is rejected by SQLite.
    {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        const std::string sql = "INSERT INTO t_endpoint_publication (stable_uid, endpoint_id, unique_id, "
                                "profile_id, profile_revision, configuration_version, active) VALUES (" +
            HexBlobLiteral(Uid(21)) + ", 4, '" + dxh::model::ToUniqueId(Uid(21)) + "', 1, 1, 1, 1)";
        const int rc = raw.Exec(sql);
        CHECK((rc & 0xFF) == SQLITE_CONSTRAINT);
    }

    // Loaded publications carry everything EndpointIdAllocator::Restore needs.
    CHECK_OK(store.LoadEndpointPublications(loaded));
    dxh::bridge::EndpointIdAllocator allocator;
    for (const StoredEndpointPublication & publication : loaded)
    {
        CHECK(allocator.Restore(publication.stableUid, publication.endpointId, publication.active) ==
              dxh::bridge::EndpointIdAllocator::RestoreResult::kOk);
    }
    const auto lookupFirst = allocator.Lookup(first.stableUid);
    CHECK(lookupFirst.has_value() && *lookupFirst == 3);
    CHECK(allocator.IsActive(first.stableUid));
    CHECK(allocator.IsActive(second.stableUid));
    CHECK(!allocator.IsActive(retired.stableUid));
    CHECK(allocator.ActiveCount() == 2);

    const dxh::bridge::EndpointIdAllocator::AcquireResult next = allocator.Acquire(Uid(30));
    CHECK(next.error == dxh::bridge::EndpointIdAllocator::Error::kNone);
    CHECK(next.endpointId == 6); // monotonically after the highest restored id
    CHECK(next.isNew);

    // A retired uid comes back to its own id, never to a neighbour's.
    const dxh::bridge::EndpointIdAllocator::AcquireResult reacquired = allocator.Acquire(retired.stableUid);
    CHECK(reacquired.error == dxh::bridge::EndpointIdAllocator::Error::kNone);
    CHECK(reacquired.endpointId == 5);
    CHECK(!reacquired.isNew);

    dxh::bridge::EndpointIdAllocator allocatorAfterReset;
    allocatorAfterReset.ResetForFactoryReset();
    CHECK(allocatorAfterReset.Lookup(first.stableUid) == std::nullopt);
}

void TestExplicitTransactionsAndRollback()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    CHECK(!store.InTransaction());
    CHECK_ERROR(store.CommitTransaction(), StateStoreErrorCode::kTransactionError);
    CHECK_ERROR(store.RollbackTransaction(), StateStoreErrorCode::kTransactionError);

    EntityRecord a = MakeMinimalRecord(40);
    CHECK_OK(store.BeginTransaction());
    CHECK(store.InTransaction());
    CHECK_ERROR(store.BeginTransaction(), StateStoreErrorCode::kTransactionError);
    CHECK_OK(store.SaveEntity(a));

    // Same connection sees the uncommitted row until the rollback.
    std::optional<EntityRecord> loaded;
    CHECK_OK(store.LoadEntity(a.stableUid, loaded));
    CHECK(loaded.has_value());

    CHECK_OK(store.RollbackTransaction());
    CHECK(!store.InTransaction());
    CHECK_ERROR(store.LoadEntity(a.stableUid, loaded), StateStoreErrorCode::kNotFound);
    CHECK(!loaded.has_value());
    CHECK_ERROR(store.CommitTransaction(), StateStoreErrorCode::kTransactionError);

    // Commit really makes the row durable.
    CHECK_OK(store.BeginTransaction());
    CHECK_OK(store.SaveEntity(a));
    CHECK_OK(store.CommitTransaction());
    CHECK(!store.InTransaction());
    CHECK_OK(store.LoadEntity(a.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(SameRecord(WithoutSessionFields(a), *loaded));
    }

    uint64_t count = 0;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);

    // A SaveEntities batch owns a transaction when none is active and rolls
    // everything back when one record violates the source-key constraint.
    EntityRecord b         = MakeMinimalRecord(41);
    EntityRecord bConflict = MakeMinimalRecord(42);
    bConflict.sourceKey    = b.sourceKey;
    CHECK_ERROR(store.SaveEntities(std::vector<EntityRecord>{ b, bConflict }), StateStoreErrorCode::kConstraintViolation);
    CHECK_ERROR(store.LoadEntity(b.stableUid, loaded), StateStoreErrorCode::kNotFound);
    CHECK_ERROR(store.LoadEntity(bConflict.stableUid, loaded), StateStoreErrorCode::kNotFound);
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);

    // Validation happens before any row is written.
    EntityRecord valid   = MakeMinimalRecord(43);
    EntityRecord invalid = MakeMinimalRecord(44);
    invalid.stableUid    = StableUid{};
    CHECK_ERROR(store.SaveEntities(std::vector<EntityRecord>{ valid, invalid }), StateStoreErrorCode::kInvalidArgument);
    CHECK_ERROR(store.LoadEntity(valid.stableUid, loaded), StateStoreErrorCode::kNotFound);

    // Inside a caller-owned transaction a failed SaveEntity does not commit
    // or roll back by itself: the earlier row is pending until rollback.
    EntityRecord c            = MakeMinimalRecord(45);
    EntityRecord duplicateOfA = MakeMinimalRecord(46);
    duplicateOfA.sourceKey    = a.sourceKey;
    CHECK_OK(store.BeginTransaction());
    CHECK_OK(store.SaveEntity(c));
    CHECK_ERROR(store.SaveEntity(duplicateOfA), StateStoreErrorCode::kConstraintViolation);
    CHECK(store.InTransaction());
    CHECK_OK(store.LoadEntity(c.stableUid, loaded));
    CHECK(loaded.has_value());
    CHECK_OK(store.RollbackTransaction());
    CHECK_ERROR(store.LoadEntity(c.stableUid, loaded), StateStoreErrorCode::kNotFound);
    CHECK(store.InTransaction() == false);

    // SaveEntities joins a caller transaction without committing it.
    EntityRecord d = MakeMinimalRecord(47);
    EntityRecord e = MakeMinimalRecord(48);
    CHECK_OK(store.BeginTransaction());
    CHECK_OK(store.SaveEntities(std::vector<EntityRecord>{ d, e }));
    CHECK(store.InTransaction());
    CHECK_OK(store.CommitTransaction());
    CHECK_OK(store.LoadEntity(d.stableUid, loaded));
    CHECK(loaded.has_value());
    CHECK_OK(store.LoadEntity(e.stableUid, loaded));
    CHECK(loaded.has_value());
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 3); // a, d, e
}

void TestReopenPersistence()
{
    TempFile file;
    EntityRecord record                   = MakeFullRecord(50);
    StoredEndpointPublication publication = MakePublication(50, 3, true);

    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK_OK(store.SaveEntity(record));
        CHECK_OK(store.SaveEndpointPublication(publication));
        // Deliberately no Close(): the destructor must close cleanly and the
        // committed WAL data must survive.
    }

    StateStore reopened;
    CHECK_OK(reopened.Open(file.path));
    CHECK(reopened.IsOpen());
    CHECK(reopened.SchemaVersion() == StateStore::kSchemaVersion);

    bool walEnabled         = false;
    bool foreignKeysEnabled = false;
    CHECK_OK(reopened.ReadConnectionSettings(walEnabled, foreignKeysEnabled));
    CHECK(walEnabled);
    CHECK(foreignKeysEnabled);

    std::optional<EntityRecord> loadedEntity;
    CHECK_OK(reopened.LoadEntity(record.stableUid, loadedEntity));
    CHECK(loadedEntity.has_value());
    if (loadedEntity.has_value())
    {
        CHECK(SameRecord(WithoutSessionFields(record), *loadedEntity));
        CHECK(loadedEntity->hostEpoch.empty());
        CHECK(loadedEntity->revision == 0);
    }

    std::optional<StoredEndpointPublication> loadedPublication;
    CHECK_OK(reopened.LoadEndpointPublication(publication.stableUid, loadedPublication));
    CHECK(loadedPublication.has_value());
    if (loadedPublication.has_value())
    {
        CHECK(SamePublication(publication, *loadedPublication));
    }

    // Saving the same record under a new session epoch stores the business
    // fields again but not the new epoch/revision.
    EntityRecord resaved   = record;
    resaved.hostEpoch      = "epoch-second-process";
    resaved.revision       = 1;
    resaved.name           = "Renamed after reopen";
    resaved.state.occupied = std::nullopt;
    CHECK_OK(reopened.SaveEntity(resaved));
    CHECK_OK(reopened.LoadEntity(record.stableUid, loadedEntity));
    CHECK(loadedEntity.has_value());
    if (loadedEntity.has_value())
    {
        CHECK(loadedEntity->hostEpoch.empty());
        CHECK(loadedEntity->revision == 0);
        CHECK(loadedEntity->name == "Renamed after reopen");
        CHECK(!loadedEntity->state.occupied.has_value());
        CHECK(SameRecord(WithoutSessionFields(resaved), *loadedEntity));
    }

    CHECK_OK(reopened.Close());
    CHECK(!reopened.IsOpen());
}

void TestSchemaErrorsAndCorruption()
{
    {
        // Not a SQLite file at all.
        TempFile file;
        std::FILE * rawFile = std::fopen(file.path.c_str(), "wb");
        CHECK(rawFile != nullptr);
        if (rawFile != nullptr)
        {
            std::fputs("this is definitely not a sqlite database file", rawFile);
            std::fclose(rawFile);
        }
        StateStore store;
        CHECK_ERROR(store.Open(file.path), StateStoreErrorCode::kSchemaError);
        CHECK(!store.IsOpen());
    }

    {
        // A non-empty database that is not ours must not be overwritten.
        TempFile file;
        {
            RawDatabase raw(file.path);
            CHECK(raw.Exec("CREATE TABLE t_entity (x INTEGER)") == SQLITE_OK);
        }
        StateStore store;
        CHECK_ERROR(store.Open(file.path), StateStoreErrorCode::kSchemaError);
        CHECK(!store.IsOpen());
    }

    {
        // A newer schema version is refused.
        TempFile file;
        {
            StateStore store;
            CHECK_OK(store.Open(file.path));
            CHECK_OK(store.Close());
        }
        {
            RawDatabase raw(file.path);
            CHECK(raw.Exec("UPDATE t_schema_migration SET version = 5 WHERE version = 4") == SQLITE_OK);
        }
        StateStore store;
        CHECK_ERROR(store.Open(file.path), StateStoreErrorCode::kSchemaError);
        CHECK(!store.IsOpen());
    }

    {
        // A missing required table is detected as a schema error.
        TempFile file;
        {
            StateStore store;
            CHECK_OK(store.Open(file.path));
            CHECK_OK(store.Close());
        }
        {
            RawDatabase raw(file.path);
            CHECK(raw.Exec("DROP TABLE t_entity") == SQLITE_OK);
        }
        StateStore store;
        CHECK_ERROR(store.Open(file.path), StateStoreErrorCode::kSchemaError);
        CHECK(!store.IsOpen());
    }

    {
        // A missing unique index is detected too.
        TempFile file;
        {
            StateStore store;
            CHECK_OK(store.Open(file.path));
            CHECK_OK(store.Close());
        }
        {
            RawDatabase raw(file.path);
            CHECK(raw.Exec("DROP INDEX t_endpoint_publication_endpoint_id_unique") == SQLITE_OK);
        }
        StateStore store;
        CHECK_ERROR(store.Open(file.path), StateStoreErrorCode::kSchemaError);
        CHECK(!store.IsOpen());
    }

    {
        // A row whose enum value no longer validates is reported, not
        // silently returned (and not coerced to a valid value).
        TempFile file;
        {
            StateStore store;
            CHECK_OK(store.Open(file.path));
            CHECK_OK(store.SaveEntity(MakeMinimalRecord(60)));
            CHECK_OK(store.Close());
        }
        {
            RawDatabase raw(file.path);
            CHECK(raw.Exec("UPDATE t_entity SET online = 77") == SQLITE_OK);
        }
        StateStore store;
        CHECK_OK(store.Open(file.path));
        std::vector<EntityRecord> records;
        CHECK_ERROR(store.LoadEntities(records), StateStoreErrorCode::kCorruptData);
        std::optional<EntityRecord> one;
        CHECK_ERROR(store.LoadEntity(Uid(60), one), StateStoreErrorCode::kCorruptData);
        CHECK(!one.has_value());
    }
}

void TestStateJsonValidationAndCorruption()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    EntityRecord record            = MakeMinimalRecord(90);
    record.state.onOff             = false;
    record.state.brightnessPercent = 0;
    record.state.temperatureCentiC = -500;
    record.state.illuminanceLux    = 12.5;
    record.state.airQuality        = dxh::model::AirQualityLevel::kGood;
    CHECK_OK(store.SaveEntity(record));

    const std::string where = " WHERE stable_uid = " + HexBlobLiteral(record.stableUid);
    auto expectCorrupt      = [&](const std::string & stateJson, int stateVersion = 1) {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        CHECK(raw.Exec("UPDATE t_entity SET state_json = '" + stateJson + "', state_version = " + std::to_string(stateVersion) +
                            where) == SQLITE_OK);
        std::optional<EntityRecord> loaded;
        CHECK_ERROR(store.LoadEntity(record.stableUid, loaded), StateStoreErrorCode::kCorruptData);
        CHECK(!loaded.has_value());
    };

    expectCorrupt("not json");
    expectCorrupt("[]");
    expectCorrupt("{\"unknown\":1}");
    expectCorrupt("{\"on_off\":1}");
    expectCorrupt("{\"on_off\":null}");
    expectCorrupt("{\"brightness_percent\":-1}");
    expectCorrupt("{\"brightness_percent\":256}");
    expectCorrupt("{\"brightness_percent\":1.5}");
    expectCorrupt("{\"brightness_percent\":\"1\"}");
    expectCorrupt("{\"temperature_centi_c\":2147483648}");
    expectCorrupt("{\"window_motion\":3}");
    expectCorrupt("{\"air_quality\":6}");
    expectCorrupt("{\"hvac_mode\":5}");
    expectCorrupt("{\"ventilation_mode\":4}");
    expectCorrupt("{\"color_hue_degrees\":10}");
    expectCorrupt("{\"illuminance_lux\":1e999}");
    expectCorrupt("{}", 2);

    // A hand-written, valid subset decodes into exactly the supplied fields.
    {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        CHECK(raw.Exec("UPDATE t_entity SET state_version = 1, state_json = "
                       "'{\"on_off\":false,\"temperature_centi_c\":-500,\"illuminance_lux\":12.5,"
                       "\"air_quality\":2}'" +
                       where) == SQLITE_OK);
    }
    std::optional<EntityRecord> loaded;
    CHECK_OK(store.LoadEntity(record.stableUid, loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(loaded->state.onOff.has_value() && !*loaded->state.onOff);
        CHECK(loaded->state.temperatureCentiC.has_value() && *loaded->state.temperatureCentiC == -500);
        CHECK(loaded->state.illuminanceLux.has_value() && *loaded->state.illuminanceLux == 12.5);
        CHECK(loaded->state.airQuality.has_value() && *loaded->state.airQuality == dxh::model::AirQualityLevel::kGood);
        CHECK(!loaded->state.brightnessPercent.has_value());
        CHECK(!loaded->state.color.has_value());
        CHECK(!loaded->state.occupied.has_value());
    }
}

void TestInvalidArgumentsAndClosedStore()
{
    StateStore store;
    std::vector<EntityRecord> records;
    std::vector<StoredEndpointPublication> publications;
    std::optional<EntityRecord> entity;
    std::optional<StoredEndpointPublication> publication;
    uint64_t count          = 0;
    bool walEnabled         = false;
    bool foreignKeysEnabled = false;

    CHECK_ERROR(store.LoadEntities(records), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.LoadEntity(Uid(1), entity), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.SaveEntity(MakeMinimalRecord(1)), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.SaveEntities(std::vector<EntityRecord>{ MakeMinimalRecord(1) }), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.CountEntities(count), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.LoadEndpointPublications(publications), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.LoadEndpointPublication(Uid(1), publication), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.SaveEndpointPublication(MakePublication(1, 3, true)), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.SetEndpointPublicationActive(Uid(1), true), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.BeginTransaction(), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.CommitTransaction(), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.RollbackTransaction(), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.ResetForFactoryReset(), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.ReadConnectionSettings(walEnabled, foreignKeysEnabled), StateStoreErrorCode::kNotOpen);
    CHECK(!store.InTransaction());
    CHECK(!store.IsOpen());

    CHECK_ERROR(store.Open(""), StateStoreErrorCode::kInvalidArgument);
    CHECK_ERROR(store.Open("/this/path/does/not/exist/dxh-state-store.sqlite"), StateStoreErrorCode::kOpenFailed);
    CHECK(!store.IsOpen());

    TempFile file;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    EntityRecord zeroUid = MakeMinimalRecord(60);
    zeroUid.stableUid    = StableUid{};
    CHECK_ERROR(store.SaveEntity(zeroUid), StateStoreErrorCode::kInvalidArgument);

    EntityRecord badEnum       = MakeMinimalRecord(61);
    badEnum.state.windowMotion = static_cast<dxh::model::WindowMotion>(200);
    CHECK_ERROR(store.SaveEntity(badEnum), StateStoreErrorCode::kInvalidArgument);

    EntityRecord badDouble         = MakeMinimalRecord(62);
    badDouble.state.illuminanceLux = std::numeric_limits<double>::quiet_NaN();
    CHECK_ERROR(store.SaveEntity(badDouble), StateStoreErrorCode::kInvalidArgument);

    CHECK_ERROR(store.SaveEndpointPublication(MakePublication(63, 2, true)), StateStoreErrorCode::kInvalidArgument);
    CHECK_ERROR(store.SaveEndpointPublication(MakePublication(64, 0xFFFF, true)), StateStoreErrorCode::kInvalidArgument);
    StoredEndpointPublication mismatched = MakePublication(65, 3, true);
    mismatched.uniqueId                  = dxh::model::ToUniqueId(Uid(99));
    CHECK_ERROR(store.SaveEndpointPublication(mismatched), StateStoreErrorCode::kInvalidArgument);
    StoredEndpointPublication badProfile = MakePublication(66, 3, true);
    badProfile.profile                   = static_cast<ProfileId>(60000);
    CHECK_ERROR(store.SaveEndpointPublication(badProfile), StateStoreErrorCode::kInvalidArgument);

    // Validation failures wrote nothing.
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 0);
    CHECK_ERROR(store.LoadEntity(Uid(62), entity), StateStoreErrorCode::kNotFound);

    // Loads reset their output even when the row is absent.
    entity = MakeMinimalRecord(70);
    CHECK_ERROR(store.LoadEntity(Uid(71), entity), StateStoreErrorCode::kNotFound);
    CHECK(!entity.has_value());
    publication = MakePublication(72, 4, true);
    CHECK_ERROR(store.LoadEndpointPublication(Uid(73), publication), StateStoreErrorCode::kNotFound);
    CHECK(!publication.has_value());

    // Empty batches succeed and write nothing.
    CHECK_OK(store.SaveEntities(std::vector<EntityRecord>{}));
    CHECK_OK(store.SaveEndpointPublications(std::vector<StoredEndpointPublication>{}));

    // Loads into non-empty outputs replace the previous contents.
    CHECK_OK(store.SaveEntity(MakeMinimalRecord(74)));
    records.push_back(MakeMinimalRecord(75));
    CHECK_OK(store.LoadEntities(records));
    CHECK(records.size() == 1);
    if (records.size() == 1)
    {
        CHECK(records[0].stableUid == Uid(74));
    }
    CHECK_OK(store.SaveEndpointPublication(MakePublication(74, 3, true)));
    publications.push_back(MakePublication(75, 4, true));
    CHECK_OK(store.LoadEndpointPublications(publications));
    CHECK(publications.size() == 1);
    if (publications.size() == 1)
    {
        CHECK(publications[0].stableUid == Uid(74));
    }
}

void TestFactoryReset()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));
    if (!store.IsOpen())
    {
        return;
    }

    CHECK_OK(store.SaveEntity(MakeMinimalRecord(80)));
    CHECK_OK(store.SaveEndpointPublication(MakePublication(80, 3, true)));

    CHECK_OK(store.ResetForFactoryReset());

    std::vector<EntityRecord> records;
    CHECK_OK(store.LoadEntities(records));
    CHECK(records.empty());
    std::vector<StoredEndpointPublication> publications;
    CHECK_OK(store.LoadEndpointPublications(publications));
    CHECK(publications.empty());
    uint64_t count = 99;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 0);

    // Only an explicit factory reset may discard the endpointId history:
    // a new stableUid can now take endpoint 3 again.
    CHECK_OK(store.SaveEndpointPublication(MakePublication(81, 3, true)));
    CHECK_OK(store.LoadEndpointPublications(publications));
    CHECK(publications.size() == 1);
    // The schema version survives the reset.
    CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
}

void TestLoadedRecordsReenterCatalogUnderNewEpoch()
{
    TempFile file;
    EntityRecord original = MakeMinimalRecord(90);
    original.hostEpoch    = "epoch-old";
    original.revision     = 42;
    original.state.onOff  = false;

    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK_OK(store.SaveEntity(original));
        CHECK_OK(store.Close());
    }

    StateStore store;
    CHECK_OK(store.Open(file.path));
    std::vector<EntityRecord> loaded;
    CHECK_OK(store.LoadEntities(loaded));
    CHECK(loaded.size() == 1);
    if (loaded.size() != 1)
    {
        return;
    }
    CHECK(loaded[0].hostEpoch.empty());
    CHECK(loaded[0].revision == 0);

    // HostRuntime restarts with a fresh hostEpoch and an empty
    // EntityCatalog. Add() assigns the session fields again (hostEpoch and
    // revision=1) and admitted records start from that fresh session.
    dxh::host::EntityCatalog catalog("epoch-new");
    CHECK(catalog.Add(loaded[0]));
    const std::optional<EntityRecord> admitted = catalog.Find(original.stableUid);
    CHECK(admitted.has_value());
    if (admitted.has_value())
    {
        CHECK(admitted->hostEpoch == "epoch-new");
        CHECK(admitted->revision == 1);
        CHECK(admitted->state == original.state);
        CHECK(SameRecord(WithoutSessionFields(original), WithoutSessionFields(*admitted)));
    }

    // Snapshot order agrees with the store's stable order (both stableUid).
    const dxh::host::CatalogSnapshot snapshot = catalog.Snapshot();
    CHECK(snapshot.hostEpoch == "epoch-new");
    CHECK(snapshot.records.size() == 1);
    if (snapshot.records.size() == 1)
    {
        CHECK(SameRecord(WithoutSessionFields(loaded[0]), WithoutSessionFields(snapshot.records[0])));
    }
}

// --- schema v1 -> v2 migration: backup, rollback, idempotence -----------------

bool FileExists(const std::string & path)
{
    std::FILE * file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        return false;
    }
    std::fclose(file);
    return true;
}

/// Renames the current (v4) t_-prefixed tables and indexes back to their
/// legacy schema v3 names.  Used to build historical fixtures for migration
/// tests (v1/v2/v3 downgrades only drop or alter objects after this).
void RenameCurrentTablesToLegacy(RawDatabase & raw)
{
    CHECK(raw.Exec("DROP INDEX t_entity_source_key_unique") == SQLITE_OK);
    CHECK(raw.Exec("ALTER TABLE t_entity RENAME TO entity") == SQLITE_OK);
    CHECK(raw.Exec("CREATE UNIQUE INDEX entity_source_key_unique "
                   "ON entity (source_kind, house_no, terminal_sequence, route_num, object_no)") == SQLITE_OK);

    CHECK(raw.Exec("DROP INDEX t_endpoint_publication_endpoint_id_unique") == SQLITE_OK);
    CHECK(raw.Exec("DROP INDEX t_endpoint_publication_unique_id_unique") == SQLITE_OK);
    CHECK(raw.Exec("ALTER TABLE t_endpoint_publication RENAME TO endpoint_publication") == SQLITE_OK);
    CHECK(raw.Exec("CREATE UNIQUE INDEX endpoint_publication_endpoint_id_unique "
                   "ON endpoint_publication (endpoint_id)") == SQLITE_OK);
    CHECK(raw.Exec("CREATE UNIQUE INDEX endpoint_publication_unique_id_unique "
                   "ON endpoint_publication (unique_id)") == SQLITE_OK);

    CHECK(raw.Exec("ALTER TABLE t_binding RENAME TO binding") == SQLITE_OK);
    CHECK(raw.Exec("ALTER TABLE t_setup_pin RENAME TO setup_pin") == SQLITE_OK);
    CHECK(raw.Exec("ALTER TABLE t_schema_migration RENAME TO schema_migration") == SQLITE_OK);
}

/// Turns a current (v4) database back into exactly the v1 schema: v2 adds the
/// binding table + two entity columns + row, v3 adds the setup_pin table,
/// v4 adds the t_ prefix.
void DowngradeDatabaseToSchemaV1(const std::string & path)
{
    RawDatabase raw(path);
    CHECK(raw.db != nullptr);
    RenameCurrentTablesToLegacy(raw);
    CHECK(raw.Exec("DROP TABLE IF EXISTS setup_pin") == SQLITE_OK);
    CHECK(raw.Exec("DROP TABLE IF EXISTS binding") == SQLITE_OK);
    CHECK(raw.Exec("ALTER TABLE entity DROP COLUMN sync_host_sequences") == SQLITE_OK);
    CHECK(raw.Exec("ALTER TABLE entity DROP COLUMN host_sequence") == SQLITE_OK);
    CHECK(raw.Exec("DELETE FROM schema_migration WHERE version >= 2") == SQLITE_OK);
    CHECK(raw.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'binding'") == 0);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'setup_pin'") == 0);
}

void TestSchemaV2MigrationWithBackupAndIdempotence()
{
    TempFile file;
    const std::string backupPath = StateStore::MigrationBackupPath(file.path, 1);
    std::remove(backupPath.c_str());
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK_OK(store.SaveEntity(MakeMinimalRecord(100)));
        CHECK_OK(store.SaveEndpointPublication(MakePublication(100, 3, true)));
        CHECK_OK(store.Close());
    }
    DowngradeDatabaseToSchemaV1(file.path);

    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK(store.IsOpen());
        CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
        CHECK(store.SchemaVersion() == 4);
        CHECK(store.LastMigrationBackupPath() == backupPath);
        CHECK(FileExists(backupPath));

        // Data written under the v1 schema survives the upgrade.
        std::vector<EntityRecord> entities;
        CHECK_OK(store.LoadEntities(entities));
        CHECK(entities.size() == 1);
        if (entities.size() == 1)
        {
            CHECK(entities[0].stableUid == Uid(100));
            CHECK(entities[0].sourceKey.objectNo == "object-100");
        }
        std::vector<StoredEndpointPublication> publications;
        CHECK_OK(store.LoadEndpointPublications(publications));
        CHECK(publications.size() == 1);
        if (publications.size() == 1)
        {
            CHECK(publications[0].endpointId == 3);
        }
        CHECK_OK(store.Close());
    }

    // The backup is a complete pre-migration snapshot at version 1 and must
    // not contain a v2 object.
    {
        RawDatabase backup(backupPath);
        CHECK(backup.db != nullptr);
        CHECK(backup.Scalar("SELECT count(*) FROM schema_migration") == 1);
        CHECK(backup.Scalar("SELECT count(*) FROM schema_migration WHERE version = 1 AND name = 'initial'") == 1);
        CHECK(backup.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'binding'") == 0);
        CHECK(backup.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'setup_pin'") == 0);
        CHECK(backup.Scalar("SELECT count(*) FROM entity") == 1);
        CHECK(backup.Scalar("SELECT count(*) FROM endpoint_publication") == 1);
    }
    {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration") == 4);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 2 AND name = 'binding_and_routing_meta'") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 3 AND name = 'setup_pin'") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 4 AND name = 'table_name_prefix'") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 't_binding'") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 't_setup_pin'") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                         "('schema_migration', 'entity', 'endpoint_publication', 'binding', 'setup_pin')") == 0);
    }

    // Already at the current version: no migration and no new backup. Remove
    // the backup first and check that reopening does not recreate it.
    std::remove(backupPath.c_str());
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
        CHECK(store.LastMigrationBackupPath().empty());
        CHECK(!FileExists(backupPath));
        std::vector<EntityRecord> entities;
        CHECK_OK(store.LoadEntities(entities));
        CHECK(entities.size() == 1);
        CHECK_OK(store.Close());
    }
    std::remove(backupPath.c_str());
    std::remove((backupPath + ".tmp").c_str());
}

void TestSchemaV2MigrationFailureRollsBackAndRetries()
{
    TempFile file;
    const std::string backupPath = StateStore::MigrationBackupPath(file.path, 1);
    std::remove(backupPath.c_str());
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK_OK(store.SaveEntity(MakeMinimalRecord(110)));
        CHECK_OK(store.Close());
    }
    DowngradeDatabaseToSchemaV1(file.path);
    {
        RawDatabase raw(file.path);
        CHECK(raw.Exec("CREATE TRIGGER block_v2_insert BEFORE INSERT ON schema_migration "
                       "WHEN NEW.version = 2 BEGIN SELECT RAISE(ABORT, 'injected v2 insert failure'); END") == SQLITE_OK);
    }

    {
        StateStore store;
        StateStoreStatus status = store.Open(file.path);
        CHECK(!status.ok());
        CHECK_ERROR(status, StateStoreErrorCode::kConstraintViolation);
        CHECK(!store.IsOpen());
        CHECK(store.LastMigrationBackupPath() == backupPath);
        CHECK(FileExists(backupPath));
    }

    // The failed step, its DDL and its schema_migration row left no residue.
    {
        RawDatabase raw(file.path);
        CHECK(raw.Scalar("SELECT count(*) FROM schema_migration") == 1);
        CHECK(raw.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'binding'") == 0);
        CHECK(raw.Scalar("SELECT count(*) FROM entity") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'trigger' AND name = 'block_v2_insert'") == 1);
        CHECK(raw.Exec("DROP TRIGGER block_v2_insert") == SQLITE_OK);
    }

    // After removing the injected failure the same file migrates cleanly
    // without losing the pre-existing entity.
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
        CHECK(store.LastMigrationBackupPath() == backupPath);
        std::vector<EntityRecord> entities;
        CHECK_OK(store.LoadEntities(entities));
        CHECK(entities.size() == 1);
        CHECK_OK(store.Close());
    }
    {
        RawDatabase raw(file.path);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration") == 4);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 4 AND name = 'table_name_prefix'") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM t_entity") == 1);
    }
    std::remove(backupPath.c_str());
}

void TestSchemaMigrationPreflightAndBackupFailure()
{
    // Backup path blocked (a directory pre-exists at the deterministic path):
    // fail closed before touching the database.
    {
        TempFile file;
        const std::string backupPath = StateStore::MigrationBackupPath(file.path, 1);
        std::remove(backupPath.c_str());
        {
            StateStore store;
            CHECK_OK(store.Open(file.path));
            CHECK_OK(store.SaveEntity(MakeMinimalRecord(120)));
            CHECK_OK(store.Close());
        }
        DowngradeDatabaseToSchemaV1(file.path);
        CHECK(::mkdir(backupPath.c_str(), 0700) == 0);

        StateStore store;
        StateStoreStatus status = store.Open(file.path);
        CHECK(!status.ok());
        CHECK_ERROR(status, StateStoreErrorCode::kBackupFailed);
        CHECK(!store.IsOpen());
        CHECK(store.LastMigrationBackupPath().empty());
        {
            RawDatabase raw(file.path);
            CHECK(raw.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 1);
            CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'binding'") == 0);
            CHECK(raw.Scalar("SELECT count(*) FROM entity") == 1);
        }
        CHECK(::rmdir(backupPath.c_str()) == 0);
        CHECK(!FileExists(backupPath + ".tmp"));

        StateStore retry;
        CHECK_OK(retry.Open(file.path));
        CHECK(retry.SchemaVersion() == StateStore::kSchemaVersion);
        CHECK(retry.LastMigrationBackupPath() == backupPath);
        CHECK(FileExists(backupPath));
        CHECK_OK(retry.Close());
        std::remove(backupPath.c_str());
    }

    // A v1 database whose schema does not match its recorded version is
    // rejected before any backup or DDL.
    {
        TempFile file;
        const std::string backupPath = StateStore::MigrationBackupPath(file.path, 1);
        std::remove(backupPath.c_str());
        {
            StateStore store;
            CHECK_OK(store.Open(file.path));
            CHECK_OK(store.Close());
        }
        DowngradeDatabaseToSchemaV1(file.path);
        {
            RawDatabase raw(file.path);
            CHECK(raw.Exec("DROP TABLE entity") == SQLITE_OK);
        }
        StateStore store;
        CHECK_ERROR(store.Open(file.path), StateStoreErrorCode::kSchemaError);
        CHECK(!store.IsOpen());
        CHECK(store.LastMigrationBackupPath().empty());
        CHECK(!FileExists(backupPath));
    }
}

void TestSchemaMigrationVersionSequenceValidation()
{
    TempFile file;
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK_OK(store.Close());
    }
    {
        RawDatabase raw(file.path);
        CHECK(raw.Exec("DELETE FROM t_schema_migration WHERE version = 1") == SQLITE_OK);
    }
    StateStore store;
    CHECK_ERROR(store.Open(file.path), StateStoreErrorCode::kSchemaError);
    CHECK(!store.IsOpen());

    TempFile nameFile;
    {
        StateStore store2;
        CHECK_OK(store2.Open(nameFile.path));
        CHECK_OK(store2.Close());
    }
    {
        RawDatabase raw(nameFile.path);
        CHECK(raw.Exec("UPDATE t_schema_migration SET name = 'bogus' WHERE version = 2") == SQLITE_OK);
    }
    StateStore store2;
    CHECK_ERROR(store2.Open(nameFile.path), StateStoreErrorCode::kSchemaError);
    CHECK(!store2.IsOpen());
}

void TestSetupPinPersistence()
{
    TempFile file;
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        std::optional<uint32_t> pin;
        pin = 42; // stale value must be reset by a non-kOk result
        CHECK_ERROR(store.LoadSetupPin(pin), StateStoreErrorCode::kNotFound);
        CHECK(!pin.has_value());

        // Out-of-range values are rejected and nothing is stored.
        CHECK_ERROR(store.SaveSetupPin(0), StateStoreErrorCode::kInvalidArgument);
        CHECK_ERROR(store.SaveSetupPin(99999999), StateStoreErrorCode::kInvalidArgument);
        CHECK_ERROR(store.LoadSetupPin(pin), StateStoreErrorCode::kNotFound);

        CHECK_OK(store.SaveSetupPin(42042042));
        CHECK_OK(store.LoadSetupPin(pin));
        CHECK(pin.has_value());
        if (pin.has_value())
        {
            CHECK(*pin == 42042042);
        }

        // Create-once: a second write is rejected and the stored PIN is kept.
        CHECK_ERROR(store.SaveSetupPin(13572468), StateStoreErrorCode::kConstraintViolation);
        CHECK_OK(store.LoadSetupPin(pin));
        CHECK(pin.has_value());
        if (pin.has_value())
        {
            CHECK(*pin == 42042042);
        }
        CHECK_OK(store.Close());
    }

    // The PIN survives closing and reopening the database.
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        std::optional<uint32_t> pin;
        CHECK_OK(store.LoadSetupPin(pin));
        CHECK(pin.has_value());
        if (pin.has_value())
        {
            CHECK(*pin == 42042042);
        }

        // A factory reset clears entities/publications but keeps the PIN:
        // it is device identity like the printed QR code.
        CHECK_OK(store.SaveEntity(MakeMinimalRecord(200)));
        CHECK_OK(store.ResetForFactoryReset());
        pin.reset();
        CHECK_OK(store.LoadSetupPin(pin));
        CHECK(pin.has_value());
        if (pin.has_value())
        {
            CHECK(*pin == 42042042);
        }
        CHECK_OK(store.Close());
    }

    // A closed store reports kNotOpen and still resets the output.
    {
        StateStore closed;
        std::optional<uint32_t> pin;
        pin = 42;
        CHECK_ERROR(closed.LoadSetupPin(pin), StateStoreErrorCode::kNotOpen);
        CHECK(!pin.has_value());
        CHECK_ERROR(closed.SaveSetupPin(42042042), StateStoreErrorCode::kNotOpen);
    }
}

/// Turns a current (v4) database back into exactly the v2 schema (removes
/// the v4 t_ prefix, then drops the setup_pin table added by v3).
void DowngradeDatabaseToSchemaV2(const std::string & path)
{
    RawDatabase raw(path);
    CHECK(raw.db != nullptr);
    RenameCurrentTablesToLegacy(raw);
    CHECK(raw.Exec("DROP TABLE IF EXISTS setup_pin") == SQLITE_OK);
    CHECK(raw.Exec("DELETE FROM schema_migration WHERE version >= 3") == SQLITE_OK);
    CHECK(raw.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 2);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'setup_pin'") == 0);
}

/// Turns a current (v4) database back into exactly the v3 schema (removes
/// the v4 t_ prefix and drops the v4 history row).
void DowngradeDatabaseToSchemaV3(const std::string & path)
{
    RawDatabase raw(path);
    CHECK(raw.db != nullptr);
    RenameCurrentTablesToLegacy(raw);
    CHECK(raw.Exec("DELETE FROM schema_migration WHERE version >= 4") == SQLITE_OK);
    CHECK(raw.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 3);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                     "('t_schema_migration', 't_entity', 't_endpoint_publication', 't_binding', 't_setup_pin')") == 0);
}

void TestSchemaV3SetupPinMigration()
{
    TempFile file;
    const std::string backupPath = StateStore::MigrationBackupPath(file.path, 2);
    std::remove(backupPath.c_str());
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        dxh::host::StoredBinding binding;
        binding.hostSequence    = "seq-v2";
        binding.shortCode       = "123456";
        binding.houseNo         = "house-v2";
        binding.lanSecretKey    = "lan-secret";
        binding.hostControlMode = "auto";
        binding.createTime      = "2026-01-01 00:00:00";
        binding.updateTime      = "2026-01-01 00:00:00";
        CHECK_OK(store.SaveBinding(binding));
        CHECK_OK(store.Close());
    }
    DowngradeDatabaseToSchemaV2(file.path);

    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
        CHECK(store.SchemaVersion() == 4);
        CHECK(store.LastMigrationBackupPath() == backupPath);
        CHECK(FileExists(backupPath));

        // A migrated v2 database has no setup PIN until the bootstrap creates it.
        std::optional<uint32_t> pin;
        CHECK_ERROR(store.LoadSetupPin(pin), StateStoreErrorCode::kNotFound);
        CHECK_OK(store.SaveSetupPin(12341234));

        // v2 binding data survives the upgrade.
        std::optional<dxh::host::StoredBinding> loaded;
        CHECK_OK(store.LoadBinding("seq-v2", loaded));
        CHECK(loaded.has_value());
        if (loaded.has_value())
        {
            CHECK(loaded->houseNo == "house-v2");
            CHECK(loaded->hostControlMode == "auto");
        }
        CHECK_OK(store.Close());
    }

    // The pre-migration backup is a v2 snapshot without the v3 table.
    {
        RawDatabase backup(backupPath);
        CHECK(backup.db != nullptr);
        CHECK(backup.Scalar("SELECT count(*) FROM schema_migration") == 2);
        CHECK(backup.Scalar("SELECT count(*) FROM schema_migration WHERE version = 3") == 0);
        CHECK(backup.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'setup_pin'") == 0);
        CHECK(backup.Scalar("SELECT count(*) FROM binding") == 1);
    }
    std::remove(backupPath.c_str());
}

void TestSchemaV4TableRenameMigration()
{
    TempFile file;
    const std::string backupPath = StateStore::MigrationBackupPath(file.path, 3);
    std::remove(backupPath.c_str());
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK_OK(store.SaveEntity(MakeMinimalRecord(130)));
        CHECK_OK(store.SaveEndpointPublication(MakePublication(130, 3, true)));
        dxh::host::StoredBinding binding;
        binding.hostSequence    = "seq-v3";
        binding.shortCode       = "654321";
        binding.houseNo         = "house-v3";
        binding.lanSecretKey    = "lan-secret-v3";
        binding.hostControlMode = "lan";
        binding.createTime      = "2026-01-02 00:00:00";
        binding.updateTime      = "2026-01-02 00:00:00";
        CHECK_OK(store.SaveBinding(binding));
        CHECK_OK(store.SaveSetupPin(12345678));
        CHECK_OK(store.Close());
    }
    DowngradeDatabaseToSchemaV3(file.path);

    // The fixture is exactly schema v3 with legacy table and index names.
    {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        CHECK(raw.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 3);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                         "('schema_migration', 'entity', 'endpoint_publication', 'binding', 'setup_pin')") == 5);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'index' AND name IN "
                         "('entity_source_key_unique', 'endpoint_publication_endpoint_id_unique', "
                         "'endpoint_publication_unique_id_unique')") == 3);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                         "('t_schema_migration', 't_entity', 't_endpoint_publication', 't_binding', 't_setup_pin')") == 0);
    }

    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
        CHECK(store.SchemaVersion() == 4);
        CHECK(store.LastMigrationBackupPath() == backupPath);
        CHECK(FileExists(backupPath));

        std::vector<EntityRecord> entities;
        CHECK_OK(store.LoadEntities(entities));
        CHECK(entities.size() == 1);
        if (entities.size() == 1)
        {
            CHECK(entities[0].stableUid == Uid(130));
        }
        std::vector<StoredEndpointPublication> publications;
        CHECK_OK(store.LoadEndpointPublications(publications));
        CHECK(publications.size() == 1);
        if (publications.size() == 1)
        {
            CHECK(publications[0].endpointId == 3);
        }
        std::optional<dxh::host::StoredBinding> binding;
        CHECK_OK(store.LoadBinding("seq-v3", binding));
        CHECK(binding.has_value());
        if (binding.has_value())
        {
            CHECK(binding->houseNo == "house-v3");
            CHECK(binding->hostControlMode == "lan");
        }
        std::optional<uint32_t> pin;
        CHECK_OK(store.LoadSetupPin(pin));
        CHECK(pin.has_value());
        if (pin.has_value())
        {
            CHECK(*pin == 12345678);
        }
        CHECK_OK(store.Close());
    }

    // The backup is a v3 snapshot with the legacy names and all data intact.
    {
        RawDatabase backup(backupPath);
        CHECK(backup.db != nullptr);
        CHECK(backup.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 3);
        CHECK(backup.Scalar("SELECT count(*) FROM schema_migration WHERE version = 4") == 0);
        CHECK(backup.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                            "('schema_migration', 'entity', 'endpoint_publication', 'binding', 'setup_pin')") == 5);
        CHECK(backup.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name LIKE 't_%'") == 0);
        CHECK(backup.Scalar("SELECT count(*) FROM entity") == 1);
        CHECK(backup.Scalar("SELECT count(*) FROM endpoint_publication") == 1);
        CHECK(backup.Scalar("SELECT count(*) FROM binding") == 1);
        CHECK(backup.Scalar("SELECT count(*) FROM setup_pin") == 1);
    }

    // After migration only the t_-prefixed tables, indexes and history row remain.
    {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration") == 4);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration WHERE version = 4 AND name = 'table_name_prefix'") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                         "('t_schema_migration', 't_entity', 't_endpoint_publication', 't_binding', 't_setup_pin')") == 5);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                         "('schema_migration', 'entity', 'endpoint_publication', 'binding', 'setup_pin')") == 0);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'index' AND name IN "
                         "('t_entity_source_key_unique', 't_endpoint_publication_endpoint_id_unique', "
                         "'t_endpoint_publication_unique_id_unique')") == 3);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'index' AND name IN "
                         "('entity_source_key_unique', 'endpoint_publication_endpoint_id_unique', "
                         "'endpoint_publication_unique_id_unique')") == 0);
        CHECK(raw.Scalar("SELECT count(*) FROM t_entity") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM t_endpoint_publication") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM t_binding") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM t_setup_pin") == 1);
    }

    // Already at v4: reopening does not migrate or create a backup again.
    std::remove(backupPath.c_str());
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
        CHECK(store.LastMigrationBackupPath().empty());
        CHECK(!FileExists(backupPath));
        CHECK_OK(store.Close());
    }
}

void TestSchemaV4MigrationFailureRollsBack()
{
    TempFile file;
    const std::string backupPath = StateStore::MigrationBackupPath(file.path, 3);
    std::remove(backupPath.c_str());
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK_OK(store.SaveEntity(MakeMinimalRecord(140)));
        CHECK_OK(store.Close());
    }
    DowngradeDatabaseToSchemaV3(file.path);
    {
        RawDatabase raw(file.path);
        CHECK(raw.Exec("CREATE TRIGGER block_v4_insert BEFORE INSERT ON schema_migration "
                       "WHEN NEW.version = 4 BEGIN SELECT RAISE(ABORT, 'injected v4 insert failure'); END") == SQLITE_OK);
    }

    {
        StateStore store;
        StateStoreStatus status = store.Open(file.path);
        CHECK(!status.ok());
        CHECK_ERROR(status, StateStoreErrorCode::kConstraintViolation);
        CHECK(!store.IsOpen());
        CHECK(store.LastMigrationBackupPath() == backupPath);
        CHECK(FileExists(backupPath));
    }

    // The failed v4 step leaves every table and the v3 history untouched.
    {
        RawDatabase raw(file.path);
        CHECK(raw.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 3);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                         "('schema_migration', 'entity', 'endpoint_publication', 'binding', 'setup_pin')") == 5);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name LIKE 't_%'") == 0);
        CHECK(raw.Scalar("SELECT count(*) FROM entity") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'trigger' AND name = 'block_v4_insert'") == 1);
        CHECK(raw.Exec("DROP TRIGGER block_v4_insert") == SQLITE_OK);
    }

    // After removing the injected failure the same file migrates cleanly.
    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
        CHECK(store.LastMigrationBackupPath() == backupPath);
        std::vector<EntityRecord> entities;
        CHECK_OK(store.LoadEntities(entities));
        CHECK(entities.size() == 1);
        if (entities.size() == 1)
        {
            CHECK(entities[0].stableUid == Uid(140));
        }
        CHECK_OK(store.Close());
    }
    {
        RawDatabase raw(file.path);
        CHECK(raw.Scalar("SELECT count(*) FROM t_schema_migration") == 4);
        CHECK(raw.Scalar("SELECT count(*) FROM t_entity") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name LIKE 't_%'") == 5);
    }
    std::remove(backupPath.c_str());
}

} // namespace

int main()
{
    TestEmptyDatabaseMigrationAndPragmas();
    TestEntityRoundTripAllFields();
    TestEntityOptionalAbsenceAndZeroValues();
    TestUpsertOverwriteAndSourceKeyConstraint();
    TestSnapshotOrdering();
    TestEndpointPublicationUniquenessAndRecovery();
    TestExplicitTransactionsAndRollback();
    TestReopenPersistence();
    TestSchemaErrorsAndCorruption();
    TestStateJsonValidationAndCorruption();
    TestInvalidArgumentsAndClosedStore();
    TestFactoryReset();
    TestLoadedRecordsReenterCatalogUnderNewEpoch();
    TestSchemaV2MigrationWithBackupAndIdempotence();
    TestSchemaV2MigrationFailureRollsBackAndRetries();
    TestSchemaMigrationPreflightAndBackupFailure();
    TestSchemaMigrationVersionSequenceValidation();
    TestSetupPinPersistence();
    TestSchemaV3SetupPinMigration();
    TestSchemaV4TableRenameMigration();
    TestSchemaV4MigrationFailureRollsBack();

    std::printf("%d checks, %d failure(s)\n", gChecks.load(), gFailures.load());
    return gFailures == 0 ? 0 : 1;
}
