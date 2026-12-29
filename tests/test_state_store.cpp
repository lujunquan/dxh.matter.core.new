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
 *       src/host/StateStore.cpp src/host/EntityCatalog.cpp src/bridge/EndpointIdAllocator.cpp \
 *       -I/opt/homebrew/opt/sqlite/include -L/opt/homebrew/opt/sqlite/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/sqlite/lib -lsqlite3 \
 *       -o out/tests/test_state_store
 *   ./out/tests/test_state_store
 *
 * Manual build & run (Linux, sudo apt-get install libsqlite3-dev):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -Isrc \
 *       tests/test_state_store.cpp src/model/EntityTypes.cpp src/model/UnitConversions.cpp src/model/ProfileValidation.cpp \
 *       src/host/StateStore.cpp src/host/EntityCatalog.cpp src/bridge/EndpointIdAllocator.cpp \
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
#include "host/LegacyHomeKitImport.h"
#include "host/StateStore.h"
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

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)
#define CHECK_OK(expr) CheckStatus((expr), #expr, __FILE__, __LINE__)
#define CHECK_ERROR(expr, expected) CheckError((expr), (expected), #expr, __FILE__, __LINE__)

using dxh::host::StateStore;
using dxh::host::StateStoreErrorCode;
using dxh::host::StateStoreSessionMark;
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
    std::optional<StateStoreSessionMark> mark;
    CHECK_OK(store.LoadSessionMark(mark));
    CHECK(!mark.has_value());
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
    CHECK(store.SchemaVersion() == 3);
    CHECK_OK(store.Close());

    RawDatabase raw(file.path);
    CHECK(raw.db != nullptr);
    CHECK(raw.Scalar("SELECT count(*) FROM schema_migration") == 3);
    CHECK(raw.Scalar("SELECT count(*) FROM schema_migration WHERE version = 1 AND name = 'initial'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM schema_migration WHERE version = 2 AND name = 'legacy_homekit_import'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM schema_migration WHERE version = 3 AND name = 'binding_and_routing_meta'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                     "('schema_migration', 'entity', 'endpoint_publication', 'session_mark', 'legacy_homekit_import', "
                     "'binding')") == 6);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'index' AND name IN "
                     "('entity_source_key_unique', 'endpoint_publication_endpoint_id_unique', "
                     "'endpoint_publication_unique_id_unique', 'legacy_homekit_import_stable_uid_idx')") == 4);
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
        const std::string sql = "INSERT INTO endpoint_publication (stable_uid, endpoint_id, unique_id, "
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

void TestReopenPersistenceAndSessionMark()
{
    TempFile file;
    EntityRecord record                   = MakeFullRecord(50);
    StoredEndpointPublication publication = MakePublication(50, 3, true);
    StateStoreSessionMark mark;
    mark.hostEpoch        = "epoch-first-process";
    mark.snapshotRevision = 1234567890123ULL;

    {
        StateStore store;
        CHECK_OK(store.Open(file.path));
        CHECK_OK(store.SaveEntity(record));
        CHECK_OK(store.SaveEndpointPublication(publication));
        CHECK_OK(store.SaveSessionMark(mark));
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

    std::optional<StateStoreSessionMark> loadedMark;
    CHECK_OK(reopened.LoadSessionMark(loadedMark));
    CHECK(loadedMark.has_value());
    if (loadedMark.has_value())
    {
        CHECK(loadedMark->hostEpoch == mark.hostEpoch);
        CHECK(loadedMark->snapshotRevision == mark.snapshotRevision);
    }

    // The mark is diagnostic only and is overwritten by the next flush; it
    // is never involved in revision ordering.
    StateStoreSessionMark secondMark;
    secondMark.hostEpoch        = "epoch-second-process";
    secondMark.snapshotRevision = 9;
    CHECK_OK(reopened.SaveSessionMark(secondMark));
    CHECK_OK(reopened.LoadSessionMark(loadedMark));
    CHECK(loadedMark.has_value());
    if (loadedMark.has_value())
    {
        CHECK(loadedMark->hostEpoch == "epoch-second-process");
        CHECK(loadedMark->snapshotRevision == 9);
    }

    CHECK_OK(reopened.ClearSessionMark());
    CHECK_OK(reopened.LoadSessionMark(loadedMark));
    CHECK(!loadedMark.has_value());

    // The entity/publication rows are untouched by the mark operations.
    CHECK_OK(reopened.LoadEntity(record.stableUid, loadedEntity));
    CHECK(loadedEntity.has_value());
    CHECK_OK(reopened.LoadEndpointPublication(publication.stableUid, loadedPublication));
    CHECK(loadedPublication.has_value());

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
            CHECK(raw.Exec("CREATE TABLE entity (x INTEGER)") == SQLITE_OK);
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
            CHECK(raw.Exec("UPDATE schema_migration SET version = 4 WHERE version = 3") == SQLITE_OK);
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
            CHECK(raw.Exec("DROP TABLE entity") == SQLITE_OK);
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
            CHECK(raw.Exec("DROP INDEX endpoint_publication_endpoint_id_unique") == SQLITE_OK);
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
            CHECK(raw.Exec("UPDATE entity SET online = 77") == SQLITE_OK);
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

void TestInvalidArgumentsAndClosedStore()
{
    StateStore store;
    std::vector<EntityRecord> records;
    std::vector<StoredEndpointPublication> publications;
    std::optional<EntityRecord> entity;
    std::optional<StoredEndpointPublication> publication;
    std::optional<StateStoreSessionMark> mark;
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
    CHECK_ERROR(store.LoadSessionMark(mark), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.SaveSessionMark(StateStoreSessionMark{}), StateStoreErrorCode::kNotOpen);
    CHECK_ERROR(store.ClearSessionMark(), StateStoreErrorCode::kNotOpen);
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
    StateStoreSessionMark mark;
    mark.hostEpoch        = "epoch-pre-reset";
    mark.snapshotRevision = 5;
    CHECK_OK(store.SaveSessionMark(mark));

    CHECK_OK(store.ResetForFactoryReset());

    std::vector<EntityRecord> records;
    CHECK_OK(store.LoadEntities(records));
    CHECK(records.empty());
    std::vector<StoredEndpointPublication> publications;
    CHECK_OK(store.LoadEndpointPublications(publications));
    CHECK(publications.empty());
    std::optional<StateStoreSessionMark> loadedMark;
    CHECK_OK(store.LoadSessionMark(loadedMark));
    CHECK(!loadedMark.has_value());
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

/// Turns a current (v3) database back into exactly the v1 schema: v2 adds the
/// legacy ledger table + index + row, v3 adds the binding table + two entity
/// columns + row.
void DowngradeDatabaseToSchemaV1(const std::string & path)
{
    RawDatabase raw(path);
    CHECK(raw.db != nullptr);
    CHECK(raw.Exec("DROP INDEX IF EXISTS legacy_homekit_import_stable_uid_idx") == SQLITE_OK);
    CHECK(raw.Exec("DROP TABLE IF EXISTS legacy_homekit_import") == SQLITE_OK);
    CHECK(raw.Exec("DROP TABLE IF EXISTS binding") == SQLITE_OK);
    CHECK(raw.Exec("ALTER TABLE entity DROP COLUMN sync_host_sequences") == SQLITE_OK);
    CHECK(raw.Exec("ALTER TABLE entity DROP COLUMN host_sequence") == SQLITE_OK);
    CHECK(raw.Exec("DELETE FROM schema_migration WHERE version >= 2") == SQLITE_OK);
    CHECK(raw.Scalar("SELECT COALESCE(MAX(version), 0) FROM schema_migration") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'legacy_homekit_import'") == 0);
    CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'binding'") == 0);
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
        CHECK(store.SchemaVersion() == 3);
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
        CHECK(backup.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'legacy_homekit_import'") ==
              0);
        CHECK(backup.Scalar("SELECT count(*) FROM entity") == 1);
        CHECK(backup.Scalar("SELECT count(*) FROM endpoint_publication") == 1);
    }
    {
        RawDatabase raw(file.path);
        CHECK(raw.db != nullptr);
        CHECK(raw.Scalar("SELECT count(*) FROM schema_migration") == 3);
        CHECK(raw.Scalar("SELECT count(*) FROM schema_migration WHERE version = 2 AND name = 'legacy_homekit_import'") == 1);
    CHECK(raw.Scalar("SELECT count(*) FROM schema_migration WHERE version = 3 AND name = 'binding_and_routing_meta'") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'legacy_homekit_import'") ==
              1);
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
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'legacy_homekit_import'") == 0);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'index' AND "
                         "name = 'legacy_homekit_import_stable_uid_idx'") == 0);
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
        CHECK(raw.Scalar("SELECT count(*) FROM schema_migration") == 3);
        CHECK(raw.Scalar("SELECT count(*) FROM entity") == 1);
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
            CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'legacy_homekit_import'") ==
                  0);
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
        CHECK(raw.Exec("DELETE FROM schema_migration WHERE version = 1") == SQLITE_OK);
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
        CHECK(raw.Exec("UPDATE schema_migration SET name = 'bogus' WHERE version = 2") == SQLITE_OK);
    }
    StateStore store2;
    CHECK_ERROR(store2.Open(nameFile.path), StateStoreErrorCode::kSchemaError);
    CHECK(!store2.IsOpen());
}

// --- legacy HomeKit SQLite database import -----------------------------------

std::string SqlTextLiteral(const std::string & value)
{
    std::string text = "'";
    for (const char ch : value)
    {
        if (ch == '\'')
        {
            text += "''";
        }
        else
        {
            text.push_back(ch);
        }
    }
    text.push_back('\'');
    return text;
}

/// Creates the old Go HomeKit schema exactly as GORM AutoMigrate leaves it
/// (varchar columns are stored as TEXT; only the column names/types matter
/// for SQLite). The device table is always present; the group and binding
/// tables can be omitted to mirror an older or interrupted baseline DB.
void CreateLegacyHomeKitDatabase(const std::string & path, bool withGroupTable, bool withBindingTable)
{
    RawDatabase raw(path);
    CHECK(raw.db != nullptr);
    CHECK(raw.Exec("CREATE TABLE t_hapdevice ("
                   "HapId INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL,"
                   "DeviceNo TEXT NOT NULL, DeviceName TEXT, DeviceTypeNo TEXT NOT NULL,"
                   "DeviceSubTypeNo TEXT NOT NULL, HostSequence TEXT NOT NULL,"
                   "TerminalSequence TEXT NOT NULL, RouteNum INTEGER NOT NULL, IsOnline INTEGER NOT NULL,"
                   "HouseNo TEXT NOT NULL, RoomNo TEXT, Value TEXT, CreateTime TEXT NOT NULL,"
                   "UpdateTime TEXT NOT NULL)") == SQLITE_OK);
    if (withGroupTable)
    {
        CHECK(raw.Exec("CREATE TABLE t_hapdevicegroup ("
                       "HapId INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL,"
                       "DeviceGroupNo TEXT NOT NULL, DeviceGroupName TEXT, DeviceGroupType TEXT NOT NULL,"
                       "IsOnline INTEGER NOT NULL, HouseNo TEXT NOT NULL, RoomNo TEXT, Value TEXT,"
                       "HostSequence TEXT, CreateTime TEXT NOT NULL, UpdateTime TEXT NOT NULL)") == SQLITE_OK);
    }
    if (withBindingTable)
    {
        CHECK(raw.Exec("CREATE TABLE t_binding ("
                       "TerminalSequence TEXT NOT NULL PRIMARY KEY, ShortCode TEXT NOT NULL, HouseNo TEXT NOT NULL,"
                       "LanSecretKey TEXT, PinNo TEXT, HostControlMode TEXT, createTime TEXT NOT NULL,"
                       "UpdateTime TEXT NOT NULL)") == SQLITE_OK);
    }
}

void InsertLegacyDevice(RawDatabase & raw, int hapId, const std::string & deviceNo, const std::string & name,
                        const std::string & typeNo, const std::string & subTypeNo, const std::string & terminal,
                        int routeNum, int isOnline, const std::string & houseNo)
{
    const std::string sql =
        "INSERT INTO t_hapdevice (HapId, DeviceNo, DeviceName, DeviceTypeNo, DeviceSubTypeNo, HostSequence, "
        "TerminalSequence, RouteNum, IsOnline, HouseNo, RoomNo, Value, CreateTime, UpdateTime) VALUES (" +
        std::to_string(hapId) + ", " + SqlTextLiteral(deviceNo) + ", " + SqlTextLiteral(name) + ", " +
        SqlTextLiteral(typeNo) + ", " + SqlTextLiteral(subTypeNo) + ", " + SqlTextLiteral("host-seq") + ", " +
        SqlTextLiteral(terminal) + ", " + std::to_string(routeNum) + ", " + std::to_string(isOnline) + ", " +
        SqlTextLiteral(houseNo) + ", " + SqlTextLiteral("room-1") + ", " + SqlTextLiteral("{}") + ", " +
        SqlTextLiteral("2025-01-01 00:00:00") + ", " + SqlTextLiteral("2025-01-01 00:00:00") + ")";
    CHECK(raw.Exec(sql) == SQLITE_OK);
}

void InsertLegacyGroup(RawDatabase & raw, int hapId, const std::string & groupNo, const std::string & name,
                       const std::string & groupType, int isOnline, const std::string & houseNo)
{
    const std::string sql =
        "INSERT INTO t_hapdevicegroup (HapId, DeviceGroupNo, DeviceGroupName, DeviceGroupType, IsOnline, HouseNo, "
        "RoomNo, Value, HostSequence, CreateTime, UpdateTime) VALUES (" +
        std::to_string(hapId) + ", " + SqlTextLiteral(groupNo) + ", " + SqlTextLiteral(name) + ", " +
        SqlTextLiteral(groupType) + ", " + std::to_string(isOnline) + ", " + SqlTextLiteral(houseNo) + ", " +
        SqlTextLiteral("room-1") + ", " + SqlTextLiteral("{}") + ", " + SqlTextLiteral("host-seq") + ", " +
        SqlTextLiteral("2025-01-01 00:00:00") + ", " + SqlTextLiteral("2025-01-01 00:00:00") + ")";
    CHECK(raw.Exec(sql) == SQLITE_OK);
}

void InsertLegacyBinding(RawDatabase & raw)
{
    CHECK(raw.Exec("INSERT INTO t_binding (TerminalSequence, ShortCode, HouseNo, LanSecretKey, PinNo, HostControlMode, "
                   "createTime, UpdateTime) VALUES ('term-bind', '12345678', 'house-1', 'lan-secret', '66773602', "
                   "'auto', '2025-01-01 00:00:00', '2025-01-01 00:00:00')") == SQLITE_OK);
}

dxh::model::SourceKey MakeDeviceSourceKey(const std::string & houseNo, const std::string & terminal, uint32_t routeNum,
                                          const std::string & deviceNo)
{
    dxh::model::SourceKey key;
    key.kind             = EntityKind::kDevice;
    key.houseNo          = houseNo;
    key.terminalSequence = terminal;
    key.routeNum         = routeNum;
    key.objectNo         = deviceNo;
    return key;
}

dxh::model::SourceKey MakeGroupSourceKey(const std::string & houseNo, const std::string & groupNo)
{
    dxh::model::SourceKey key;
    key.kind    = EntityKind::kGroup;
    key.houseNo = houseNo;
    key.objectNo = groupNo;
    return key;
}

void TestLegacyHomeKitImportImportsDevicesAndGroups()
{
    TempFile legacy;
    CreateLegacyHomeKitDatabase(legacy.path, true, true);
    {
        RawDatabase raw(legacy.path);
        InsertLegacyDevice(raw, 1, "dev-lamp", "Legacy Lamp", "1-001", "1-001-001", "term-1", 1, 1, "house-1");
        InsertLegacyDevice(raw, 2, "dev-temp", "Legacy Temp", "7-001", "7-001-001", "term-1", 2, 0, "house-1");
        InsertLegacyDevice(raw, 3, "dev-rgb", "Legacy RGB", "3-004", "3-004-001", "term-1", 3, 1, "house-1");
        InsertLegacyGroup(raw, 10, "group-1", "Legacy Group", "FA", 1, "house-1");
        InsertLegacyGroup(raw, 11, "group-2", "Legacy Light Group", "Light", 0, "house-1");
        InsertLegacyBinding(raw);
        // Old raw state JSON that must NOT be imported as a fresh reading.
        CHECK(raw.Exec("UPDATE t_hapdevice SET Value = '{\"switch\":\"on\",\"online\":true}' WHERE HapId = 1") ==
              SQLITE_OK);
    }

    TempFile storeFile;
    StateStore store;
    CHECK_OK(store.Open(storeFile.path));
    if (!store.IsOpen())
    {
        return;
    }

    dxh::host::LegacyHomeKitImportOptions options;
    int generated = 0;
    options.stableUidFactory = [&generated]() -> std::optional<StableUid> {
        ++generated;
        if (generated > 250)
        {
            return std::nullopt;
        }
        return Uid(static_cast<uint8_t>(generated));
    };

    dxh::host::LegacyHomeKitImportReport report;
    CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, report));
    CHECK(report.deviceRows == 3);
    CHECK(report.groupRows == 2);
    CHECK(report.bindingRows == 1);
    CHECK(report.groupTablePresent);
    CHECK(report.bindingTablePresent);
    CHECK(report.devicesImported == 3);
    CHECK(report.groupsImported == 2);
    CHECK(report.devicesUnknownProfile == 0);
    CHECK(report.groupsUnknownProfile == 0);
    CHECK(report.devicesSkippedInvalid == 0);
    CHECK(report.groupsSkippedInvalid == 0);
    CHECK(report.devicesAlreadyImported == 0);
    CHECK(report.devicesLinkedExisting == 0);
    CHECK(generated == 5);
    CHECK(report.warnings.empty());

    std::optional<EntityRecord> lamp;
    const dxh::model::SourceKey lampKey = MakeDeviceSourceKey("house-1", "term-1", 1, "dev-lamp");
    CHECK_OK(store.LoadEntityBySourceKey(lampKey, lamp));
    CHECK(lamp.has_value());
    if (lamp.has_value())
    {
        CHECK(lamp->stableUid == Uid(1));
        CHECK(lamp->kind == EntityKind::kDevice);
        CHECK(lamp->name == "Legacy Lamp");
        CHECK(lamp->profile == ProfileId::kOnOffLight);
        CHECK(lamp->profileRevision == 1);
        CHECK(lamp->online == OnlineState::kUnknown);
        CHECK(lamp->availability == dxh::model::Availability::kStale);
        CHECK(lamp->present);
        CHECK(lamp->sourceTypeNo == "1-001");
        CHECK(lamp->sourceSubTypeNo == "1-001-001");
        CHECK(lamp->model.empty());
        CHECK(lamp->firmware.empty());
        CHECK(lamp->hostEpoch.empty());
        CHECK(lamp->revision == 0);
        // Neither the old Value JSON nor the old online bit was imported.
        CHECK(lamp->state == dxh::model::EntityState{});
    }

    std::optional<EntityRecord> lightGroup;
    const dxh::model::SourceKey groupKey = MakeGroupSourceKey("house-1", "group-1");
    CHECK_OK(store.LoadEntityBySourceKey(groupKey, lightGroup));
    CHECK(lightGroup.has_value());
    if (lightGroup.has_value())
    {
        CHECK(lightGroup->stableUid == Uid(4));
        CHECK(lightGroup->kind == EntityKind::kGroup);
        CHECK(lightGroup->name == "Legacy Group");
        CHECK(lightGroup->profile == ProfileId::kOnOffGroup);
        CHECK(lightGroup->profileRevision == 1);
        CHECK(lightGroup->online == OnlineState::kUnknown);
        CHECK(lightGroup->availability == dxh::model::Availability::kStale);
        CHECK(lightGroup->sourceTypeNo == "FA");
        CHECK(lightGroup->sourceSubTypeNo.empty());
        CHECK(lightGroup->sourceKey == groupKey);
        CHECK(lightGroup->state == dxh::model::EntityState{});
    }

    std::optional<dxh::host::StoredLegacyHomeKitImport> mapping;
    CHECK_OK(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 1, mapping));
    CHECK(mapping.has_value());
    if (mapping.has_value())
    {
        CHECK(mapping->stableUid == Uid(1));
    }
    CHECK_OK(store.LoadLegacyHomeKitImport(EntityKind::kGroup, 10, mapping));
    CHECK(mapping.has_value());
    if (mapping.has_value())
    {
        CHECK(mapping->stableUid == Uid(4));
    }
    std::vector<dxh::host::StoredLegacyHomeKitImport> ledger;
    CHECK_OK(store.LoadLegacyHomeKitImports(ledger));
    CHECK(ledger.size() == 5);

    // The old database is opened read-only: no new tables, rows, or schema.
    {
        RawDatabase raw(legacy.path);
        CHECK(raw.Scalar("SELECT count(*) FROM t_hapdevice") == 3);
        CHECK(raw.Scalar("SELECT count(*) FROM t_hapdevicegroup") == 2);
        CHECK(raw.Scalar("SELECT count(*) FROM t_binding") == 1);
        CHECK(raw.Scalar("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN "
                         "('entity', 'schema_migration', 'legacy_homekit_import')") == 0);
        CHECK(raw.Scalar("SELECT count(*) FROM t_hapdevice WHERE HapId = 1 AND Value LIKE '%switch%'") == 1);
    }

    // A second run is a pure no-op: same five stableUids, no new UID generation.
    dxh::host::LegacyHomeKitImportReport again;
    CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, again));
    CHECK(again.deviceRows == 3);
    CHECK(again.groupRows == 2);
    CHECK(again.devicesImported == 0);
    CHECK(again.groupsImported == 0);
    CHECK(again.devicesAlreadyImported == 3);
    CHECK(again.groupsAlreadyImported == 2);
    CHECK(again.devicesLinkedExisting == 0);
    CHECK(generated == 5);
    std::vector<EntityRecord> entities;
    CHECK_OK(store.LoadEntities(entities));
    CHECK(entities.size() == 5);
    CHECK_OK(store.LoadEntityBySourceKey(lampKey, lamp));
    CHECK(lamp.has_value());
    if (lamp.has_value())
    {
        CHECK(lamp->stableUid == Uid(1));
    }

    // Factory reset deletes the entities and, through ON DELETE CASCADE, the
    // legacy ledger: the reset really discards all endpointId/identity history.
    CHECK_OK(store.ResetForFactoryReset());
    CHECK_OK(store.LoadLegacyHomeKitImports(ledger));
    CHECK(ledger.empty());
    CHECK_ERROR(store.LoadEntityBySourceKey(lampKey, lamp), StateStoreErrorCode::kNotFound);
    CHECK(!lamp.has_value());
    CHECK_OK(store.Close());
}

void TestLegacyHomeKitImportLinksExistingSourceKey()
{
    TempFile legacy;
    CreateLegacyHomeKitDatabase(legacy.path, false, false);
    {
        RawDatabase raw(legacy.path);
        InsertLegacyDevice(raw, 21, "dev-existing", "Old Name", "3-004", "3-004-001", "term-9", 9, 1, "house-9");
    }

    TempFile storeFile;
    StateStore store;
    CHECK_OK(store.Open(storeFile.path));

    EntityRecord existing                         = MakeMinimalRecord(150);
    existing.sourceKey.kind                       = EntityKind::kDevice;
    existing.sourceKey.houseNo                    = "house-9";
    existing.sourceKey.terminalSequence           = "term-9";
    existing.sourceKey.routeNum                   = 9;
    existing.sourceKey.objectNo                   = "dev-existing";
    existing.name                                 = "New Cloud Name";
    existing.profile                              = ProfileId::kColorLight;
    existing.profileRevision                      = 9;
    existing.online                               = OnlineState::kOnline;
    existing.availability                         = dxh::model::Availability::kFresh;
    existing.state.onOff                          = true;
    CHECK_OK(store.SaveEntity(existing));

    dxh::host::LegacyHomeKitImportOptions options;
    int generated = 0;
    options.stableUidFactory = [&generated]() -> std::optional<StableUid> {
        ++generated;
        return Uid(static_cast<uint8_t>(generated + 40));
    };

    dxh::host::LegacyHomeKitImportReport report;
    CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, report));
    CHECK(report.deviceRows == 1);
    CHECK(report.devicesImported == 0);
    CHECK(report.devicesLinkedExisting == 1);
    CHECK(report.devicesAlreadyImported == 0);
    CHECK(generated == 0);

    std::optional<EntityRecord> loaded;
    CHECK_OK(store.LoadEntity(Uid(150), loaded));
    CHECK(loaded.has_value());
    if (loaded.has_value())
    {
        CHECK(SameRecord(WithoutSessionFields(existing), *loaded));
    }
    std::optional<dxh::host::StoredLegacyHomeKitImport> mapping;
    CHECK_OK(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 21, mapping));
    CHECK(mapping.has_value());
    if (mapping.has_value())
    {
        CHECK(mapping->stableUid == Uid(150));
    }
    uint64_t count = 0;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);

    // Re-import: now the ledger exists, so the row is merely already-imported.
    dxh::host::LegacyHomeKitImportReport again;
    CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, again));
    CHECK(again.devicesAlreadyImported == 1);
    CHECK(again.devicesLinkedExisting == 0);
    CHECK(again.devicesImported == 0);
    CHECK(generated == 0);
    CHECK_OK(store.Close());
}

void TestLegacyHomeKitImportUnknownProfileAndMissingGroupTable()
{
    {
        TempFile legacy;
        CreateLegacyHomeKitDatabase(legacy.path, false, false);
        {
            RawDatabase raw(legacy.path);
            InsertLegacyDevice(raw, 31, "dev-unknown", "Unknown Thing", "99-999", "99-999-001", "term-3", 3, 1,
                               "house-3");
        }

        TempFile storeFile;
        StateStore store;
        CHECK_OK(store.Open(storeFile.path));
        dxh::host::LegacyHomeKitImportOptions options;
        options.stableUidFactory = []() -> std::optional<StableUid> { return Uid(33); };

        dxh::host::LegacyHomeKitImportReport report;
        CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, report));
        CHECK(!report.groupTablePresent);
        CHECK(!report.bindingTablePresent);
        CHECK(report.groupRows == 0);
        CHECK(report.bindingRows == 0);
        CHECK(report.deviceRows == 1);
        CHECK(report.devicesImported == 1);
        CHECK(report.devicesUnknownProfile == 1);
        CHECK(!report.warnings.empty());

        std::optional<EntityRecord> entity;
        CHECK_OK(store.LoadEntityBySourceKey(MakeDeviceSourceKey("house-3", "term-3", 3, "dev-unknown"), entity));
        CHECK(entity.has_value());
        if (entity.has_value())
        {
            CHECK(entity->profile == ProfileId::kUnknown);
            CHECK(entity->availability == dxh::model::Availability::kStale);
            CHECK(entity->online == OnlineState::kUnknown);
            CHECK(entity->state == dxh::model::EntityState{});
            CHECK(entity->present);
        }
        CHECK_OK(store.Close());
    }

    {
        TempFile legacy;
        CreateLegacyHomeKitDatabase(legacy.path, true, false);
        {
            RawDatabase raw(legacy.path);
            InsertLegacyGroup(raw, 41, "group-unknown", "Unknown Group", "NOPE", 1, "house-4");
        }
        TempFile storeFile;
        StateStore store;
        CHECK_OK(store.Open(storeFile.path));
        dxh::host::LegacyHomeKitImportOptions options;
        options.stableUidFactory = []() -> std::optional<StableUid> { return Uid(43); };
        dxh::host::LegacyHomeKitImportReport report;
        CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, report));
        CHECK(report.groupTablePresent);
        CHECK(report.groupRows == 1);
        CHECK(report.groupsImported == 1);
        CHECK(report.groupsUnknownProfile == 1);
        std::optional<EntityRecord> group;
        CHECK_OK(store.LoadEntityBySourceKey(MakeGroupSourceKey("house-4", "group-unknown"), group));
        CHECK(group.has_value());
        if (group.has_value())
        {
            CHECK(group->profile == ProfileId::kUnknown);
            CHECK(group->kind == EntityKind::kGroup);
        }
        CHECK_OK(store.Close());
    }
}

void TestLegacyHomeKitImportInvalidRowsAndStrictMode()
{
    TempFile legacy;
    CreateLegacyHomeKitDatabase(legacy.path, false, false);
    {
        RawDatabase raw(legacy.path);
        InsertLegacyDevice(raw, 51, "dev-good", "Good", "1-001", "1-001-001", "term-5", 5, 1, "house-5");
        InsertLegacyDevice(raw, 52, "dev-bad", "Bad", "1-001", "1-001-001", "term-5", -1, 1, "house-5");
    }

    TempFile storeFile;
    StateStore store;
    CHECK_OK(store.Open(storeFile.path));
    dxh::host::LegacyHomeKitImportOptions options;
    options.stableUidFactory = []() -> std::optional<StableUid> { return Uid(55); };
    dxh::host::LegacyHomeKitImportReport report;
    CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, report));
    CHECK(report.deviceRows == 2);
    CHECK(report.devicesImported == 1);
    CHECK(report.devicesSkippedInvalid == 1);
    CHECK(!report.warnings.empty());
    uint64_t count = 0;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);
    std::vector<dxh::host::StoredLegacyHomeKitImport> ledger;
    CHECK_OK(store.LoadLegacyHomeKitImports(ledger));
    CHECK(ledger.size() == 1);

    // Strict mode: the malformed row fails the whole import and leaves no
    // partial entity or ledger row behind.
    TempFile strictFile;
    StateStore strict;
    CHECK_OK(strict.Open(strictFile.path));
    dxh::host::LegacyHomeKitImportOptions strictOptions = options;
    strictOptions.skipInvalidRows                         = false;
    dxh::host::LegacyHomeKitImportReport strictReport;
    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(strict, legacy.path, strictOptions, strictReport),
                StateStoreErrorCode::kCorruptData);
    CHECK_OK(strict.CountEntities(count));
    CHECK(count == 0);
    CHECK_OK(strict.LoadLegacyHomeKitImports(ledger));
    CHECK(ledger.empty());
    CHECK(!strict.InTransaction());
    CHECK_OK(strict.Close());
    CHECK_OK(store.Close());
}

void TestLegacyHomeKitImportRollsBackOnUidFailureAndRetries()
{
    TempFile legacy;
    CreateLegacyHomeKitDatabase(legacy.path, false, false);
    {
        RawDatabase raw(legacy.path);
        InsertLegacyDevice(raw, 61, "dev-a", "A", "1-001", "1-001-001", "term-6", 6, 1, "house-6");
        InsertLegacyDevice(raw, 62, "dev-b", "B", "1-001", "1-001-001", "term-6", 7, 1, "house-6");
    }

    TempFile storeFile;
    StateStore store;
    CHECK_OK(store.Open(storeFile.path));
    int calls = 0;
    dxh::host::LegacyHomeKitImportOptions failingOptions;
    failingOptions.stableUidFactory = [&calls]() -> std::optional<StableUid> {
        ++calls;
        if (calls == 1)
        {
            return Uid(61);
        }
        return std::nullopt;
    };

    dxh::host::LegacyHomeKitImportReport report;
    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, failingOptions, report),
                StateStoreErrorCode::kUidGenerationFailed);
    uint64_t count = 99;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 0);
    std::vector<dxh::host::StoredLegacyHomeKitImport> ledger;
    CHECK_OK(store.LoadLegacyHomeKitImports(ledger));
    CHECK(ledger.empty());
    CHECK(!store.InTransaction());

    int generated = 70;
    dxh::host::LegacyHomeKitImportOptions retryOptions;
    retryOptions.stableUidFactory = [&generated]() -> std::optional<StableUid> {
        ++generated;
        return Uid(static_cast<uint8_t>(generated));
    };
    dxh::host::LegacyHomeKitImportReport retryReport;
    CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, retryOptions, retryReport));
    CHECK(retryReport.devicesImported == 2);
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 2);
    CHECK_OK(store.LoadLegacyHomeKitImports(ledger));
    CHECK(ledger.size() == 2);
    CHECK_OK(store.Close());
}

void TestLegacyHomeKitImportDuplicateSourceKeysShareOneEntity()
{
    TempFile legacy;
    CreateLegacyHomeKitDatabase(legacy.path, false, false);
    {
        RawDatabase raw(legacy.path);
        InsertLegacyDevice(raw, 91, "dev-dup", "First", "1-001", "1-001-001", "term-9", 9, 1, "house-9");
        InsertLegacyDevice(raw, 92, "dev-dup", "Second", "1-001", "1-001-001", "term-9", 9, 1, "house-9");
    }
    TempFile storeFile;
    StateStore store;
    CHECK_OK(store.Open(storeFile.path));
    int generated = 0;
    dxh::host::LegacyHomeKitImportOptions options;
    options.stableUidFactory = [&generated]() -> std::optional<StableUid> {
        ++generated;
        return Uid(91);
    };
    dxh::host::LegacyHomeKitImportReport report;
    CHECK_OK(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, report));
    CHECK(report.deviceRows == 2);
    CHECK(report.devicesImported == 1);
    CHECK(report.devicesLinkedExisting == 1);
    CHECK(generated == 1);
    uint64_t count = 0;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 1);
    std::optional<dxh::host::StoredLegacyHomeKitImport> first;
    std::optional<dxh::host::StoredLegacyHomeKitImport> second;
    CHECK_OK(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 91, first));
    CHECK_OK(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 92, second));
    CHECK(first.has_value());
    CHECK(second.has_value());
    if (first.has_value() && second.has_value())
    {
        CHECK(first->stableUid == second->stableUid);
        CHECK(first->stableUid == Uid(91));
    }
    CHECK_OK(store.Close());
}

void TestLegacyHomeKitImportGuardsAndErrors()
{
    dxh::host::LegacyHomeKitImportOptions options;
    options.stableUidFactory = []() -> std::optional<StableUid> { return Uid(81); };
    dxh::host::LegacyHomeKitImportReport report;

    StateStore closed;
    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(closed, "/tmp/does-not-matter", options, report),
                StateStoreErrorCode::kNotOpen);

    TempFile legacy;
    CreateLegacyHomeKitDatabase(legacy.path, false, false);
    {
        RawDatabase raw(legacy.path);
        InsertLegacyDevice(raw, 81, "dev-guard", "Guard", "1-001", "1-001-001", "term-8", 8, 1, "house-8");
    }

    TempFile storeFile;
    StateStore store;
    CHECK_OK(store.Open(storeFile.path));

    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(store, "", options, report),
                StateStoreErrorCode::kInvalidArgument);
    dxh::host::LegacyHomeKitImportOptions noFactory;
    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, noFactory, report),
                StateStoreErrorCode::kInvalidArgument);
    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(store, storeFile.path, options, report),
                StateStoreErrorCode::kInvalidArgument);

    CHECK_OK(store.BeginTransaction());
    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(store, legacy.path, options, report),
                StateStoreErrorCode::kTransactionError);
    CHECK_OK(store.RollbackTransaction());

    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(store, "/this/path/does/not/exist/legacy.db", options, report),
                StateStoreErrorCode::kOpenFailed);

    TempFile garbage;
    {
        std::FILE * rawFile = std::fopen(garbage.path.c_str(), "wb");
        CHECK(rawFile != nullptr);
        if (rawFile != nullptr)
        {
            std::fputs("this is definitely not sqlite", rawFile);
            std::fclose(rawFile);
        }
    }
    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(store, garbage.path, options, report),
                StateStoreErrorCode::kSchemaError);

    TempFile unrelated;
    {
        RawDatabase raw(unrelated.path);
        CHECK(raw.Exec("CREATE TABLE unrelated (x INTEGER)") == SQLITE_OK);
    }
    CHECK_ERROR(dxh::host::ImportLegacyHomeKitDatabase(store, unrelated.path, options, report),
                StateStoreErrorCode::kSchemaError);

    uint64_t count = 99;
    CHECK_OK(store.CountEntities(count));
    CHECK(count == 0);
    CHECK_OK(store.Close());
}

void TestLegacyImportLedgerAndSourceKeyLookup()
{
    TempFile file;
    StateStore store;
    CHECK_OK(store.Open(file.path));

    EntityRecord record = MakeMinimalRecord(170);
    CHECK_OK(store.SaveEntity(record));

    std::optional<EntityRecord> byKey;
    CHECK_OK(store.LoadEntityBySourceKey(record.sourceKey, byKey));
    CHECK(byKey.has_value());
    if (byKey.has_value())
    {
        CHECK(SameRecord(WithoutSessionFields(record), *byKey));
    }

    dxh::model::SourceKey missing = record.sourceKey;
    missing.objectNo               = "object-absent";
    byKey                          = record;
    CHECK_ERROR(store.LoadEntityBySourceKey(missing, byKey), StateStoreErrorCode::kNotFound);
    CHECK(!byKey.has_value());

    dxh::model::SourceKey badKind = record.sourceKey;
    badKind.kind                  = static_cast<EntityKind>(9);
    CHECK_ERROR(store.LoadEntityBySourceKey(badKind, byKey), StateStoreErrorCode::kInvalidArgument);

    dxh::host::StoredLegacyHomeKitImport entry;
    entry.kind      = EntityKind::kDevice;
    entry.legacyId  = 77;
    entry.stableUid = Uid(200);
    CHECK_ERROR(store.SaveLegacyHomeKitImport(entry), StateStoreErrorCode::kConstraintViolation);

    entry.stableUid = record.stableUid;
    CHECK_OK(store.SaveLegacyHomeKitImport(entry));
    std::optional<dxh::host::StoredLegacyHomeKitImport> ledger;
    CHECK_OK(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 77, ledger));
    CHECK(ledger.has_value());
    if (ledger.has_value())
    {
        CHECK(ledger->kind == EntityKind::kDevice);
        CHECK(ledger->legacyId == 77);
        CHECK(ledger->stableUid == record.stableUid);
    }

    ledger = entry;
    CHECK_ERROR(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 78, ledger), StateStoreErrorCode::kNotFound);
    CHECK(!ledger.has_value());
    CHECK_ERROR(store.LoadLegacyHomeKitImport(EntityKind::kGroup, 77, ledger), StateStoreErrorCode::kNotFound);
    ledger = entry;
    CHECK_ERROR(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 0, ledger), StateStoreErrorCode::kInvalidArgument);

    dxh::host::StoredLegacyHomeKitImport rebind = entry;
    rebind.stableUid                            = Uid(201);
    CHECK_ERROR(store.SaveLegacyHomeKitImport(rebind), StateStoreErrorCode::kInvalidArgument);
    dxh::host::StoredLegacyHomeKitImport invalid = entry;
    invalid.legacyId                             = 0;
    CHECK_ERROR(store.SaveLegacyHomeKitImport(invalid), StateStoreErrorCode::kInvalidArgument);
    invalid            = entry;
    invalid.stableUid  = StableUid{};
    CHECK_ERROR(store.SaveLegacyHomeKitImport(invalid), StateStoreErrorCode::kInvalidArgument);
    invalid            = entry;
    invalid.kind       = static_cast<EntityKind>(9);
    CHECK_ERROR(store.SaveLegacyHomeKitImport(invalid), StateStoreErrorCode::kInvalidArgument);
    CHECK_OK(store.SaveLegacyHomeKitImport(entry)); // idempotent resave

    std::vector<dxh::host::StoredLegacyHomeKitImport> ledgerRows;
    CHECK_OK(store.LoadLegacyHomeKitImports(ledgerRows));
    CHECK(ledgerRows.size() == 1);

    // Factory reset deletes the entity; the FK cascade removes its ledger row.
    CHECK_OK(store.ResetForFactoryReset());
    CHECK_OK(store.LoadLegacyHomeKitImports(ledgerRows));
    CHECK(ledgerRows.empty());
    CHECK_ERROR(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 77, ledger), StateStoreErrorCode::kNotFound);
    CHECK(!ledger.has_value());
    CHECK_OK(store.Close());
}

void TestLegacyHomeKitStartupImportHelper()
{
    // Absent env / empty legacy path: explicit no-op. It must not open or
    // create the StateStore file and must not call the stableUid factory.
    {
        TempFile untouchedStore;
        std::remove(untouchedStore.path.c_str());
        std::remove((untouchedStore.path + "-wal").c_str());
        std::remove((untouchedStore.path + "-shm").c_str());
        bool called = false;
        dxh::host::LegacyStableUidFactory factory = [&called]() -> std::optional<StableUid> {
            called = true;
            return Uid(1);
        };
        dxh::host::LegacyHomeKitImportReport report;
        CHECK_OK(dxh::host::RunLegacyHomeKitStartupImport(untouchedStore.path, "", factory, report));
        CHECK(!called);
        CHECK(!FileExists(untouchedStore.path));
        CHECK(report.deviceRows == 0);
        CHECK(report.devicesImported == 0);
    }

    TempFile legacy;
    CreateLegacyHomeKitDatabase(legacy.path, false, false);
    {
        RawDatabase raw(legacy.path);
        InsertLegacyDevice(raw, 101, "dev-auto", "Auto Imported", "1-001", "1-001-001", "term-auto", 1, 1,
                           "house-auto");
    }

    TempFile stateFile;
    int generated = 0;
    dxh::host::LegacyStableUidFactory factory = [&generated]() -> std::optional<StableUid> {
        ++generated;
        return Uid(static_cast<uint8_t>(60 + generated));
    };
    dxh::host::LegacyHomeKitImportReport report;
    CHECK_OK(dxh::host::RunLegacyHomeKitStartupImport(stateFile.path, legacy.path, factory, report));
    CHECK(report.deviceRows == 1);
    CHECK(report.devicesImported == 1);
    CHECK(generated == 1);

    const dxh::model::SourceKey key = MakeDeviceSourceKey("house-auto", "term-auto", 1, "dev-auto");
    {
        StateStore store;
        CHECK_OK(store.Open(stateFile.path));
        CHECK(store.SchemaVersion() == StateStore::kSchemaVersion);
        std::optional<EntityRecord> entity;
        CHECK_OK(store.LoadEntityBySourceKey(key, entity));
        CHECK(entity.has_value());
        if (entity.has_value())
        {
            CHECK(entity->stableUid == Uid(61));
            CHECK(entity->name == "Auto Imported");
            CHECK(entity->availability == dxh::model::Availability::kStale);
            CHECK(entity->online == OnlineState::kUnknown);
            CHECK(entity->state == dxh::model::EntityState{});
        }
        std::optional<dxh::host::StoredLegacyHomeKitImport> mapping;
        CHECK_OK(store.LoadLegacyHomeKitImport(EntityKind::kDevice, 101, mapping));
        CHECK(mapping.has_value());
        if (mapping.has_value())
        {
            CHECK(mapping->stableUid == Uid(61));
        }
        uint64_t count = 0;
        CHECK_OK(store.CountEntities(count));
        CHECK(count == 1);
        CHECK_OK(store.Close());
    }

    // Re-running through the same hook hits the v2 StateStore and the ledger:
    // no new UID is generated and the entity is not duplicated.
    dxh::host::LegacyHomeKitImportReport again;
    CHECK_OK(dxh::host::RunLegacyHomeKitStartupImport(stateFile.path, legacy.path, factory, again));
    CHECK(again.devicesAlreadyImported == 1);
    CHECK(again.devicesImported == 0);
    CHECK(generated == 1);

    // Missing legacy file: clear failure and nothing imported into the new
    // StateStore that the hook opened first.
    {
        TempFile freshState;
        dxh::host::LegacyHomeKitImportReport missingReport;
        CHECK_ERROR(dxh::host::RunLegacyHomeKitStartupImport(freshState.path,
                                                             "/this/path/does/not/exist/legacy.db", factory,
                                                             missingReport),
                    StateStoreErrorCode::kOpenFailed);
        StateStore probe;
        CHECK_OK(probe.Open(freshState.path));
        uint64_t count = 99;
        CHECK_OK(probe.CountEntities(count));
        CHECK(count == 0);
        CHECK_OK(probe.Close());
    }

    // A legacy path that is actually a v2 StateStore has no t_hapdevice:
    // reject it instead of silently pretending the import succeeded.
    {
        TempFile otherState;
        {
            StateStore other;
            CHECK_OK(other.Open(otherState.path));
            CHECK_OK(other.Close());
        }
        TempFile freshState;
        dxh::host::LegacyHomeKitImportReport wrongSchemaReport;
        CHECK_ERROR(dxh::host::RunLegacyHomeKitStartupImport(freshState.path, otherState.path, factory,
                                                             wrongSchemaReport),
                    StateStoreErrorCode::kSchemaError);
    }

    // legacy path == stateStore path is rejected (no self-import).
    {
        dxh::host::LegacyHomeKitImportReport sameFileReport;
        CHECK_ERROR(dxh::host::RunLegacyHomeKitStartupImport(stateFile.path, stateFile.path, factory, sameFileReport),
                    StateStoreErrorCode::kInvalidArgument);
        StateStore probe;
        CHECK_OK(probe.Open(stateFile.path));
        uint64_t count = 0;
        CHECK_OK(probe.CountEntities(count));
        CHECK(count == 1);
        CHECK_OK(probe.Close());
    }

    // Missing factory and empty stateStorePath are invalid arguments.
    {
        TempFile freshState;
        dxh::host::LegacyHomeKitImportReport noFactoryReport;
        dxh::host::LegacyStableUidFactory noFactory;
        CHECK_ERROR(dxh::host::RunLegacyHomeKitStartupImport(freshState.path, legacy.path, noFactory, noFactoryReport),
                    StateStoreErrorCode::kInvalidArgument);
        dxh::host::LegacyHomeKitImportReport noStateReport;
        CHECK_ERROR(dxh::host::RunLegacyHomeKitStartupImport("", legacy.path, factory, noStateReport),
                    StateStoreErrorCode::kInvalidArgument);
    }

    // Through the same startup hook a v1 StateStore is migrated (with its
    // backup) by the helper's Open before the legacy import runs; the
    // pre-existing entity survives and the imported one is added.
    {
        TempFile legacy2;
        CreateLegacyHomeKitDatabase(legacy2.path, false, false);
        {
            RawDatabase raw(legacy2.path);
            InsertLegacyDevice(raw, 111, "dev-v1", "From V1 Store", "1-001", "1-001-001", "term-v1", 1, 1,
                               "house-v1");
        }
        TempFile stateV1;
        {
            StateStore seed;
            CHECK_OK(seed.Open(stateV1.path));
            CHECK_OK(seed.SaveEntity(MakeMinimalRecord(200)));
            CHECK_OK(seed.Close());
        }
        DowngradeDatabaseToSchemaV1(stateV1.path);
        const std::string backupPath = StateStore::MigrationBackupPath(stateV1.path, 1);
        std::remove(backupPath.c_str());

        int generated2 = 0;
        dxh::host::LegacyStableUidFactory factory2 = [&generated2]() -> std::optional<StableUid> {
            ++generated2;
            return Uid(static_cast<uint8_t>(210 + generated2));
        };
        dxh::host::LegacyHomeKitImportReport report2;
        CHECK_OK(dxh::host::RunLegacyHomeKitStartupImport(stateV1.path, legacy2.path, factory2, report2));
        CHECK(report2.devicesImported == 1);
        CHECK(generated2 == 1);
        CHECK(FileExists(backupPath));
        {
            StateStore upgraded;
            CHECK_OK(upgraded.Open(stateV1.path));
            CHECK(upgraded.SchemaVersion() == StateStore::kSchemaVersion);
            uint64_t count = 0;
            CHECK_OK(upgraded.CountEntities(count));
            CHECK(count == 2);
            std::optional<EntityRecord> imported;
            CHECK_OK(upgraded.LoadEntityBySourceKey(MakeDeviceSourceKey("house-v1", "term-v1", 1, "dev-v1"), imported));
            CHECK(imported.has_value());
            if (imported.has_value())
            {
                CHECK(imported->stableUid == Uid(211));
            }
            CHECK_OK(upgraded.Close());
        }
        std::remove(backupPath.c_str());
    }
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
    TestReopenPersistenceAndSessionMark();
    TestSchemaErrorsAndCorruption();
    TestInvalidArgumentsAndClosedStore();
    TestFactoryReset();
    TestLoadedRecordsReenterCatalogUnderNewEpoch();
    TestSchemaV2MigrationWithBackupAndIdempotence();
    TestSchemaV2MigrationFailureRollsBackAndRetries();
    TestSchemaMigrationPreflightAndBackupFailure();
    TestSchemaMigrationVersionSequenceValidation();
    TestLegacyHomeKitImportImportsDevicesAndGroups();
    TestLegacyHomeKitImportLinksExistingSourceKey();
    TestLegacyHomeKitImportUnknownProfileAndMissingGroupTable();
    TestLegacyHomeKitImportInvalidRowsAndStrictMode();
    TestLegacyHomeKitImportRollsBackOnUidFailureAndRetries();
    TestLegacyHomeKitImportDuplicateSourceKeysShareOneEntity();
    TestLegacyHomeKitImportGuardsAndErrors();
    TestLegacyImportLedgerAndSourceKeyLookup();
    TestLegacyHomeKitStartupImportHelper();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
