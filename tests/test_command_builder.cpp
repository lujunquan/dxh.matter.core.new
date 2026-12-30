/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-independent DUWI cloud control-command builder
 * (src/host/DeviceCommandBuilder.h/.cpp).
 *
 * No network, no credentials, no SQLite/Matter/HostRuntime: the golden JSON
 * below is hand-written from the Go handlers in dxh.homekit.core
 * src/internal/core/internal/hapdevice*.go (all OnValueRemoteUpdate /
 * OnSetRemoteValue command maps; the *Group handlers build the same code/value
 * maps) and from apiservice/base.go CommandsOperate.Commands /
 * CommandDeviceGroupOperate.Commands ([]map[string]interface{}).
 *
 * Manual build & run (no SDK, no OpenSSL; JsonValue.cpp + model only):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -Isrc \
 *       tests/test_command_builder.cpp src/host/DeviceCommandBuilder.cpp \
 *       src/duwi/JsonValue.cpp src/model/EntityTypes.cpp \
 *       src/model/UnitConversions.cpp \
 *       -o out/tests/test_command_builder
 *   ./out/tests/test_command_builder
 *
 * macOS and Linux (clang++ or g++); use clang++ instead of c++ if desired.
 *
 * Coverage:
 *   - all 38 device type numbers (1-001..9-002, including all six 9-002
 *     remote subtypes and both binary-window subtypes), all 14 group types,
 *     all 27 ProfileId enumerators;
 *   - every accepted command list is compared as exact compact JSON so the
 *     {"code":..., "value":...} shape, value JSON type and order are checked;
 *   - per-profile capability matrix (27 profiles x 10 request fields sweep),
 *     unsupported actions, missing fields, out-of-range values, invalid enum
 *     discriminants (the typed-input equivalent of a wrong JSON type), and
 *     multi-field ordering;
 *   - C-01 (CT-only light has no brightness), C-02 (colour light is h/s/v
 *     only), C-04 (manual/auto fan mapping), C-05/C-06 (remote keys, both
 *     wire forms, repeated same value is not swallowed);
 *   - group output equals the shared device-profile output; only profiles
 *     reachable from MapGroupProfile are accepted by BuildGroupCommands.
 */

#include <cstdint>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "duwi/JsonValue.h"
#include "host/DeviceCommandBuilder.h"
#include "model/EntityTypes.h"

namespace {

using dxh::duwi::JsonValue;
using dxh::host::BuildDeviceCommands;
using dxh::host::BuildGroupCommands;
using dxh::host::CommandBuildError;
using dxh::host::CommandBuildErrorCode;
using dxh::host::CommandBuildErrorCodeName;
using dxh::host::CommandBuildOptions;
using dxh::host::CommandBuildResult;
using dxh::host::DeviceCommandRequest;
using dxh::host::IsGroupProfile;
using dxh::host::MakeVentilationFanRequest;
using dxh::host::RemoteKeyForm;
using dxh::host::VentilationFanMode;
using dxh::model::HsvColor;
using dxh::model::HvacMode;
using dxh::model::MapDeviceProfile;
using dxh::model::MapGroupProfile;
using dxh::model::ProfileId;
using dxh::model::VentilationMode;
using dxh::model::WindowMotion;

using Commands    = std::vector<JsonValue>;
using BuildResult = CommandBuildResult<Commands>;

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

std::string SerializeCommands(const Commands & commands)
{
    JsonValue array = JsonValue::MakeArray();
    for (const JsonValue & command : commands)
    {
        array.Push(command);
    }
    return array.Serialize();
}

/// The CloudApi contract: an array of JSON objects, each with exactly the
/// "code" (string) and "value" members.  A colour value is a {h,s,v} object.
void CheckCommandShape(const Commands & commands)
{
    CHECK(!commands.empty());
    for (const JsonValue & command : commands)
    {
        CHECK(command.IsObject());
        CHECK(command.Size() == 2);
        const JsonValue * code  = command.Find("code");
        const JsonValue * value = command.Find("value");
        CHECK(code != nullptr);
        CHECK(value != nullptr);
        if (code != nullptr)
        {
            CHECK(code->IsString());
            CHECK(!code->AsString().empty());
        }
        if (value != nullptr)
        {
            const bool validType = value->IsString() || value->IsNumber() || value->IsObject();
            CHECK(validType);
            if (value->IsObject())
            {
                // The cloud remote-key form uses the Go struct{}{} value: an
                // empty object.  The only non-empty object value is the Go
                // colour object {h,s,v}.
                CHECK(value->Size() == 0 || value->Size() == 3);
                if (value->Size() == 3)
                {
                    const JsonValue * h = value->Find("h");
                    const JsonValue * s = value->Find("s");
                    const JsonValue * v = value->Find("v");
                    CHECK(h != nullptr && h->IsNumber());
                    CHECK(s != nullptr && s->IsNumber());
                    CHECK(v != nullptr && v->IsNumber());
                }
            }
        }
    }
}

void ExpectCommandsAt(const char * file, int line, const BuildResult & result, const char * expected)
{
    ++gChecks;
    if (!result.ok())
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: expected %s but got error: %s\n", file, line, expected, result.error.ToString().c_str());
        return;
    }
    const std::string actual = SerializeCommands(result.value);
    ++gChecks;
    if (actual != expected)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: golden mismatch\n  want: %s\n  got : %s\n", file, line, expected, actual.c_str());
    }
    CheckCommandShape(result.value);
}

#define EXPECT_COMMANDS(result, expected) ExpectCommandsAt(__FILE__, __LINE__, (result), (expected))

void ExpectErrorAt(const char * file, int line, const BuildResult & result, CommandBuildErrorCode code, const char * field)
{
    ++gChecks;
    if (result.ok())
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: expected error %s [%s], got success: %s\n", file, line, CommandBuildErrorCodeName(code),
                     field, SerializeCommands(result.value).c_str());
        return;
    }
    ++gChecks;
    if (result.error.code != code)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: expected error code %s, got %s (%s)\n", file, line, CommandBuildErrorCodeName(code),
                     CommandBuildErrorCodeName(result.error.code), result.error.ToString().c_str());
    }
    ++gChecks;
    if (result.error.field != field)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: expected error field [%s], got [%s]\n", file, line, field, result.error.field.c_str());
    }
    // "no pseudo command": an errored build returns no commands at all.
    ++gChecks;
    if (!result.value.empty())
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: error result also carried %zu command(s)\n", file, line, result.value.size());
    }
    ++gChecks;
    if (result.error.detail.empty())
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: error detail is empty\n", file, line);
    }
}

#define EXPECT_ERROR(result, code, field) ExpectErrorAt(__FILE__, __LINE__, (result), (code), (field))

// ---------------------------------------------------------------------------
// Device / group type tables (same type numbers as the Go dispatch and as
// model::MapDeviceProfile / MapGroupProfile).
// ---------------------------------------------------------------------------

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

/// All 27 non-unknown ProfileId enumerators, in declaration order.
const ProfileId kAllProfiles[] = {
    ProfileId::kOnOffLight,
    ProfileId::kSwitch,
    ProfileId::kOutlet,
    ProfileId::kDimmableLight,
    ProfileId::kColorTemperatureOnlyLight,
    ProfileId::kDimmableColorTemperatureLight,
    ProfileId::kColorLight,
    ProfileId::kWindowCoveringPosition,
    ProfileId::kWindowCoveringBinary,
    ProfileId::kWindowCoveringHorizontalTilt,
    ProfileId::kWindowCoveringVerticalTilt,
    ProfileId::kWindowOpener,
    ProfileId::kThermostat,
    ProfileId::kHeater,
    ProfileId::kVentilation,
    ProfileId::kTemperatureSensor,
    ProfileId::kHumiditySensor,
    ProfileId::kLightSensor,
    ProfileId::kCarbonDioxideSensor,
    ProfileId::kAirQualitySensor,
    ProfileId::kOccupancySensor,
    ProfileId::kMotionSensor,
    ProfileId::kMultiParameterSensor,
    ProfileId::kRemoteSwitch,
    ProfileId::kRemoteLight,
    ProfileId::kRemoteWindow,
    ProfileId::kOnOffGroup,
};

bool HasControls(ProfileId profile)
{
    switch (profile)
    {
    case ProfileId::kTemperatureSensor:
    case ProfileId::kHumiditySensor:
    case ProfileId::kLightSensor:
    case ProfileId::kCarbonDioxideSensor:
    case ProfileId::kAirQualitySensor:
    case ProfileId::kOccupancySensor:
    case ProfileId::kMotionSensor:
    case ProfileId::kMultiParameterSensor:
    case ProfileId::kUnknown:
        return false;
    default:
        return true;
    }
}

/// One representative request per profile, exercising the whole family.
DeviceCommandRequest RepresentativeRequest(ProfileId profile)
{
    DeviceCommandRequest request;
    switch (profile)
    {
    case ProfileId::kOnOffLight:
    case ProfileId::kSwitch:
    case ProfileId::kOutlet:
        request.onOff = true;
        break;
    case ProfileId::kDimmableLight:
        request.onOff             = true;
        request.brightnessPercent = 42;
        break;
    case ProfileId::kColorTemperatureOnlyLight:
        request.onOff                  = true;
        request.colorTemperatureKelvin = 2700;
        break;
    case ProfileId::kDimmableColorTemperatureLight:
        request.onOff                  = true;
        request.brightnessPercent      = 70;
        request.colorTemperatureKelvin = 4000;
        break;
    case ProfileId::kColorLight:
        request.onOff             = true;
        request.color             = HsvColor{ 120, 80 };
        request.brightnessPercent = 55;
        break;
    case ProfileId::kWindowCoveringPosition:
        request.windowMotion = WindowMotion::kOpening;
        request.liftPercent  = 40;
        break;
    case ProfileId::kWindowCoveringBinary:
        request.windowMotion = WindowMotion::kOpening;
        break;
    case ProfileId::kWindowCoveringHorizontalTilt:
        request.windowMotion = WindowMotion::kOpening;
        request.liftPercent  = 50;
        request.tiltDegrees  = -30;
        break;
    case ProfileId::kWindowCoveringVerticalTilt:
        request.windowMotion = WindowMotion::kOpening;
        request.liftPercent  = 50;
        request.tiltDegrees  = 30;
        break;
    case ProfileId::kWindowOpener:
        request.windowMotion = WindowMotion::kOpening;
        request.liftPercent  = 100;
        break;
    case ProfileId::kThermostat:
        request.hvacMode                = HvacMode::kCool;
        request.targetTemperatureCentiC = 2650;
        break;
    case ProfileId::kHeater:
        request.onOff                   = true;
        request.targetTemperatureCentiC = 2250;
        break;
    case ProfileId::kVentilation:
        request.onOff           = true;
        request.ventilationMode = VentilationMode::kAuto;
        break;
    case ProfileId::kOnOffGroup:
        request.onOff = true;
        break;
    case ProfileId::kRemoteSwitch:
        request.onOff = true;
        break;
    case ProfileId::kRemoteLight:
        request.onOff = false;
        break;
    case ProfileId::kRemoteWindow:
        request.windowMotion = WindowMotion::kOpening;
        break;
    case ProfileId::kTemperatureSensor:
    case ProfileId::kHumiditySensor:
    case ProfileId::kLightSensor:
    case ProfileId::kCarbonDioxideSensor:
    case ProfileId::kAirQualitySensor:
    case ProfileId::kOccupancySensor:
    case ProfileId::kMotionSensor:
    case ProfileId::kMultiParameterSensor:
    case ProfileId::kUnknown:
        break;
    }
    return request;
}

/// Hand-written golden JSON for RepresentativeRequest(profile).  Empty for the
/// eight sensor profiles (they have no commands at all).
const char * RepresentativeGolden(ProfileId profile)
{
    switch (profile)
    {
    case ProfileId::kOnOffLight:
    case ProfileId::kSwitch:
    case ProfileId::kOutlet:
        return R"([{"code":"switch","value":"on"}])";
    case ProfileId::kDimmableLight:
        return R"([{"code":"switch","value":"on"},{"code":"light","value":42}])";
    case ProfileId::kColorTemperatureOnlyLight:
        return R"([{"code":"switch","value":"on"},{"code":"color_temp","value":2700}])";
    case ProfileId::kDimmableColorTemperatureLight:
        return R"([{"code":"switch","value":"on"},{"code":"light","value":70},{"code":"color_temp","value":4000}])";
    case ProfileId::kColorLight:
        return R"([{"code":"switch","value":"on"},{"code":"color","value":{"h":120,"s":80,"v":55}}])";
    case ProfileId::kWindowCoveringPosition:
        return R"([{"code":"control","value":"open"},{"code":"control_percent","value":40}])";
    case ProfileId::kWindowCoveringBinary:
        return R"([{"code":"control","value":"open"}])";
    case ProfileId::kWindowCoveringHorizontalTilt:
        return R"([{"code":"control","value":"open"},{"code":"control_percent","value":50},{"code":"angle_degree","value":60}])";
    case ProfileId::kWindowCoveringVerticalTilt:
        return R"([{"code":"control","value":"open"},{"code":"control_percent","value":50},{"code":"light_angle","value":120}])";
    case ProfileId::kWindowOpener:
        return R"([{"code":"control","value":"open"},{"code":"control_percent","value":100}])";
    case ProfileId::kThermostat:
        return R"([{"code":"ac_switch","value":"on"},{"code":"ac_mode","value":"cold"},{"code":"ac_set_temp","value":26.5}])";
    case ProfileId::kHeater:
        return R"([{"code":"fh_switch","value":"on"},{"code":"fh_set_temp","value":22.5}])";
    case ProfileId::kVentilation:
        return R"([{"code":"fa_switch","value":"on"},{"code":"fa_work_mode","value":"auto"}])";
    case ProfileId::kOnOffGroup:
        return R"([{"code":"fa_switch","value":"on"}])";
    case ProfileId::kRemoteSwitch:
        return R"([{"code":"custom_key1","value":{}}])";
    case ProfileId::kRemoteLight:
        return R"([{"code":"custom_key2","value":{}}])";
    case ProfileId::kRemoteWindow:
        return R"([{"code":"custom_key1","value":{}}])";
    case ProfileId::kTemperatureSensor:
    case ProfileId::kHumiditySensor:
    case ProfileId::kLightSensor:
    case ProfileId::kCarbonDioxideSensor:
    case ProfileId::kAirQualitySensor:
    case ProfileId::kOccupancySensor:
    case ProfileId::kMotionSensor:
    case ProfileId::kMultiParameterSensor:
    case ProfileId::kUnknown:
        break;
    }
    return "";
}

// ---------------------------------------------------------------------------
// Coverage
// ---------------------------------------------------------------------------

void TestDeviceTypeCoverage()
{
    std::set<std::string> covered;
    for (const DeviceCase & item : kDeviceCases)
    {
        const std::optional<ProfileId> mapped = MapDeviceProfile(item.typeNo, item.subTypeNo);
        CHECK(mapped.has_value());
        if (!mapped.has_value())
        {
            continue;
        }
        CHECK(*mapped == item.profile);
        CHECK(covered.insert(item.typeNo).second);

        const BuildResult result = BuildDeviceCommands(item.profile, RepresentativeRequest(item.profile));
        if (HasControls(item.profile))
        {
            EXPECT_COMMANDS(result, RepresentativeGolden(item.profile));
        }
        else
        {
            EXPECT_ERROR(result, CommandBuildErrorCode::kUnsupportedProfile, "$profile");
        }
    }
    CHECK(covered.size() == 38);
}

void TestSpecialSubtypes()
{
    // All six 9-002 remote subtypes: 002/003/012/013 RemoteWindow,
    // 004 RemoteSwitch, 005 RemoteLight.
    struct RemoteCase
    {
        const char * subTypeNo;
        ProfileId profile;
    };
    const RemoteCase kRemoteCases[] = {
        { "9-002-002", ProfileId::kRemoteWindow }, { "9-002-003", ProfileId::kRemoteWindow },
        { "9-002-004", ProfileId::kRemoteSwitch }, { "9-002-005", ProfileId::kRemoteLight },
        { "9-002-012", ProfileId::kRemoteWindow }, { "9-002-013", ProfileId::kRemoteWindow },
    };
    for (const RemoteCase & item : kRemoteCases)
    {
        const std::optional<ProfileId> mapped = MapDeviceProfile("9-002", item.subTypeNo);
        CHECK(mapped.has_value());
        CHECK(mapped.has_value() && *mapped == item.profile);
        const BuildResult result = BuildDeviceCommands(item.profile, RepresentativeRequest(item.profile));
        EXPECT_COMMANDS(result, RepresentativeGolden(item.profile));
    }
    CHECK(!MapDeviceProfile("9-002", "9-002-999").has_value());

    // Both "no percent" window subtypes are the binary profile.
    struct BinaryCase
    {
        const char * typeNo;
        const char * subTypeNo;
    };
    const BinaryCase kBinary[] = {
        { "4-001", "4-001-010" },
        { "4-002", "4-002-006" },
    };
    for (const BinaryCase & item : kBinary)
    {
        const std::optional<ProfileId> mapped = MapDeviceProfile(item.typeNo, item.subTypeNo);
        CHECK(mapped.has_value());
        CHECK(mapped.has_value() && *mapped == ProfileId::kWindowCoveringBinary);

        DeviceCommandRequest request;
        request.windowMotion = WindowMotion::kOpening;
        EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringBinary, request), R"([{"code":"control","value":"open"}])");

        DeviceCommandRequest lift;
        lift.liftPercent = 25;
        EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringBinary, lift), CommandBuildErrorCode::kUnsupportedAction,
                     "liftPercent");
    }

    // Plain 4-001/4-002 (any other subtype) stays position-aware.
    const std::optional<ProfileId> plain = MapDeviceProfile("4-001", "");
    CHECK(plain.has_value() && *plain == ProfileId::kWindowCoveringPosition);
    const std::optional<ProfileId> other = MapDeviceProfile("4-002", "4-002-999");
    CHECK(other.has_value() && *other == ProfileId::kWindowCoveringPosition);
}

void TestGroupTypeCoverage()
{
    std::set<std::string> seen;
    std::set<int> groupProfiles;
    for (const GroupCase & item : kGroupCases)
    {
        const std::optional<ProfileId> mapped = MapGroupProfile(item.groupType);
        CHECK(mapped.has_value());
        if (!mapped.has_value())
        {
            continue;
        }
        CHECK(*mapped == item.profile);
        CHECK(seen.insert(item.groupType).second);
        groupProfiles.insert(static_cast<int>(item.profile));
        CHECK(IsGroupProfile(item.profile));

        const BuildResult result = BuildGroupCommands(item.profile, RepresentativeRequest(item.profile));
        EXPECT_COMMANDS(result, RepresentativeGolden(item.profile));

        // Go's group handlers produce the same code/value maps as the matching
        // device family; BuildDeviceCommands must accept every shared profile.
        if (item.profile != ProfileId::kOnOffGroup)
        {
            EXPECT_COMMANDS(BuildDeviceCommands(item.profile, RepresentativeRequest(item.profile)),
                            RepresentativeGolden(item.profile));
        }
        else
        {
            EXPECT_ERROR(BuildDeviceCommands(item.profile, RepresentativeRequest(item.profile)),
                         CommandBuildErrorCode::kUnsupportedProfile, "$profile");
        }
    }
    CHECK(seen.size() == 14);
    CHECK(groupProfiles.size() == 11); // 14 types -> 11 distinct profiles

    // IsGroupProfile must be exactly the set reachable from MapGroupProfile.
    CHECK(sizeof(kAllProfiles) / sizeof(kAllProfiles[0]) == 27);
    for (const ProfileId profile : kAllProfiles)
    {
        const bool expected = groupProfiles.count(static_cast<int>(profile)) != 0;
        CHECK(IsGroupProfile(profile) == expected);

        if (!expected)
        {
            DeviceCommandRequest request = RepresentativeRequest(profile);
            if (!HasControls(profile))
            {
                // BuildGroupCommands checks group eligibility before the
                // "has no controls" rule.
                request.onOff = true;
            }
            const BuildResult result = BuildGroupCommands(profile, request);
            EXPECT_ERROR(result, CommandBuildErrorCode::kUnsupportedProfile, "$profile");
        }
    }
    CHECK(!IsGroupProfile(ProfileId::kUnknown));
    CHECK(!IsGroupProfile(static_cast<ProfileId>(9999)));
}

/// Union of profiles reached through the device table, special subtypes and
/// group table must be all 27 enumerators.
void TestAllProfileIdsCovered()
{
    std::set<int> profiles;
    for (const DeviceCase & item : kDeviceCases)
    {
        profiles.insert(static_cast<int>(item.profile));
    }
    profiles.insert(static_cast<int>(ProfileId::kWindowCoveringBinary));
    profiles.insert(static_cast<int>(ProfileId::kRemoteLight));
    profiles.insert(static_cast<int>(ProfileId::kRemoteWindow));
    for (const GroupCase & item : kGroupCases)
    {
        profiles.insert(static_cast<int>(item.profile));
    }
    CHECK(profiles.size() == 27);
    for (const ProfileId profile : kAllProfiles)
    {
        CHECK(profiles.count(static_cast<int>(profile)) != 0);
    }
}

// ---------------------------------------------------------------------------
// Goldens
// ---------------------------------------------------------------------------

void TestLightGoldens()
{
    DeviceCommandRequest request;
    request.onOff = false;
    for (const ProfileId profile : { ProfileId::kOnOffLight, ProfileId::kSwitch, ProfileId::kOutlet })
    {
        EXPECT_COMMANDS(BuildDeviceCommands(profile, request), R"([{"code":"switch","value":"off"}])");
    }

    request       = DeviceCommandRequest{};
    request.onOff = true;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kOnOffLight, request), R"([{"code":"switch","value":"on"}])");

    // Dimmable light: switch then light; brightness alone is also valid.
    request                   = DeviceCommandRequest{};
    request.onOff             = true;
    request.brightnessPercent = 42;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kDimmableLight, request),
                    R"([{"code":"switch","value":"on"},{"code":"light","value":42}])");
    request                   = DeviceCommandRequest{};
    request.brightnessPercent = 100;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kDimmableLight, request), R"([{"code":"light","value":100}])");
    request.brightnessPercent = 0;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kDimmableLight, request), R"([{"code":"light","value":0}])");

    // C-01: CT-only (3-002 / Color group) has no brightness at all.
    request                        = DeviceCommandRequest{};
    request.onOff                  = true;
    request.colorTemperatureKelvin = 6500;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kColorTemperatureOnlyLight, request),
                    R"([{"code":"switch","value":"on"},{"code":"color_temp","value":6500}])");
    request                   = DeviceCommandRequest{};
    request.brightnessPercent = 50;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorTemperatureOnlyLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "brightnessPercent");

    // Dimmable CT: all three codes in Go group-key order.
    request                        = DeviceCommandRequest{};
    request.onOff                  = true;
    request.brightnessPercent      = 70;
    request.colorTemperatureKelvin = 4000;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kDimmableColorTemperatureLight, request),
                    R"([{"code":"switch","value":"on"},{"code":"light","value":70},{"code":"color_temp","value":4000}])");

    // No colour_temp or HS colour command may be produced for CT-only.
    request       = DeviceCommandRequest{};
    request.color = HsvColor{ 10, 20 };
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorTemperatureOnlyLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "color");
    request.brightnessPercent = 30;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorTemperatureOnlyLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "brightnessPercent");
}

void TestColorLightGoldens()
{
    // C-02: colour light uses only the Go `color` object {h,s,v}; never
    // `light` and never color_temp.
    DeviceCommandRequest request;
    request.onOff             = true;
    request.color             = HsvColor{ 120, 80 };
    request.brightnessPercent = 55;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kColorLight, request),
                    R"([{"code":"switch","value":"on"},{"code":"color","value":{"h":120,"s":80,"v":55}}])");

    // Colour-only: no switch code at all.
    request                   = DeviceCommandRequest{};
    request.color             = HsvColor{ 0, 0 };
    request.brightnessPercent = 0;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kColorLight, request), R"([{"code":"color","value":{"h":0,"s":0,"v":0}}])");

    // Boundaries of hue/saturation/value.
    request                   = DeviceCommandRequest{};
    request.color             = HsvColor{ 360, 100 };
    request.brightnessPercent = 100;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kColorLight, request),
                    R"([{"code":"color","value":{"h":360,"s":100,"v":100}}])");

    // switch=false + colour: unlike Go's 300ms assembly (which discards the
    // pending colour when switch is off), an explicit request is not dropped.
    request                   = DeviceCommandRequest{};
    request.onOff             = false;
    request.color             = HsvColor{ 250, 100 };
    request.brightnessPercent = 50;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kColorLight, request),
                    R"([{"code":"switch","value":"off"},{"code":"color","value":{"h":250,"s":100,"v":50}}])");

    // h/s and v must be supplied together.
    request                   = DeviceCommandRequest{};
    request.brightnessPercent = 55;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorLight, request), CommandBuildErrorCode::kMissingField, "color");
    request       = DeviceCommandRequest{};
    request.color = HsvColor{ 120, 80 };
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorLight, request), CommandBuildErrorCode::kMissingField, "brightnessPercent");

    // Out of range members are rejected before any command is built.
    request                   = DeviceCommandRequest{};
    request.color             = HsvColor{ 361, 80 };
    request.brightnessPercent = 55;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorLight, request), CommandBuildErrorCode::kOutOfRange, "color.hueDegrees");
    request                   = DeviceCommandRequest{};
    request.color             = HsvColor{ 120, 101 };
    request.brightnessPercent = 55;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorLight, request), CommandBuildErrorCode::kOutOfRange,
                 "color.saturationPercent");
    request                   = DeviceCommandRequest{};
    request.color             = HsvColor{ 120, 80 };
    request.brightnessPercent = 101;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorLight, request), CommandBuildErrorCode::kOutOfRange, "brightnessPercent");

    // No colour temperature command for an HS-only light (C-02).
    request                        = DeviceCommandRequest{};
    request.colorTemperatureKelvin = 2700;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "colorTemperatureKelvin");
}

void TestWindowGoldens()
{
    DeviceCommandRequest request;
    request.windowMotion = WindowMotion::kClosing;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), R"([{"code":"control","value":"close"}])");
    request.windowMotion = WindowMotion::kStopped;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), R"([{"code":"control","value":"stop"}])");

    request             = DeviceCommandRequest{};
    request.liftPercent = 0;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), R"([{"code":"control_percent","value":0}])");
    request.liftPercent = 100;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request),
                    R"([{"code":"control_percent","value":100}])");

    // Horizontal tilt: raw = canonical + 90. angle_degree, not light_angle.
    request             = DeviceCommandRequest{};
    request.tiltDegrees = -90;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringHorizontalTilt, request),
                    R"([{"code":"angle_degree","value":0}])");
    request.tiltDegrees = 0;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringHorizontalTilt, request),
                    R"([{"code":"angle_degree","value":90}])");
    request.tiltDegrees = 90;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringHorizontalTilt, request),
                    R"([{"code":"angle_degree","value":180}])");

    // Vertical tilt uses light_angle.
    request.tiltDegrees = -90;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringVerticalTilt, request), R"([{"code":"light_angle","value":0}])");
    request.tiltDegrees = 30;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringVerticalTilt, request),
                    R"([{"code":"light_angle","value":120}])");

    // Complete three-code request in control, control_percent, tilt order.
    request              = DeviceCommandRequest{};
    request.windowMotion = WindowMotion::kStopped;
    request.liftPercent  = 50;
    request.tiltDegrees  = 0;
    EXPECT_COMMANDS(
        BuildDeviceCommands(ProfileId::kWindowCoveringVerticalTilt, request),
        R"([{"code":"control","value":"stop"},{"code":"control_percent","value":50},{"code":"light_angle","value":90}])");

    // Window opener (4-005): control_percent and control; no tilt.
    request              = DeviceCommandRequest{};
    request.windowMotion = WindowMotion::kOpening;
    request.liftPercent  = 100;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowOpener, request),
                    R"([{"code":"control","value":"open"},{"code":"control_percent","value":100}])");
    request             = DeviceCommandRequest{};
    request.tiltDegrees = 0;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowOpener, request), CommandBuildErrorCode::kUnsupportedAction, "tiltDegrees");

    // Tilt is not a capability of a position-only covering.
    request             = DeviceCommandRequest{};
    request.tiltDegrees = 10;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), CommandBuildErrorCode::kUnsupportedAction,
                 "tiltDegrees");

    // Binary window (no percent): direction works, lift does not.
    request              = DeviceCommandRequest{};
    request.windowMotion = WindowMotion::kClosing;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringBinary, request), R"([{"code":"control","value":"close"}])");
    request.windowMotion = WindowMotion::kStopped;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringBinary, request), R"([{"code":"control","value":"stop"}])");

    // Range boundaries.
    request             = DeviceCommandRequest{};
    request.tiltDegrees = -91;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringHorizontalTilt, request), CommandBuildErrorCode::kOutOfRange,
                 "tiltDegrees");
    request.tiltDegrees = 91;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringHorizontalTilt, request), CommandBuildErrorCode::kOutOfRange,
                 "tiltDegrees");
    request             = DeviceCommandRequest{};
    request.liftPercent = 101;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), CommandBuildErrorCode::kOutOfRange,
                 "liftPercent");
    request.liftPercent = 255;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), CommandBuildErrorCode::kOutOfRange,
                 "liftPercent");
}

void TestThermostatGoldens()
{
    DeviceCommandRequest request;
    request.hvacMode = HvacMode::kOff;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request), R"([{"code":"ac_switch","value":"off"}])");
    request.hvacMode = HvacMode::kHeat;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request),
                    R"([{"code":"ac_switch","value":"on"},{"code":"ac_mode","value":"hot"}])");
    request.hvacMode = HvacMode::kCool;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request),
                    R"([{"code":"ac_switch","value":"on"},{"code":"ac_mode","value":"cold"}])");
    request.hvacMode = HvacMode::kAuto;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request),
                    R"([{"code":"ac_switch","value":"on"},{"code":"ac_mode","value":"auto"}])");
    request.hvacMode = HvacMode::kDry;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request),
                    R"([{"code":"ac_switch","value":"on"},{"code":"ac_mode","value":"wet"}])");

    // onOff alone is the plain ac_switch write (no ac_mode).
    request       = DeviceCommandRequest{};
    request.onOff = true;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request), R"([{"code":"ac_switch","value":"on"}])");
    request.onOff = false;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request), R"([{"code":"ac_switch","value":"off"}])");

    // C-03: one ac_set_temp; mode + setpoint are emitted in Go order.
    request                         = DeviceCommandRequest{};
    request.hvacMode                = HvacMode::kAuto;
    request.targetTemperatureCentiC = 2350;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request),
                    R"([{"code":"ac_switch","value":"on"},{"code":"ac_mode","value":"auto"},{"code":"ac_set_temp","value":23.5}])");
    request                         = DeviceCommandRequest{};
    request.targetTemperatureCentiC = 2200;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request), R"([{"code":"ac_set_temp","value":22}])");
    request.targetTemperatureCentiC = 1;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request), R"([{"code":"ac_set_temp","value":0.01}])");
    request.targetTemperatureCentiC = -1234;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request), R"([{"code":"ac_set_temp","value":-12.34}])");
    request.targetTemperatureCentiC = -27315;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request), R"([{"code":"ac_set_temp","value":-273.15}])");
    request.targetTemperatureCentiC = 32766;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request), R"([{"code":"ac_set_temp","value":327.66}])");

    // Conflicting onOff/hvacMode is not silently resolved.
    request          = DeviceCommandRequest{};
    request.onOff    = true;
    request.hvacMode = HvacMode::kOff;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, request), CommandBuildErrorCode::kInvalidValue, "onOff");
    request          = DeviceCommandRequest{};
    request.onOff    = false;
    request.hvacMode = HvacMode::kHeat;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, request), CommandBuildErrorCode::kInvalidValue, "onOff");

    // Agreeing onOff + hvacMode emits ac_switch once.
    request          = DeviceCommandRequest{};
    request.onOff    = true;
    request.hvacMode = HvacMode::kCool;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kThermostat, request),
                    R"([{"code":"ac_switch","value":"on"},{"code":"ac_mode","value":"cold"}])");

    // Range check.
    request                         = DeviceCommandRequest{};
    request.targetTemperatureCentiC = 32767;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, request), CommandBuildErrorCode::kOutOfRange,
                 "targetTemperatureCentiC");
    request.targetTemperatureCentiC = -27316;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, request), CommandBuildErrorCode::kOutOfRange,
                 "targetTemperatureCentiC");
}

void TestHeaterGoldens()
{
    DeviceCommandRequest request;
    request.onOff = true;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kHeater, request), R"([{"code":"fh_switch","value":"on"}])");
    request.onOff = false;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kHeater, request), R"([{"code":"fh_switch","value":"off"}])");

    request          = DeviceCommandRequest{};
    request.hvacMode = HvacMode::kHeat;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kHeater, request), R"([{"code":"fh_switch","value":"on"}])");
    request.hvacMode = HvacMode::kOff;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kHeater, request), R"([{"code":"fh_switch","value":"off"}])");

    // Heater has no cooling/auto mode (Go: fh_switch v==1 on, everything else
    // off; a canonical mode request may only be Heat or Off).
    request.hvacMode = HvacMode::kCool;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kHeater, request), CommandBuildErrorCode::kInvalidValue, "hvacMode");
    request.hvacMode = HvacMode::kAuto;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kHeater, request), CommandBuildErrorCode::kInvalidValue, "hvacMode");

    request          = DeviceCommandRequest{};
    request.onOff    = true;
    request.hvacMode = HvacMode::kOff;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kHeater, request), CommandBuildErrorCode::kInvalidValue, "onOff");

    request                         = DeviceCommandRequest{};
    request.onOff                   = true;
    request.targetTemperatureCentiC = 2250;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kHeater, request),
                    R"([{"code":"fh_switch","value":"on"},{"code":"fh_set_temp","value":22.5}])");
    request                         = DeviceCommandRequest{};
    request.targetTemperatureCentiC = 2100;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kHeater, request), R"([{"code":"fh_set_temp","value":21}])");
    request.hvacMode                = HvacMode::kHeat;
    request.targetTemperatureCentiC = 2250;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kHeater, request),
                    R"([{"code":"fh_switch","value":"on"},{"code":"fh_set_temp","value":22.5}])");
}

void TestVentilationGoldens()
{
    DeviceCommandRequest request;
    request.onOff = true;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, request), R"([{"code":"fa_switch","value":"on"}])");
    request.onOff = false;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, request), R"([{"code":"fa_switch","value":"off"}])");

    // C-04 semantic-name mapping: kManual -> "manual", kAuto -> "auto".
    request                 = DeviceCommandRequest{};
    request.ventilationMode = VentilationMode::kManual;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, request), R"([{"code":"fa_work_mode","value":"manual"}])");
    request.ventilationMode = VentilationMode::kAuto;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, request), R"([{"code":"fa_work_mode","value":"auto"}])");
    request.ventilationMode = VentilationMode::kExhaust;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, request), R"([{"code":"fa_work_mode","value":"exhaust"}])");
    request.ventilationMode = VentilationMode::kIndoorLoop;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, request), R"([{"code":"fa_work_mode","value":"indoor_loop"}])");

    // on + manual / on + auto (C-04: High / Auto), fa_switch first.
    request                 = DeviceCommandRequest{};
    request.onOff           = true;
    request.ventilationMode = VentilationMode::kManual;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, request),
                    R"([{"code":"fa_switch","value":"on"},{"code":"fa_work_mode","value":"manual"}])");
    request.ventilationMode = VentilationMode::kAuto;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, request),
                    R"([{"code":"fa_switch","value":"on"},{"code":"fa_work_mode","value":"auto"}])");

    // C-04 fan: three reachable states, no fan-speed code exists.
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, MakeVentilationFanRequest(VentilationFanMode::kOff)),
                    R"([{"code":"fa_switch","value":"off"}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, MakeVentilationFanRequest(VentilationFanMode::kHigh)),
                    R"([{"code":"fa_switch","value":"on"},{"code":"fa_work_mode","value":"manual"}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kVentilation, MakeVentilationFanRequest(VentilationFanMode::kAuto)),
                    R"([{"code":"fa_switch","value":"on"},{"code":"fa_work_mode","value":"auto"}])");

    // No brightness/fan percent code exists.
    request                   = DeviceCommandRequest{};
    request.brightnessPercent = 50;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kVentilation, request), CommandBuildErrorCode::kUnsupportedAction,
                 "brightnessPercent");

    // C-10: the FA group only has fa_switch.
    request       = DeviceCommandRequest{};
    request.onOff = true;
    EXPECT_COMMANDS(BuildGroupCommands(ProfileId::kOnOffGroup, request), R"([{"code":"fa_switch","value":"on"}])");
    request                 = DeviceCommandRequest{};
    request.ventilationMode = VentilationMode::kAuto;
    EXPECT_ERROR(BuildGroupCommands(ProfileId::kOnOffGroup, request), CommandBuildErrorCode::kUnsupportedAction, "ventilationMode");
}

void TestRemoteGoldens()
{
    // C-05: RemoteSwitch / RemoteLight On -> custom_key1, Off -> custom_key2
    // in the cloud (default) wire form: {"code":"custom_key1","value":{}}.
    DeviceCommandRequest on;
    on.onOff = true;
    DeviceCommandRequest off;
    off.onOff = false;
    for (const ProfileId profile : { ProfileId::kRemoteSwitch, ProfileId::kRemoteLight })
    {
        EXPECT_COMMANDS(BuildDeviceCommands(profile, on), R"([{"code":"custom_key1","value":{}}])");
        EXPECT_COMMANDS(BuildDeviceCommands(profile, off), R"([{"code":"custom_key2","value":{}}])");
    }

    // C-06: RemoteWindow Open -> custom_key1, Close -> custom_key3, no percent.
    DeviceCommandRequest open;
    open.windowMotion = WindowMotion::kOpening;
    DeviceCommandRequest close;
    close.windowMotion = WindowMotion::kClosing;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteWindow, open), R"([{"code":"custom_key1","value":{}}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteWindow, close), R"([{"code":"custom_key3","value":{}}])");

    // The stop action is not a remote key (neither key1 nor key3).
    DeviceCommandRequest stop;
    stop.windowMotion = WindowMotion::kStopped;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kRemoteWindow, stop), CommandBuildErrorCode::kUnsupportedAction, "windowMotion");

    // LAN wire form, explicitly chosen by the caller (never silently switched).
    CommandBuildOptions lan;
    lan.remoteKeyForm = RemoteKeyForm::kRemoteExecute;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteSwitch, on, lan), R"([{"code":"remote_execute","value":"custom_key1"}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteSwitch, off, lan),
                    R"([{"code":"remote_execute","value":"custom_key2"}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteLight, on, lan), R"([{"code":"remote_execute","value":"custom_key1"}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteLight, off, lan), R"([{"code":"remote_execute","value":"custom_key2"}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteWindow, open, lan),
                    R"([{"code":"remote_execute","value":"custom_key1"}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteWindow, close, lan),
                    R"([{"code":"remote_execute","value":"custom_key3"}])");

    // No `switch` command and no control_percent for remotes.
    const BuildResult remoteResult = BuildDeviceCommands(ProfileId::kRemoteSwitch, on);
    CHECK(remoteResult.ok());
    if (remoteResult.ok())
    {
        CHECK(remoteResult.value.size() == 1);
        const JsonValue * code = remoteResult.value[0].Find("code");
        CHECK(code != nullptr && code->AsString() != "switch");
        const JsonValue * value = remoteResult.value[0].Find("value");
        CHECK(value != nullptr && value->IsObject() && value->Size() == 0);
    }
    DeviceCommandRequest lift;
    lift.liftPercent = 50;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kRemoteWindow, lift), CommandBuildErrorCode::kUnsupportedAction, "liftPercent");

    // C-05: same-value repeats are not swallowed.  The builder has no state:
    // the same On request twice yields the same non-empty command each time.
    const BuildResult first  = BuildDeviceCommands(ProfileId::kRemoteSwitch, on);
    const BuildResult second = BuildDeviceCommands(ProfileId::kRemoteSwitch, on);
    EXPECT_COMMANDS(first, R"([{"code":"custom_key1","value":{}}])");
    EXPECT_COMMANDS(second, R"([{"code":"custom_key1","value":{}}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteLight, off), R"([{"code":"custom_key2","value":{}}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteLight, off), R"([{"code":"custom_key2","value":{}}])");
    const BuildResult firstLan  = BuildDeviceCommands(ProfileId::kRemoteLight, on, lan);
    const BuildResult secondLan = BuildDeviceCommands(ProfileId::kRemoteLight, on, lan);
    EXPECT_COMMANDS(firstLan, R"([{"code":"remote_execute","value":"custom_key1"}])");
    EXPECT_COMMANDS(secondLan, R"([{"code":"remote_execute","value":"custom_key1"}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteWindow, open), R"([{"code":"custom_key1","value":{}}])");
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kRemoteWindow, open), R"([{"code":"custom_key1","value":{}}])");

    // No remote profile emits switch/control_percent/color etc.
    DeviceCommandRequest brightness;
    brightness.brightnessPercent = 50;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kRemoteLight, brightness), CommandBuildErrorCode::kUnsupportedAction,
                 "brightnessPercent");
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kRemoteSwitch, open), CommandBuildErrorCode::kUnsupportedAction, "windowMotion");
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kRemoteWindow, on), CommandBuildErrorCode::kUnsupportedAction, "onOff");

    // Unknown RemoteKeyForm is a structured invalid-value error.
    CommandBuildOptions badOptions;
    badOptions.remoteKeyForm = static_cast<RemoteKeyForm>(9);
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kRemoteSwitch, on, badOptions), CommandBuildErrorCode::kInvalidValue,
                 "remoteKeyForm");
}

// ---------------------------------------------------------------------------
// Error paths
// ---------------------------------------------------------------------------

void TestUnsupportedActions()
{
    DeviceCommandRequest request;

    request.brightnessPercent = 50;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kOnOffLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "brightnessPercent");
    request                        = DeviceCommandRequest{};
    request.colorTemperatureKelvin = 2700;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kSwitch, request), CommandBuildErrorCode::kUnsupportedAction,
                 "colorTemperatureKelvin");
    request             = DeviceCommandRequest{};
    request.tiltDegrees = 0;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kOutlet, request), CommandBuildErrorCode::kUnsupportedAction, "tiltDegrees");

    request       = DeviceCommandRequest{};
    request.color = HsvColor{ 1, 2 };
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kDimmableLight, request), CommandBuildErrorCode::kUnsupportedAction, "color");
    request                        = DeviceCommandRequest{};
    request.colorTemperatureKelvin = 2700;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kDimmableLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "colorTemperatureKelvin");
    request       = DeviceCommandRequest{};
    request.color = HsvColor{ 1, 2 };
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kDimmableColorTemperatureLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "color");

    request             = DeviceCommandRequest{};
    request.tiltDegrees = 0;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), CommandBuildErrorCode::kUnsupportedAction,
                 "tiltDegrees");
    request                   = DeviceCommandRequest{};
    request.brightnessPercent = 50;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), CommandBuildErrorCode::kUnsupportedAction,
                 "brightnessPercent");
    request              = DeviceCommandRequest{};
    request.windowMotion = WindowMotion::kOpening;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, request), CommandBuildErrorCode::kUnsupportedAction, "windowMotion");
    request             = DeviceCommandRequest{};
    request.liftPercent = 50;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, request), CommandBuildErrorCode::kUnsupportedAction, "liftPercent");
    request                 = DeviceCommandRequest{};
    request.ventilationMode = VentilationMode::kAuto;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kHeater, request), CommandBuildErrorCode::kUnsupportedAction, "ventilationMode");
    request       = DeviceCommandRequest{};
    request.color = HsvColor{ 1, 2 };
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kVentilation, request), CommandBuildErrorCode::kUnsupportedAction, "color");
    request             = DeviceCommandRequest{};
    request.tiltDegrees = 0;
    EXPECT_ERROR(BuildGroupCommands(ProfileId::kOnOffGroup, request), CommandBuildErrorCode::kUnsupportedAction, "tiltDegrees");

    // Precedence: an unsupported field is reported before an out-of-range one,
    // in the declaration order of DeviceCommandRequest.
    request                        = DeviceCommandRequest{};
    request.brightnessPercent      = 200;
    request.colorTemperatureKelvin = 0;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kOnOffLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "brightnessPercent");
    request                        = DeviceCommandRequest{};
    request.colorTemperatureKelvin = 2700;
    request.brightnessPercent      = 50;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kOnOffLight, request), CommandBuildErrorCode::kUnsupportedAction,
                 "brightnessPercent");

    // Sensor profiles are read-only: the whole profile is unsupported, even
    // for an empty request (no command may be invented for them).
    for (const ProfileId profile :
         { ProfileId::kTemperatureSensor, ProfileId::kHumiditySensor, ProfileId::kLightSensor, ProfileId::kCarbonDioxideSensor,
           ProfileId::kAirQualitySensor, ProfileId::kOccupancySensor, ProfileId::kMotionSensor, ProfileId::kMultiParameterSensor })
    {
        DeviceCommandRequest empty;
        EXPECT_ERROR(BuildDeviceCommands(profile, empty), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
        DeviceCommandRequest on;
        on.onOff = true;
        EXPECT_ERROR(BuildDeviceCommands(profile, on), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
    }
}

void TestMissingAndUnknown()
{
    DeviceCommandRequest empty;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kOnOffLight, empty), CommandBuildErrorCode::kMissingField, "$request");
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kDimmableLight, empty), CommandBuildErrorCode::kMissingField, "$request");
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, empty), CommandBuildErrorCode::kMissingField, "$request");
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kRemoteSwitch, empty), CommandBuildErrorCode::kMissingField, "$request");
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorLight, empty), CommandBuildErrorCode::kMissingField, "$request");

    // Unknown ProfileId values (kUnknown and an out-of-enum cast).
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kUnknown, empty), CommandBuildErrorCode::kUnknownProfile, "$profile");
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kUnknown, DeviceCommandRequest{}), CommandBuildErrorCode::kUnknownProfile,
                 "$profile");
    EXPECT_ERROR(BuildDeviceCommands(static_cast<ProfileId>(9999), empty), CommandBuildErrorCode::kUnknownProfile, "$profile");
    EXPECT_ERROR(BuildGroupCommands(static_cast<ProfileId>(9999), empty), CommandBuildErrorCode::kUnknownProfile, "$profile");

    // Group-only / device-only profiles are rejected by the wrong entry point.
    DeviceCommandRequest on;
    on.onOff = true;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kOnOffGroup, on), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
    EXPECT_ERROR(BuildGroupCommands(ProfileId::kOnOffLight, on), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
    EXPECT_ERROR(BuildGroupCommands(ProfileId::kOutlet, on), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
    EXPECT_ERROR(BuildGroupCommands(ProfileId::kWindowOpener, on), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
    EXPECT_ERROR(BuildGroupCommands(ProfileId::kVentilation, on), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
    EXPECT_ERROR(BuildGroupCommands(ProfileId::kRemoteSwitch, on), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
    EXPECT_ERROR(BuildGroupCommands(ProfileId::kWindowCoveringBinary, on), CommandBuildErrorCode::kUnsupportedProfile, "$profile");
}

void TestRangeAndInvalidEnums()
{
    DeviceCommandRequest request;
    request.brightnessPercent = 101;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kDimmableLight, request), CommandBuildErrorCode::kOutOfRange, "brightnessPercent");
    request.brightnessPercent = 255;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kDimmableLight, request), CommandBuildErrorCode::kOutOfRange, "brightnessPercent");

    // Kelvin (not mired): only values for which model::KelvinToMatterMired
    // succeeds are accepted; 16 K is the smallest valid one.
    request                        = DeviceCommandRequest{};
    request.colorTemperatureKelvin = 0;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorTemperatureOnlyLight, request), CommandBuildErrorCode::kOutOfRange,
                 "colorTemperatureKelvin");
    request.colorTemperatureKelvin = 15;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kColorTemperatureOnlyLight, request), CommandBuildErrorCode::kOutOfRange,
                 "colorTemperatureKelvin");
    request.colorTemperatureKelvin = 16;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kColorTemperatureOnlyLight, request), R"([{"code":"color_temp","value":16}])");
    request.colorTemperatureKelvin = 4294967295u;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kColorTemperatureOnlyLight, request),
                    R"([{"code":"color_temp","value":4294967295}])");

    // Invalid enum discriminants (the typed equivalent of a wrong JSON type).
    request          = DeviceCommandRequest{};
    request.hvacMode = static_cast<HvacMode>(5);
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, request), CommandBuildErrorCode::kInvalidValue, "hvacMode");
    request.hvacMode = static_cast<HvacMode>(255);
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kThermostat, request), CommandBuildErrorCode::kInvalidValue, "hvacMode");

    request                 = DeviceCommandRequest{};
    request.ventilationMode = static_cast<VentilationMode>(4);
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kVentilation, request), CommandBuildErrorCode::kInvalidValue, "ventilationMode");

    request              = DeviceCommandRequest{};
    request.windowMotion = static_cast<WindowMotion>(3);
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kWindowCoveringPosition, request), CommandBuildErrorCode::kInvalidValue,
                 "windowMotion");

    // Wrong mode for the heater.
    request          = DeviceCommandRequest{};
    request.hvacMode = HvacMode::kCool;
    EXPECT_ERROR(BuildDeviceCommands(ProfileId::kHeater, request), CommandBuildErrorCode::kInvalidValue, "hvacMode");

    // A remoteKeyForm only matters for remote profiles; valid options on a
    // normal light profile are ignored.
    CommandBuildOptions options;
    options.remoteKeyForm = static_cast<RemoteKeyForm>(7);
    request               = DeviceCommandRequest{};
    request.onOff         = true;
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kOnOffLight, request, options), R"([{"code":"switch","value":"on"}])");
}

// ---------------------------------------------------------------------------
// Whole-matrix sweep: every profile x every request field, structured result.
// ---------------------------------------------------------------------------

enum ProbeField
{
    kProbeOnOff = 0,
    kProbeBrightness,
    kProbeColorTemp,
    kProbeColor,
    kProbeWindowMotion,
    kProbeLift,
    kProbeTilt,
    kProbeHvacMode,
    kProbeTargetTemp,
    kProbeVentilationMode,
    kProbeCount,
};

const char * const kProbeNames[kProbeCount] = {
    "onOff",       "brightnessPercent", "colorTemperatureKelvin",  "color",           "windowMotion", "liftPercent",
    "tiltDegrees", "hvacMode",          "targetTemperatureCentiC", "ventilationMode",
};

DeviceCommandRequest ProbeRequest(ProbeField field)
{
    DeviceCommandRequest request;
    switch (field)
    {
    case kProbeOnOff:
        request.onOff = true;
        break;
    case kProbeBrightness:
        request.brightnessPercent = 42;
        break;
    case kProbeColorTemp:
        request.colorTemperatureKelvin = 2700;
        break;
    case kProbeColor:
        request.color = HsvColor{ 120, 80 };
        break;
    case kProbeWindowMotion:
        request.windowMotion = WindowMotion::kOpening;
        break;
    case kProbeLift:
        request.liftPercent = 40;
        break;
    case kProbeTilt:
        request.tiltDegrees = -30;
        break;
    case kProbeHvacMode:
        request.hvacMode = HvacMode::kCool;
        break;
    case kProbeTargetTemp:
        request.targetTemperatureCentiC = 2650;
        break;
    case kProbeVentilationMode:
        request.ventilationMode = VentilationMode::kAuto;
        break;
    case kProbeCount:
        break;
    }
    return request;
}

void TestFieldSweep()
{
    int accepted = 0;
    int rejected = 0;
    for (const ProfileId profile : kAllProfiles)
    {
        for (int field = 0; field < kProbeCount; ++field)
        {
            const BuildResult result = BuildDeviceCommands(profile, ProbeRequest(static_cast<ProbeField>(field)));
            if (result.ok())
            {
                ++accepted;
                CheckCommandShape(result.value);
                CHECK(HasControls(profile));
            }
            else
            {
                ++rejected;
                CHECK(result.error.code != CommandBuildErrorCode::kNone);
                CHECK(!result.error.field.empty());
                CHECK(!result.error.detail.empty());
                CHECK(result.value.empty());
                CHECK(!result.error.ToString().empty());
                if (!HasControls(profile))
                {
                    CHECK(result.error.code == CommandBuildErrorCode::kUnsupportedProfile);
                }
                if (result.error.code == CommandBuildErrorCode::kUnsupportedAction)
                {
                    CHECK(result.error.field == kProbeNames[field]);
                }
            }
        }
    }
    CHECK(accepted > 0);
    CHECK(rejected > 0);
    CHECK(accepted + rejected == 27 * kProbeCount);
}

// ---------------------------------------------------------------------------
// Small helpers and error-name checks
// ---------------------------------------------------------------------------

void TestErrorNames()
{
    CHECK(std::string(CommandBuildErrorCodeName(CommandBuildErrorCode::kNone)) == "none");
    CHECK(std::string(CommandBuildErrorCodeName(CommandBuildErrorCode::kUnknownProfile)) == "unknown-profile");
    CHECK(std::string(CommandBuildErrorCodeName(CommandBuildErrorCode::kUnsupportedProfile)) == "unsupported-profile");
    CHECK(std::string(CommandBuildErrorCodeName(CommandBuildErrorCode::kUnsupportedAction)) == "unsupported-action");
    CHECK(std::string(CommandBuildErrorCodeName(CommandBuildErrorCode::kMissingField)) == "missing-field");
    CHECK(std::string(CommandBuildErrorCodeName(CommandBuildErrorCode::kOutOfRange)) == "out-of-range");
    CHECK(std::string(CommandBuildErrorCodeName(CommandBuildErrorCode::kInvalidValue)) == "invalid-value");
    CHECK(std::string(CommandBuildErrorCodeName(static_cast<CommandBuildErrorCode>(99))) == "unknown");

    CommandBuildError error;
    CHECK(error.ok());
    CHECK(!static_cast<bool>(error));
    error.code   = CommandBuildErrorCode::kUnsupportedAction;
    error.field  = "brightnessPercent";
    error.detail = "nope";
    CHECK(!error.ok());
    CHECK(static_cast<bool>(error));
    const std::string text = error.ToString();
    CHECK(text.find("unsupported-action") != std::string::npos);
    CHECK(text.find("brightnessPercent") != std::string::npos);
    CHECK(text.find("nope") != std::string::npos);

    BuildResult result;
    CHECK(result.ok());
    result.error.code = CommandBuildErrorCode::kInvalidValue;
    CHECK(!result.ok());
    CHECK(!static_cast<bool>(result));

    // Options default: cloud shape for remote keys.
    const CommandBuildOptions defaults;
    CHECK(defaults.remoteKeyForm == RemoteKeyForm::kCustomKeyCode);
}

void TestGroupUsesSameBuilder()
{
    // The same code/value list for device and group profiles: blind group.
    DeviceCommandRequest blind;
    blind.windowMotion = WindowMotion::kStopped;
    blind.liftPercent  = 25;
    blind.tiltDegrees  = 45;
    const std::string golden =
        R"([{"code":"control","value":"stop"},{"code":"control_percent","value":25},{"code":"angle_degree","value":135}])";
    EXPECT_COMMANDS(BuildDeviceCommands(ProfileId::kWindowCoveringHorizontalTilt, blind), golden.c_str());
    EXPECT_COMMANDS(BuildGroupCommands(ProfileId::kWindowCoveringHorizontalTilt, blind), golden.c_str());
    // Group API is also valid for Breaker (kSwitch) and AC (kThermostat).
    DeviceCommandRequest breaker;
    breaker.onOff = true;
    EXPECT_COMMANDS(BuildGroupCommands(ProfileId::kSwitch, breaker), R"([{"code":"switch","value":"on"}])");
    DeviceCommandRequest ac;
    ac.hvacMode                = HvacMode::kHeat;
    ac.targetTemperatureCentiC = 2100;
    EXPECT_COMMANDS(BuildGroupCommands(ProfileId::kThermostat, ac),
                    R"([{"code":"ac_switch","value":"on"},{"code":"ac_mode","value":"hot"},{"code":"ac_set_temp","value":21}])");
}

} // namespace

int main()
{
    TestDeviceTypeCoverage();
    TestSpecialSubtypes();
    TestGroupTypeCoverage();
    TestAllProfileIdsCovered();
    TestLightGoldens();
    TestColorLightGoldens();
    TestWindowGoldens();
    TestThermostatGoldens();
    TestHeaterGoldens();
    TestVentilationGoldens();
    TestRemoteGoldens();
    TestUnsupportedActions();
    TestMissingAndUnknown();
    TestRangeAndInvalidEnums();
    TestFieldSweep();
    TestErrorNames();
    TestGroupUsesSameBuilder();

    std::printf("command-builder tests: %d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
