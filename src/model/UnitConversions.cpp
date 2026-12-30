/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "model/UnitConversions.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace dxh::model {

namespace {

template <typename T>
std::optional<T> RoundedInRange(double value, double low, double high)
{
    if (!std::isfinite(value))
    {
        return std::nullopt;
    }
    const long rounded = std::lround(value);
    if (rounded < static_cast<long>(low) || rounded > static_cast<long>(high))
    {
        return std::nullopt;
    }
    return static_cast<T>(rounded);
}

} // namespace

std::optional<int16_t> CelsiusToMatterTemperature(double celsius)
{
    const auto centi = RoundedInRange<int16_t>(celsius * 100.0, kMatterTemperatureMinCentiC,
                                               kMatterTemperatureMaxCentiC);
    return centi;
}

std::optional<uint16_t> HumidityPercentToMatter(double percent)
{
    if (!std::isfinite(percent) || percent < 0.0 || percent > 100.0)
    {
        return std::nullopt;
    }
    const long rounded = std::lround(percent * 100.0);
    if (rounded < 0 || rounded > 10000)
    {
        return std::nullopt;
    }
    return static_cast<uint16_t>(rounded);
}

std::optional<uint8_t> BrightnessPercentToMatterLevel(uint8_t percent)
{
    if (percent == 0 || percent > 100)
    {
        return std::nullopt;
    }
    if (percent == 1)
    {
        return 1;
    }
    const long level = 1 + std::lround((static_cast<double>(percent) - 1.0) * 253.0 / 99.0);
    if (level < 1 || level > 254)
    {
        return std::nullopt;
    }
    return static_cast<uint8_t>(level);
}

std::optional<uint8_t> MatterLevelToBrightnessPercent(uint8_t level)
{
    if (level == 0 || level > 254)
    {
        return std::nullopt;
    }
    if (level == 1)
    {
        return 1;
    }
    const long percent = 1 + std::lround((static_cast<double>(level) - 1.0) * 99.0 / 253.0);
    if (percent < 1 || percent > 100)
    {
        return std::nullopt;
    }
    return static_cast<uint8_t>(percent);
}

std::optional<uint8_t> HueDegreesToMatter(uint16_t hueDegrees)
{
    if (hueDegrees > 360)
    {
        return std::nullopt;
    }
    const uint16_t normalized = hueDegrees == 360 ? 0 : hueDegrees;
    return static_cast<uint8_t>(std::lround(static_cast<double>(normalized) * 254.0 / 360.0));
}

std::optional<uint8_t> SaturationPercentToMatter(uint8_t percent)
{
    if (percent > 100)
    {
        return std::nullopt;
    }
    return static_cast<uint8_t>(std::lround(static_cast<double>(percent) * 254.0 / 100.0));
}

std::optional<uint16_t> MatterHueToDegrees(uint8_t hue)
{
    if (hue > 254)
    {
        return std::nullopt;
    }
    return static_cast<uint16_t>(std::lround(static_cast<double>(hue) * 360.0 / 254.0));
}

std::optional<uint8_t> MatterSaturationToPercent(uint8_t saturation)
{
    if (saturation > 254)
    {
        return std::nullopt;
    }
    return static_cast<uint8_t>(std::lround(static_cast<double>(saturation) * 100.0 / 254.0));
}

namespace {

/// sRGB transfer function (IEC 61966-2-1) and its inverse.
double SrgbToLinear(double value)
{
    return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

double LinearToSrgb(double value)
{
    if (value <= 0.0)
    {
        return 0.0;
    }
    if (value >= 1.0)
    {
        return 1.0;
    }
    return value <= 0.0031308 ? 12.92 * value : 1.055 * std::pow(value, 1.0 / 2.4) - 0.055;
}

} // namespace

std::optional<MatterXyColor> HsvColorToMatterXy(const HsvColor & color)
{
    if (color.hueDegrees > 360 || color.saturationPercent > 100)
    {
        return std::nullopt;
    }

    // HS -> sRGB with V = 1.
    const double hueSector = std::fmod(static_cast<double>(color.hueDegrees), 360.0) / 60.0;
    const double chroma    = static_cast<double>(color.saturationPercent) / 100.0;
    const double second    = chroma * (1.0 - std::fabs(std::fmod(hueSector, 2.0) - 1.0));
    double r = 0.0, g = 0.0, b = 0.0;
    if (hueSector < 1.0)
    {
        r = chroma;
        g = second;
    }
    else if (hueSector < 2.0)
    {
        r = second;
        g = chroma;
    }
    else if (hueSector < 3.0)
    {
        g = chroma;
        b = second;
    }
    else if (hueSector < 4.0)
    {
        g = second;
        b = chroma;
    }
    else if (hueSector < 5.0)
    {
        r = second;
        b = chroma;
    }
    else
    {
        r = chroma;
        b = second;
    }
    const double m = 1.0 - chroma;
    r = SrgbToLinear(r + m);
    g = SrgbToLinear(g + m);
    b = SrgbToLinear(b + m);

    // Linear sRGB -> XYZ, D65 white point (sRGB reference matrix).
    const double xTristimulus = 0.4124564 * r + 0.3575761 * g + 0.1804375 * b;
    const double yTristimulus = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b;
    const double zTristimulus = 0.0193339 * r + 0.1191920 * g + 0.9503041 * b;
    const double sum          = xTristimulus + yTristimulus + zTristimulus;
    if (!(sum > 0.0))
    {
        return std::nullopt;
    }

    MatterXyColor xy;
    xy.x = static_cast<uint16_t>(std::lround(xTristimulus / sum * 65279.0));
    xy.y = static_cast<uint16_t>(std::lround(yTristimulus / sum * 65279.0));
    return xy;
}

std::optional<HsvColor> MatterXyToHsvColor(uint16_t x, uint16_t y)
{
    if (x > 65279 || y > 65279 || y == 0)
    {
        return std::nullopt;
    }

    const double chromaticityX = static_cast<double>(x) / 65279.0;
    const double chromaticityY = static_cast<double>(y) / 65279.0;
    const double xTristimulus   = chromaticityX / chromaticityY;
    const double yTristimulus   = 1.0;
    const double zTristimulus   = (1.0 - chromaticityX - chromaticityY) / chromaticityY;

    // XYZ -> linear sRGB (inverse of the D65 matrix above).
    double r = 3.2404542 * xTristimulus - 1.5371385 * yTristimulus - 0.4985314 * zTristimulus;
    double g = -0.9692660 * xTristimulus + 1.8760108 * yTristimulus + 0.0415560 * zTristimulus;
    double b = 0.0556434 * xTristimulus - 0.2040259 * yTristimulus + 1.0572252 * zTristimulus;

    // V=1 normalization: the XYZ scale is arbitrary, RGB has to be scaled
    // so the largest channel is 1 before the sRGB transfer function.
    const double maximum = std::max({ r, g, b });
    if (!(maximum > 0.0))
    {
        return std::nullopt;
    }
    r = LinearToSrgb(r / maximum);
    g = LinearToSrgb(g / maximum);
    b = LinearToSrgb(b / maximum);

    const double maximumRgb = std::max({ r, g, b });
    const double minimumRgb = std::min({ r, g, b });
    const double delta      = maximumRgb - minimumRgb;

    HsvColor result;
    if (!(delta > 0.0) || !(maximumRgb > 0.0))
    {
        // Achromatic: saturation 0, hue is undefined and reported as 0.
        result.hueDegrees       = 0;
        result.saturationPercent = 0;
        return result;
    }

    double hueSector = 0.0;
    if (maximumRgb == r)
    {
        hueSector = std::fmod((g - b) / delta, 6.0);
        if (hueSector < 0.0)
        {
            hueSector += 6.0;
        }
    }
    else if (maximumRgb == g)
    {
        hueSector = (b - r) / delta + 2.0;
    }
    else
    {
        hueSector = (r - g) / delta + 4.0;
    }

    long hueDegrees = std::lround(hueSector * 60.0) % 360;
    if (hueDegrees < 0)
    {
        hueDegrees += 360;
    }
    result.hueDegrees        = static_cast<uint16_t>(hueDegrees);
    result.saturationPercent = static_cast<uint8_t>(std::lround(delta / maximumRgb * 100.0));
    return result;
}

std::optional<uint32_t> KelvinToMatterMired(uint32_t kelvin)
{
    if (kelvin == 0)
    {
        return std::nullopt;
    }
    const double value = std::ceil(1000000.0 / static_cast<double>(kelvin));
    if (value > std::numeric_limits<uint32_t>::max() || value > kMatterColorTemperatureMiredMax)
    {
        return std::nullopt;
    }
    return static_cast<uint32_t>(value);
}

std::optional<uint32_t> MatterMiredToKelvin(uint16_t mired)
{
    if (mired == 0)
    {
        return std::nullopt;
    }
    if (mired > kMatterColorTemperatureMiredMax)
    {
        return std::nullopt;
    }
    const double divided = std::ceil(1000000.0 / static_cast<double>(mired)) / 100.0;
    const double value   = std::ceil(divided) * 100.0;
    if (value > std::numeric_limits<uint32_t>::max())
    {
        return std::nullopt;
    }
    return static_cast<uint32_t>(value);
}

std::optional<uint16_t> OpenPercentToMatterLift(uint8_t openPercent)
{
    if (openPercent > 100)
    {
        return std::nullopt;
    }
    return static_cast<uint16_t>((100 - openPercent) * 100);
}

std::optional<uint8_t> MatterLiftToOpenPercent(uint16_t liftPercent100ths)
{
    if (liftPercent100ths > 10000)
    {
        return std::nullopt;
    }
    const long lift = std::lround(static_cast<double>(liftPercent100ths) / 100.0);
    return static_cast<uint8_t>(100 - lift);
}

std::optional<uint16_t> TiltDegreesToMatterTilt(int16_t degrees)
{
    if (degrees < -90 || degrees > 90)
    {
        return std::nullopt;
    }
    // 180 degrees span 0..10000 with round-to-nearest; the +90 offset keeps
    // the integer division rounding symmetric for negative degrees.
    const long value = (static_cast<long>(degrees) + 90) * 10000;
    return static_cast<uint16_t>((value + 90) / 180);
}

std::optional<int16_t> MatterTiltToTiltDegrees(uint16_t tiltPercent100ths)
{
    if (tiltPercent100ths > 10000)
    {
        return std::nullopt;
    }
    const long value = (static_cast<long>(tiltPercent100ths) * 180 + 5000) / 10000;
    return static_cast<int16_t>(value - 90);
}

std::optional<uint16_t> IlluminanceLuxToMatter(double lux)
{
    if (!std::isfinite(lux) || lux < 0.0)
    {
        return std::nullopt;
    }
    // Matter's log encoding cannot represent a positive value below 1 lux.
    // 0 is the specified "too low" value.
    if (lux < 1.0)
    {
        return 0;
    }

    const double encoded = 10000.0 * std::log10(lux) + 1.0;
    const long rounded   = std::lround(encoded);
    if (rounded < 1 || rounded > 65533)
    {
        return std::nullopt;
    }
    return static_cast<uint16_t>(rounded);
}

std::optional<MatterAirQuality> AirQualityLevelToMatter(AirQualityLevel level)
{
    switch (level)
    {
    case AirQualityLevel::kUnknown:
        return MatterAirQuality{ 0, false, false, false };
    case AirQualityLevel::kExcellent:
        return MatterAirQuality{ 1, false, false, false };
    case AirQualityLevel::kGood:
        return MatterAirQuality{ 2, true, false, false };
    case AirQualityLevel::kFair:
        return MatterAirQuality{ 3, false, true, false };
    case AirQualityLevel::kInferior:
        return MatterAirQuality{ 4, false, false, false };
    case AirQualityLevel::kPoor:
        return MatterAirQuality{ 5, false, false, true };
    }
    return std::nullopt;
}

std::optional<AirQualityLevel> IaqValueToAirQualityLevel(double iaq)
{
    if (!std::isfinite(iaq) || iaq < 0.0)
    {
        return std::nullopt;
    }
    if (iaq < 1.2)
    {
        return AirQualityLevel::kExcellent;
    }
    if (iaq < 2.4)
    {
        return AirQualityLevel::kGood;
    }
    if (iaq < 4.0)
    {
        return AirQualityLevel::kFair;
    }
    if (iaq < 6.0)
    {
        return AirQualityLevel::kInferior;
    }
    return AirQualityLevel::kPoor;
}

} // namespace dxh::model
