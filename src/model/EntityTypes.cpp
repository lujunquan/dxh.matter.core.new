/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "model/EntityTypes.h"

#include <tuple>

namespace dxh::model {

namespace {

int HexValue(char value)
{
    if (value >= '0' && value <= '9')
    {
        return value - '0';
    }
    if (value >= 'A' && value <= 'F')
    {
        return value - 'A' + 10;
    }
    if (value >= 'a' && value <= 'f')
    {
        return value - 'a' + 10;
    }
    return -1;
}

} // namespace

std::string ToUniqueId(const StableUid & uid)
{
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(uid.size() * 2);
    for (const uint8_t byte : uid)
    {
        result.push_back(kHex[byte >> 4]);
        result.push_back(kHex[byte & 0x0F]);
    }
    return result;
}

std::optional<StableUid> StableUidFromUniqueId(std::string_view text)
{
    if (text.size() != 32)
    {
        return std::nullopt;
    }

    StableUid uid{};
    for (size_t i = 0; i < uid.size(); ++i)
    {
        const int high = HexValue(text[i * 2]);
        const int low  = HexValue(text[i * 2 + 1]);
        if (high < 0 || low < 0)
        {
            return std::nullopt;
        }
        uid[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return uid;
}

const char * ProfileName(ProfileId profile)
{
    switch (profile)
    {
    case ProfileId::kOnOffLight:
        return "on-off-light";
    case ProfileId::kSwitch:
        return "switch";
    case ProfileId::kOutlet:
        return "outlet";
    case ProfileId::kDimmableLight:
        return "dimmable-light";
    case ProfileId::kColorTemperatureOnlyLight:
        return "color-temperature-only-light";
    case ProfileId::kDimmableColorTemperatureLight:
        return "dimmable-color-temperature-light";
    case ProfileId::kColorLight:
        return "color-light";
    case ProfileId::kWindowCoveringPosition:
        return "window-covering-position";
    case ProfileId::kWindowCoveringBinary:
        return "window-covering-binary";
    case ProfileId::kWindowCoveringHorizontalTilt:
        return "window-covering-horizontal-tilt";
    case ProfileId::kWindowCoveringVerticalTilt:
        return "window-covering-vertical-tilt";
    case ProfileId::kWindowOpener:
        return "window-opener";
    case ProfileId::kThermostat:
        return "thermostat";
    case ProfileId::kHeater:
        return "heater";
    case ProfileId::kVentilation:
        return "ventilation";
    case ProfileId::kTemperatureSensor:
        return "temperature-sensor";
    case ProfileId::kHumiditySensor:
        return "humidity-sensor";
    case ProfileId::kLightSensor:
        return "light-sensor";
    case ProfileId::kCarbonDioxideSensor:
        return "carbon-dioxide-sensor";
    case ProfileId::kAirQualitySensor:
        return "air-quality-sensor";
    case ProfileId::kOccupancySensor:
        return "occupancy-sensor";
    case ProfileId::kMotionSensor:
        return "motion-sensor";
    case ProfileId::kMultiParameterSensor:
        return "multi-parameter-sensor";
    case ProfileId::kRemoteSwitch:
        return "remote-switch";
    case ProfileId::kRemoteLight:
        return "remote-light";
    case ProfileId::kRemoteWindow:
        return "remote-window";
    case ProfileId::kOnOffGroup:
        return "on-off-group";
    case ProfileId::kUnknown:
        break;
    }
    return "unknown";
}

std::optional<ProfileId> MapDeviceProfile(std::string_view typeNo, std::string_view subTypeNo)
{
    if (typeNo == "1-001" || typeNo == "1-004" || typeNo == "3-007")
    {
        return ProfileId::kOnOffLight;
    }
    if (typeNo == "1-003" || typeNo == "1-006" || typeNo == "3-009")
    {
        return ProfileId::kSwitch;
    }
    if (typeNo == "1-002" || typeNo == "1-005" || typeNo == "3-008")
    {
        return ProfileId::kOutlet;
    }
    if (typeNo == "3-001")
    {
        return ProfileId::kDimmableLight;
    }
    if (typeNo == "3-002")
    {
        return ProfileId::kColorTemperatureOnlyLight;
    }
    if (typeNo == "3-003")
    {
        return ProfileId::kDimmableColorTemperatureLight;
    }
    if (typeNo == "3-004" || typeNo == "3-005" || typeNo == "3-006")
    {
        return ProfileId::kColorLight;
    }
    if (typeNo == "4-001" || typeNo == "4-002")
    {
        if (subTypeNo == "4-001-010" || subTypeNo == "4-002-006")
        {
            return ProfileId::kWindowCoveringBinary;
        }
        return ProfileId::kWindowCoveringPosition;
    }
    if (typeNo == "4-003")
    {
        return ProfileId::kWindowCoveringHorizontalTilt;
    }
    if (typeNo == "4-004")
    {
        return ProfileId::kWindowCoveringVerticalTilt;
    }
    if (typeNo == "4-005")
    {
        return ProfileId::kWindowOpener;
    }
    if (typeNo == "5-001")
    {
        return ProfileId::kThermostat;
    }
    if (typeNo == "5-002")
    {
        return ProfileId::kHeater;
    }
    if (typeNo == "5-003")
    {
        return ProfileId::kVentilation;
    }
    if (typeNo == "7-001")
    {
        return ProfileId::kTemperatureSensor;
    }
    if (typeNo == "7-002")
    {
        return ProfileId::kHumiditySensor;
    }
    if (typeNo == "7-003")
    {
        return ProfileId::kLightSensor;
    }
    if (typeNo == "7-006")
    {
        return ProfileId::kCarbonDioxideSensor;
    }
    if (typeNo == "7-007")
    {
        return ProfileId::kAirQualitySensor;
    }
    if (typeNo == "7-008" || typeNo == "7-013")
    {
        return ProfileId::kOccupancySensor;
    }
    if (typeNo == "7-009")
    {
        return ProfileId::kMotionSensor;
    }
    if (typeNo == "7-012" || typeNo == "6-001" || typeNo == "6-002" || typeNo == "6-003" || typeNo == "6-004" ||
        typeNo == "6-005")
    {
        return ProfileId::kMultiParameterSensor;
    }
    if (typeNo == "9-002")
    {
        if (subTypeNo == "9-002-004")
        {
            return ProfileId::kRemoteSwitch;
        }
        if (subTypeNo == "9-002-005")
        {
            return ProfileId::kRemoteLight;
        }
        if (subTypeNo == "9-002-002" || subTypeNo == "9-002-003" || subTypeNo == "9-002-012" ||
            subTypeNo == "9-002-013")
        {
            return ProfileId::kRemoteWindow;
        }
    }
    return std::nullopt;
}

std::optional<ProfileId> MapGroupProfile(std::string_view groupType)
{
    if (groupType == "Light")
    {
        return ProfileId::kDimmableLight;
    }
    if (groupType == "Color")
    {
        return ProfileId::kColorTemperatureOnlyLight;
    }
    if (groupType == "LightColor")
    {
        return ProfileId::kDimmableColorTemperatureLight;
    }
    if (groupType == "RGB" || groupType == "RGBW" || groupType == "RGBCW")
    {
        return ProfileId::kColorLight;
    }
    if (groupType == "Retractable" || groupType == "Roller")
    {
        return ProfileId::kWindowCoveringPosition;
    }
    if (groupType == "Blind")
    {
        return ProfileId::kWindowCoveringHorizontalTilt;
    }
    if (groupType == "VerticalBlind")
    {
        return ProfileId::kWindowCoveringVerticalTilt;
    }
    if (groupType == "Breaker")
    {
        return ProfileId::kSwitch;
    }
    if (groupType == "AC")
    {
        return ProfileId::kThermostat;
    }
    if (groupType == "FH")
    {
        return ProfileId::kHeater;
    }
    if (groupType == "FA")
    {
        return ProfileId::kOnOffGroup;
    }
    return std::nullopt;
}

bool operator==(const SourceKey & left, const SourceKey & right)
{
    return left.kind == right.kind && left.houseNo == right.houseNo && left.terminalSequence == right.terminalSequence &&
        left.routeNum == right.routeNum && left.objectNo == right.objectNo;
}

bool operator==(const HsvColor & left, const HsvColor & right)
{
    return left.hueDegrees == right.hueDegrees && left.saturationPercent == right.saturationPercent;
}

bool operator==(const EntityState & left, const EntityState & right)
{
    return std::tie(left.onOff, left.brightnessPercent, left.colorTemperatureKelvin, left.color, left.liftPercent,
                    left.targetLiftPercent, left.tiltDegrees, left.targetTiltDegrees, left.windowMotion,
                    left.temperatureCentiC, left.targetTemperatureCentiC, left.humidityBasisPoints, left.illuminanceLux,
                    left.co2Ppm, left.tvocUgM3, left.pm25UgM3, left.pm10UgM3, left.iaqValue, left.airQuality,
                    left.occupied, left.motionDetected, left.hvacMode, left.ventilationMode) ==
        std::tie(right.onOff, right.brightnessPercent, right.colorTemperatureKelvin, right.color, right.liftPercent,
                 right.targetLiftPercent, right.tiltDegrees, right.targetTiltDegrees, right.windowMotion,
                 right.temperatureCentiC, right.targetTemperatureCentiC, right.humidityBasisPoints,
                 right.illuminanceLux, right.co2Ppm, right.tvocUgM3, right.pm25UgM3, right.pm10UgM3,
                 right.iaqValue, right.airQuality, right.occupied, right.motionDetected, right.hvacMode,
                 right.ventilationMode);
}

bool MergeState(EntityState & current, const EntityState & patch)
{
    EntityState next = current;

    if (patch.onOff)
    {
        next.onOff = patch.onOff;
    }
    if (patch.brightnessPercent)
    {
        next.brightnessPercent = patch.brightnessPercent;
    }
    if (patch.colorTemperatureKelvin)
    {
        next.colorTemperatureKelvin = patch.colorTemperatureKelvin;
    }
    if (patch.color)
    {
        next.color = patch.color;
    }
    if (patch.liftPercent)
    {
        next.liftPercent = patch.liftPercent;
    }
    if (patch.targetLiftPercent)
    {
        next.targetLiftPercent = patch.targetLiftPercent;
    }
    if (patch.tiltDegrees)
    {
        next.tiltDegrees = patch.tiltDegrees;
    }
    if (patch.targetTiltDegrees)
    {
        next.targetTiltDegrees = patch.targetTiltDegrees;
    }
    if (patch.windowMotion)
    {
        next.windowMotion = patch.windowMotion;
    }
    if (patch.temperatureCentiC)
    {
        next.temperatureCentiC = patch.temperatureCentiC;
    }
    if (patch.targetTemperatureCentiC)
    {
        next.targetTemperatureCentiC = patch.targetTemperatureCentiC;
    }
    if (patch.humidityBasisPoints)
    {
        next.humidityBasisPoints = patch.humidityBasisPoints;
    }
    if (patch.illuminanceLux)
    {
        next.illuminanceLux = patch.illuminanceLux;
    }
    if (patch.co2Ppm)
    {
        next.co2Ppm = patch.co2Ppm;
    }
    if (patch.tvocUgM3)
    {
        next.tvocUgM3 = patch.tvocUgM3;
    }
    if (patch.pm25UgM3)
    {
        next.pm25UgM3 = patch.pm25UgM3;
    }
    if (patch.pm10UgM3)
    {
        next.pm10UgM3 = patch.pm10UgM3;
    }
    if (patch.iaqValue)
    {
        next.iaqValue = patch.iaqValue;
    }
    if (patch.airQuality)
    {
        next.airQuality = patch.airQuality;
    }
    if (patch.occupied)
    {
        next.occupied = patch.occupied;
    }
    if (patch.motionDetected)
    {
        next.motionDetected = patch.motionDetected;
    }
    if (patch.hvacMode)
    {
        next.hvacMode = patch.hvacMode;
    }
    if (patch.ventilationMode)
    {
        next.ventilationMode = patch.ventilationMode;
    }

    if (next == current)
    {
        return false;
    }
    current = next;
    return true;
}

} // namespace dxh::model
