/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Canonical-unit conversions shared by host tests and the Matter bridge.
 * No connectedhomeip headers may be included here.
 */

#pragma once

#include <cstdint>
#include <optional>

#include "model/EntityTypes.h"

namespace dxh::model {

inline constexpr int16_t kMatterTemperatureMinCentiC = -27315;
inline constexpr int16_t kMatterTemperatureMaxCentiC = 32766;
inline constexpr uint16_t kMatterColorTemperatureMiredMax = 65279;

/// Rounds Celsius to 0.01 degC and rejects anything outside the Matter
/// TemperatureMeasurement representable range.
std::optional<int16_t> CelsiusToMatterTemperature(double celsius);

/// Converts 0..100 percent RH to Matter RelativeHumidityMeasurement
/// (hundredths of a percent, 0..10000). Out-of-range returns nullopt.
std::optional<uint16_t> HumidityPercentToMatter(double percent);

/// Converts 1..100 percent dim level to Matter CurrentLevel 1..254.
/// 0 percent is represented by OnOff=false, not by a CurrentLevel of zero,
/// so this function returns nullopt for 0. The Dimmable Light device type
/// constrains CurrentLevel/MinLevel to 1..254.
std::optional<uint8_t> BrightnessPercentToMatterLevel(uint8_t percent);

/// Inverse of BrightnessPercentToMatterLevel: Matter CurrentLevel 1..254 back
/// to the canonical 0..100 percent. 0 and 255 (the nullable sentinel) are not
/// valid levels and return nullopt.
std::optional<uint8_t> MatterLevelToBrightnessPercent(uint8_t level);

std::optional<uint8_t> HueDegreesToMatter(uint16_t hueDegrees);
std::optional<uint8_t> SaturationPercentToMatter(uint8_t percent);

/// Inverses of the HS quantisation (Matter hue 0..254 / saturation 0..254
/// back to canonical degrees / percent). Hue has 254 buckets over 360
/// degrees, so the round trip is exact to +-1 degree; saturation round-trips
/// exactly.
std::optional<uint16_t> MatterHueToDegrees(uint8_t hue);
std::optional<uint8_t> MatterSaturationToPercent(uint8_t saturation);

/// Matter CIE XY colour point, 0..65279 (the cluster's 0xFEFF maximum).
struct MatterXyColor
{
    uint16_t x = 0;
    uint16_t y = 0;
};

inline bool operator==(const MatterXyColor & left, const MatterXyColor & right)
{
    return left.x == right.x && left.y == right.y;
}

/// Canonical hue/saturation -> Matter CurrentX/CurrentY.
///
/// Explicit sRGB/D65 conversion: HS -> sRGB (V=1) -> linear -> XYZ (D65) ->
/// chromaticity xy -> 0..65279.  Saturation 0 is the D65 white point.
/// Out-of-range hue/saturation return nullopt.
std::optional<MatterXyColor> HsvColorToMatterXy(const HsvColor & color);

/// Matter CurrentX/CurrentY -> canonical hue/saturation (inverse of
/// HsvColorToMatterXy).  Values outside the sRGB gamut are clamped to it.
/// y == 0 or an out-of-range component returns nullopt.
std::optional<HsvColor> MatterXyToHsvColor(uint16_t x, uint16_t y);

/// Uses the same single rounding as the HomeKit baseline:
/// K -> mired = ceil(1e6 / Kelvin)
std::optional<uint32_t> KelvinToMatterMired(uint32_t kelvin);

/// Matter mired -> DUWI Kelvin, rounded to 100 K as the HomeKit baseline did:
/// ceil(ceil(1e6 / mired) / 100) * 100
std::optional<uint32_t> MatterMiredToKelvin(uint16_t mired);

/// HAP WindowCovering position is 0=closed, 100=open; Matter WindowCovering
/// Percent100ths is 0=open, 10000=closed.
std::optional<uint16_t> OpenPercentToMatterLift(uint8_t openPercent);
std::optional<uint8_t> MatterLiftToOpenPercent(uint16_t liftPercent100ths);

/// Canonical tilt degrees (-90..90) <-> Matter TiltPercent100ths (0..10000).
///
/// The canonical degree span is mapped linearly and monotonically onto the
/// Matter percentage: -90 maps to 0 (fully open), +90 to 10000 (fully
/// closed) and 0 to 5000. This is an explicit engineering choice (the cloud
/// only states an angle, not a Matter percentage); it is invertible, but the
/// physical tilt direction of the product has not been measured yet and must
/// be confirmed in Gate 3 before claiming controller-side conformance.
std::optional<uint16_t> TiltDegreesToMatterTilt(int16_t degrees);
std::optional<int16_t> MatterTiltToTiltDegrees(uint16_t tiltPercent100ths);

/// Matter IlluminanceMeasurement uses 10000*log10(lux)+1, with 0 meaning
/// "too low". The conversion deliberately returns 0 for 0..1 lux, nullopt
/// for invalid negative/non-finite input and for values that would exceed
/// the measured-value range.
std::optional<uint16_t> IlluminanceLuxToMatter(double lux);

/// Original HAP 0..5 air-quality value to Matter AirQuality enum, per v2
/// C-11. The returned value must be matched with the corresponding
/// feature bits (FAIR/MOD/VPOOR) when exposed.
struct MatterAirQuality
{
    uint8_t value = 0;
    bool requiresFair = false;
    bool requiresModerate = false;
    bool requiresVeryPoor = false;
};

std::optional<MatterAirQuality> AirQualityLevelToMatter(AirQualityLevel level);

/// The HAP baseline's IAQ thresholds (values 0..6+ map to Excellent..Poor).
std::optional<AirQualityLevel> IaqValueToAirQualityLevel(double iaq);

} // namespace dxh::model
