/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "model/ProfileValidation.h"

#include <cmath>
#include <limits>

#include "model/UnitConversions.h"

namespace dxh::model {

namespace {

StateValidationResult OutOfRange(const char * reason)
{
    return StateValidationResult{ StateValidationCode::kOutOfRange, reason };
}

bool HasRequiredState(ProfileId profile, const EntityState & state)
{
    switch (profile)
    {
    case ProfileId::kTemperatureSensor:
        return state.temperatureCentiC.has_value();
    case ProfileId::kHumiditySensor:
        return state.humidityBasisPoints.has_value();
    case ProfileId::kLightSensor:
        return state.illuminanceLux.has_value();
    case ProfileId::kCarbonDioxideSensor:
        return state.co2Ppm.has_value();
    case ProfileId::kAirQualitySensor:
        return state.airQuality.has_value();
    case ProfileId::kOccupancySensor:
        return state.occupied.has_value();
    case ProfileId::kMotionSensor:
        return state.motionDetected.has_value();
    case ProfileId::kMultiParameterSensor:
        return state.temperatureCentiC.has_value() || state.humidityBasisPoints.has_value() ||
            state.co2Ppm.has_value() || state.tvocUgM3.has_value() || state.pm25UgM3.has_value() ||
            state.pm10UgM3.has_value() || state.iaqValue.has_value() || state.airQuality.has_value();
    default:
        return true;
    }
}

bool IsFiniteNonNegative(double value)
{
    return std::isfinite(value) && value >= 0.0;
}

} // namespace

StateValidationResult ValidateState(ProfileId profile, const EntityState & state)
{
    if (profile == ProfileId::kUnknown)
    {
        return StateValidationResult{ StateValidationCode::kUnknownProfile, "unknown profile" };
    }

    // Present values must be within their canonical units, even for optional
    // or currently irrelevant fields. Invalid input must not be published.
    if (state.brightnessPercent && *state.brightnessPercent > 100)
    {
        return OutOfRange("brightnessPercent outside 0..100");
    }
    if (state.colorTemperatureKelvin && !KelvinToMatterMired(*state.colorTemperatureKelvin).has_value())
    {
        return OutOfRange("colorTemperatureKelvin outside Matter mired range");
    }
    if (state.color && (state.color->hueDegrees > 360 || state.color->saturationPercent > 100))
    {
        return OutOfRange("color hue/saturation outside 0..360 / 0..100");
    }
    if ((state.liftPercent && *state.liftPercent > 100) || (state.targetLiftPercent && *state.targetLiftPercent > 100))
    {
        return OutOfRange("window lift percent outside 0..100");
    }
    if ((state.tiltDegrees && (*state.tiltDegrees < -90 || *state.tiltDegrees > 90)) ||
        (state.targetTiltDegrees && (*state.targetTiltDegrees < -90 || *state.targetTiltDegrees > 90)))
    {
        return OutOfRange("window tilt degrees outside -90..90");
    }
    if (state.windowMotion && static_cast<uint8_t>(*state.windowMotion) > 2)
    {
        return OutOfRange("invalid window motion value");
    }
    if ((state.temperatureCentiC && (*state.temperatureCentiC < kMatterTemperatureMinCentiC ||
                                     *state.temperatureCentiC > kMatterTemperatureMaxCentiC)) ||
        (state.targetTemperatureCentiC && (*state.targetTemperatureCentiC < kMatterTemperatureMinCentiC ||
                                           *state.targetTemperatureCentiC > kMatterTemperatureMaxCentiC)))
    {
        return OutOfRange("temperature outside Matter TemperatureMeasurement range");
    }
    if (state.humidityBasisPoints && *state.humidityBasisPoints > 10000)
    {
        return OutOfRange("humidityBasisPoints outside 0..10000");
    }
    if (state.illuminanceLux &&
        (!IsFiniteNonNegative(*state.illuminanceLux) || *state.illuminanceLux > 100000.0))
    {
        return OutOfRange("illuminanceLux outside 0..100000");
    }
    if ((state.co2Ppm && !IsFiniteNonNegative(*state.co2Ppm)) ||
        (state.tvocUgM3 && !IsFiniteNonNegative(*state.tvocUgM3)) ||
        (state.pm25UgM3 && !IsFiniteNonNegative(*state.pm25UgM3)) ||
        (state.pm10UgM3 && !IsFiniteNonNegative(*state.pm10UgM3)) ||
        (state.iaqValue && !IsFiniteNonNegative(*state.iaqValue)))
    {
        return OutOfRange("air-quality numeric value must be finite and non-negative");
    }
    if (state.airQuality && static_cast<uint8_t>(*state.airQuality) > 5)
    {
        return OutOfRange("airQuality enum outside 0..5");
    }
    if (state.hvacMode && static_cast<uint8_t>(*state.hvacMode) > static_cast<uint8_t>(HvacMode::kDry))
    {
        return OutOfRange("invalid HVAC mode");
    }
    if (state.ventilationMode &&
        static_cast<uint8_t>(*state.ventilationMode) > static_cast<uint8_t>(VentilationMode::kIndoorLoop))
    {
        return OutOfRange("invalid ventilation mode");
    }

    bool required = true;
    switch (profile)
    {
    case ProfileId::kOnOffLight:
    case ProfileId::kSwitch:
    case ProfileId::kOutlet:
    case ProfileId::kOnOffGroup:
        required = state.onOff.has_value();
        break;
    case ProfileId::kDimmableLight:
        required = state.onOff.has_value() && state.brightnessPercent.has_value();
        break;
    case ProfileId::kColorTemperatureOnlyLight:
        required = state.onOff.has_value() && state.colorTemperatureKelvin.has_value();
        break;
    case ProfileId::kDimmableColorTemperatureLight:
        required = state.onOff.has_value() && state.brightnessPercent.has_value() &&
            state.colorTemperatureKelvin.has_value();
        break;
    case ProfileId::kColorLight:
        required = state.onOff.has_value() && state.brightnessPercent.has_value() && state.color.has_value();
        break;
    case ProfileId::kWindowCoveringPosition:
    case ProfileId::kWindowOpener:
        required = state.liftPercent.has_value();
        break;
    case ProfileId::kWindowCoveringBinary:
        required = true;
        break;
    case ProfileId::kWindowCoveringHorizontalTilt:
    case ProfileId::kWindowCoveringVerticalTilt:
        required = state.liftPercent.has_value() && state.tiltDegrees.has_value();
        break;
    case ProfileId::kThermostat:
    case ProfileId::kHeater:
        required = state.hvacMode.has_value() && state.targetTemperatureCentiC.has_value();
        break;
    case ProfileId::kVentilation:
        required = state.onOff.has_value() && state.ventilationMode.has_value();
        break;
    case ProfileId::kTemperatureSensor:
    case ProfileId::kHumiditySensor:
    case ProfileId::kLightSensor:
    case ProfileId::kCarbonDioxideSensor:
    case ProfileId::kAirQualitySensor:
    case ProfileId::kOccupancySensor:
    case ProfileId::kMotionSensor:
    case ProfileId::kMultiParameterSensor:
        required = HasRequiredState(profile, state);
        break;
    case ProfileId::kRemoteSwitch:
    case ProfileId::kRemoteLight:
    case ProfileId::kRemoteWindow:
        // Virtual action endpoints have no real load/sensor state. Their
        // OnOff/position attributes represent the last accepted action and
        // are created by the bridge, not by a HostRuntime sensor snapshot.
        required = true;
        break;
    case ProfileId::kUnknown:
        required = false;
        break;
    }

    if (!required)
    {
        return StateValidationResult{ StateValidationCode::kMissingRequiredState, "required state field missing" };
    }
    return StateValidationResult{ StateValidationCode::kOk, nullptr };
}

bool IsStatePublishable(ProfileId profile, const EntityState & state)
{
    return ValidateState(profile, state).ok();
}

} // namespace dxh::model
