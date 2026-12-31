/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Single source of truth for per-profile metadata: display name, group
 * eligibility, Matter DeviceKind, required canonical state fields and the
 * command fields the cloud builder accepts.  The host mapper/builder,
 * validation and bridge mapping all derive from this table instead of
 * maintaining separate ProfileId switches.
 *
 * No connectedhomeip headers may be included here.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "model/DeviceTypes.h"

namespace dxh::model {

/// Command-field capability bits shared by the command builder and
/// SupportedCommandFields().  Bit positions are part of the internal
/// contract with DeviceCommandBuilder's request validation.
enum class CommandFieldFlag : std::uint32_t
{
    kOnOff           = 1u << 0,
    kBrightness      = 1u << 1,
    kColorTemp       = 1u << 2,
    kColor           = 1u << 3,
    kWindowMotion    = 1u << 4,
    kLift            = 1u << 5,
    kTilt            = 1u << 6,
    kHvacMode        = 1u << 7,
    kTargetTemp      = 1u << 8,
    kVentilationMode = 1u << 9,
};

constexpr std::uint32_t Cmd(CommandFieldFlag flag) noexcept
{
    return static_cast<std::uint32_t>(flag);
}

constexpr std::uint32_t Cmd(CommandFieldFlag first, CommandFieldFlag second) noexcept
{
    return Cmd(first) | Cmd(second);
}

constexpr std::uint32_t Cmd(CommandFieldFlag first, CommandFieldFlag second, CommandFieldFlag third) noexcept
{
    return Cmd(first) | Cmd(second) | Cmd(third);
}

/// Required canonical state-field bits used by ValidateState().  A profile
/// either requires every bit in `requiredAll` or, when `requiredAny` is
/// non-zero (multi-parameter sensors), at least one of those bits.
enum class StateFieldFlag : std::uint32_t
{
    kOnOff             = 1u << 0,
    kBrightness        = 1u << 1,
    kColorTemp         = 1u << 2,
    kColor             = 1u << 3,
    kLift              = 1u << 4,
    kTilt              = 1u << 5,
    kHvacMode          = 1u << 6,
    kTargetTemp        = 1u << 7,
    kVentilationMode   = 1u << 8,
    kTemperature       = 1u << 9,
    kHumidity          = 1u << 10,
    kIlluminance       = 1u << 11,
    kCo2               = 1u << 12,
    kAirQuality        = 1u << 13,
    kOccupied          = 1u << 14,
    kMotionDetected    = 1u << 15,
    kTvoc              = 1u << 16,
    kPm25              = 1u << 17,
    kPm10              = 1u << 18,
    kIaq               = 1u << 19,
};

constexpr std::uint32_t State(StateFieldFlag flag) noexcept
{
    return static_cast<std::uint32_t>(flag);
}

constexpr std::uint32_t State(StateFieldFlag first, StateFieldFlag second) noexcept
{
    return State(first) | State(second);
}

constexpr std::uint32_t State(StateFieldFlag first, StateFieldFlag second, StateFieldFlag third) noexcept
{
    return State(first) | State(second) | State(third);
}

constexpr std::uint32_t State(StateFieldFlag first, StateFieldFlag second, StateFieldFlag third,
                              StateFieldFlag fourth, StateFieldFlag fifth, StateFieldFlag sixth,
                              StateFieldFlag seventh, StateFieldFlag eighth) noexcept
{
    return State(first) | State(second) | State(third) | State(fourth) | State(fifth) | State(sixth) | State(seventh) |
        State(eighth);
}

struct ProfileTraits
{
    ProfileId id;
    const char * name;
    bool group;
    std::optional<DeviceKind> deviceKind;
    std::uint32_t requiredAll;
    std::uint32_t requiredAny;
    std::uint32_t commandFields;
};

inline constexpr const ProfileTraits kProfileTraits[] = {
    { ProfileId::kOnOffLight, "on-off-light", false, DeviceKind::kOnOffLight, State(StateFieldFlag::kOnOff), 0,
      Cmd(CommandFieldFlag::kOnOff) },
    { ProfileId::kSwitch, "switch", true, DeviceKind::kSwitch, State(StateFieldFlag::kOnOff), 0,
      Cmd(CommandFieldFlag::kOnOff) },
    { ProfileId::kOutlet, "outlet", false, DeviceKind::kOutlet, State(StateFieldFlag::kOnOff), 0,
      Cmd(CommandFieldFlag::kOnOff) },
    { ProfileId::kDimmableLight, "dimmable-light", true, DeviceKind::kDimmableLight,
      State(StateFieldFlag::kOnOff, StateFieldFlag::kBrightness), 0,
      Cmd(CommandFieldFlag::kOnOff, CommandFieldFlag::kBrightness) },
    { ProfileId::kColorTemperatureOnlyLight, "color-temperature-only-light", true,
      DeviceKind::kColorTemperatureOnlyLight, State(StateFieldFlag::kOnOff, StateFieldFlag::kColorTemp), 0,
      Cmd(CommandFieldFlag::kOnOff, CommandFieldFlag::kColorTemp) },
    { ProfileId::kDimmableColorTemperatureLight, "dimmable-color-temperature-light", true,
      DeviceKind::kDimmableColorTemperatureLight,
      State(StateFieldFlag::kOnOff, StateFieldFlag::kBrightness, StateFieldFlag::kColorTemp), 0,
      Cmd(CommandFieldFlag::kOnOff, CommandFieldFlag::kBrightness, CommandFieldFlag::kColorTemp) },
    { ProfileId::kColorLight, "color-light", true, DeviceKind::kColorLight,
      State(StateFieldFlag::kOnOff, StateFieldFlag::kBrightness, StateFieldFlag::kColor), 0,
      Cmd(CommandFieldFlag::kOnOff, CommandFieldFlag::kColor, CommandFieldFlag::kBrightness) },
    { ProfileId::kWindowCoveringPosition, "window-covering-position", true, DeviceKind::kWindowCovering,
      State(StateFieldFlag::kLift), 0, Cmd(CommandFieldFlag::kWindowMotion, CommandFieldFlag::kLift) },
    { ProfileId::kWindowCoveringBinary, "window-covering-binary", false, DeviceKind::kWindowCoveringBinary, 0, 0,
      Cmd(CommandFieldFlag::kWindowMotion) },
    { ProfileId::kWindowCoveringHorizontalTilt, "window-covering-horizontal-tilt", true,
      DeviceKind::kWindowCoveringTilt, State(StateFieldFlag::kLift, StateFieldFlag::kTilt), 0,
      Cmd(CommandFieldFlag::kWindowMotion) | Cmd(CommandFieldFlag::kLift) | Cmd(CommandFieldFlag::kTilt) },
    { ProfileId::kWindowCoveringVerticalTilt, "window-covering-vertical-tilt", true, DeviceKind::kWindowCoveringTilt,
      State(StateFieldFlag::kLift, StateFieldFlag::kTilt), 0,
      Cmd(CommandFieldFlag::kWindowMotion) | Cmd(CommandFieldFlag::kLift) | Cmd(CommandFieldFlag::kTilt) },
    { ProfileId::kWindowOpener, "window-opener", false, DeviceKind::kWindowCovering, State(StateFieldFlag::kLift), 0,
      Cmd(CommandFieldFlag::kWindowMotion, CommandFieldFlag::kLift) },
    { ProfileId::kThermostat, "thermostat", true, DeviceKind::kThermostat,
      State(StateFieldFlag::kHvacMode, StateFieldFlag::kTargetTemp), 0,
      Cmd(CommandFieldFlag::kOnOff) | Cmd(CommandFieldFlag::kHvacMode) | Cmd(CommandFieldFlag::kTargetTemp) },
    { ProfileId::kHeater, "heater", true, DeviceKind::kHeater,
      State(StateFieldFlag::kHvacMode, StateFieldFlag::kTargetTemp), 0,
      Cmd(CommandFieldFlag::kOnOff) | Cmd(CommandFieldFlag::kHvacMode) | Cmd(CommandFieldFlag::kTargetTemp) },
    { ProfileId::kVentilation, "ventilation", false, DeviceKind::kVentilation,
      State(StateFieldFlag::kOnOff, StateFieldFlag::kVentilationMode), 0,
      Cmd(CommandFieldFlag::kOnOff, CommandFieldFlag::kVentilationMode) },
    { ProfileId::kTemperatureSensor, "temperature-sensor", false, DeviceKind::kTemperatureSensor,
      State(StateFieldFlag::kTemperature), 0, 0 },
    { ProfileId::kHumiditySensor, "humidity-sensor", false, DeviceKind::kHumiditySensor,
      State(StateFieldFlag::kHumidity), 0, 0 },
    { ProfileId::kLightSensor, "light-sensor", false, DeviceKind::kLightSensor,
      State(StateFieldFlag::kIlluminance), 0, 0 },
    { ProfileId::kCarbonDioxideSensor, "carbon-dioxide-sensor", false, DeviceKind::kCarbonDioxideSensor,
      State(StateFieldFlag::kCo2), 0, 0 },
    { ProfileId::kAirQualitySensor, "air-quality-sensor", false, DeviceKind::kAirQualitySensor,
      State(StateFieldFlag::kAirQuality), 0, 0 },
    { ProfileId::kOccupancySensor, "occupancy-sensor", false, DeviceKind::kOccupancySensor,
      State(StateFieldFlag::kOccupied), 0, 0 },
    { ProfileId::kMotionSensor, "motion-sensor", false, DeviceKind::kMotionSensor,
      State(StateFieldFlag::kMotionDetected), 0, 0 },
    { ProfileId::kMultiParameterSensor, "multi-parameter-sensor", false, DeviceKind::kMultiParameterSensor, 0,
      State(StateFieldFlag::kTemperature, StateFieldFlag::kHumidity, StateFieldFlag::kCo2, StateFieldFlag::kTvoc,
            StateFieldFlag::kPm25, StateFieldFlag::kPm10, StateFieldFlag::kIaq, StateFieldFlag::kAirQuality),
      0 },
    { ProfileId::kRemoteSwitch, "remote-switch", false, DeviceKind::kRemoteSwitch, 0, 0,
      Cmd(CommandFieldFlag::kOnOff) },
    { ProfileId::kRemoteLight, "remote-light", false, DeviceKind::kRemoteLight, 0, 0,
      Cmd(CommandFieldFlag::kOnOff) },
    { ProfileId::kRemoteWindow, "remote-window", false, DeviceKind::kRemoteWindow, 0, 0,
      Cmd(CommandFieldFlag::kWindowMotion) },
    { ProfileId::kOnOffGroup, "on-off-group", true, DeviceKind::kOnOffGroup, State(StateFieldFlag::kOnOff), 0,
      Cmd(CommandFieldFlag::kOnOff) },
};

inline const ProfileTraits * FindProfileTraits(ProfileId profile) noexcept
{
    for (const ProfileTraits & entry : kProfileTraits)
    {
        if (entry.id == profile)
        {
            return &entry;
        }
    }
    return nullptr;
}

inline bool IsKnownProfile(ProfileId profile) noexcept
{
    return FindProfileTraits(profile) != nullptr;
}

inline bool IsGroupProfile(ProfileId profile) noexcept
{
    const ProfileTraits * traits = FindProfileTraits(profile);
    return traits != nullptr && traits->group;
}

inline std::optional<DeviceKind> DeviceKindForProfile(ProfileId profile) noexcept
{
    const ProfileTraits * traits = FindProfileTraits(profile);
    if (traits == nullptr)
    {
        return std::nullopt;
    }
    return traits->deviceKind;
}

inline std::uint32_t SupportedCommandFields(ProfileId profile) noexcept
{
    const ProfileTraits * traits = FindProfileTraits(profile);
    return traits != nullptr ? traits->commandFields : 0u;
}

} // namespace dxh::model
