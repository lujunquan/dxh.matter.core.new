/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-independent DUWI cloud state mapper
 * (src/host/DeviceStateMapper.h/.cpp). Synthetic duwi::Device and
 * duwi::DeviceGroup records only: no network, no credentials, no SQLite.
 * Every cloud JSON value is a hand-written fake payload.
 *
 * Manual build & run (no SDK, no OpenSSL; JsonValue.cpp + model only):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -Isrc \
 *       tests/test_state_mapper.cpp src/host/DeviceStateMapper.cpp \
 *       src/duwi/JsonValue.cpp src/model/EntityTypes.cpp \
 *       src/model/UnitConversions.cpp src/model/ProfileValidation.cpp \
 *       -o out/tests/test_state_mapper
 *   ./out/tests/test_state_mapper
 *
 * macOS and Linux (clang++ or g++). The command is identical except for the
 * compiler name.
 *
 * Coverage:
 *   - all 38 device type numbers (1-001..9-002), all 14 device group types,
 *     all six 9-002 remote subtypes and both 4-001/4-002 binary subtypes;
 *   - every canonical EntityState field at least one positive assertion:
 *     onOff, brightnessPercent, colorTemperatureKelvin, color, liftPercent,
 *     targetLiftPercent, tiltDegrees, targetTiltDegrees, windowMotion,
 *     temperatureCentiC, targetTemperatureCentiC, humidityBasisPoints,
 *     illuminanceLux, co2Ppm, tvocUgM3, pm25UgM3, pm10UgM3, iaqValue,
 *     airQuality, occupied, motionDetected, hvacMode, ventilationMode;
 *   - mixed JSON field types, wrong types, invalid enums, out-of-range and
 *     non-finite numbers, null/missing fields, unknown keys;
 *   - profile-driven partial updates (Apply, Merge and Map...Value) where missing
 *     fields never overwrite existing values and errors leave the target
 *     state unchanged;
 *   - every ProfileId enumerator is handled (unknown profile fails).
 */

#include <cmath>
#include <cstdio>
#include <optional>
#include <set>
#include <string>

#include "duwi/JsonValue.h"
#include "host/DeviceStateMapper.h"
#include "model/EntityTypes.h"
#include "model/ProfileValidation.h"
#include "model/UnitConversions.h"

namespace {

using dxh::duwi::Device;
using dxh::duwi::DeviceGroup;
using dxh::duwi::JsonValue;
using dxh::host::ApplyDeviceValue;
using dxh::host::ApplyGroupValue;
using dxh::host::MapDevice;
using dxh::host::MapDeviceValue;
using dxh::host::MapGroup;
using dxh::host::MapGroupValue;
using dxh::host::MappedEntity;
using dxh::host::MergeDeviceValue;
using dxh::host::MergeGroupValue;
using dxh::host::StateMapError;
using dxh::host::StateMapErrorCode;
using dxh::host::StateMapResult;
using dxh::model::AirQualityLevel;
using dxh::model::EntityKind;
using dxh::model::EntityState;
using dxh::model::HsvColor;
using dxh::model::HvacMode;
using dxh::model::ProfileId;
using dxh::model::VentilationMode;
using dxh::model::WindowMotion;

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

#define CHECK(expression) Check((expression), #expression, __FILE__, __LINE__)

JsonValue Json(const char * text)
{
    std::string error;
    const std::optional<JsonValue> parsed = JsonValue::Parse(text, &error);
    if (!parsed.has_value())
    {
        ++gChecks;
        ++gFailures;
        std::fprintf(stderr, "FAIL test JSON does not parse: %s (%s)\n", error.c_str(), text);
        return JsonValue();
    }
    return *parsed;
}

Device MakeDevice(const std::string & typeNo, const std::string & subTypeNo, const char * valueJson, bool online = true)
{
    Device device;
    device.deviceNo       = "dev-" + typeNo + (subTypeNo.empty() ? std::string() : "-" + subTypeNo);
    device.deviceName     = "Device " + typeNo;
    device.houseNo        = "house-1";
    device.terminalSequence = "terminal-1";
    device.routeNum       = 7;
    device.isOnline       = online;
    device.deviceTypeNo   = typeNo;
    device.deviceSubTypeNo = subTypeNo;
    device.value          = Json(valueJson);
    return device;
}

DeviceGroup MakeGroup(const std::string & groupType, const char * valueJson)
{
    DeviceGroup group;
    group.deviceGroupNo   = "group-" + groupType;
    group.deviceGroupName = "Group " + groupType;
    group.houseNo         = "house-2";
    group.deviceGroupType = groupType;
    group.value           = Json(valueJson);
    return group;
}

/// Maps a device and fails the test (with a diagnostic) when it did not map.
MappedEntity MapDeviceOk(const std::string & typeNo, const std::string & subTypeNo, const char * valueJson,
                         bool online = true)
{
    const StateMapResult<MappedEntity> mapped = MapDevice(MakeDevice(typeNo, subTypeNo, valueJson, online));
    ++gChecks;
    if (!mapped.ok())
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL MapDeviceOk(%s/%s): %s\n", typeNo.c_str(), subTypeNo.c_str(),
                     mapped.error.ToString().c_str());
        return MappedEntity{};
    }
    return mapped.value;
}

EntityState StateOf(const std::string & typeNo, const std::string & subTypeNo, const char * valueJson)
{
    return MapDeviceOk(typeNo, subTypeNo, valueJson).state;
}

bool DeviceErrorIs(const std::string & typeNo, const std::string & subTypeNo, const char * valueJson,
                   StateMapErrorCode code, const char * field)
{
    const StateMapResult<MappedEntity> mapped = MapDevice(MakeDevice(typeNo, subTypeNo, valueJson));
    if (mapped.ok())
    {
        return false;
    }
    if (mapped.error.code != code)
    {
        return false;
    }
    if (field != nullptr && mapped.error.field != field)
    {
        return false;
    }
    return true;
}

bool AirQualityIs(const std::string & typeNo, const std::string & subTypeNo, const char * valueJson,
                  AirQualityLevel expected)
{
    const EntityState state = StateOf(typeNo, subTypeNo, valueJson);
    return state.airQuality.has_value() && *state.airQuality == expected;
}

const char * SampleValue(ProfileId profile)
{
    switch (profile)
    {
    case ProfileId::kOnOffLight:
    case ProfileId::kSwitch:
    case ProfileId::kOutlet:
        return R"({"switch":"on"})";
    case ProfileId::kDimmableLight:
        return R"({"switch":"on","light":42})";
    case ProfileId::kColorTemperatureOnlyLight:
        return R"({"switch":"on","color_temp":2700})";
    case ProfileId::kDimmableColorTemperatureLight:
        return R"({"switch":"on","light":70,"color_temp":4000})";
    case ProfileId::kColorLight:
        return R"({"switch":"on","color":{"h":120,"s":80,"v":55}})";
    case ProfileId::kWindowCoveringPosition:
        return R"({"control":"stop","control_percent":40})";
    case ProfileId::kWindowCoveringBinary:
        return R"({"control":"open"})";
    case ProfileId::kWindowCoveringHorizontalTilt:
        return R"({"control":"stop","control_percent":50,"angle_degree":120})";
    case ProfileId::kWindowCoveringVerticalTilt:
        return R"({"control":"stop","control_percent":50,"light_angle":60})";
    case ProfileId::kWindowOpener:
        return R"({"control":"close","control_percent":0})";
    case ProfileId::kThermostat:
        return R"({"ac_switch":"on","ac_mode":"cold","ac_set_temp":26.5,"ac_real_temp":24.25})";
    case ProfileId::kHeater:
        return R"({"fh_switch":"on","fh_set_temp":22.5,"fh_real_temp":21})";
    case ProfileId::kVentilation:
        return R"({"fa_switch":"on","fa_work_mode":"auto","fa_real_temp":23.5,"fa_real_humidity":45.5,"co2_value":800,"pm25_value":12.5})";
    case ProfileId::kTemperatureSensor:
        return R"({"temp_value":-5.25})";
    case ProfileId::kHumiditySensor:
        return R"({"humidity_value":50.25})";
    case ProfileId::kLightSensor:
        return R"({"bright_value":123.5})";
    case ProfileId::kCarbonDioxideSensor:
        return R"({"co2_value":1200})";
    case ProfileId::kAirQualitySensor:
        return R"({"iaq_value":1.5})";
    case ProfileId::kOccupancySensor:
        return R"({"human_state":true})";
    case ProfileId::kMotionSensor:
        return R"({"trigger_state":false})";
    case ProfileId::kMultiParameterSensor:
        return R"({"temp_value":24.3,"humidity_value":55.5,"co2_value":900,"tvoc_value":0.7,"pm25_value":12,"pm10_value":20,"iaq_value":1.8})";
    case ProfileId::kRemoteSwitch:
    case ProfileId::kRemoteLight:
    case ProfileId::kRemoteWindow:
        return R"({})";
    case ProfileId::kOnOffGroup:
        return R"({"fa_switch":"on"})";
    case ProfileId::kUnknown:
        break;
    }
    return R"({})";
}

struct DeviceCase
{
    const char * typeNo;
    const char * subTypeNo;
    ProfileId profile;
};

const DeviceCase kDeviceCases[] = {
    { "1-001", "", ProfileId::kOnOffLight },
    { "1-002", "", ProfileId::kOutlet },
    { "1-003", "", ProfileId::kSwitch },
    { "1-004", "", ProfileId::kOnOffLight },
    { "1-005", "", ProfileId::kOutlet },
    { "1-006", "", ProfileId::kSwitch },
    { "3-001", "", ProfileId::kDimmableLight },
    { "3-002", "", ProfileId::kColorTemperatureOnlyLight },
    { "3-003", "", ProfileId::kDimmableColorTemperatureLight },
    { "3-004", "", ProfileId::kColorLight },
    { "3-005", "", ProfileId::kColorLight },
    { "3-006", "", ProfileId::kColorLight },
    { "3-007", "", ProfileId::kOnOffLight },
    { "3-008", "", ProfileId::kOutlet },
    { "3-009", "", ProfileId::kSwitch },
    { "4-001", "", ProfileId::kWindowCoveringPosition },
    { "4-002", "", ProfileId::kWindowCoveringPosition },
    { "4-003", "", ProfileId::kWindowCoveringHorizontalTilt },
    { "4-004", "", ProfileId::kWindowCoveringVerticalTilt },
    { "4-005", "", ProfileId::kWindowOpener },
    { "5-001", "", ProfileId::kThermostat },
    { "5-002", "", ProfileId::kHeater },
    { "5-003", "", ProfileId::kVentilation },
    { "6-001", "", ProfileId::kMultiParameterSensor },
    { "6-002", "", ProfileId::kMultiParameterSensor },
    { "6-003", "", ProfileId::kMultiParameterSensor },
    { "6-004", "", ProfileId::kMultiParameterSensor },
    { "6-005", "", ProfileId::kMultiParameterSensor },
    { "7-001", "", ProfileId::kTemperatureSensor },
    { "7-002", "", ProfileId::kHumiditySensor },
    { "7-003", "", ProfileId::kLightSensor },
    { "7-006", "", ProfileId::kCarbonDioxideSensor },
    { "7-007", "", ProfileId::kAirQualitySensor },
    { "7-008", "", ProfileId::kOccupancySensor },
    { "7-009", "", ProfileId::kMotionSensor },
    { "7-012", "", ProfileId::kMultiParameterSensor },
    { "7-013", "", ProfileId::kOccupancySensor },
    { "9-002", "9-002-004", ProfileId::kRemoteSwitch },
};

struct GroupCase
{
    const char * groupType;
    ProfileId profile;
};

const GroupCase kGroupCases[] = {
    { "Light", ProfileId::kDimmableLight },
    { "Color", ProfileId::kColorTemperatureOnlyLight },
    { "LightColor", ProfileId::kDimmableColorTemperatureLight },
    { "RGB", ProfileId::kColorLight },
    { "RGBW", ProfileId::kColorLight },
    { "RGBCW", ProfileId::kColorLight },
    { "Retractable", ProfileId::kWindowCoveringPosition },
    { "Roller", ProfileId::kWindowCoveringPosition },
    { "Blind", ProfileId::kWindowCoveringHorizontalTilt },
    { "VerticalBlind", ProfileId::kWindowCoveringVerticalTilt },
    { "Breaker", ProfileId::kSwitch },
    { "AC", ProfileId::kThermostat },
    { "FH", ProfileId::kHeater },
    { "FA", ProfileId::kOnOffGroup },
};

void TestDeviceTypeCoverage()
{
    std::set<std::string> coveredTypes;
    for (const DeviceCase & item : kDeviceCases)
    {
        const MappedEntity mapped = MapDeviceOk(item.typeNo, item.subTypeNo, SampleValue(item.profile));
        CHECK(mapped.profile == item.profile);
        CHECK(coveredTypes.insert(item.typeNo).second);
        CHECK(mapped.sourceTypeNo == item.typeNo);
        CHECK(mapped.sourceSubTypeNo == item.subTypeNo);
        CHECK(mapped.kind == EntityKind::kDevice);
        CHECK(mapped.online == dxh::model::OnlineState::kOnline);
        CHECK(mapped.availability == dxh::model::Availability::kFresh);
        CHECK(mapped.name == "Device " + std::string(item.typeNo));
        CHECK(mapped.sourceKey.kind == EntityKind::kDevice);
        CHECK(mapped.sourceKey.houseNo == "house-1");
        CHECK(mapped.sourceKey.terminalSequence == "terminal-1");
        CHECK(mapped.sourceKey.routeNum == 7U);
        CHECK(mapped.sourceKey.objectNo == "dev-" + std::string(item.typeNo) +
                  (std::string(item.subTypeNo).empty() ? std::string() : "-" + std::string(item.subTypeNo)));

        const dxh::model::StateValidationResult validation = dxh::model::ValidateState(mapped.profile, mapped.state);
        CHECK(validation.ok());
        if (!validation.ok())
        {
            std::fprintf(stderr, "state validation failed for %s/%s: %s\n", item.typeNo, item.subTypeNo,
                         validation.reason == nullptr ? "" : validation.reason);
        }
    }
    CHECK(coveredTypes.size() == 38);
}

void TestSpecialSubtypes()
{
    struct RemoteCase
    {
        const char * subTypeNo;
        ProfileId profile;
    };
    const RemoteCase kRemoteCases[] = {
        { "9-002-002", ProfileId::kRemoteWindow },
        { "9-002-003", ProfileId::kRemoteWindow },
        { "9-002-004", ProfileId::kRemoteSwitch },
        { "9-002-005", ProfileId::kRemoteLight },
        { "9-002-012", ProfileId::kRemoteWindow },
        { "9-002-013", ProfileId::kRemoteWindow },
    };
    for (const RemoteCase & item : kRemoteCases)
    {
        const MappedEntity mapped = MapDeviceOk("9-002", item.subTypeNo, R"({"switch":"on"})");
        CHECK(mapped.profile == item.profile);
        // Remote endpoints have no cloud load state (v2 C-05/C-06).
        CHECK(mapped.state == EntityState{});
    }

    const StateMapResult<MappedEntity> badRemote =
        MapDevice(MakeDevice("9-002", "9-002-999", R"({"switch":"on"})"));
    CHECK(!badRemote.ok());
    CHECK(badRemote.error.code == StateMapErrorCode::kUnknownDeviceType);
    CHECK(badRemote.error.field == "deviceTypeNo");
    CHECK(badRemote.error.detail.find("9-002-999") != std::string::npos);

    // The two "no percent" window subtypes are WindowCoveringBinary and only
    // accept the control direction; control_percent must not become a lift.
    struct BinaryWindowCase
    {
        const char * typeNo;
        const char * subTypeNo;
    };
    const BinaryWindowCase kBinaryWindows[] = {
        { "4-001", "4-001-010" },
        { "4-002", "4-002-006" },
    };
    for (const BinaryWindowCase & item : kBinaryWindows)
    {
        const MappedEntity mapped =
            MapDeviceOk(item.typeNo, item.subTypeNo, R"({"control":"open","control_percent":25})");
        CHECK(mapped.profile == ProfileId::kWindowCoveringBinary);
        CHECK(mapped.state.windowMotion.has_value());
        CHECK(mapped.state.windowMotion == std::optional<WindowMotion>(WindowMotion::kOpening));
        CHECK(!mapped.state.liftPercent.has_value());
        CHECK(!mapped.state.targetLiftPercent.has_value());
    }

    // Plain 4-001/4-002 (any other subtype) stays position-aware.
    const MappedEntity plain = MapDeviceOk("4-001", "", R"({"control":"stop","control_percent":33})");
    CHECK(plain.profile == ProfileId::kWindowCoveringPosition);
    CHECK(plain.state.liftPercent == std::optional<uint8_t>(33));
    const MappedEntity other = MapDeviceOk("4-002", "4-002-999", R"({"control_percent":12})");
    CHECK(other.profile == ProfileId::kWindowCoveringPosition);

    const StateMapResult<MappedEntity> unknownType = MapDevice(MakeDevice("8-001", "", R"({})"));
    CHECK(!unknownType.ok());
    CHECK(unknownType.error.code == StateMapErrorCode::kUnknownDeviceType);
    CHECK(unknownType.error.detail.find("8-001") != std::string::npos);
    CHECK(unknownType.error.ToString().find("8-001") != std::string::npos);
}

void TestGroupTypeCoverage()
{
    std::set<std::string> coveredTypes;
    for (const GroupCase & item : kGroupCases)
    {
        const StateMapResult<MappedEntity> mapped = MapGroup(MakeGroup(item.groupType, SampleValue(item.profile)));
        CHECK(mapped.ok());
        if (!mapped.ok())
        {
            std::fprintf(stderr, "MapGroup failed for %s: %s\n", item.groupType, mapped.error.ToString().c_str());
            continue;
        }
        CHECK(mapped.value.kind == EntityKind::kGroup);
        CHECK(mapped.value.profile == item.profile);
        CHECK(coveredTypes.insert(item.groupType).second);
        CHECK(mapped.value.sourceKey.kind == EntityKind::kGroup);
        CHECK(mapped.value.sourceKey.houseNo == "house-2");
        CHECK(mapped.value.sourceKey.terminalSequence.empty());
        CHECK(mapped.value.sourceKey.routeNum == 0U);
        CHECK(mapped.value.sourceKey.objectNo == "group-" + std::string(item.groupType));
        CHECK(mapped.value.name == "Group " + std::string(item.groupType));
        CHECK(mapped.value.online == dxh::model::OnlineState::kUnknown);
        CHECK(mapped.value.availability == dxh::model::Availability::kFresh);
        CHECK(mapped.value.sourceTypeNo == item.groupType);
        CHECK(mapped.value.sourceSubTypeNo.empty());
        CHECK(dxh::model::ValidateState(mapped.value.profile, mapped.value.state).ok());
    }
    CHECK(coveredTypes.size() == 14);

    for (const char * groupType : { "RGBCWSegment", "Unknown", "" })
    {
        const StateMapResult<MappedEntity> mapped = MapGroup(MakeGroup(groupType, R"({})"));
        CHECK(!mapped.ok());
        CHECK(mapped.error.code == StateMapErrorCode::kUnknownGroupType);
        CHECK(mapped.error.field == "deviceGroupType");
        CHECK(mapped.error.detail.find(groupType) != std::string::npos);
    }
}

void TestRecordIdentityAndMetadata()
{
    Device device = MakeDevice("1-001", "", R"({"switch":"on"})");
    device.deviceNo         = "dev-A";
    device.deviceName       = "Lamp";
    device.houseNo          = "H-9";
    device.terminalSequence = "T-77";
    device.routeNum         = 5;
    device.isOnline         = true;
    const StateMapResult<MappedEntity> mapped = MapDevice(device);
    CHECK(mapped.ok());
    if (mapped.ok())
    {
        CHECK(mapped.value.kind == EntityKind::kDevice);
        CHECK(mapped.value.sourceKey.kind == EntityKind::kDevice);
        CHECK(mapped.value.sourceKey.houseNo == "H-9");
        CHECK(mapped.value.sourceKey.terminalSequence == "T-77");
        CHECK(mapped.value.sourceKey.routeNum == 5U);
        CHECK(mapped.value.sourceKey.objectNo == "dev-A");
        CHECK(mapped.value.name == "Lamp");
        CHECK(mapped.value.profile == ProfileId::kOnOffLight);
        CHECK(mapped.value.online == dxh::model::OnlineState::kOnline);
        CHECK(mapped.value.availability == dxh::model::Availability::kFresh);
        CHECK(mapped.value.sourceTypeNo == "1-001");
        CHECK(mapped.value.sourceSubTypeNo.empty());
        CHECK(mapped.value.model.empty());
        CHECK(mapped.value.firmware.empty());
        CHECK(mapped.value.state.onOff == std::optional<bool>(true));
    }

    // Offline keeps the last cloud value; online is the cloud bit and
    // availability is still the freshness of this accepted snapshot.
    const MappedEntity offline = MapDeviceOk("1-001", "", R"({"switch":"on"})", false);
    CHECK(offline.online == dxh::model::OnlineState::kOffline);
    CHECK(offline.availability == dxh::model::Availability::kFresh);
    CHECK(offline.state.onOff == std::optional<bool>(true));

    // An empty value still produces a valid record; onOff stays unknown.
    const MappedEntity empty = MapDeviceOk("1-001", "", R"({})");
    CHECK(!empty.state.onOff.has_value());
    CHECK(empty.state == EntityState{});

    Device negativeRoute = MakeDevice("1-001", "", R"({"switch":"on"})");
    negativeRoute.routeNum = -1;
    const StateMapResult<MappedEntity> badRoute = MapDevice(negativeRoute);
    CHECK(!badRoute.ok());
    CHECK(badRoute.error.code == StateMapErrorCode::kOutOfRange);
    CHECK(badRoute.error.field == "routeNum");
}

void TestGroupOnline()
{
    {
        const StateMapResult<MappedEntity> mapped =
            MapGroup(MakeGroup("Light", R"({"online":false,"switch":"on","light":30})"));
        CHECK(mapped.ok());
        if (mapped.ok())
        {
            CHECK(mapped.value.online == dxh::model::OnlineState::kOffline);
            CHECK(mapped.value.state.onOff == std::optional<bool>(true));
            CHECK(mapped.value.state.brightnessPercent == std::optional<uint8_t>(30));
        }
    }
    {
        const StateMapResult<MappedEntity> mapped =
            MapGroup(MakeGroup("Breaker", R"({"online":true,"switch":"off"})"));
        CHECK(mapped.ok());
        if (mapped.ok())
        {
            CHECK(mapped.value.online == dxh::model::OnlineState::kOnline);
            CHECK(mapped.value.state.onOff == std::optional<bool>(false));
        }
    }
    {
        // Missing or null "online" is unknown, not the baseline's optimistic
        // "otherwise online" default.
        const StateMapResult<MappedEntity> missing = MapGroup(MakeGroup("FA", R"({"fa_switch":"on"})"));
        CHECK(missing.ok());
        CHECK(missing.value.online == dxh::model::OnlineState::kUnknown);
        const StateMapResult<MappedEntity> nullOnline =
            MapGroup(MakeGroup("Light", R"({"online":null,"switch":"on"})"));
        CHECK(nullOnline.ok());
        CHECK(nullOnline.value.online == dxh::model::OnlineState::kUnknown);
    }
    {
        const StateMapResult<MappedEntity> wrongType = MapGroup(MakeGroup("Light", R"({"online":"yes"})"));
        CHECK(!wrongType.ok());
        CHECK(wrongType.error.code == StateMapErrorCode::kWrongType);
        CHECK(wrongType.error.field == "online");
    }
}

void TestCanonicalFields()
{
    // --- onOff -------------------------------------------------------------
    CHECK(StateOf("1-001", "", R"({"switch":"on"})").onOff == std::optional<bool>(true));
    {
        const EntityState state = StateOf("1-001", "", R"({"switch":"off"})");
        CHECK(state.onOff.has_value());
        CHECK(!state.onOff.value_or(true));
    }
    CHECK(StateOf("1-003", "", R"({"switch":"off"})").onOff == std::optional<bool>(false));
    CHECK(StateOf("1-002", "", R"({"switch":"on"})").onOff == std::optional<bool>(true));
    CHECK(StateOf("3-007", "", R"({"switch":"on"})").onOff == std::optional<bool>(true));

    // --- brightnessPercent -------------------------------------------------
    CHECK(StateOf("3-001", "", R"({"switch":"on","light":37})").brightnessPercent == std::optional<uint8_t>(37));
    CHECK(StateOf("3-001", "", R"({"light":0})").brightnessPercent == std::optional<uint8_t>(0));
    CHECK(StateOf("3-001", "", R"({"light":100})").brightnessPercent == std::optional<uint8_t>(100));
    // Round to nearest canonical integer, not truncate.
    CHECK(StateOf("3-001", "", R"({"light":37.4})").brightnessPercent == std::optional<uint8_t>(37));
    CHECK(StateOf("3-001", "", R"({"light":37.6})").brightnessPercent == std::optional<uint8_t>(38));
    CHECK(StateOf("3-001", "", R"({"light":37.5})").brightnessPercent == std::optional<uint8_t>(38));

    // --- colorTemperatureKelvin -------------------------------------------
    CHECK(StateOf("3-002", "", R"({"color_temp":2700})").colorTemperatureKelvin == std::optional<uint32_t>(2700));
    CHECK(StateOf("3-002", "", R"({"color_temp":6500})").colorTemperatureKelvin == std::optional<uint32_t>(6500));
    // Lowest Kelvin whose ceil(1e6/K) still fits the Matter mired range.
    CHECK(StateOf("3-002", "", R"({"color_temp":16})").colorTemperatureKelvin == std::optional<uint32_t>(16));

    // --- color -------------------------------------------------------------
    {
        const EntityState state = StateOf("3-004", "", R"({"switch":"on","color":{"h":120,"s":80,"v":55}})");
        CHECK(state.onOff == std::optional<bool>(true));
        CHECK(state.color.has_value());
        CHECK(state.color == std::optional<HsvColor>(HsvColor{ 120, 80 }));
        CHECK(state.brightnessPercent == std::optional<uint8_t>(55));
        CHECK(StateOf("3-005", "", R"({"color":{"h":360,"s":0,"v":100}})").color ==
              std::optional<HsvColor>(HsvColor{ 360, 0 }));
        CHECK(StateOf("3-006", "", R"({"color":{"h":0,"s":100,"v":0}})").brightnessPercent ==
              std::optional<uint8_t>(0));
    }

    // --- liftPercent / targetLiftPercent / windowMotion -------------------
    {
        const EntityState state = StateOf("4-001", "", R"({"control":"open","control_percent":65})");
        CHECK(state.liftPercent == std::optional<uint8_t>(65));
        CHECK(state.targetLiftPercent == std::optional<uint8_t>(65));
        CHECK(state.windowMotion == std::optional<WindowMotion>(WindowMotion::kOpening));
        CHECK(StateOf("4-002", "", R"({"control":"close"})").windowMotion ==
              std::optional<WindowMotion>(WindowMotion::kClosing));
        CHECK(StateOf("4-002", "", R"({"control":"stop"})").windowMotion ==
              std::optional<WindowMotion>(WindowMotion::kStopped));
        CHECK(StateOf("4-005", "", R"({"control_percent":100})").liftPercent == std::optional<uint8_t>(100));
        CHECK(StateOf("4-005", "", R"({"control_percent":0})").targetLiftPercent == std::optional<uint8_t>(0));
    }

    // --- tiltDegrees / targetTiltDegrees ---------------------------------
    {
        const EntityState state = StateOf("4-003", "", R"({"control_percent":50,"angle_degree":120})");
        CHECK(state.tiltDegrees == std::optional<int16_t>(30));
        CHECK(state.targetTiltDegrees == std::optional<int16_t>(30));
        CHECK(StateOf("4-003", "", R"({"angle_degree":0})").tiltDegrees == std::optional<int16_t>(-90));
        CHECK(StateOf("4-003", "", R"({"angle_degree":180})").tiltDegrees == std::optional<int16_t>(90));
        CHECK(StateOf("4-003", "", R"({"angle_degree":90})").tiltDegrees == std::optional<int16_t>(0));
        CHECK(StateOf("4-004", "", R"({"light_angle":30})").tiltDegrees == std::optional<int16_t>(-60));
        CHECK(StateOf("4-004", "", R"({"light_angle":90})").targetTiltDegrees == std::optional<int16_t>(0));
    }

    // --- temperatureCentiC / targetTemperatureCentiC ---------------------
    CHECK(StateOf("7-001", "", R"({"temp_value":23.456})").temperatureCentiC == std::optional<int32_t>(2346));
    CHECK(StateOf("7-001", "", R"({"temp_value":-5.25})").temperatureCentiC == std::optional<int32_t>(-525));
    CHECK(StateOf("7-001", "", R"({"temp_value":0})").temperatureCentiC == std::optional<int32_t>(0));
    CHECK(StateOf("5-001", "", R"({"ac_set_temp":26.5})").targetTemperatureCentiC ==
          std::optional<int32_t>(2650));
    CHECK(StateOf("5-001", "", R"({"ac_real_temp":24.25})").temperatureCentiC == std::optional<int32_t>(2425));
    CHECK(StateOf("5-002", "", R"({"fh_real_temp":21})").temperatureCentiC == std::optional<int32_t>(2100));
    CHECK(StateOf("5-002", "", R"({"fh_set_temp":22.5})").targetTemperatureCentiC ==
          std::optional<int32_t>(2250));
    CHECK(StateOf("5-003", "", R"({"fa_real_temp":23.5})").temperatureCentiC == std::optional<int32_t>(2350));

    // --- humidityBasisPoints ----------------------------------------------
    CHECK(StateOf("7-002", "", R"({"humidity_value":50.25})").humidityBasisPoints ==
          std::optional<uint16_t>(5025));
    CHECK(StateOf("7-002", "", R"({"humidity_value":100})").humidityBasisPoints ==
          std::optional<uint16_t>(10000));
    CHECK(StateOf("5-003", "", R"({"fa_real_humidity":45.5})").humidityBasisPoints ==
          std::optional<uint16_t>(4550));

    // --- illuminanceLux ---------------------------------------------------
    {
        const EntityState state = StateOf("7-003", "", R"({"bright_value":123.5})");
        CHECK(state.illuminanceLux.has_value());
        CHECK(std::fabs(state.illuminanceLux.value_or(-1.0) - 123.5) < 1e-9);
        CHECK(StateOf("7-003", "", R"({"bright_value":0})").illuminanceLux == std::optional<double>(0.0));
        CHECK(StateOf("7-003", "", R"({"bright_value":100000})").illuminanceLux ==
              std::optional<double>(100000.0));
    }

    // --- co2Ppm / tvocUgM3 / pm25UgM3 / pm10UgM3 / iaqValue --------------
    CHECK(StateOf("7-006", "", R"({"co2_value":1200})").co2Ppm == std::optional<double>(1200.0));
    CHECK(StateOf("5-003", "", R"({"co2_value":800})").co2Ppm == std::optional<double>(800.0));
    {
        const EntityState state = StateOf("7-012", "",
                                          R"({"temp_value":24.3,"humidity_value":55.5,"co2_value":900,"tvoc_value":0.7,"pm25_value":12,"pm10_value":20,"iaq_value":1.8})");
        CHECK(state.temperatureCentiC == std::optional<int32_t>(2430));
        CHECK(state.humidityBasisPoints == std::optional<uint16_t>(5550));
        CHECK(state.co2Ppm == std::optional<double>(900.0));
        CHECK(state.tvocUgM3 == std::optional<double>(0.7));
        CHECK(state.pm25UgM3 == std::optional<double>(12.0));
        CHECK(state.pm10UgM3 == std::optional<double>(20.0));
        CHECK(state.iaqValue == std::optional<double>(1.8));
        // iaq 1.8 -> Good(2), pm25 12 -> Excellent(1), tvoc 0.7 -> Fair(3):
        // the multi-parameter constructor takes the maximum of the bands.
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kFair));
        CHECK(StateOf("5-003", "", R"({"pm25_value":12.5})").pm25UgM3 == std::optional<double>(12.5));
        CHECK(StateOf("7-007", "", R"({"iaq_value":1.5})").iaqValue == std::optional<double>(1.5));
    }

    // --- occupied / motionDetected ---------------------------------------
    {
        const EntityState occupied = StateOf("7-008", "", R"({"human_state":true})");
        CHECK(occupied.occupied == std::optional<bool>(true));
        const EntityState notOccupied = StateOf("7-013", "", R"({"human_state":false})");
        CHECK(notOccupied.occupied.has_value());
        CHECK(!notOccupied.occupied.value_or(true));
        const EntityState motion = StateOf("7-009", "", R"({"trigger_state":true})");
        CHECK(motion.motionDetected == std::optional<bool>(true));
        const EntityState noMotion = StateOf("7-009", "", R"({"trigger_state":false})");
        CHECK(noMotion.motionDetected.has_value());
        CHECK(!noMotion.motionDetected.value_or(true));
    }

    // --- hvacMode ---------------------------------------------------------
    {
        const EntityState heat = StateOf("5-001", "", R"({"ac_switch":"on","ac_mode":"hot"})");
        CHECK(heat.hvacMode == std::optional<HvacMode>(HvacMode::kHeat));
        CHECK(heat.onOff == std::optional<bool>(true));
        CHECK(StateOf("5-001", "", R"({"ac_switch":"on","ac_mode":"cold"})").hvacMode ==
              std::optional<HvacMode>(HvacMode::kCool));
        CHECK(StateOf("5-001", "", R"({"ac_switch":"on","ac_mode":"auto"})").hvacMode ==
              std::optional<HvacMode>(HvacMode::kAuto));
        CHECK(StateOf("5-001", "", R"({"ac_switch":"on","ac_mode":"wet"})").hvacMode ==
              std::optional<HvacMode>(HvacMode::kDry));
        // Unrecognized non-empty AC modes present as auto instead of failing
        // the whole cloud snapshot.
        CHECK(StateOf("5-001", "", R"({"ac_switch":"on","ac_mode":"fan"})").hvacMode ==
              std::optional<HvacMode>(HvacMode::kAuto));
        CHECK(StateOf("5-001", "", R"({"ac_mode":"cold"})").hvacMode ==
              std::optional<HvacMode>(HvacMode::kCool));
        {
            const EntityState off = StateOf("5-001", "", R"({"ac_switch":"off","ac_mode":"hot"})");
            CHECK(off.onOff == std::optional<bool>(false));
            CHECK(off.hvacMode == std::optional<HvacMode>(HvacMode::kOff));
        }
        CHECK(StateOf("5-001", "", R"({"ac_switch":"off"})").hvacMode ==
              std::optional<HvacMode>(HvacMode::kOff));
        CHECK(StateOf("5-002", "", R"({"fh_switch":"on"})").hvacMode ==
              std::optional<HvacMode>(HvacMode::kHeat));
        CHECK(StateOf("5-002", "", R"({"fh_switch":"off"})").hvacMode ==
              std::optional<HvacMode>(HvacMode::kOff));
    }

    // --- ventilationMode --------------------------------------------------
    CHECK(StateOf("5-003", "", R"({"fa_switch":"on","fa_work_mode":"auto"})").ventilationMode ==
          std::optional<VentilationMode>(VentilationMode::kAuto));
    CHECK(StateOf("5-003", "", R"({"fa_switch":"on","fa_work_mode":"manual"})").ventilationMode ==
          std::optional<VentilationMode>(VentilationMode::kManual));
    CHECK(StateOf("5-003", "", R"({"fa_switch":"on","fa_work_mode":"exhaust"})").ventilationMode ==
          std::optional<VentilationMode>(VentilationMode::kExhaust));
    CHECK(StateOf("5-003", "", R"({"fa_switch":"on","fa_work_mode":"indoor_loop"})").ventilationMode ==
          std::optional<VentilationMode>(VentilationMode::kIndoorLoop));
    // Unrecognized non-empty work modes are "running, not auto" and present
    // like manual instead of failing the whole cloud snapshot.
    CHECK(StateOf("5-003", "", R"({"fa_switch":"on","fa_work_mode":"turbo"})").ventilationMode ==
          std::optional<VentilationMode>(VentilationMode::kManual));
}

void TestAirQualityDerivation()
{
    // 7-007 iaq_value bands (model::IaqValueToAirQualityLevel).
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":0})", AirQualityLevel::kExcellent)));
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":1.19})", AirQualityLevel::kExcellent)));
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":1.2})", AirQualityLevel::kGood)));
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":2.39})", AirQualityLevel::kGood)));
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":2.4})", AirQualityLevel::kFair)));
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":3.99})", AirQualityLevel::kFair)));
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":4})", AirQualityLevel::kInferior)));
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":5.99})", AirQualityLevel::kInferior)));
    CHECK((AirQualityIs("7-007", "", R"({"iaq_value":6})", AirQualityLevel::kPoor)));
    CHECK(!StateOf("7-007", "", R"({})").airQuality.has_value());

    // 7-006 CO2 sensor, v2 C-07: <=1000 -> Matter Good(1), >1000 -> Poor(4).
    // In the HAP-scale canonical enum those are kExcellent (1) and kInferior
    // (4), because AirQualityLevelToMatter maps them to Matter 1 and 4.
    CHECK((AirQualityIs("7-006", "", R"({"co2_value":1000})", AirQualityLevel::kExcellent)));
    CHECK((AirQualityIs("7-006", "", R"({"co2_value":1000.01})", AirQualityLevel::kInferior)));
    CHECK((AirQualityIs("7-006", "", R"({"co2_value":0})", AirQualityLevel::kExcellent)));
    CHECK((AirQualityIs("7-006", "", R"({"co2_value":5000})", AirQualityLevel::kInferior)));
    {
        const auto mapToMatter = dxh::model::AirQualityLevelToMatter(AirQualityLevel::kExcellent);
        CHECK(mapToMatter.has_value() && mapToMatter->value == 1);
        const auto poorToMatter = dxh::model::AirQualityLevelToMatter(AirQualityLevel::kInferior);
        CHECK(poorToMatter.has_value() && poorToMatter->value == 4);
    }
    CHECK(!StateOf("7-006", "", R"({})").airQuality.has_value());

    // 7-012 / 6-00x multi-parameter bands (hapdevice_MultiParameterSensor.go).
    CHECK((AirQualityIs("7-012", "", R"({"tvoc_value":0.59})", AirQualityLevel::kExcellent)));
    CHECK((AirQualityIs("7-012", "", R"({"tvoc_value":0.6})", AirQualityLevel::kFair)));
    CHECK((AirQualityIs("7-012", "", R"({"tvoc_value":2})", AirQualityLevel::kInferior)));
    CHECK((AirQualityIs("7-012", "", R"({"tvoc_value":5})", AirQualityLevel::kPoor)));
    CHECK((AirQualityIs("6-001", "", R"({"pm25_value":34.9})", AirQualityLevel::kExcellent)));
    CHECK((AirQualityIs("6-002", "", R"({"pm25_value":35})", AirQualityLevel::kGood)));
    CHECK((AirQualityIs("6-003", "", R"({"pm25_value":75})", AirQualityLevel::kFair)));
    CHECK((AirQualityIs("6-004", "", R"({"pm25_value":115})", AirQualityLevel::kInferior)));
    CHECK((AirQualityIs("6-005", "", R"({"pm25_value":150})", AirQualityLevel::kPoor)));

    // The three metrics combine by maximum, as the baseline constructor did.
    CHECK((AirQualityIs("7-012", "", R"({"pm25_value":40,"iaq_value":1.0})", AirQualityLevel::kGood)));
    CHECK((AirQualityIs("7-012", "", R"({"tvoc_value":0.7,"pm25_value":10})", AirQualityLevel::kFair)));
    CHECK((AirQualityIs("7-012", "", R"({"tvoc_value":0.7,"iaq_value":4.5})", AirQualityLevel::kInferior)));
    CHECK((AirQualityIs("7-012", "", R"({"tvoc_value":0.7,"pm25_value":10,"iaq_value":1.0})",
                        AirQualityLevel::kFair)));
    CHECK(!StateOf("7-012", "", R"({})").airQuality.has_value());
    CHECK(!StateOf("7-012", "", R"({"temp_value":20})").airQuality.has_value());

    // Partial updates recompute the derived airQuality over the merged state.
    {
        EntityState state = StateOf("7-012", "", R"({"iaq_value":4.5,"pm25_value":10})");
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kInferior));
        const StateMapResult<bool> raised = MergeDeviceValue(ProfileId::kMultiParameterSensor,
                                                             Json(R"({"pm25_value":200})"), state);
        CHECK(raised.ok());
        CHECK(raised.value);
        CHECK(state.pm25UgM3 == std::optional<double>(200.0));
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kPoor));
        // A later low iaq_value does not lower the level already established.
        const StateMapResult<bool> lowered = MergeDeviceValue(ProfileId::kMultiParameterSensor,
                                                              Json(R"({"iaq_value":1.0})"), state);
        CHECK(lowered.ok());
        CHECK(state.iaqValue == std::optional<double>(1.0));
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kPoor));
    }
    {
        // MapDeviceValue returns a patch built only from the fields present in
        // this payload: pm25 alone raises the derived level without bringing
        // any other metric along.
        const StateMapResult<EntityState> patch = MapDeviceValue(ProfileId::kMultiParameterSensor,
                                                                  Json(R"({"pm25_value":200})"));
        CHECK(patch.ok());
        CHECK(patch.value.pm25UgM3 == std::optional<double>(200.0));
        CHECK(!patch.value.iaqValue.has_value());
        CHECK(!patch.value.temperatureCentiC.has_value());
        CHECK(patch.value.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kPoor));
        // An unknown key is ignored like the Go per-type switch does.
        const StateMapResult<EntityState> ignored = MapDeviceValue(ProfileId::kMultiParameterSensor,
                                                                    Json(R"({"switch":1})"));
        CHECK(ignored.ok());
        CHECK(ignored.value == EntityState{});
    }
    {
        EntityState state;
        const StateMapError error = ApplyDeviceValue(ProfileId::kAirQualitySensor, Json(R"({"iaq_value":1.0})"), state);
        CHECK(error.ok());
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kExcellent));
        const StateMapError next = ApplyDeviceValue(ProfileId::kAirQualitySensor, Json(R"({"iaq_value":2.5})"), state);
        CHECK(next.ok());
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kFair));
        const StateMapError missing = ApplyDeviceValue(ProfileId::kAirQualitySensor, Json(R"({})"), state);
        CHECK(missing.ok());
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kFair));
    }
    {
        EntityState state;
        CHECK(ApplyDeviceValue(ProfileId::kCarbonDioxideSensor, Json(R"({"co2_value":1500})"), state).ok());
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kInferior));
        CHECK(ApplyDeviceValue(ProfileId::kCarbonDioxideSensor, Json(R"({"co2_value":500})"), state).ok());
        CHECK(state.airQuality == std::optional<AirQualityLevel>(AirQualityLevel::kExcellent));
    }
}

void TestWrongTypes()
{
    CHECK((DeviceErrorIs("1-001", "", R"({"switch":1})", StateMapErrorCode::kWrongType, "switch")));
    CHECK((DeviceErrorIs("1-001", "", R"({"switch":true})", StateMapErrorCode::kWrongType, "switch")));
    CHECK((DeviceErrorIs("1-001", "", R"({"switch":"ON"})", StateMapErrorCode::kInvalidEnum, "switch")));
    CHECK((DeviceErrorIs("3-001", "", R"({"light":"10"})", StateMapErrorCode::kWrongType, "light")));
    CHECK((DeviceErrorIs("3-002", "", R"({"color_temp":"2700"})", StateMapErrorCode::kWrongType, "color_temp")));
    CHECK((DeviceErrorIs("7-001", "", R"({"temp_value":"22"})", StateMapErrorCode::kWrongType, "temp_value")));
    CHECK((DeviceErrorIs("7-002", "", R"({"humidity_value":"50"})", StateMapErrorCode::kWrongType, "humidity_value")));
    CHECK((DeviceErrorIs("7-003", "", R"({"bright_value":true})", StateMapErrorCode::kWrongType, "bright_value")));
    CHECK((DeviceErrorIs("7-008", "", R"({"human_state":1})", StateMapErrorCode::kWrongType, "human_state")));
    CHECK((DeviceErrorIs("7-009", "", R"({"trigger_state":"true"})", StateMapErrorCode::kWrongType, "trigger_state")));
    CHECK((DeviceErrorIs("4-001", "", R"({"control":true})", StateMapErrorCode::kWrongType, "control")));
    CHECK((DeviceErrorIs("4-001", "", R"({"control_percent":"50"})", StateMapErrorCode::kWrongType,
                         "control_percent")));
    CHECK((DeviceErrorIs("4-003", "", R"({"angle_degree":"120"})", StateMapErrorCode::kWrongType,
                         "angle_degree")));
    CHECK((DeviceErrorIs("5-001", "", R"({"ac_switch":1})", StateMapErrorCode::kWrongType, "ac_switch")));
    CHECK((DeviceErrorIs("5-001", "", R"({"ac_mode":2})", StateMapErrorCode::kWrongType, "ac_mode")));
    CHECK((DeviceErrorIs("5-001", "", R"({"ac_set_temp":"26"})", StateMapErrorCode::kWrongType, "ac_set_temp")));
    CHECK((DeviceErrorIs("5-002", "", R"({"fh_switch":true})", StateMapErrorCode::kWrongType, "fh_switch")));
    CHECK((DeviceErrorIs("5-003", "", R"({"fa_switch":1})", StateMapErrorCode::kWrongType, "fa_switch")));
    CHECK((DeviceErrorIs("5-003", "", R"({"fa_work_mode":true})", StateMapErrorCode::kWrongType, "fa_work_mode")));

    // color object shape errors
    CHECK((DeviceErrorIs("3-004", "", R"({"color":[]})", StateMapErrorCode::kWrongType, "color")));
    CHECK((DeviceErrorIs("3-004", "", R"({"color":{"h":120}})", StateMapErrorCode::kInvalidValue, "color")));
    CHECK((DeviceErrorIs("3-004", "", R"({"color":{"s":10}})", StateMapErrorCode::kInvalidValue, "color")));
    CHECK((DeviceErrorIs("3-004", "", R"({"color":{"h":"1","s":10}})", StateMapErrorCode::kWrongType,
                         "color.h")));
    CHECK((DeviceErrorIs("3-004", "", R"({"color":{"h":10,"s":"10"}})", StateMapErrorCode::kWrongType,
                         "color.s")));
    CHECK((DeviceErrorIs("3-004", "", R"({"color":{"h":10,"s":10,"v":"5"}})", StateMapErrorCode::kWrongType,
                         "color.v")));

    // Unknown enum strings are errors, not silently treated as off.
    CHECK((DeviceErrorIs("4-001", "", R"({"control":"sideways"})", StateMapErrorCode::kInvalidEnum, "control")));
    // ac_mode is an open cloud vocabulary (auto/cold/hot/wet + future values):
    // only the empty string is rejected, other names fall back to auto in
    // TestDerivedFields (same policy as fa_work_mode).
    CHECK((DeviceErrorIs("5-001", "", R"({"ac_mode":""})", StateMapErrorCode::kInvalidEnum, "ac_mode")));
    // fa_work_mode is an open cloud vocabulary (auto/manual/exhaust/indoor_loop
    // + future values): only the empty string is rejected, other names fall
    // back to manual in TestVentilationDerivations.
    CHECK((DeviceErrorIs("5-003", "", R"({"fa_work_mode":""})", StateMapErrorCode::kInvalidEnum, "fa_work_mode")));
    CHECK((DeviceErrorIs("5-002", "", R"({"fh_switch":"yes"})", StateMapErrorCode::kInvalidEnum, "fh_switch")));

    // Root value must be an object (or null, which is an empty patch).
    {
        Device device = MakeDevice("1-001", "", R"({})");
        device.value = JsonValue("not-an-object");
        const StateMapResult<MappedEntity> mapped = MapDevice(device);
        CHECK(!mapped.ok());
        CHECK(mapped.error.code == StateMapErrorCode::kWrongType);
        CHECK(mapped.error.field == "$value");
    }
    {
        const StateMapResult<EntityState> mapped = MapDeviceValue(ProfileId::kOnOffLight, Json(R"([1,2])"));
        CHECK(!mapped.ok());
        CHECK(mapped.error.code == StateMapErrorCode::kWrongType);
        CHECK(mapped.error.field == "$value");
    }

    // Error details are populated for diagnostics.
    {
        const StateMapResult<MappedEntity> mapped = MapDevice(MakeDevice("1-001", "", R"({"switch":1})"));
        CHECK(!mapped.ok());
        CHECK(!mapped.error.detail.empty());
        CHECK(mapped.error.ToString().find("wrong-type") != std::string::npos);
        CHECK(mapped.error.ToString().find("switch") != std::string::npos);
    }
}

void TestOutOfRange()
{
    CHECK((DeviceErrorIs("3-001", "", R"({"light":-1})", StateMapErrorCode::kOutOfRange, "light")));
    CHECK((DeviceErrorIs("3-001", "", R"({"light":101})", StateMapErrorCode::kOutOfRange, "light")));
    CHECK((DeviceErrorIs("3-001", "", R"({"light":100.6})", StateMapErrorCode::kOutOfRange, "light")));
    CHECK((DeviceErrorIs("3-001", "", R"({"light":1e999})", StateMapErrorCode::kOutOfRange, "light")));
    CHECK((DeviceErrorIs("3-002", "", R"({"color_temp":0})", StateMapErrorCode::kOutOfRange, "color_temp")));
    CHECK((DeviceErrorIs("3-002", "", R"({"color_temp":15})", StateMapErrorCode::kOutOfRange, "color_temp")));
    CHECK((DeviceErrorIs("7-001", "", R"({"temp_value":400})", StateMapErrorCode::kOutOfRange, "temp_value")));
    CHECK((DeviceErrorIs("7-001", "", R"({"temp_value":-300})", StateMapErrorCode::kOutOfRange, "temp_value")));
    CHECK((DeviceErrorIs("7-002", "", R"({"humidity_value":100.1})", StateMapErrorCode::kOutOfRange,
                         "humidity_value")));
    CHECK((DeviceErrorIs("7-002", "", R"({"humidity_value":-0.1})", StateMapErrorCode::kOutOfRange,
                         "humidity_value")));
    CHECK((DeviceErrorIs("7-003", "", R"({"bright_value":-1})", StateMapErrorCode::kOutOfRange,
                         "bright_value")));
    CHECK((DeviceErrorIs("7-003", "", R"({"bright_value":100001})", StateMapErrorCode::kOutOfRange,
                         "bright_value")));
    CHECK((DeviceErrorIs("7-006", "", R"({"co2_value":-1})", StateMapErrorCode::kOutOfRange, "co2_value")));
    CHECK((DeviceErrorIs("7-012", "", R"({"tvoc_value":-0.1})", StateMapErrorCode::kOutOfRange,
                         "tvoc_value")));
    CHECK((DeviceErrorIs("7-012", "", R"({"pm25_value":-1})", StateMapErrorCode::kOutOfRange, "pm25_value")));
    CHECK((DeviceErrorIs("7-012", "", R"({"pm10_value":-1})", StateMapErrorCode::kOutOfRange, "pm10_value")));
    CHECK((DeviceErrorIs("7-007", "", R"({"iaq_value":-1})", StateMapErrorCode::kOutOfRange, "iaq_value")));
    CHECK((DeviceErrorIs("4-001", "", R"({"control_percent":101})", StateMapErrorCode::kOutOfRange,
                         "control_percent")));
    CHECK((DeviceErrorIs("4-001", "", R"({"control_percent":-1})", StateMapErrorCode::kOutOfRange,
                         "control_percent")));
    CHECK((DeviceErrorIs("4-003", "", R"({"angle_degree":181})", StateMapErrorCode::kOutOfRange,
                         "angle_degree")));
    CHECK((DeviceErrorIs("4-003", "", R"({"angle_degree":-1})", StateMapErrorCode::kOutOfRange,
                         "angle_degree")));
    CHECK((DeviceErrorIs("4-004", "", R"({"light_angle":181})", StateMapErrorCode::kOutOfRange,
                         "light_angle")));
    CHECK((DeviceErrorIs("5-001", "", R"({"ac_set_temp":400})", StateMapErrorCode::kOutOfRange,
                         "ac_set_temp")));
    CHECK((DeviceErrorIs("3-004", "", R"({"color":{"h":361,"s":50}})", StateMapErrorCode::kOutOfRange,
                         "color.h")));
    CHECK((DeviceErrorIs("3-004", "", R"({"color":{"h":10,"s":101}})", StateMapErrorCode::kOutOfRange,
                         "color.s")));
    CHECK((DeviceErrorIs("3-004", "", R"({"color":{"h":10,"s":10,"v":101}})", StateMapErrorCode::kOutOfRange,
                         "color.v")));

    // Boundary values that ARE representable are accepted.
    CHECK(StateOf("7-001", "", R"({"temp_value":327.66})").temperatureCentiC == std::optional<int32_t>(32766));
    CHECK(StateOf("7-001", "", R"({"temp_value":-273.15})").temperatureCentiC ==
          std::optional<int32_t>(-27315));
    CHECK(StateOf("7-003", "", R"({"bright_value":100000})").illuminanceLux == std::optional<double>(100000.0));
    CHECK(StateOf("7-002", "", R"({"humidity_value":0})").humidityBasisPoints == std::optional<uint16_t>(0));
    CHECK(StateOf("4-003", "", R"({"angle_degree":0})").tiltDegrees == std::optional<int16_t>(-90));
    CHECK(StateOf("3-002", "", R"({"color_temp":16})").colorTemperatureKelvin == std::optional<uint32_t>(16));
}

void TestPartialUpdates()
{
    const JsonValue patchJson = Json(R"({"switch":"on","light":30})");
    {
        const StateMapResult<EntityState> patch = MapDeviceValue(ProfileId::kDimmableLight, patchJson);
        CHECK(patch.ok());
        CHECK(patch.value.onOff == std::optional<bool>(true));
        CHECK(patch.value.brightnessPercent == std::optional<uint8_t>(30));
    }
    {
        // Only fields present in this value are in the patch: missing onOff
        // stays nullopt instead of false.
        const StateMapResult<EntityState> patch = MapDeviceValue(ProfileId::kDimmableLight, Json(R"({"light":10})"));
        CHECK(patch.ok());
        CHECK(!patch.value.onOff.has_value());
        CHECK(patch.value.brightnessPercent == std::optional<uint8_t>(10));
    }
    {
        // A JSON null value is an empty patch, not an error and not zeros.
        const StateMapResult<EntityState> patch = MapDeviceValue(ProfileId::kDimmableLight, JsonValue());
        CHECK(patch.ok());
        CHECK(patch.value == EntityState{});
    }

    {
        EntityState state;
        const StateMapResult<bool> first =
            MergeDeviceValue(ProfileId::kDimmableLight, patchJson, state);
        CHECK(first.ok());
        CHECK(first.value);
        CHECK(state.onOff == std::optional<bool>(true));
        CHECK(state.brightnessPercent == std::optional<uint8_t>(30));

        // A partial update with only light keeps onOff.
        const StateMapResult<bool> second =
            MergeDeviceValue(ProfileId::kDimmableLight, Json(R"({"light":55})"), state);
        CHECK(second.ok());
        CHECK(second.value);
        CHECK(state.onOff == std::optional<bool>(true));
        CHECK(state.brightnessPercent == std::optional<uint8_t>(55));

        // A partial update with only switch keeps the last brightness.
        const StateMapResult<bool> third =
            MergeDeviceValue(ProfileId::kDimmableLight, Json(R"({"switch":"off"})"), state);
        CHECK(third.ok());
        CHECK(third.value);
        CHECK(state.onOff == std::optional<bool>(false));
        CHECK(state.brightnessPercent == std::optional<uint8_t>(55));

        // Repeating the same field value reports "no change".
        const StateMapResult<bool> repeat =
            MergeDeviceValue(ProfileId::kDimmableLight, Json(R"({"switch":"off","light":55})"), state);
        CHECK(repeat.ok());
        CHECK(!repeat.value);

        // Empty payload changes nothing.
        const StateMapResult<bool> empty = MergeDeviceValue(ProfileId::kDimmableLight, Json(R"({})"), state);
        CHECK(empty.ok());
        CHECK(!empty.value);

        // A failing payload leaves the whole state unchanged (atomic).
        const EntityState before = state;
        const StateMapResult<bool> bad =
            MergeDeviceValue(ProfileId::kDimmableLight, Json(R"({"light":-4})"), state);
        CHECK(!bad.ok());
        CHECK(bad.error.code == StateMapErrorCode::kOutOfRange);
        CHECK(bad.error.field == "light");
        CHECK(state == before);

        // Unknown keys are ignored like the Go per-type switch; a known key
        // that is not part of this profile is also ignored (3-001 has no
        // 'color' member, so its wrong type does not matter here).
        const StateMapResult<bool> ignored =
            MergeDeviceValue(ProfileId::kDimmableLight, Json(R"({"deviceNo":"x","color":"ignored","switch":"on"})"),
                             state);
        CHECK(ignored.ok());
        CHECK(state.onOff == std::optional<bool>(true));
        CHECK(!state.color.has_value());
    }

    {
        EntityState patch;
        CHECK(ApplyDeviceValue(ProfileId::kDimmableLight, Json(R"({"switch":"on"})"), patch).ok());
        CHECK(patch.onOff == std::optional<bool>(true));
        CHECK(!patch.brightnessPercent.has_value());
        CHECK(ApplyDeviceValue(ProfileId::kDimmableLight, Json(R"({"light":25})"), patch).ok());
        CHECK(patch.onOff == std::optional<bool>(true));
        CHECK(patch.brightnessPercent == std::optional<uint8_t>(25));
        const EntityState before = patch;
        const StateMapError error = ApplyDeviceValue(ProfileId::kDimmableLight, Json(R"({"light":-1})"), patch);
        CHECK(!error.ok());
        CHECK(error.code == StateMapErrorCode::kOutOfRange);
        CHECK(patch == before);
    }

    {
        // Group values use the same partial-update entry points.
        EntityState groupState;
        CHECK(ApplyGroupValue(ProfileId::kOnOffGroup, Json(R"({"fa_switch":"on"})"), groupState).ok());
        CHECK(groupState.onOff == std::optional<bool>(true));
        const StateMapResult<bool> off = MergeGroupValue(ProfileId::kOnOffGroup, Json(R"({"fa_switch":"off"})"), groupState);
        CHECK(off.ok());
        CHECK(off.value);
        CHECK(groupState.onOff == std::optional<bool>(false));
        CHECK(!groupState.brightnessPercent.has_value());

        const StateMapResult<EntityState> patch = MapGroupValue(ProfileId::kWindowCoveringHorizontalTilt,
                                                                 Json(R"({"angle_degree":100})"));
        CHECK(patch.ok());
        CHECK(!patch.value.liftPercent.has_value());
        CHECK(patch.value.tiltDegrees == std::optional<int16_t>(10));
        CHECK(patch.value.targetTiltDegrees == std::optional<int16_t>(10));
    }

    {
        // A missing field in the patch never clears a field that is present
        // in the target; profile-specific field mapping is enforced.
        EntityState state;
        CHECK(ApplyDeviceValue(ProfileId::kColorLight,
                               Json(R"({"switch":"on","color":{"h":10,"s":20,"v":30}})"), state).ok());
        CHECK(state.color == std::optional<HsvColor>(HsvColor{ 10, 20 }));
        CHECK(state.brightnessPercent == std::optional<uint8_t>(30));
        CHECK(ApplyDeviceValue(ProfileId::kColorLight, Json(R"({"color":{"h":50,"s":60}})"), state).ok());
        CHECK(state.color == std::optional<HsvColor>(HsvColor{ 50, 60 }));
        CHECK(state.brightnessPercent == std::optional<uint8_t>(30)); // v missing: kept
        CHECK(state.onOff == std::optional<bool>(true));
    }
}

void TestNullAndUnknownKeys()
{
    {
        const MappedEntity mapped = MapDeviceOk("1-001", "", R"({"switch":null})");
        CHECK(!mapped.state.onOff.has_value());
        CHECK(mapped.state == EntityState{});
    }
    {
        Device device = MakeDevice("1-001", "", R"({})");
        device.value = JsonValue(); // null
        const StateMapResult<MappedEntity> mapped = MapDevice(device);
        CHECK(mapped.ok());
        CHECK(mapped.value.state == EntityState{});
    }
    {
        const MappedEntity mapped = MapDeviceOk("1-001", "", R"({"light":55,"switch":"on","deviceNo":"x","extra":[1,2]})");
        CHECK(mapped.state.onOff == std::optional<bool>(true));
        CHECK(!mapped.state.brightnessPercent.has_value());
    }
}

void TestAllProfileIdsHandled()
{
    for (int raw = 1; raw <= static_cast<int>(ProfileId::kOnOffGroup); ++raw)
    {
        const ProfileId profile = static_cast<ProfileId>(raw);
        const StateMapResult<EntityState> mapped = MapDeviceValue(profile, JsonValue::MakeObject());
        CHECK(mapped.ok());
        if (!mapped.ok())
        {
            std::fprintf(stderr, "profile %d (%s) has no empty-patch mapping: %s\n", raw,
                         dxh::model::ProfileName(profile), mapped.error.ToString().c_str());
        }
    }
    const StateMapResult<EntityState> unknown = MapDeviceValue(ProfileId::kUnknown, JsonValue::MakeObject());
    CHECK(!unknown.ok());
    CHECK(unknown.error.code == StateMapErrorCode::kUnknownProfile);
    CHECK(unknown.error.field == "$profile");
}

void TestErrorNames()
{
    CHECK(std::string(StateMapErrorCodeName(StateMapErrorCode::kNone)) == "none");
    CHECK(std::string(StateMapErrorCodeName(StateMapErrorCode::kUnknownDeviceType)) == "unknown-device-type");
    CHECK(std::string(StateMapErrorCodeName(StateMapErrorCode::kUnknownGroupType)) == "unknown-group-type");
    CHECK(std::string(StateMapErrorCodeName(StateMapErrorCode::kWrongType)) == "wrong-type");
    CHECK(std::string(StateMapErrorCodeName(StateMapErrorCode::kInvalidEnum)) == "invalid-enum");
    CHECK(std::string(StateMapErrorCodeName(StateMapErrorCode::kOutOfRange)) == "out-of-range");
    CHECK(std::string(StateMapErrorCodeName(StateMapErrorCode::kInvalidValue)) == "invalid-value");
    CHECK(std::string(StateMapErrorCodeName(StateMapErrorCode::kUnknownProfile)) == "unknown-profile");

    StateMapError error;
    CHECK(error.ok());
    CHECK(!static_cast<bool>(error));
    error.code  = StateMapErrorCode::kInvalidEnum;
    error.field = "ac_mode";
    error.detail = "expected auto, cold or hot";
    CHECK(!error.ok());
    CHECK(static_cast<bool>(error));
    const std::string text = error.ToString();
    CHECK(text.find("invalid-enum") != std::string::npos);
    CHECK(text.find("ac_mode") != std::string::npos);
    CHECK(text.find("expected") != std::string::npos);
}

} // namespace

int main()
{
    TestDeviceTypeCoverage();
    TestSpecialSubtypes();
    TestGroupTypeCoverage();
    TestGroupOnline();
    TestRecordIdentityAndMetadata();
    TestCanonicalFields();
    TestAirQualityDerivation();
    TestWrongTypes();
    TestOutOfRange();
    TestPartialUpdates();
    TestNullAndUnknownKeys();
    TestAllProfileIdsHandled();
    TestErrorNames();

    std::printf("state-mapper tests: %d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
