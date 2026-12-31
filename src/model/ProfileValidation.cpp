/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "model/ProfileValidation.h"

#include <cmath>
#include <limits>

#include "model/ProfileTraits.h"
#include "model/UnitConversions.h"

namespace dxh::model {

namespace {

StateValidationResult OutOfRange(const char * reason)
{
    return StateValidationResult{ StateValidationCode::kOutOfRange, reason };
}

bool HasStateField(const EntityState & state, StateFieldFlag flag)
{
    switch (flag)
    {
    case StateFieldFlag::kOnOff:
        return state.onOff.has_value();
    case StateFieldFlag::kBrightness:
        return state.brightnessPercent.has_value();
    case StateFieldFlag::kColorTemp:
        return state.colorTemperatureKelvin.has_value();
    case StateFieldFlag::kColor:
        return state.color.has_value();
    case StateFieldFlag::kLift:
        return state.liftPercent.has_value();
    case StateFieldFlag::kTilt:
        return state.tiltDegrees.has_value();
    case StateFieldFlag::kHvacMode:
        return state.hvacMode.has_value();
    case StateFieldFlag::kTargetTemp:
        return state.targetTemperatureCentiC.has_value();
    case StateFieldFlag::kVentilationMode:
        return state.ventilationMode.has_value();
    case StateFieldFlag::kTemperature:
        return state.temperatureCentiC.has_value();
    case StateFieldFlag::kHumidity:
        return state.humidityBasisPoints.has_value();
    case StateFieldFlag::kIlluminance:
        return state.illuminanceLux.has_value();
    case StateFieldFlag::kCo2:
        return state.co2Ppm.has_value();
    case StateFieldFlag::kAirQuality:
        return state.airQuality.has_value();
    case StateFieldFlag::kOccupied:
        return state.occupied.has_value();
    case StateFieldFlag::kMotionDetected:
        return state.motionDetected.has_value();
    case StateFieldFlag::kTvoc:
        return state.tvocUgM3.has_value();
    case StateFieldFlag::kPm25:
        return state.pm25UgM3.has_value();
    case StateFieldFlag::kPm10:
        return state.pm10UgM3.has_value();
    case StateFieldFlag::kIaq:
        return state.iaqValue.has_value();
    }
    return false;
}

constexpr StateFieldFlag kAllStateFieldFlags[] = {
    StateFieldFlag::kOnOff,          StateFieldFlag::kBrightness,  StateFieldFlag::kColorTemp,
    StateFieldFlag::kColor,          StateFieldFlag::kLift,        StateFieldFlag::kTilt,
    StateFieldFlag::kHvacMode,       StateFieldFlag::kTargetTemp,  StateFieldFlag::kVentilationMode,
    StateFieldFlag::kTemperature,    StateFieldFlag::kHumidity,    StateFieldFlag::kIlluminance,
    StateFieldFlag::kCo2,            StateFieldFlag::kAirQuality,  StateFieldFlag::kOccupied,
    StateFieldFlag::kMotionDetected, StateFieldFlag::kTvoc,        StateFieldFlag::kPm25,
    StateFieldFlag::kPm10,           StateFieldFlag::kIaq,
};

bool HasRequiredState(const ProfileTraits & traits, const EntityState & state)
{
    for (const StateFieldFlag flag : kAllStateFieldFlags)
    {
        const std::uint32_t bit = State(flag);
        const bool present      = HasStateField(state, flag);
        if ((traits.requiredAll & bit) != 0 && !present)
        {
            return false;
        }
        if (traits.requiredAny != 0 && (traits.requiredAny & bit) != 0 && present)
        {
            return true;
        }
    }
    return traits.requiredAny == 0;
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

    const ProfileTraits * traits = FindProfileTraits(profile);
    const bool required = traits != nullptr && HasRequiredState(*traits, state);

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
