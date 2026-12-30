/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the MatterRuntime record -> DeviceDescriptor mapping
 * (src/bridge/MatterRuntimeMapping.h).  No connectedhomeip headers are
 * involved: this is the SDK-free part of the MatterRuntime wiring, covering
 * the first-wave supported profiles (On/Off light, switch, outlet, dimmable
 * light, temperature sensor, window covering position and lift+tilt) and the
 * explicit unsupported / missing-required-state / unit-conversion rules.
 *
 * It does NOT exercise BridgeEndpointManager/connectedhomeip itself; the full
 * endpoint stack is covered by the Matter build/smoke only.
 */

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <variant>

#include "bridge/MatterRuntimeMapping.h"
#include "model/EntityTypes.h"
#include "model/UnitConversions.h"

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

using namespace dxh::bridge;
using namespace dxh::model;

StableUid TestUid(uint32_t number)
{
    StableUid uid{};
    uid[0]  = 0x5A;
    uid[12] = static_cast<uint8_t>((number >> 24) & 0xFF);
    uid[13] = static_cast<uint8_t>((number >> 16) & 0xFF);
    uid[14] = static_cast<uint8_t>((number >> 8) & 0xFF);
    uid[15] = static_cast<uint8_t>(number & 0xFF);
    return uid;
}

/// Reachable, present, fresh record with a supported OnOffLight shape.
EntityRecord MakeRecord(ProfileId profile)
{
    EntityRecord record;
    record.hostEpoch       = "epoch-1";
    record.revision        = 1;
    record.stableUid       = TestUid(1);
    record.kind            = EntityKind::kDevice;
    record.present         = true;
    record.name            = "Device 1";
    record.profile         = profile;
    record.profileRevision = 1;
    record.online          = OnlineState::kOnline;
    record.availability    = Availability::kFresh;
    return record;
}

void TestProfileToKind()
{
    CHECK(DeviceKindForProfile(ProfileId::kOnOffLight) == DeviceKind::kOnOffLight);
    CHECK(DeviceKindForProfile(ProfileId::kTemperatureSensor) == DeviceKind::kTemperatureSensor);
    CHECK(DeviceKindForProfile(ProfileId::kWindowCoveringPosition) == DeviceKind::kWindowCovering);

    // First wave: switch/outlet reuse the On/Off template with their own
    // device type; dimmable light uses LevelControl; horizontal/vertical tilt
    // share the tilt-capable WindowCovering template.
    CHECK(DeviceKindForProfile(ProfileId::kSwitch) == DeviceKind::kSwitch);
    CHECK(DeviceKindForProfile(ProfileId::kOutlet) == DeviceKind::kOutlet);
    CHECK(DeviceKindForProfile(ProfileId::kDimmableLight) == DeviceKind::kDimmableLight);
    CHECK(DeviceKindForProfile(ProfileId::kWindowCoveringHorizontalTilt) == DeviceKind::kWindowCoveringTilt);
    CHECK(DeviceKindForProfile(ProfileId::kWindowCoveringVerticalTilt) == DeviceKind::kWindowCoveringTilt);

    // Second wave: C-01 CT-only (On/Off Light + ColorControl CT) and 3-003
    // Dimmable CT (0x010C).  The HS+XY colour profile is still not mapped.
    CHECK(DeviceKindForProfile(ProfileId::kColorTemperatureOnlyLight) == DeviceKind::kColorTemperatureOnlyLight);
    CHECK(DeviceKindForProfile(ProfileId::kDimmableColorTemperatureLight) == DeviceKind::kDimmableColorTemperatureLight);
    CHECK(DeviceKindForProfile(ProfileId::kColorLight) == DeviceKind::kColorLight);

    // Third wave: 5-001 Thermostat / 5-002 Heater / 5-003 Ventilation.
    CHECK(DeviceKindForProfile(ProfileId::kThermostat) == DeviceKind::kThermostat);
    CHECK(DeviceKindForProfile(ProfileId::kHeater) == DeviceKind::kHeater);
    CHECK(DeviceKindForProfile(ProfileId::kVentilation) == DeviceKind::kVentilation);

    // Fourth wave (sensors, first batch): humidity and light sensors.
    CHECK(DeviceKindForProfile(ProfileId::kHumiditySensor) == DeviceKind::kHumiditySensor);
    CHECK(DeviceKindForProfile(ProfileId::kLightSensor) == DeviceKind::kLightSensor);
    CHECK(DeviceKindForProfile(ProfileId::kAirQualitySensor) == DeviceKind::kAirQualitySensor);
    CHECK(DeviceKindForProfile(ProfileId::kCarbonDioxideSensor) == DeviceKind::kCarbonDioxideSensor);
    CHECK(DeviceKindForProfile(ProfileId::kOccupancySensor) == DeviceKind::kOccupancySensor);
    CHECK(DeviceKindForProfile(ProfileId::kMotionSensor) == DeviceKind::kMotionSensor);

    // Fifth wave: LF-only WindowCovering, remote action endpoints and the
    // FA group On/Off switch.
    CHECK(DeviceKindForProfile(ProfileId::kWindowCoveringBinary) == DeviceKind::kWindowCoveringBinary);
    CHECK(DeviceKindForProfile(ProfileId::kRemoteSwitch) == DeviceKind::kRemoteSwitch);
    CHECK(DeviceKindForProfile(ProfileId::kRemoteLight) == DeviceKind::kRemoteLight);
    CHECK(DeviceKindForProfile(ProfileId::kRemoteWindow) == DeviceKind::kRemoteWindow);
    CHECK(DeviceKindForProfile(ProfileId::kOnOffGroup) == DeviceKind::kOnOffGroup);
    CHECK(DeviceKindForProfile(ProfileId::kMultiParameterSensor) == DeviceKind::kMultiParameterSensor);

    // Everything outside the implemented templates is unsupported, never a
    // guessed kind.
    CHECK(!DeviceKindForProfile(ProfileId::kUnknown).has_value());
}

void TestReachability()
{
    EntityRecord record = MakeRecord(ProfileId::kOnOffLight);
    record.state.onOff  = true;
    CHECK(IsRecordReachable(record));

    record.availability = Availability::kStale;
    CHECK(!IsRecordReachable(record));
    record.availability = Availability::kFresh;

    record.online = OnlineState::kOffline;
    CHECK(!IsRecordReachable(record));
    record.online = OnlineState::kUnknown;
    CHECK(!IsRecordReachable(record));
    record.online = OnlineState::kOnline;

    record.present = false;
    CHECK(!IsRecordReachable(record));
}

void TestOnOffMapping()
{
    EntityRecord record = MakeRecord(ProfileId::kOnOffLight);
    record.state.onOff  = true;

    const RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    CHECK(result.error == RecordMapError::kNone);
    CHECK(result.descriptor.has_value());
    if (!result.descriptor.has_value())
    {
        return;
    }

    const DeviceDescriptor & descriptor = *result.descriptor;
    CHECK(descriptor.name == "Device 1");
    CHECK(descriptor.reachable);
    CHECK(KindOf(descriptor.state) == DeviceKind::kOnOffLight);
    CHECK(std::get<OnOffLightState>(descriptor.state).onOff);

    // Identity: the physicalId is exactly the 32-hex stableUid rendering the
    // BridgedDevice receives as UniqueID.
    CHECK(descriptor.physicalId == ToUniqueId(record.stableUid));
    CHECK(descriptor.physicalId.size() == 32);
    CHECK(ToUniqueId(record.stableUid) == "5A000000000000000000000000000001");

    record.state.onOff            = std::nullopt;
    const RecordMapResult missing = MapRecordToDeviceDescriptor(record);
    CHECK(!missing.ok());
    CHECK(missing.error == RecordMapError::kMissingRequiredState);

    record.state.onOff          = false;
    record.availability         = Availability::kStale;
    const RecordMapResult stale = MapRecordToDeviceDescriptor(record);
    CHECK(stale.ok());
    CHECK(stale.descriptor.has_value() && !stale.descriptor->reachable);
}

void TestTemperatureMapping()
{
    EntityRecord record            = MakeRecord(ProfileId::kTemperatureSensor);
    record.state.temperatureCentiC = -500;

    const RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kTemperatureSensor);
        const auto & state = std::get<TemperatureSensorState>(result.descriptor->state);
        CHECK(state.measuredValue == -500);
        CHECK(state.minMeasuredValue == kMatterTemperatureMinCentiC);
        CHECK(state.maxMeasuredValue == kMatterTemperatureMaxCentiC);
        CHECK(state.minMeasuredValue < 0); // v1's default range must not truncate negative temperatures
    }

    // Explicit int16 boundary acceptance.
    record.state.temperatureCentiC = kMatterTemperatureMinCentiC;
    CHECK(MapRecordToDeviceDescriptor(record).ok());
    record.state.temperatureCentiC = kMatterTemperatureMaxCentiC;
    CHECK(MapRecordToDeviceDescriptor(record).ok());

    // Out of int16 range: rejected, never silently clamped/published.
    record.state.temperatureCentiC = static_cast<int32_t>(kMatterTemperatureMaxCentiC) + 1;
    RecordMapResult invalid        = MapRecordToDeviceDescriptor(record);
    CHECK(!invalid.ok());
    CHECK(invalid.error == RecordMapError::kInvalidState);

    record.state.temperatureCentiC = static_cast<int32_t>(kMatterTemperatureMinCentiC) - 1;
    invalid                        = MapRecordToDeviceDescriptor(record);
    CHECK(!invalid.ok());
    CHECK(invalid.error == RecordMapError::kInvalidState);

    record.state.temperatureCentiC = std::nullopt;
    const RecordMapResult missing  = MapRecordToDeviceDescriptor(record);
    CHECK(!missing.ok());
    CHECK(missing.error == RecordMapError::kMissingRequiredState);
}

void TestWindowMapping()
{
    EntityRecord record            = MakeRecord(ProfileId::kWindowCoveringPosition);
    record.state.liftPercent       = 25;
    record.state.targetLiftPercent = 75;
    record.state.windowMotion      = WindowMotion::kOpening;

    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kWindowCovering);
        const auto & state = std::get<WindowCoveringState>(result.descriptor->state);
        // canonical open-percent 25 -> Matter lift (100-25)*100 = 7500
        CHECK(state.liftPercent100ths == 7500);
        CHECK(state.targetLiftPercent100ths == 2500);
        CHECK(state.motion == WindowCoveringMotion::kOpening);
    }

    // 100 = open -> Matter lift 0; 0 = closed -> Matter lift 10000.
    record.state.liftPercent       = 100;
    record.state.targetLiftPercent = 100;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(std::get<WindowCoveringState>(result.descriptor->state).liftPercent100ths == 0);
        CHECK(std::get<WindowCoveringState>(result.descriptor->state).targetLiftPercent100ths == 0);
    }

    record.state.liftPercent       = 0;
    record.state.targetLiftPercent = 0;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(std::get<WindowCoveringState>(result.descriptor->state).liftPercent100ths == 10000);
        CHECK(std::get<WindowCoveringState>(result.descriptor->state).targetLiftPercent100ths == 10000);
    }

    // Optional target: falls back to the current position (not to "open" 0).
    record.state.liftPercent       = 40;
    record.state.targetLiftPercent = std::nullopt;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(std::get<WindowCoveringState>(result.descriptor->state).liftPercent100ths == 6000);
        CHECK(std::get<WindowCoveringState>(result.descriptor->state).targetLiftPercent100ths == 6000);
    }

    // windowMotion is HAP PositionState: 0=closing, 1=opening, 2=stopped.
    // The old WindowCoveringMotion is 0=stopped, 1=opening, 2=closing: the
    // mapping is an explicit switch, not a cast.
    record.state.windowMotion = WindowMotion::kClosing;
    result                    = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<WindowCoveringState>(result.descriptor->state).motion == WindowCoveringMotion::kClosing);

    record.state.windowMotion = WindowMotion::kStopped;
    result                    = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<WindowCoveringState>(result.descriptor->state).motion == WindowCoveringMotion::kStopped);

    record.state.windowMotion = std::nullopt;
    result                    = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<WindowCoveringState>(result.descriptor->state).motion == WindowCoveringMotion::kStopped);

    // Invalid values are rejected before reaching BridgeEndpointManager.
    record.state.liftPercent = 101;
    result                   = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.liftPercent       = 50;
    record.state.targetLiftPercent = 101;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.targetLiftPercent = 50;
    record.state.windowMotion      = static_cast<WindowMotion>(3);
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.windowMotion = WindowMotion::kStopped;
    record.state.liftPercent  = std::nullopt;
    result                    = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);
}

void TestUnsupportedMapping()
{
    EntityRecord record            = MakeRecord(ProfileId::kUnknown);
    record.state.onOff             = true;
    record.state.brightnessPercent = 50;
    RecordMapResult result         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kUnsupportedProfile);

    // An On/Off Light is not one of the group-capable profiles (host
    // IsGroupProfile list), so a group record with that profile is rejected
    // as an unsupported profile (not an unsupported kind).
    record             = MakeRecord(ProfileId::kOnOffLight);
    record.state.onOff = true;
    record.kind        = EntityKind::kGroup;
    result             = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kUnsupportedProfile);

    // kOnOffGroup is a group-only profile (not a device profile).
    record.kind        = EntityKind::kDevice;
    record.profile     = ProfileId::kOnOffGroup;
    record.state.onOff = true;
    result             = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kUnsupportedProfile);
}

void TestGroupRecordMapping()
{
    // A group record uses the same Matter device type / template as a device
    // with the same profile (host IsGroupProfile list).
    EntityRecord record            = MakeRecord(ProfileId::kDimmableLight);
    record.kind                    = EntityKind::kGroup;
    record.state.onOff             = true;
    record.state.brightnessPercent = 50;
    RecordMapResult result         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kDimmableLight);
        CHECK(std::get<DimmableLightState>(result.descriptor->state).currentLevel == std::optional<uint8_t>(126));
        CHECK(result.descriptor->physicalId == ToUniqueId(record.stableUid));
    }

    EntityRecord switchGroup = MakeRecord(ProfileId::kSwitch);
    switchGroup.kind         = EntityKind::kGroup;
    switchGroup.state.onOff  = true;
    result                   = MapRecordToDeviceDescriptor(switchGroup);
    CHECK(result.ok() && KindOf(result.descriptor->state) == DeviceKind::kSwitch);

    // Device-only profiles (not in IsGroupProfile) are rejected for groups.
    EntityRecord sensor           = MakeRecord(ProfileId::kTemperatureSensor);
    sensor.kind                   = EntityKind::kGroup;
    sensor.state.temperatureCentiC = 2100;
    result                        = MapRecordToDeviceDescriptor(sensor);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kUnsupportedProfile);
}

void TestWindowOpenerMapping()
{
    // 4-005 Window opener: same Window Covering 0x0202 LF+PA_LF template as a
    // position-aware covering; liftPercent is the single canonical position.
    CHECK(DeviceKindForProfile(ProfileId::kWindowOpener) == DeviceKind::kWindowCovering);

    EntityRecord record            = MakeRecord(ProfileId::kWindowOpener);
    record.state.liftPercent       = 25;
    record.state.targetLiftPercent = 75;
    record.state.windowMotion      = WindowMotion::kOpening;
    RecordMapResult result         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kWindowCovering);
        const auto & state = std::get<WindowCoveringState>(result.descriptor->state);
        CHECK(state.liftPercent100ths == 7500);
        CHECK(state.targetLiftPercent100ths == 2500);
        CHECK(state.motion == WindowCoveringMotion::kOpening);
    }
    record.state.liftPercent = std::nullopt;
    result                   = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);
}

void TestSwitchOutletMapping()
{
    const ProfileId profiles[] = { ProfileId::kSwitch, ProfileId::kOutlet };
    for (const ProfileId profile : profiles)
    {
        EntityRecord record = MakeRecord(profile);
        record.state.onOff  = true;
        const RecordMapResult result = MapRecordToDeviceDescriptor(record);
        CHECK(result.ok());
        if (!result.ok())
        {
            continue;
        }
        CHECK(KindOf(result.descriptor->state) == (profile == ProfileId::kSwitch ? DeviceKind::kSwitch : DeviceKind::kOutlet));
        if (profile == ProfileId::kSwitch)
        {
            CHECK(std::get<SwitchState>(result.descriptor->state).onOff);
        }
        else
        {
            CHECK(std::get<OutletState>(result.descriptor->state).onOff);
        }

        record.state.onOff              = std::nullopt;
        const RecordMapResult missing   = MapRecordToDeviceDescriptor(record);
        CHECK(!missing.ok());
        CHECK(missing.error == RecordMapError::kMissingRequiredState);
    }
}

void TestDimmableMapping()
{
    EntityRecord record            = MakeRecord(ProfileId::kDimmableLight);
    record.state.onOff             = true;
    record.state.brightnessPercent = 50;

    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kDimmableLight);
        const auto & state = std::get<DimmableLightState>(result.descriptor->state);
        CHECK(state.onOff);
        CHECK(state.currentLevel.has_value());
        CHECK(state.currentLevel.value_or(0) == 126); // v1 fixed formula: 1 + round(49 * 253 / 99)
    }

    // Boundary mapping: 1 %, 99 % and 100 % stay inside 1..254 (never 253 for
    // 100 %), and every canonical percent round-trips through LevelControl.
    record.state.brightnessPercent = 1;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<DimmableLightState>(result.descriptor->state).currentLevel == std::optional<uint8_t>(1));
    record.state.brightnessPercent = 99;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<DimmableLightState>(result.descriptor->state).currentLevel == std::optional<uint8_t>(251));
    record.state.brightnessPercent = 100;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<DimmableLightState>(result.descriptor->state).currentLevel == std::optional<uint8_t>(254));

    // 0 % is carried by OnOff=false: it must not overwrite the last valid
    // CurrentLevel, so the descriptor carries "no new level".
    record.state.onOff             = false;
    record.state.brightnessPercent = 0;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        const auto & state = std::get<DimmableLightState>(result.descriptor->state);
        CHECK(!state.onOff);
        CHECK(!state.currentLevel.has_value());
    }

    // Missing mandatory state never produces a publishable descriptor.
    record.state.brightnessPercent = 50;
    record.state.brightnessPercent = std::nullopt;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    record.state.brightnessPercent = 101;
    record.state.onOff             = true;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.onOff             = std::nullopt;
    record.state.brightnessPercent = 50;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);
}

void TestColorTemperatureMapping()
{
    // C-01: 3-002 CT-only light -> OnOff Light device type + CT-only ColorControl.
    EntityRecord record                = MakeRecord(ProfileId::kColorTemperatureOnlyLight);
    record.state.onOff                  = true;
    record.state.colorTemperatureKelvin = 3000;

    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kColorTemperatureOnlyLight);
        const auto & state = std::get<ColorTemperatureOnlyLightState>(result.descriptor->state);
        CHECK(state.onOff);
        CHECK(state.colorTemperatureMireds == 334); // ceil(1e6 / 3000)
    }

    record.state.colorTemperatureKelvin = 2700;
    result                              = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<ColorTemperatureOnlyLightState>(result.descriptor->state).colorTemperatureMireds == 371);

    // Kelvin 0 and values beyond the Matter mired range are rejected, not
    // clamped.  15 K -> 66667 mired > 65279.
    record.state.colorTemperatureKelvin = 0;
    result                              = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
    record.state.colorTemperatureKelvin = 15;
    result                              = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.colorTemperatureKelvin = std::nullopt;
    result                              = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    record.state.colorTemperatureKelvin = 3000;
    record.state.onOff                  = std::nullopt;
    result                              = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    // 3-003 Dimmable CT: OnOff + brightness + colour temperature.
    EntityRecord dimmable               = MakeRecord(ProfileId::kDimmableColorTemperatureLight);
    dimmable.state.onOff                = true;
    dimmable.state.brightnessPercent    = 50;
    dimmable.state.colorTemperatureKelvin = 3000;
    result                              = MapRecordToDeviceDescriptor(dimmable);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kDimmableColorTemperatureLight);
        const auto & state = std::get<DimmableColorTemperatureLightState>(result.descriptor->state);
        CHECK(state.onOff);
        CHECK(state.currentLevel == std::optional<uint8_t>(126));
        CHECK(state.colorTemperatureMireds == 334);
    }

    // 0 % brightness is OnOff=false and keeps the last valid level.
    dimmable.state.onOff             = false;
    dimmable.state.brightnessPercent = 0;
    result                           = MapRecordToDeviceDescriptor(dimmable);
    CHECK(result.ok() && !std::get<DimmableColorTemperatureLightState>(result.descriptor->state).currentLevel.has_value());

    dimmable.state.onOff             = true;
    dimmable.state.brightnessPercent = std::nullopt;
    result                           = MapRecordToDeviceDescriptor(dimmable);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    dimmable.state.brightnessPercent    = 50;
    dimmable.state.colorTemperatureKelvin = std::nullopt;
    result                              = MapRecordToDeviceDescriptor(dimmable);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    dimmable.state.colorTemperatureKelvin = 15;
    result                              = MapRecordToDeviceDescriptor(dimmable);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    dimmable.state.colorTemperatureKelvin = 3000;
    dimmable.state.brightnessPercent      = 101;
    result                                = MapRecordToDeviceDescriptor(dimmable);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
}

void TestColorLightMapping()
{
    EntityRecord record          = MakeRecord(ProfileId::kColorLight);
    record.state.onOff           = true;
    record.state.brightnessPercent = 50;
    record.state.color           = HsvColor{ 120, 80 };

    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kColorLight);
        const auto & state = std::get<ColorLightState>(result.descriptor->state);
        CHECK(state.onOff);
        CHECK(state.currentLevel == std::optional<uint8_t>(126));
        CHECK(state.hue == 85);        // round(120 * 254 / 360)
        CHECK(state.saturation == 203); // round(80 * 254 / 100)
        CHECK(state.currentX == 19650); // sRGB/D65 HS -> XY conversion
        CHECK(state.currentY == 37747);
    }

    // 0 % brightness: OnOff=false and no new CurrentLevel; the colour is still
    // mapped (a colour state with the light off is valid).
    record.state.onOff             = false;
    record.state.brightnessPercent = 0;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        const auto & state = std::get<ColorLightState>(result.descriptor->state);
        CHECK(!state.onOff);
        CHECK(!state.currentLevel.has_value());
        CHECK(state.hue == 85);
    }

    // Mandatory fields: onOff, brightnessPercent and color must all be present.
    record.state.onOff             = true;
    record.state.brightnessPercent = 50;
    record.state.color             = std::nullopt;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    record.state.color             = HsvColor{ 120, 80 };
    record.state.brightnessPercent = std::nullopt;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    record.state.brightnessPercent = 50;
    record.state.onOff             = std::nullopt;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    // Out-of-range hue/saturation/brightness is rejected, never clamped.
    record.state.onOff             = true;
    record.state.color             = HsvColor{ 361, 80 };
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.color             = HsvColor{ 120, 101 };
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.color             = HsvColor{ 120, 80 };
    record.state.brightnessPercent = 101;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
}

void TestColorXyConversions()
{
    // sRGB/D65 HS -> XY reference vectors.
    const std::optional<MatterXyColor> white = HsvColorToMatterXy(HsvColor{ 0, 0 });
    CHECK(white.has_value() && white->x == 20414 && white->y == 21478);
    const std::optional<MatterXyColor> red = HsvColorToMatterXy(HsvColor{ 0, 100 });
    CHECK(red.has_value() && red->x == 41779 && red->y == 21542);
    const std::optional<MatterXyColor> green = HsvColorToMatterXy(HsvColor{ 120, 100 });
    CHECK(green.has_value() && green->x == 19584 && green->y == 39167);
    const std::optional<MatterXyColor> blue = HsvColorToMatterXy(HsvColor{ 240, 100 });
    CHECK(blue.has_value() && blue->x == 9792 && blue->y == 3917);

    // hue 360 is the same colour as hue 0.
    CHECK(HsvColorToMatterXy(HsvColor{ 360, 100 }) == red);

    // Out-of-range canonical colour is rejected.
    CHECK(!HsvColorToMatterXy(HsvColor{ 361, 50 }).has_value());
    CHECK(!HsvColorToMatterXy(HsvColor{ 10, 101 }).has_value());
    // A zero y chromaticity and out-of-range XY are rejected.
    CHECK(!MatterXyToHsvColor(20000, 0).has_value());
    CHECK(!MatterXyToHsvColor(65280, 20000).has_value());

    // HS -> XY -> HS round trip over the canonical grid (saturation > 0).
    // Excludes saturation 0 where hue is undefined.
    for (uint16_t hue = 0; hue < 360; hue += 15)
    {
        for (uint8_t saturation = 5; saturation <= 100; saturation += 5)
        {
            const HsvColor color{ hue, saturation };
            const std::optional<MatterXyColor> xy = HsvColorToMatterXy(color);
            CHECK(xy.has_value());
            if (!xy.has_value())
            {
                continue;
            }
            const std::optional<HsvColor> back = MatterXyToHsvColor(xy->x, xy->y);
            CHECK(back.has_value());
            if (!back.has_value())
            {
                continue;
            }
            const int hueDifference = std::abs(static_cast<int>(back->hueDegrees) - static_cast<int>(hue));
            CHECK(hueDifference <= 1 || hueDifference >= 359);
            CHECK(std::abs(static_cast<int>(back->saturationPercent) - static_cast<int>(saturation)) <= 1);
        }
    }

    // White point: saturation is 0 (hue is undefined, reported as 0).
    const std::optional<HsvColor> backWhite = MatterXyToHsvColor(white->x, white->y);
    CHECK(backWhite.has_value() && backWhite->saturationPercent == 0);

    // Matter hue 0..253 -> degrees keeps the hub quantisation reversible.
    for (uint8_t hue = 0; hue <= 253; ++hue)
    {
        const std::optional<uint16_t> degrees = MatterHueToDegrees(hue);
        CHECK(degrees.has_value());
        if (!degrees.has_value())
        {
            continue;
        }
        CHECK(HueDegreesToMatter(*degrees) == std::optional<uint8_t>(hue));
    }
    // hue 254 is the top bucket: its degree value is 360, which is the same
    // angle as 0 and HueDegreesToMatter(360) normalises it to 0.
    CHECK(MatterHueToDegrees(254) == std::optional<uint16_t>(360));
    CHECK(HueDegreesToMatter(360) == std::optional<uint8_t>(0));
    CHECK(!MatterHueToDegrees(255).has_value());
    CHECK(!MatterSaturationToPercent(255).has_value());
    CHECK(MatterSaturationToPercent(254) == std::optional<uint8_t>(100));
    CHECK(MatterSaturationToPercent(0) == std::optional<uint8_t>(0));
}

void TestThermostatMapping()
{
    // 5-001 AC: Thermostat with HEAT+COOL+AUTO, one shared setpoint target.
    EntityRecord record                  = MakeRecord(ProfileId::kThermostat);
    record.state.hvacMode                = HvacMode::kAuto;
    record.state.targetTemperatureCentiC = 2200;

    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kThermostat);
        const auto & state = std::get<ThermostatState>(result.descriptor->state);
        CHECK(state.hvacMode == HvacMode::kAuto);
        CHECK(state.targetTemperatureCentiC == 2200);
        // C-09: no real measurement -> LocalTemperature stays null, never the
        // setpoint.
        CHECK(!state.localTemperatureCentiC.has_value());
    }

    // A real temperatureCentiC becomes LocalTemperature.
    record.state.temperatureCentiC = 2350;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<ThermostatState>(result.descriptor->state).localTemperatureCentiC == std::optional<int16_t>(2350));

    // All canonical modes (including the cloud-only Dry) are allowed for the AC.
    for (const HvacMode mode : { HvacMode::kOff, HvacMode::kHeat, HvacMode::kCool, HvacMode::kAuto, HvacMode::kDry })
    {
        record.state.hvacMode = mode;
        result                = MapRecordToDeviceDescriptor(record);
        CHECK(result.ok() && std::get<ThermostatState>(result.descriptor->state).hvacMode == mode);
    }
    record.state.hvacMode = HvacMode::kAuto;

    // Missing required state never publishes an endpoint.
    record.state.hvacMode                = std::nullopt;
    record.state.targetTemperatureCentiC = 2200;
    result                               = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    record.state.hvacMode                = HvacMode::kAuto;
    record.state.targetTemperatureCentiC = std::nullopt;
    result                               = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    // Out-of-range temperatures are rejected, never clamped.
    record.state.targetTemperatureCentiC = static_cast<int32_t>(kMatterTemperatureMaxCentiC) + 1;
    result                               = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.targetTemperatureCentiC = 2200;
    record.state.temperatureCentiC       = static_cast<int32_t>(kMatterTemperatureMinCentiC) - 1;
    result                               = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    // Boundaries are accepted.
    record.state.temperatureCentiC       = kMatterTemperatureMinCentiC;
    record.state.targetTemperatureCentiC = kMatterTemperatureMaxCentiC;
    CHECK(MapRecordToDeviceDescriptor(record).ok());
}

void TestHeaterMapping()
{
    // 5-002 Heater: the Thermostat device type with HeatingOnly (Off/Heat only).
    EntityRecord record                  = MakeRecord(ProfileId::kHeater);
    record.state.hvacMode                = HvacMode::kHeat;
    record.state.targetTemperatureCentiC = 2000;

    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kHeater);
        const auto & state = std::get<HeaterState>(result.descriptor->state);
        CHECK(state.hvacMode == HvacMode::kHeat);
        CHECK(state.targetTemperatureCentiC == 2000);
        CHECK(!state.localTemperatureCentiC.has_value());
    }

    record.state.hvacMode = HvacMode::kOff;
    result                = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<HeaterState>(result.descriptor->state).hvacMode == HvacMode::kOff);

    // HeatingOnly does not support Cool or Auto.
    record.state.hvacMode = HvacMode::kCool;
    result                = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.hvacMode = HvacMode::kAuto;
    result                = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.hvacMode = HvacMode::kDry;
    result                = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.hvacMode                = HvacMode::kHeat;
    record.state.targetTemperatureCentiC = std::nullopt;
    result                               = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);
}

void TestVentilationMapping()
{
    // 5-003 Ventilation: Air Purifier + OnOff + FanControl (C-04).
    EntityRecord record           = MakeRecord(ProfileId::kVentilation);
    record.state.onOff            = true;
    record.state.ventilationMode  = VentilationMode::kAuto;

    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kVentilation);
        const auto & state = std::get<VentilationState>(result.descriptor->state);
        CHECK(state.onOff);
        CHECK(state.ventilationMode == VentilationMode::kAuto);
    }

    record.state.ventilationMode = VentilationMode::kManual;
    result                       = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<VentilationState>(result.descriptor->state).ventilationMode == VentilationMode::kManual);

    record.state.ventilationMode = VentilationMode::kExhaust;
    result                       = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<VentilationState>(result.descriptor->state).ventilationMode == VentilationMode::kExhaust);

    record.state.ventilationMode = VentilationMode::kIndoorLoop;
    result                       = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() &&
          std::get<VentilationState>(result.descriptor->state).ventilationMode == VentilationMode::kIndoorLoop);

    record.state.onOff = false;
    result             = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && !std::get<VentilationState>(result.descriptor->state).onOff);

    record.state.onOff = std::nullopt;
    result             = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    record.state.onOff           = true;
    record.state.ventilationMode = std::nullopt;
    result                       = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    // A value outside the canonical VentilationMode values is rejected.
    record.state.ventilationMode = static_cast<VentilationMode>(4);
    result                       = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
}

void TestHumidityLightMapping()
{
    // Humidity Sensor: canonical hundredths of %RH -> RelativeHumidityMeasurement.MeasuredValue.
    EntityRecord record            = MakeRecord(ProfileId::kHumiditySensor);
    record.state.humidityBasisPoints = 5555;
    RecordMapResult result         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kHumiditySensor);
        CHECK(std::get<HumiditySensorState>(result.descriptor->state).measuredValue == 5555);
    }

    record.state.humidityBasisPoints = 10000;
    CHECK(MapRecordToDeviceDescriptor(record).ok());
    record.state.humidityBasisPoints = 10001;
    result                           = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    record.state.humidityBasisPoints = std::nullopt;
    result                           = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    // Light Sensor: lux -> Matter log encoding 10000*log10(lux)+1.
    EntityRecord light            = MakeRecord(ProfileId::kLightSensor);
    light.state.illuminanceLux    = 100.0;
    result                        = MapRecordToDeviceDescriptor(light);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kLightSensor);
        CHECK(std::get<LightSensorState>(result.descriptor->state).measuredValue == 20001);
    }

    light.state.illuminanceLux = 1.0;
    result                     = MapRecordToDeviceDescriptor(light);
    CHECK(result.ok() && std::get<LightSensorState>(result.descriptor->state).measuredValue == 1);
    light.state.illuminanceLux = 0.0; // below 1 lux -> 0 = "too low"
    result                     = MapRecordToDeviceDescriptor(light);
    CHECK(result.ok() && std::get<LightSensorState>(result.descriptor->state).measuredValue == 0);

    light.state.illuminanceLux = std::nullopt;
    result                     = MapRecordToDeviceDescriptor(light);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    light.state.illuminanceLux = -1.0;
    result                     = MapRecordToDeviceDescriptor(light);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
}

void TestAirQualitySensorMapping()
{
    // C-11: HAP AirQuality level -> Matter AirQuality enum.
    struct Case
    {
        AirQualityLevel level;
        uint8_t matter;
    };
    const Case cases[] = {
        { AirQualityLevel::kUnknown, 0 },  { AirQualityLevel::kExcellent, 1 }, { AirQualityLevel::kGood, 2 },
        { AirQualityLevel::kFair, 3 },     { AirQualityLevel::kInferior, 4 },  { AirQualityLevel::kPoor, 5 },
    };
    for (const Case & one : cases)
    {
        EntityRecord record       = MakeRecord(ProfileId::kAirQualitySensor);
        record.state.airQuality   = one.level;
        const RecordMapResult result = MapRecordToDeviceDescriptor(record);
        CHECK(result.ok());
        if (result.ok())
        {
            CHECK(KindOf(result.descriptor->state) == DeviceKind::kAirQualitySensor);
            CHECK(std::get<AirQualitySensorState>(result.descriptor->state).airQuality == one.matter);
        }
    }

    EntityRecord record     = MakeRecord(ProfileId::kAirQualitySensor);
    record.state.airQuality = std::nullopt;
    const RecordMapResult missing = MapRecordToDeviceDescriptor(record);
    CHECK(!missing.ok());
    CHECK(missing.error == RecordMapError::kMissingRequiredState);
}

void TestCarbonDioxideSensorMapping()
{
    // C-07: co2 <= 1000 ppm -> AirQuality Good(1), > 1000 ppm -> Poor(4).
    EntityRecord record = MakeRecord(ProfileId::kCarbonDioxideSensor);
    record.state.co2Ppm = 1500.0;
    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kCarbonDioxideSensor);
        const auto & state = std::get<CarbonDioxideSensorState>(result.descriptor->state);
        CHECK(state.co2Ppm == 1500.0f);
        CHECK(state.airQuality == 4); // Poor
    }

    record.state.co2Ppm = 400.0;
    result              = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<CarbonDioxideSensorState>(result.descriptor->state).airQuality == 1); // Good

    record.state.co2Ppm = 1000.0;
    result              = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<CarbonDioxideSensorState>(result.descriptor->state).airQuality == 1);
    record.state.co2Ppm = 1000.1;
    result              = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<CarbonDioxideSensorState>(result.descriptor->state).airQuality == 4);

    // A stale/unknown HAP airQuality field must not override the C-07 threshold.
    record.state.airQuality = AirQualityLevel::kUnknown;
    record.state.co2Ppm     = 500.0;
    result                  = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<CarbonDioxideSensorState>(result.descriptor->state).airQuality == 1);

    record.state.co2Ppm = std::nullopt;
    result              = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    record.state.co2Ppm = -1.0;
    result              = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
}

void TestOccupancyMotionSensorMapping()
{
    EntityRecord record = MakeRecord(ProfileId::kOccupancySensor);
    record.state.occupied = true;
    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kOccupancySensor);
        CHECK(std::get<OccupancySensorState>(result.descriptor->state).occupied);
    }
    record.state.occupied = false;
    result                = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && !std::get<OccupancySensorState>(result.descriptor->state).occupied);
    record.state.occupied = std::nullopt;
    result                = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    EntityRecord motion         = MakeRecord(ProfileId::kMotionSensor);
    motion.state.motionDetected = true;
    result                      = MapRecordToDeviceDescriptor(motion);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kMotionSensor);
        CHECK(std::get<MotionSensorState>(result.descriptor->state).motionDetected);
    }
    motion.state.motionDetected = false;
    result                      = MapRecordToDeviceDescriptor(motion);
    CHECK(result.ok() && !std::get<MotionSensorState>(result.descriptor->state).motionDetected);
    motion.state.motionDetected = std::nullopt;
    result                      = MapRecordToDeviceDescriptor(motion);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);
}

void TestWindowCoveringBinaryMapping()
{
    // 4-001-010/4-002-006: LF-only WindowCovering, direction state only.
    EntityRecord record       = MakeRecord(ProfileId::kWindowCoveringBinary);
    record.state.windowMotion = WindowMotion::kOpening;
    RecordMapResult result    = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kWindowCoveringBinary);
        CHECK(std::get<WindowCoveringBinaryState>(result.descriptor->state).motion == WindowCoveringMotion::kOpening);
    }

    record.state.windowMotion = WindowMotion::kClosing;
    result                    = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<WindowCoveringBinaryState>(result.descriptor->state).motion == WindowCoveringMotion::kClosing);

    record.state.windowMotion = std::nullopt;
    result                    = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(std::get<WindowCoveringBinaryState>(result.descriptor->state).motion == WindowCoveringMotion::kStopped);
    }
}

void TestRemoteActionMapping()
{
    // C-05/C-06 virtual action endpoints: no required record state.
    {
        EntityRecord record  = MakeRecord(ProfileId::kRemoteSwitch);
        RecordMapResult res  = MapRecordToDeviceDescriptor(record);
        CHECK(res.ok() && KindOf(res.descriptor->state) == DeviceKind::kRemoteSwitch);
    }
    {
        EntityRecord record  = MakeRecord(ProfileId::kRemoteLight);
        RecordMapResult res  = MapRecordToDeviceDescriptor(record);
        CHECK(res.ok() && KindOf(res.descriptor->state) == DeviceKind::kRemoteLight);
    }
    {
        EntityRecord record  = MakeRecord(ProfileId::kRemoteWindow);
        RecordMapResult res  = MapRecordToDeviceDescriptor(record);
        CHECK(res.ok() && KindOf(res.descriptor->state) == DeviceKind::kRemoteWindow);
    }

    // Remote action profiles are not group-capable (host IsGroupProfile list).
    EntityRecord group   = MakeRecord(ProfileId::kRemoteSwitch);
    group.kind           = EntityKind::kGroup;
    RecordMapResult res  = MapRecordToDeviceDescriptor(group);
    CHECK(!res.ok());
    CHECK(res.error == RecordMapError::kUnsupportedProfile);
}

void TestOnOffGroupMapping()
{
    EntityRecord record = MakeRecord(ProfileId::kOnOffGroup);
    record.kind         = EntityKind::kGroup;
    record.state.onOff  = true;
    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kOnOffGroup);
        CHECK(std::get<OnOffGroupState>(result.descriptor->state).onOff);
    }

    record.state.onOff = false;
    result             = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && !std::get<OnOffGroupState>(result.descriptor->state).onOff);

    record.state.onOff = std::nullopt;
    result             = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    // kOnOffGroup is group-only: a device record with that profile is invalid.
    record.state.onOff = true;
    record.kind        = EntityKind::kDevice;
    result             = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kUnsupportedProfile);

    // A group record for kOnOffLight is not in the group profile list.
    EntityRecord light = MakeRecord(ProfileId::kOnOffLight);
    light.kind         = EntityKind::kGroup;
    light.state.onOff  = true;
    result             = MapRecordToDeviceDescriptor(light);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kUnsupportedProfile);
}

void TestMultiParameterSensorMapping()
{
    EntityRecord record              = MakeRecord(ProfileId::kMultiParameterSensor);
    record.state.temperatureCentiC   = 2150;
    record.state.humidityBasisPoints = 5555;
    record.state.co2Ppm              = 800.0;
    record.state.tvocUgM3            = 0.4;
    record.state.pm25UgM3            = 12.0;
    record.state.pm10UgM3            = 20.0;
    record.state.airQuality          = AirQualityLevel::kFair;
    RecordMapResult result           = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kMultiParameterSensor);
        const auto & state = std::get<MultiParameterSensorState>(result.descriptor->state);
        CHECK(state.temperatureMeasuredValue == std::optional<int16_t>(2150));
        CHECK(state.humidityMeasuredValue == std::optional<uint16_t>(5555));
        CHECK(state.co2Ppm == std::optional<float>(800.0f));
        CHECK(state.tvocUgM3 == std::optional<float>(0.4f));
        CHECK(state.pm25UgM3 == std::optional<float>(12.0f));
        CHECK(state.pm10UgM3 == std::optional<float>(20.0f));
        CHECK(state.airQuality == 3); // C-11: HAP Fair -> Matter Moderate
    }

    // Every measurement field is optional: a single field is publishable.
    EntityRecord onlyTemp           = MakeRecord(ProfileId::kMultiParameterSensor);
    onlyTemp.state.temperatureCentiC = 2000;
    result                          = MapRecordToDeviceDescriptor(onlyTemp);
    CHECK(result.ok());
    if (result.ok())
    {
        const auto & state = std::get<MultiParameterSensorState>(result.descriptor->state);
        CHECK(state.temperatureMeasuredValue == std::optional<int16_t>(2000));
        CHECK(!state.humidityMeasuredValue.has_value());
    }

    // No field at all is missing required state.
    EntityRecord empty = MakeRecord(ProfileId::kMultiParameterSensor);
    result             = MapRecordToDeviceDescriptor(empty);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    EntityRecord negative              = MakeRecord(ProfileId::kMultiParameterSensor);
    negative.state.co2Ppm              = -1.0;
    result                             = MapRecordToDeviceDescriptor(negative);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);

    EntityRecord tooHumid               = MakeRecord(ProfileId::kMultiParameterSensor);
    tooHumid.state.humidityBasisPoints  = 10001;
    result                              = MapRecordToDeviceDescriptor(tooHumid);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
}

void TestWindowTiltMapping()
{
    EntityRecord record            = MakeRecord(ProfileId::kWindowCoveringHorizontalTilt);
    record.state.liftPercent       = 25;
    record.state.targetLiftPercent = 75;
    record.state.tiltDegrees       = 0;
    record.state.targetTiltDegrees = 45;
    record.state.windowMotion      = WindowMotion::kOpening;

    RecordMapResult result = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        CHECK(KindOf(result.descriptor->state) == DeviceKind::kWindowCoveringTilt);
        const auto & state = std::get<WindowCoveringTiltState>(result.descriptor->state);
        CHECK(state.liftPercent100ths == 7500);
        CHECK(state.targetLiftPercent100ths == 2500);
        CHECK(state.tiltPercent100ths == 5000);       // 0 degrees -> 50 % of the 0..10000 tilt span
        CHECK(state.targetTiltPercent100ths == 7500); // 45 degrees -> 75 %
        CHECK(state.motion == WindowCoveringMotion::kOpening);
        CHECK(!state.vertical);
    }

    // Vertical blinds get the vertical hint; horizontal/vertical share the
    // same Matter device type and features.
    record.profile = ProfileId::kWindowCoveringVerticalTilt;
    result         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok() && std::get<WindowCoveringTiltState>(result.descriptor->state).vertical);

    // Optional target fields fall back to the current value.
    record.state.targetLiftPercent = std::nullopt;
    record.state.targetTiltDegrees = std::nullopt;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        const auto & state = std::get<WindowCoveringTiltState>(result.descriptor->state);
        CHECK(state.targetLiftPercent100ths == state.liftPercent100ths);
        CHECK(state.targetTiltPercent100ths == state.tiltPercent100ths);
    }

    // Boundary tilt: -90 .. 90 maps to 0 .. 10000.
    record.state.tiltDegrees       = -90;
    record.state.targetTiltDegrees = 90;
    result                         = MapRecordToDeviceDescriptor(record);
    CHECK(result.ok());
    if (result.ok())
    {
        const auto & state = std::get<WindowCoveringTiltState>(result.descriptor->state);
        CHECK(state.tiltPercent100ths == 0);
        CHECK(state.targetTiltPercent100ths == 10000);
    }

    // Both lift and tilt are mandatory for the tilt profiles.
    record.state.tiltDegrees = std::nullopt;
    result                   = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    record.state.tiltDegrees  = 0;
    record.state.liftPercent  = std::nullopt;
    result                    = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kMissingRequiredState);

    // Out-of-range tilt is rejected, not clamped.
    record.state.liftPercent = 50;
    record.state.tiltDegrees = -91;
    result                   = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
    record.state.tiltDegrees = 91;
    result                   = MapRecordToDeviceDescriptor(record);
    CHECK(!result.ok());
    CHECK(result.error == RecordMapError::kInvalidState);
}

void TestNewUnitConversions()
{
    // The inverse brightness mapping round-trips every canonical percent.
    for (uint8_t percent = 1; percent <= 100; ++percent)
    {
        const std::optional<uint8_t> level = BrightnessPercentToMatterLevel(percent);
        CHECK(level.has_value());
        if (!level.has_value())
        {
            continue;
        }
        CHECK(MatterLevelToBrightnessPercent(*level) == std::optional<uint8_t>(percent));
    }
    CHECK(!MatterLevelToBrightnessPercent(0).has_value());
    CHECK(!MatterLevelToBrightnessPercent(255).has_value());

    // Tilt degrees -> Matter TiltPercent100ths, and its inverse.
    CHECK(TiltDegreesToMatterTilt(-90) == std::optional<uint16_t>(0));
    CHECK(TiltDegreesToMatterTilt(0) == std::optional<uint16_t>(5000));
    CHECK(TiltDegreesToMatterTilt(90) == std::optional<uint16_t>(10000));
    CHECK(!TiltDegreesToMatterTilt(-91).has_value());
    CHECK(!TiltDegreesToMatterTilt(91).has_value());
    CHECK(!MatterTiltToTiltDegrees(10001).has_value());
    for (int16_t degrees = -90; degrees <= 90; ++degrees)
    {
        const std::optional<uint16_t> tilt = TiltDegreesToMatterTilt(degrees);
        CHECK(tilt.has_value());
        if (!tilt.has_value())
        {
            continue;
        }
        CHECK(MatterTiltToTiltDegrees(*tilt) == std::optional<int16_t>(degrees));
    }
}

void TestIdentityIsDeterministic()
{
    EntityRecord record = MakeRecord(ProfileId::kOnOffLight);
    record.state.onOff  = true;
    record.stableUid    = TestUid(0x01020304);

    const RecordMapResult first  = MapRecordToDeviceDescriptor(record);
    const RecordMapResult second = MapRecordToDeviceDescriptor(record);
    CHECK(first.ok() && second.ok());
    CHECK(first.descriptor->physicalId == second.descriptor->physicalId);
    CHECK(first.descriptor->physicalId == "5A" + std::string(22, '0') + "01020304");
    CHECK(ToUniqueId(record.stableUid).size() == 32);
}

} // namespace

int main()
{
    TestProfileToKind();
    TestReachability();
    TestOnOffMapping();
    TestTemperatureMapping();
    TestWindowMapping();
    TestSwitchOutletMapping();
    TestDimmableMapping();
    TestColorTemperatureMapping();
    TestColorLightMapping();
    TestColorXyConversions();
    TestThermostatMapping();
    TestHeaterMapping();
    TestVentilationMapping();
    TestHumidityLightMapping();
    TestAirQualitySensorMapping();
    TestCarbonDioxideSensorMapping();
    TestOccupancyMotionSensorMapping();
    TestGroupRecordMapping();
    TestWindowOpenerMapping();
    TestWindowCoveringBinaryMapping();
    TestRemoteActionMapping();
    TestOnOffGroupMapping();
    TestMultiParameterSensorMapping();
    TestWindowTiltMapping();
    TestNewUnitConversions();
    TestUnsupportedMapping();
    TestIdentityIsDeterministic();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
