/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-free record -> pre-v2 DeviceDescriptor mapping for MatterRuntime.
 *
 * The first-wave profiles that the current Matter endpoint templates can carry
 * are mapped here (see MatterRuntime::ApplyRecord for the policy):
 *
 *   kOnOffLight               -> device::kOnOffLight
 *   kSwitch                   -> device::kSwitch
 *   kOutlet                   -> device::kOutlet
 *   kDimmableLight            -> device::kDimmableLight
 *   kWindowCoveringHorizontalTilt / kWindowCoveringVerticalTilt
 *                             -> device::kWindowCoveringTilt
 *   kTemperatureSensor        -> device::kTemperatureSensor
 *   kWindowCoveringPosition   -> device::kWindowCovering
 *
 * Everything else is reported as unsupported.  This header must stay free of
 * connectedhomeip includes so the mapping rules can be unit tested without
 * the SDK (like the rest of src/model and src/host).
 */

#pragma once

#include <cstdint>
#include <cmath>
#include <optional>

#include "model/DeviceTypes.h"
#include "model/EntityTypes.h"
#include "model/UnitConversions.h"

namespace dxh::bridge {

/// Why one EntityRecord cannot be represented by the current v2 templates.
enum class RecordMapError : uint8_t
{
    kNone = 0,
    kUnsupportedKind,      ///< not a device record (groups are not wired in phase 1)
    kUnsupportedProfile,   ///< profile outside the supported device profiles
    kMissingRequiredState, ///< the profile's mandatory state field is absent
    kInvalidState,         ///< a present value is outside the canonical range
};

struct RecordMapResult
{
    std::optional<model::DeviceDescriptor> descriptor;
    RecordMapError error = RecordMapError::kNone;

    bool ok() const noexcept { return descriptor.has_value(); }
};

/// The Matter templates exist for the first-wave profiles listed above.
/// Returns nullopt for every other profile (they must be skipped, not faked).
std::optional<model::DeviceKind> DeviceKindForProfile(model::ProfileId profile);

/// "Available" means the record says the device is present, the host has
/// fresh data for it (availability == kFresh) and the cloud explicitly says it
/// is online.  An unknown online state is NOT treated as online; the callers
/// expose that as BDBI Reachable=false while keeping the last valid state.
bool IsRecordReachable(const model::EntityRecord & record);

/// Builds the DeviceDescriptor consumed by the existing BridgedDevice
/// subclasses, including the canonical-unit conversions:
///
///   * temperatureCentiC : validated to the int16 Matter range; the declared
///     sensor range is the full Matter range [-27315, 32766] (the v2 model has
///     no min/max fields and v1's small default range must not truncate
///     negative values).
///   * window liftPercent: 0 = closed .. 100 = open.  Matter's
///     Current/TargetPositionLiftPercent100ths use 0 = open .. 10000 = closed,
///     so the conversion is `MatterLift = (100 - openPercent) * 100`.
///   * targetLiftPercent : optional -> falls back to the current liftPercent
///     (the best known target is where the covering currently is).
///   * windowMotion      : optional -> kStopped (no direction observed).  The
///     v2 enum is HAP PositionState (0=closing,1=opening,2=stopped) while the
///     old WindowCoveringMotion is 0=stopped,1=opening,2=closing; this is an
///     explicit switch, never a cast.
///
/// `physicalId` is the record's stableUid rendered with ToUniqueId(): it is
/// the same 32-hex string that is passed to the BridgedDevice constructor as
/// the Matter UniqueID, so BridgeEndpointManager parses exactly the
/// record.stableUid for its persistent endpointId allocator.
RecordMapResult MapRecordToDeviceDescriptor(const model::EntityRecord & record);

// ---------------------------------------------------------------------------
// inline definitions

inline std::optional<model::DeviceKind> DeviceKindForProfile(model::ProfileId profile)
{
    switch (profile)
    {
    case model::ProfileId::kOnOffLight:
        return model::DeviceKind::kOnOffLight;
    case model::ProfileId::kSwitch:
        return model::DeviceKind::kSwitch;
    case model::ProfileId::kOutlet:
        return model::DeviceKind::kOutlet;
    case model::ProfileId::kDimmableLight:
        return model::DeviceKind::kDimmableLight;
    case model::ProfileId::kColorTemperatureOnlyLight:
        return model::DeviceKind::kColorTemperatureOnlyLight;
    case model::ProfileId::kDimmableColorTemperatureLight:
        return model::DeviceKind::kDimmableColorTemperatureLight;
    case model::ProfileId::kColorLight:
        return model::DeviceKind::kColorLight;
    case model::ProfileId::kThermostat:
        return model::DeviceKind::kThermostat;
    case model::ProfileId::kHeater:
        return model::DeviceKind::kHeater;
    case model::ProfileId::kVentilation:
        return model::DeviceKind::kVentilation;
    case model::ProfileId::kHumiditySensor:
        return model::DeviceKind::kHumiditySensor;
    case model::ProfileId::kLightSensor:
        return model::DeviceKind::kLightSensor;
    case model::ProfileId::kAirQualitySensor:
        return model::DeviceKind::kAirQualitySensor;
    case model::ProfileId::kCarbonDioxideSensor:
        return model::DeviceKind::kCarbonDioxideSensor;
    case model::ProfileId::kOccupancySensor:
        return model::DeviceKind::kOccupancySensor;
    case model::ProfileId::kMotionSensor:
        return model::DeviceKind::kMotionSensor;
    case model::ProfileId::kWindowCoveringBinary:
        return model::DeviceKind::kWindowCoveringBinary;
    case model::ProfileId::kRemoteSwitch:
        return model::DeviceKind::kRemoteSwitch;
    case model::ProfileId::kRemoteLight:
        return model::DeviceKind::kRemoteLight;
    case model::ProfileId::kRemoteWindow:
        return model::DeviceKind::kRemoteWindow;
    case model::ProfileId::kOnOffGroup:
        return model::DeviceKind::kOnOffGroup;
    case model::ProfileId::kMultiParameterSensor:
        return model::DeviceKind::kMultiParameterSensor;
    case model::ProfileId::kTemperatureSensor:
        return model::DeviceKind::kTemperatureSensor;
    case model::ProfileId::kWindowCoveringPosition:
    case model::ProfileId::kWindowOpener:
        return model::DeviceKind::kWindowCovering;
    case model::ProfileId::kWindowCoveringHorizontalTilt:
    case model::ProfileId::kWindowCoveringVerticalTilt:
        return model::DeviceKind::kWindowCoveringTilt;
    default:
        return std::nullopt;
    }
}

inline bool IsRecordReachable(const model::EntityRecord & record)
{
    return record.present && record.availability == model::Availability::kFresh && record.online == model::OnlineState::kOnline;
}

inline model::WindowCoveringMotion ToOldWindowMotion(model::WindowMotion motion)
{
    switch (motion)
    {
    case model::WindowMotion::kClosing:
        return model::WindowCoveringMotion::kClosing;
    case model::WindowMotion::kOpening:
        return model::WindowCoveringMotion::kOpening;
    case model::WindowMotion::kStopped:
        return model::WindowCoveringMotion::kStopped;
    }
    return model::WindowCoveringMotion::kStopped;
}

/// Profiles that may be published for an EntityKind::kGroup record (cloud
/// group object).  Mirrors host::IsGroupProfile(): a group record uses the
/// same Matter device type / endpoint template as a device with this profile.
/// kOnOffGroup is the only group-only profile (C-10: the FA group's minimal
/// On/Off switch).
inline bool IsGroupRecordProfile(model::ProfileId profile)
{
    switch (profile)
    {
    case model::ProfileId::kDimmableLight:
    case model::ProfileId::kColorTemperatureOnlyLight:
    case model::ProfileId::kDimmableColorTemperatureLight:
    case model::ProfileId::kColorLight:
    case model::ProfileId::kWindowCoveringPosition:
    case model::ProfileId::kWindowCoveringHorizontalTilt:
    case model::ProfileId::kWindowCoveringVerticalTilt:
    case model::ProfileId::kSwitch:
    case model::ProfileId::kThermostat:
    case model::ProfileId::kHeater:
    case model::ProfileId::kOnOffGroup:
        return true;
    default:
        return false;
    }
}

inline RecordMapResult MapRecordToDeviceDescriptor(const model::EntityRecord & record)
{
    RecordMapResult result;

    if (record.kind == model::EntityKind::kGroup)
    {
        if (!IsGroupRecordProfile(record.profile))
        {
            result.error = RecordMapError::kUnsupportedProfile;
            return result;
        }
    }
    else if (record.kind != model::EntityKind::kDevice)
    {
        result.error = RecordMapError::kUnsupportedKind;
        return result;
    }

    const std::optional<model::DeviceKind> kind = DeviceKindForProfile(record.profile);
    if (!kind.has_value())
    {
        result.error = RecordMapError::kUnsupportedProfile;
        return result;
    }

    // kOnOffGroup is a group-only profile (C-10 FA group).  A device record
    // with that profile is not a valid device kind.
    if (record.kind == model::EntityKind::kDevice && record.profile == model::ProfileId::kOnOffGroup)
    {
        result.error = RecordMapError::kUnsupportedProfile;
        return result;
    }

    model::DeviceDescriptor descriptor;
    descriptor.physicalId = model::ToUniqueId(record.stableUid);
    descriptor.name       = record.name;
    descriptor.reachable  = IsRecordReachable(record);

    switch (*kind)
    {
    case model::DeviceKind::kOnOffLight: {
        if (!record.state.onOff.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::OnOffLightState state;
        state.onOff      = *record.state.onOff;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kSwitch: {
        if (!record.state.onOff.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::SwitchState state;
        state.onOff      = *record.state.onOff;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kOutlet: {
        if (!record.state.onOff.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::OutletState state;
        state.onOff      = *record.state.onOff;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kDimmableLight: {
        if (!record.state.onOff.has_value() || !record.state.brightnessPercent.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::DimmableLightState state;
        state.onOff = *record.state.onOff;
        if (*record.state.brightnessPercent > 100)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        if (*record.state.brightnessPercent == 0)
        {
            // 0 % is carried by OnOff=false; it must not overwrite the last
            // valid CurrentLevel (v1 brightness rule).
            state.currentLevel = std::nullopt;
        }
        else
        {
            const std::optional<uint8_t> level = model::BrightnessPercentToMatterLevel(*record.state.brightnessPercent);
            if (!level.has_value())
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            state.currentLevel = *level;
        }
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kColorTemperatureOnlyLight: {
        if (!record.state.onOff.has_value() || !record.state.colorTemperatureKelvin.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        const std::optional<uint32_t> mireds = model::KelvinToMatterMired(*record.state.colorTemperatureKelvin);
        if (!mireds.has_value() || *mireds > model::kMatterColorTemperatureMiredMax)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        model::ColorTemperatureOnlyLightState state;
        state.onOff                  = *record.state.onOff;
        state.colorTemperatureMireds = static_cast<uint16_t>(*mireds);
        descriptor.state             = state;
        break;
    }
    case model::DeviceKind::kDimmableColorTemperatureLight: {
        if (!record.state.onOff.has_value() || !record.state.brightnessPercent.has_value() ||
            !record.state.colorTemperatureKelvin.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::DimmableColorTemperatureLightState state;
        state.onOff = *record.state.onOff;
        if (*record.state.brightnessPercent > 100)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        if (*record.state.brightnessPercent == 0)
        {
            // 0 % is carried by OnOff=false; keep the last valid CurrentLevel.
            state.currentLevel = std::nullopt;
        }
        else
        {
            const std::optional<uint8_t> level = model::BrightnessPercentToMatterLevel(*record.state.brightnessPercent);
            if (!level.has_value())
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            state.currentLevel = *level;
        }
        const std::optional<uint32_t> mireds = model::KelvinToMatterMired(*record.state.colorTemperatureKelvin);
        if (!mireds.has_value() || *mireds > model::kMatterColorTemperatureMiredMax)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        state.colorTemperatureMireds = static_cast<uint16_t>(*mireds);
        descriptor.state             = state;
        break;
    }
    case model::DeviceKind::kColorLight: {
        if (!record.state.onOff.has_value() || !record.state.brightnessPercent.has_value() ||
            !record.state.color.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::ColorLightState state;
        state.onOff = *record.state.onOff;
        if (*record.state.brightnessPercent > 100)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        if (*record.state.brightnessPercent == 0)
        {
            state.currentLevel = std::nullopt;
        }
        else
        {
            const std::optional<uint8_t> level = model::BrightnessPercentToMatterLevel(*record.state.brightnessPercent);
            if (!level.has_value())
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            state.currentLevel = *level;
        }

        const model::HsvColor & color          = *record.state.color;
        const std::optional<uint8_t> hue       = model::HueDegreesToMatter(color.hueDegrees);
        const std::optional<uint8_t> saturation = model::SaturationPercentToMatter(color.saturationPercent);
        const std::optional<model::MatterXyColor> xy = model::HsvColorToMatterXy(color);
        if (!hue.has_value() || !saturation.has_value() || !xy.has_value())
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        state.hue        = *hue;
        state.saturation = *saturation;
        state.currentX   = xy->x;
        state.currentY   = xy->y;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kTemperatureSensor: {
        if (!record.state.temperatureCentiC.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        const int64_t centi = static_cast<int64_t>(*record.state.temperatureCentiC);
        if (centi < model::kMatterTemperatureMinCentiC || centi > model::kMatterTemperatureMaxCentiC)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        model::TemperatureSensorState state;
        state.measuredValue    = static_cast<int16_t>(centi);
        state.minMeasuredValue = model::kMatterTemperatureMinCentiC;
        state.maxMeasuredValue = model::kMatterTemperatureMaxCentiC;
        descriptor.state       = state;
        break;
    }
    case model::DeviceKind::kWindowCovering: {
        if (!record.state.liftPercent.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        const uint8_t liftPercent       = *record.state.liftPercent;
        const uint8_t targetLiftPercent = record.state.targetLiftPercent.value_or(liftPercent);
        if (liftPercent > 100 || targetLiftPercent > 100)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }

        model::WindowCoveringMotion motion = model::WindowCoveringMotion::kStopped;
        if (record.state.windowMotion.has_value())
        {
            if (static_cast<uint8_t>(*record.state.windowMotion) > 2)
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            motion = ToOldWindowMotion(*record.state.windowMotion);
        }

        const std::optional<uint16_t> liftPercent100ths       = model::OpenPercentToMatterLift(liftPercent);
        const std::optional<uint16_t> targetLiftPercent100ths = model::OpenPercentToMatterLift(targetLiftPercent);
        if (!liftPercent100ths.has_value() || !targetLiftPercent100ths.has_value())
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }

        model::WindowCoveringState state;
        state.liftPercent100ths       = *liftPercent100ths;
        state.targetLiftPercent100ths = *targetLiftPercent100ths;
        state.motion                  = motion;
        descriptor.state              = state;
        break;
    }
    case model::DeviceKind::kWindowCoveringTilt: {
        if (!record.state.liftPercent.has_value() || !record.state.tiltDegrees.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        const uint8_t liftPercent       = *record.state.liftPercent;
        const uint8_t targetLiftPercent = record.state.targetLiftPercent.value_or(liftPercent);
        if (liftPercent > 100 || targetLiftPercent > 100)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }

        const int16_t tiltDegrees       = *record.state.tiltDegrees;
        const int16_t targetTiltDegrees = record.state.targetTiltDegrees.value_or(tiltDegrees);
        if (tiltDegrees < -90 || tiltDegrees > 90 || targetTiltDegrees < -90 || targetTiltDegrees > 90)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }

        model::WindowCoveringMotion motion = model::WindowCoveringMotion::kStopped;
        if (record.state.windowMotion.has_value())
        {
            if (static_cast<uint8_t>(*record.state.windowMotion) > 2)
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            motion = ToOldWindowMotion(*record.state.windowMotion);
        }

        const std::optional<uint16_t> liftPercent100ths       = model::OpenPercentToMatterLift(liftPercent);
        const std::optional<uint16_t> targetLiftPercent100ths = model::OpenPercentToMatterLift(targetLiftPercent);
        const std::optional<uint16_t> tiltPercent100ths       = model::TiltDegreesToMatterTilt(tiltDegrees);
        const std::optional<uint16_t> targetTiltPercent100ths = model::TiltDegreesToMatterTilt(targetTiltDegrees);
        if (!liftPercent100ths.has_value() || !targetLiftPercent100ths.has_value() || !tiltPercent100ths.has_value() ||
            !targetTiltPercent100ths.has_value())
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }

        model::WindowCoveringTiltState state;
        state.liftPercent100ths       = *liftPercent100ths;
        state.targetLiftPercent100ths = *targetLiftPercent100ths;
        state.tiltPercent100ths       = *tiltPercent100ths;
        state.targetTiltPercent100ths = *targetTiltPercent100ths;
        state.motion                  = motion;
        state.vertical                = record.profile == model::ProfileId::kWindowCoveringVerticalTilt;
        descriptor.state              = state;
        break;
    }
    case model::DeviceKind::kThermostat:
    case model::DeviceKind::kHeater: {
        if (!record.state.hvacMode.has_value() || !record.state.targetTemperatureCentiC.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        const int64_t target = static_cast<int64_t>(*record.state.targetTemperatureCentiC);
        if (target < model::kMatterTemperatureMinCentiC || target > model::kMatterTemperatureMaxCentiC)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }

        std::optional<int16_t> localTemperature;
        if (record.state.temperatureCentiC.has_value())
        {
            const int64_t local = static_cast<int64_t>(*record.state.temperatureCentiC);
            if (local < model::kMatterTemperatureMinCentiC || local > model::kMatterTemperatureMaxCentiC)
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            localTemperature = static_cast<int16_t>(local);
        }

        if (*kind == model::DeviceKind::kHeater)
        {
            // 5-002 is the HeatingOnly sequence: SystemMode is Off/Heat only.
            if (*record.state.hvacMode == model::HvacMode::kCool || *record.state.hvacMode == model::HvacMode::kAuto ||
                *record.state.hvacMode == model::HvacMode::kDry)
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            model::HeaterState state;
            state.hvacMode                = *record.state.hvacMode;
            state.targetTemperatureCentiC = static_cast<int16_t>(target);
            state.localTemperatureCentiC  = localTemperature;
            descriptor.state              = state;
            break;
        }
        model::ThermostatState state;
        state.hvacMode                = *record.state.hvacMode;
        state.targetTemperatureCentiC = static_cast<int16_t>(target);
        state.localTemperatureCentiC  = localTemperature;
        descriptor.state              = state;
        break;
    }
    case model::DeviceKind::kVentilation: {
        if (!record.state.onOff.has_value() || !record.state.ventilationMode.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        if (static_cast<uint8_t>(*record.state.ventilationMode) >
            static_cast<uint8_t>(model::VentilationMode::kIndoorLoop))
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        model::VentilationState state;
        state.onOff             = *record.state.onOff;
        state.ventilationMode   = *record.state.ventilationMode;
        descriptor.state        = state;
        break;
    }
    case model::DeviceKind::kHumiditySensor: {
        if (!record.state.humidityBasisPoints.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        if (*record.state.humidityBasisPoints > 10000)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        model::HumiditySensorState state;
        state.measuredValue = *record.state.humidityBasisPoints;
        descriptor.state    = state;
        break;
    }
    case model::DeviceKind::kLightSensor: {
        if (!record.state.illuminanceLux.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        const std::optional<uint16_t> measured = model::IlluminanceLuxToMatter(*record.state.illuminanceLux);
        if (!measured.has_value())
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        model::LightSensorState state;
        state.measuredValue = *measured;
        descriptor.state    = state;
        break;
    }
    case model::DeviceKind::kAirQualitySensor: {
        if (!record.state.airQuality.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        const std::optional<model::MatterAirQuality> matter = model::AirQualityLevelToMatter(*record.state.airQuality);
        if (!matter.has_value())
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        model::AirQualitySensorState state;
        state.airQuality = matter->value; // C-11: HAP level -> Matter AirQuality enum
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kCarbonDioxideSensor: {
        if (!record.state.co2Ppm.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        const double co2Ppm = *record.state.co2Ppm;
        if (!std::isfinite(co2Ppm) || co2Ppm < 0.0)
        {
            result.error = RecordMapError::kInvalidState;
            return result;
        }
        model::CarbonDioxideSensorState state;
        state.co2Ppm     = static_cast<float>(co2Ppm);
        // C-07: co2 <= 1000 ppm -> AirQuality Good(1), > 1000 ppm -> Poor(4).
        state.airQuality = co2Ppm <= 1000.0 ? 1 : 4;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kOccupancySensor: {
        if (!record.state.occupied.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::OccupancySensorState state;
        state.occupied   = *record.state.occupied;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kMotionSensor: {
        if (!record.state.motionDetected.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::MotionSensorState state;
        state.motionDetected = *record.state.motionDetected;
        descriptor.state     = state;
        break;
    }
    case model::DeviceKind::kWindowCoveringBinary: {
        model::WindowCoveringBinaryState state;
        if (record.state.windowMotion.has_value())
        {
            if (static_cast<uint8_t>(*record.state.windowMotion) > 2)
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            state.motion = ToOldWindowMotion(*record.state.windowMotion);
        }
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kRemoteSwitch: {
        model::RemoteSwitchState state;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kRemoteLight: {
        model::RemoteLightState state;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kRemoteWindow: {
        model::RemoteWindowState state;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kOnOffGroup: {
        if (!record.state.onOff.has_value())
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        model::OnOffGroupState state;
        state.onOff      = *record.state.onOff;
        descriptor.state = state;
        break;
    }
    case model::DeviceKind::kMultiParameterSensor: {
        model::MultiParameterSensorState state;
        bool any = false;
        if (record.state.temperatureCentiC.has_value())
        {
            const int64_t centi = static_cast<int64_t>(*record.state.temperatureCentiC);
            if (centi < model::kMatterTemperatureMinCentiC || centi > model::kMatterTemperatureMaxCentiC)
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            state.temperatureMeasuredValue = static_cast<int16_t>(centi);
            any                            = true;
        }
        if (record.state.humidityBasisPoints.has_value())
        {
            if (*record.state.humidityBasisPoints > 10000)
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            state.humidityMeasuredValue = *record.state.humidityBasisPoints;
            any                         = true;
        }
        const auto takeConcentration = [&result, &any](const std::optional<double> & value, std::optional<float> & out) -> bool {
            if (!value.has_value())
            {
                return true;
            }
            if (!std::isfinite(*value) || *value < 0.0)
            {
                result.error = RecordMapError::kInvalidState;
                return false;
            }
            out = static_cast<float>(*value);
            any = true;
            return true;
        };
        if (!takeConcentration(record.state.co2Ppm, state.co2Ppm) || !takeConcentration(record.state.tvocUgM3, state.tvocUgM3) ||
            !takeConcentration(record.state.pm25UgM3, state.pm25UgM3) || !takeConcentration(record.state.pm10UgM3, state.pm10UgM3))
        {
            return result;
        }
        if (record.state.airQuality.has_value())
        {
            const std::optional<model::MatterAirQuality> matter = model::AirQualityLevelToMatter(*record.state.airQuality);
            if (!matter.has_value())
            {
                result.error = RecordMapError::kInvalidState;
                return result;
            }
            state.airQuality = matter->value;
            any              = true;
        }
        if (!any)
        {
            result.error = RecordMapError::kMissingRequiredState;
            return result;
        }
        descriptor.state = state;
        break;
    }
    default:
        // DeviceKindForProfile() only returns the kinds handled above.
        result.error = RecordMapError::kUnsupportedProfile;
        return result;
    }

    result.descriptor = std::move(descriptor);
    result.error      = RecordMapError::kNone;
    return result;
}

} // namespace dxh::bridge
