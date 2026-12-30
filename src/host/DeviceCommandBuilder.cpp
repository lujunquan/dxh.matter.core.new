/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent DUWI cloud control-command builder.  See
 * DeviceCommandBuilder.h for the full contract, units, Go evidence and
 * C-01..C-06 semantics.
 */

#include "host/DeviceCommandBuilder.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/UnitConversions.h"

namespace dxh::host {

namespace {

using duwi::JsonValue;
using model::HvacMode;
using model::ProfileId;
using model::VentilationMode;
using model::WindowMotion;

using CommandList = std::vector<JsonValue>;
using BuildResult = CommandBuildResult<CommandList>;

/// One bit per DeviceCommandRequest member, in declaration order.  The mask
/// returned by SupportedFieldMask() is the per-profile capability matrix.
enum FieldFlag : std::uint32_t
{
    kFieldOnOff           = 1u << 0,
    kFieldBrightness      = 1u << 1,
    kFieldColorTemp       = 1u << 2,
    kFieldColor           = 1u << 3,
    kFieldWindowMotion    = 1u << 4,
    kFieldLift            = 1u << 5,
    kFieldTilt            = 1u << 6,
    kFieldHvacMode        = 1u << 7,
    kFieldTargetTemp      = 1u << 8,
    kFieldVentilationMode = 1u << 9,
};

bool IsKnownProfile(ProfileId profile) noexcept
{
    switch (profile)
    {
    case ProfileId::kOnOffLight:
    case ProfileId::kSwitch:
    case ProfileId::kOutlet:
    case ProfileId::kDimmableLight:
    case ProfileId::kColorTemperatureOnlyLight:
    case ProfileId::kDimmableColorTemperatureLight:
    case ProfileId::kColorLight:
    case ProfileId::kWindowCoveringPosition:
    case ProfileId::kWindowCoveringBinary:
    case ProfileId::kWindowCoveringHorizontalTilt:
    case ProfileId::kWindowCoveringVerticalTilt:
    case ProfileId::kWindowOpener:
    case ProfileId::kThermostat:
    case ProfileId::kHeater:
    case ProfileId::kVentilation:
    case ProfileId::kTemperatureSensor:
    case ProfileId::kHumiditySensor:
    case ProfileId::kLightSensor:
    case ProfileId::kCarbonDioxideSensor:
    case ProfileId::kAirQualitySensor:
    case ProfileId::kOccupancySensor:
    case ProfileId::kMotionSensor:
    case ProfileId::kMultiParameterSensor:
    case ProfileId::kRemoteSwitch:
    case ProfileId::kRemoteLight:
    case ProfileId::kRemoteWindow:
    case ProfileId::kOnOffGroup:
        return true;
    case ProfileId::kUnknown:
        break;
    }
    return false;
}

std::uint32_t SupportedFieldMask(ProfileId profile) noexcept
{
    switch (profile)
    {
    case ProfileId::kOnOffLight:
    case ProfileId::kSwitch:
    case ProfileId::kOutlet:
    case ProfileId::kOnOffGroup:
        return kFieldOnOff;

    case ProfileId::kDimmableLight:
        return kFieldOnOff | kFieldBrightness;

    case ProfileId::kColorTemperatureOnlyLight:
        return kFieldOnOff | kFieldColorTemp;

    case ProfileId::kDimmableColorTemperatureLight:
        return kFieldOnOff | kFieldBrightness | kFieldColorTemp;

    case ProfileId::kColorLight:
        // C-02: brightness lives inside the Go `color` object's "v"; hue/sat
        // and v must always be built together.
        return kFieldOnOff | kFieldColor | kFieldBrightness;

    case ProfileId::kWindowCoveringPosition:
    case ProfileId::kWindowOpener:
        return kFieldWindowMotion | kFieldLift;

    case ProfileId::kWindowCoveringBinary:
        // "no percent" subtype: direction only, no control_percent / tilt.
        return kFieldWindowMotion;

    case ProfileId::kWindowCoveringHorizontalTilt:
    case ProfileId::kWindowCoveringVerticalTilt:
        return kFieldWindowMotion | kFieldLift | kFieldTilt;

    case ProfileId::kThermostat:
    case ProfileId::kHeater:
        return kFieldOnOff | kFieldHvacMode | kFieldTargetTemp;

    case ProfileId::kVentilation:
        return kFieldOnOff | kFieldVentilationMode;

    case ProfileId::kRemoteSwitch:
    case ProfileId::kRemoteLight:
        return kFieldOnOff;

    case ProfileId::kRemoteWindow:
        return kFieldWindowMotion;

    case ProfileId::kTemperatureSensor:
    case ProfileId::kHumiditySensor:
    case ProfileId::kLightSensor:
    case ProfileId::kCarbonDioxideSensor:
    case ProfileId::kAirQualitySensor:
    case ProfileId::kOccupancySensor:
    case ProfileId::kMotionSensor:
    case ProfileId::kMultiParameterSensor:
        return 0;

    case ProfileId::kUnknown:
        break;
    }
    return 0;
}

bool IsRemoteProfile(ProfileId profile) noexcept
{
    return profile == ProfileId::kRemoteSwitch || profile == ProfileId::kRemoteLight || profile == ProfileId::kRemoteWindow;
}

BuildResult Failure(CommandBuildErrorCode code, std::string field, std::string detail)
{
    BuildResult result;
    result.error.code   = code;
    result.error.field  = std::move(field);
    result.error.detail = std::move(detail);
    return result;
}

JsonValue Command(std::string_view code, JsonValue value)
{
    JsonValue::Object members;
    members.emplace_back("code", JsonValue(code));
    members.emplace_back("value", std::move(value));
    return JsonValue(std::move(members));
}

JsonValue OnOffValue(bool on)
{
    return JsonValue(on ? "on" : "off");
}

/// C-04 semantic mapping (names, not the inverted numeric Go write handler).
const char * VentilationModeText(VentilationMode mode) noexcept
{
    switch (mode)
    {
    case VentilationMode::kManual:
        return "manual";
    case VentilationMode::kAuto:
        return "auto";
    case VentilationMode::kExhaust:
        return "exhaust";
    case VentilationMode::kIndoorLoop:
        return "indoor_loop";
    }
    return nullptr;
}

std::optional<std::string_view> WindowMotionText(WindowMotion motion) noexcept
{
    switch (motion)
    {
    case WindowMotion::kClosing:
        return std::string_view("close");
    case WindowMotion::kOpening:
        return std::string_view("open");
    case WindowMotion::kStopped:
        return std::string_view("stop");
    }
    return std::nullopt;
}

/// ac_mode text; nullopt for kOff (C-03: "off" has no ac_mode).
std::optional<std::string_view> ThermostatModeText(HvacMode mode) noexcept
{
    switch (mode)
    {
    case HvacMode::kHeat:
        return std::string_view("hot");
    case HvacMode::kCool:
        return std::string_view("cold");
    case HvacMode::kAuto:
        return std::string_view("auto");
    case HvacMode::kDry:
        return std::string_view("wet");
    case HvacMode::kOff:
        break;
    }
    return std::nullopt;
}

BuildResult BuildCore(ProfileId profile, const DeviceCommandRequest & request, const CommandBuildOptions & options)
{
    if (!IsKnownProfile(profile))
    {
        return Failure(CommandBuildErrorCode::kUnknownProfile, "$profile",
                       "unknown ProfileId " + std::to_string(static_cast<std::uint16_t>(profile)));
    }

    const std::uint32_t mask = SupportedFieldMask(profile);
    if (mask == 0)
    {
        return Failure(CommandBuildErrorCode::kUnsupportedProfile, "$profile",
                       std::string("profile ") + model::ProfileName(profile) + " has no controllable actions");
    }

    if (IsRemoteProfile(profile) && options.remoteKeyForm != RemoteKeyForm::kCustomKeyCode &&
        options.remoteKeyForm != RemoteKeyForm::kRemoteExecute)
    {
        return Failure(CommandBuildErrorCode::kInvalidValue, "remoteKeyForm", "unknown RemoteKeyForm value");
    }

    // 1. Reject every request member this profile does not support.  The
    //    declaration order of DeviceCommandRequest decides which field is
    //    reported when several are set.
    struct Presence
    {
        bool present;
        std::uint32_t flag;
        const char * name;
    };
    const Presence presence[] = {
        { request.onOff.has_value(), kFieldOnOff, "onOff" },
        { request.brightnessPercent.has_value(), kFieldBrightness, "brightnessPercent" },
        { request.colorTemperatureKelvin.has_value(), kFieldColorTemp, "colorTemperatureKelvin" },
        { request.color.has_value(), kFieldColor, "color" },
        { request.windowMotion.has_value(), kFieldWindowMotion, "windowMotion" },
        { request.liftPercent.has_value(), kFieldLift, "liftPercent" },
        { request.tiltDegrees.has_value(), kFieldTilt, "tiltDegrees" },
        { request.hvacMode.has_value(), kFieldHvacMode, "hvacMode" },
        { request.targetTemperatureCentiC.has_value(), kFieldTargetTemp, "targetTemperatureCentiC" },
        { request.ventilationMode.has_value(), kFieldVentilationMode, "ventilationMode" },
    };

    bool anyField = false;
    for (const Presence & item : presence)
    {
        if (!item.present)
        {
            continue;
        }
        anyField = true;
        if ((mask & item.flag) == 0)
        {
            return Failure(CommandBuildErrorCode::kUnsupportedAction, item.name,
                           std::string("profile ") + model::ProfileName(profile) + " does not support " + item.name);
        }
    }
    if (!anyField)
    {
        return Failure(CommandBuildErrorCode::kMissingField, "$request", "request has no command fields");
    }

    // 2. Range / enum validation of the members that are present.
    if (request.brightnessPercent.has_value() && *request.brightnessPercent > 100)
    {
        return Failure(CommandBuildErrorCode::kOutOfRange, "brightnessPercent", "brightnessPercent must be in 0..100");
    }
    if (request.colorTemperatureKelvin.has_value() && !model::KelvinToMatterMired(*request.colorTemperatureKelvin).has_value())
    {
        return Failure(CommandBuildErrorCode::kOutOfRange, "colorTemperatureKelvin",
                       "colorTemperatureKelvin must be a Kelvin value accepted by model::KelvinToMatterMired");
    }
    if (request.color.has_value())
    {
        if (request.color->hueDegrees > 360)
        {
            return Failure(CommandBuildErrorCode::kOutOfRange, "color.hueDegrees", "hue must be in 0..360");
        }
        if (request.color->saturationPercent > 100)
        {
            return Failure(CommandBuildErrorCode::kOutOfRange, "color.saturationPercent", "saturation must be in 0..100");
        }
    }
    if (profile == ProfileId::kColorLight && request.color.has_value() != request.brightnessPercent.has_value())
    {
        if (!request.color.has_value())
        {
            return Failure(CommandBuildErrorCode::kMissingField, "color",
                           "color-light needs color {hueDegrees,saturationPercent} together with brightnessPercent (v)");
        }
        return Failure(CommandBuildErrorCode::kMissingField, "brightnessPercent",
                       "color-light needs brightnessPercent (v) together with color {hueDegrees,saturationPercent}");
    }

    if (request.windowMotion.has_value())
    {
        if (!WindowMotionText(*request.windowMotion).has_value())
        {
            return Failure(CommandBuildErrorCode::kInvalidValue, "windowMotion", "not a valid WindowMotion value");
        }
        if (profile == ProfileId::kRemoteWindow && *request.windowMotion == WindowMotion::kStopped)
        {
            return Failure(CommandBuildErrorCode::kUnsupportedAction, "windowMotion",
                           "remote-window has only the Open (custom_key1) and Close (custom_key3) keys");
        }
    }
    if (request.liftPercent.has_value() && *request.liftPercent > 100)
    {
        return Failure(CommandBuildErrorCode::kOutOfRange, "liftPercent", "liftPercent must be in 0..100");
    }
    if (request.tiltDegrees.has_value() && (*request.tiltDegrees < -90 || *request.tiltDegrees > 90))
    {
        return Failure(CommandBuildErrorCode::kOutOfRange, "tiltDegrees", "tiltDegrees must be in -90..90");
    }

    if (request.hvacMode.has_value())
    {
        switch (*request.hvacMode)
        {
        case HvacMode::kOff:
        case HvacMode::kHeat:
        case HvacMode::kCool:
        case HvacMode::kAuto:
        case HvacMode::kDry:
            break;
        default:
            return Failure(CommandBuildErrorCode::kInvalidValue, "hvacMode", "not a valid HvacMode value");
        }
        if (profile == ProfileId::kHeater && *request.hvacMode != HvacMode::kHeat && *request.hvacMode != HvacMode::kOff)
        {
            return Failure(CommandBuildErrorCode::kInvalidValue, "hvacMode", "heater supports only kHeat (on) and kOff (off)");
        }
        if (request.onOff.has_value() && *request.onOff != (*request.hvacMode != HvacMode::kOff))
        {
            return Failure(CommandBuildErrorCode::kInvalidValue, "onOff", "onOff conflicts with hvacMode");
        }
    }
    if (request.ventilationMode.has_value() && VentilationModeText(*request.ventilationMode) == nullptr)
    {
        return Failure(CommandBuildErrorCode::kInvalidValue, "ventilationMode", "not a valid VentilationMode value");
    }
    if (request.targetTemperatureCentiC.has_value() &&
        (*request.targetTemperatureCentiC < model::kMatterTemperatureMinCentiC ||
         *request.targetTemperatureCentiC > model::kMatterTemperatureMaxCentiC))
    {
        return Failure(CommandBuildErrorCode::kOutOfRange, "targetTemperatureCentiC",
                       "targetTemperatureCentiC must be in the canonical temperature range");
    }

    // 3. Build the command list in Go order.
    BuildResult result;
    CommandList & commands = result.value;
    auto push       = [&commands](std::string_view code, JsonValue value) { commands.push_back(Command(code, std::move(value))); };
    auto pushSwitch = [&push](bool on) { push("switch", OnOffValue(on)); };

    switch (profile)
    {
    case ProfileId::kOnOffLight:
    case ProfileId::kSwitch:
    case ProfileId::kOutlet:
        if (request.onOff.has_value())
        {
            pushSwitch(*request.onOff);
        }
        break;

    case ProfileId::kDimmableLight:
        if (request.onOff.has_value())
        {
            pushSwitch(*request.onOff);
        }
        if (request.brightnessPercent.has_value())
        {
            push("light", JsonValue(static_cast<int>(*request.brightnessPercent)));
        }
        break;

    case ProfileId::kColorTemperatureOnlyLight:
        if (request.onOff.has_value())
        {
            pushSwitch(*request.onOff);
        }
        if (request.colorTemperatureKelvin.has_value())
        {
            push("color_temp", JsonValue(*request.colorTemperatureKelvin));
        }
        break;

    case ProfileId::kDimmableColorTemperatureLight:
        if (request.onOff.has_value())
        {
            pushSwitch(*request.onOff);
        }
        if (request.brightnessPercent.has_value())
        {
            push("light", JsonValue(static_cast<int>(*request.brightnessPercent)));
        }
        if (request.colorTemperatureKelvin.has_value())
        {
            push("color_temp", JsonValue(*request.colorTemperatureKelvin));
        }
        break;

    case ProfileId::kColorLight:
        if (request.onOff.has_value())
        {
            pushSwitch(*request.onOff);
        }
        if (request.color.has_value() && request.brightnessPercent.has_value())
        {
            JsonValue::Object color;
            color.emplace_back("h", JsonValue(static_cast<int>(request.color->hueDegrees)));
            color.emplace_back("s", JsonValue(static_cast<int>(request.color->saturationPercent)));
            color.emplace_back("v", JsonValue(static_cast<int>(*request.brightnessPercent)));
            push("color", JsonValue(std::move(color)));
        }
        break;

    case ProfileId::kWindowCoveringPosition:
    case ProfileId::kWindowCoveringBinary:
    case ProfileId::kWindowCoveringHorizontalTilt:
    case ProfileId::kWindowCoveringVerticalTilt:
    case ProfileId::kWindowOpener:
        if (request.windowMotion.has_value())
        {
            const std::optional<std::string_view> text = WindowMotionText(*request.windowMotion);
            if (text.has_value())
            {
                push("control", JsonValue(*text));
            }
        }
        if (request.liftPercent.has_value())
        {
            push("control_percent", JsonValue(static_cast<int>(*request.liftPercent)));
        }
        if (request.tiltDegrees.has_value())
        {
            const int raw = static_cast<int>(*request.tiltDegrees) + 90;
            if (profile == ProfileId::kWindowCoveringHorizontalTilt)
            {
                push("angle_degree", JsonValue(raw));
            }
            else if (profile == ProfileId::kWindowCoveringVerticalTilt)
            {
                push("light_angle", JsonValue(raw));
            }
        }
        break;

    case ProfileId::kThermostat: {
        std::optional<bool> switchOn;
        if (request.hvacMode.has_value())
        {
            switchOn = *request.hvacMode != HvacMode::kOff;
        }
        if (request.onOff.has_value())
        {
            switchOn = *request.onOff; // conflict already rejected above
        }
        if (switchOn.has_value())
        {
            push("ac_switch", OnOffValue(*switchOn));
        }
        if (request.hvacMode.has_value())
        {
            const std::optional<std::string_view> mode = ThermostatModeText(*request.hvacMode);
            if (mode.has_value())
            {
                push("ac_mode", JsonValue(*mode));
            }
        }
        if (request.targetTemperatureCentiC.has_value())
        {
            push("ac_set_temp", JsonValue(static_cast<double>(*request.targetTemperatureCentiC) / 100.0));
        }
        break;
    }

    case ProfileId::kHeater: {
        std::optional<bool> switchOn;
        if (request.hvacMode.has_value())
        {
            switchOn = *request.hvacMode != HvacMode::kOff; // only kHeat/kOff reach here
        }
        if (request.onOff.has_value())
        {
            switchOn = *request.onOff; // conflict already rejected above
        }
        if (switchOn.has_value())
        {
            push("fh_switch", OnOffValue(*switchOn));
        }
        if (request.targetTemperatureCentiC.has_value())
        {
            push("fh_set_temp", JsonValue(static_cast<double>(*request.targetTemperatureCentiC) / 100.0));
        }
        break;
    }

    case ProfileId::kVentilation:
        if (request.onOff.has_value())
        {
            push("fa_switch", OnOffValue(*request.onOff));
        }
        if (request.ventilationMode.has_value())
        {
            const char * mode = VentilationModeText(*request.ventilationMode);
            if (mode != nullptr)
            {
                push("fa_work_mode", JsonValue(std::string_view(mode)));
            }
        }
        break;

    case ProfileId::kOnOffGroup:
        if (request.onOff.has_value())
        {
            push("fa_switch", OnOffValue(*request.onOff));
        }
        break;

    case ProfileId::kRemoteSwitch:
    case ProfileId::kRemoteLight: {
        if (!request.onOff.has_value())
        {
            break; // unreachable: the mask for these profiles is onOff only
        }
        const char * key = *request.onOff ? "custom_key1" : "custom_key2";
        if (options.remoteKeyForm == RemoteKeyForm::kRemoteExecute)
        {
            push("remote_execute", JsonValue(std::string_view(key)));
        }
        else
        {
            push(key, JsonValue::MakeObject());
        }
        break;
    }

    case ProfileId::kRemoteWindow: {
        if (!request.windowMotion.has_value())
        {
            break; // unreachable: the mask for this profile is windowMotion only
        }
        const char * key = *request.windowMotion == WindowMotion::kOpening ? "custom_key1" : "custom_key3";
        if (options.remoteKeyForm == RemoteKeyForm::kRemoteExecute)
        {
            push("remote_execute", JsonValue(std::string_view(key)));
        }
        else
        {
            push(key, JsonValue::MakeObject());
        }
        break;
    }

    case ProfileId::kTemperatureSensor:
    case ProfileId::kHumiditySensor:
    case ProfileId::kLightSensor:
    case ProfileId::kCarbonDioxideSensor:
    case ProfileId::kAirQualitySensor:
    case ProfileId::kOccupancySensor:
    case ProfileId::kMotionSensor:
    case ProfileId::kMultiParameterSensor:
        // Unreachable: mask == 0 already returned kUnsupportedProfile.
        break;

    case ProfileId::kUnknown:
        break;
    }

    if (result.value.empty())
    {
        // Should be unreachable for a valid request; never produce (or return)
        // a pseudo command or an empty commands array.
        return Failure(CommandBuildErrorCode::kInvalidValue, "$request", "request produced no commands");
    }
    return result;
}

} // namespace

const char * CommandBuildErrorCodeName(CommandBuildErrorCode code) noexcept
{
    switch (code)
    {
    case CommandBuildErrorCode::kNone:
        return "none";
    case CommandBuildErrorCode::kUnknownProfile:
        return "unknown-profile";
    case CommandBuildErrorCode::kUnsupportedProfile:
        return "unsupported-profile";
    case CommandBuildErrorCode::kUnsupportedAction:
        return "unsupported-action";
    case CommandBuildErrorCode::kMissingField:
        return "missing-field";
    case CommandBuildErrorCode::kOutOfRange:
        return "out-of-range";
    case CommandBuildErrorCode::kInvalidValue:
        return "invalid-value";
    }
    return "unknown";
}

std::string CommandBuildError::ToString() const
{
    std::string text = CommandBuildErrorCodeName(code);
    if (!field.empty())
    {
        text += " [";
        text += field;
        text += "]";
    }
    if (!detail.empty())
    {
        text += ": ";
        text += detail;
    }
    return text;
}

bool IsGroupProfile(ProfileId profile) noexcept
{
    switch (profile)
    {
    case ProfileId::kDimmableLight:
    case ProfileId::kColorTemperatureOnlyLight:
    case ProfileId::kDimmableColorTemperatureLight:
    case ProfileId::kColorLight:
    case ProfileId::kWindowCoveringPosition:
    case ProfileId::kWindowCoveringHorizontalTilt:
    case ProfileId::kWindowCoveringVerticalTilt:
    case ProfileId::kSwitch:
    case ProfileId::kThermostat:
    case ProfileId::kHeater:
    case ProfileId::kOnOffGroup:
        return true;
    default:
        return false;
    }
}

CommandBuildResult<std::vector<duwi::JsonValue>> BuildDeviceCommands(ProfileId profile, const DeviceCommandRequest & request,
                                                                     const CommandBuildOptions & options)
{
    if (profile == ProfileId::kOnOffGroup)
    {
        return Failure(CommandBuildErrorCode::kUnsupportedProfile, "$profile",
                       "on-off-group is a group-only profile; use BuildGroupCommands");
    }
    return BuildCore(profile, request, options);
}

CommandBuildResult<std::vector<duwi::JsonValue>> BuildGroupCommands(ProfileId profile, const DeviceCommandRequest & request,
                                                                    const CommandBuildOptions & options)
{
    if (IsKnownProfile(profile) && !IsGroupProfile(profile))
    {
        return Failure(CommandBuildErrorCode::kUnsupportedProfile, "$profile",
                       std::string("profile ") + model::ProfileName(profile) + " is not a group profile");
    }
    return BuildCore(profile, request, options);
}

DeviceCommandRequest MakeVentilationFanRequest(VentilationFanMode mode)
{
    DeviceCommandRequest request;
    switch (mode)
    {
    case VentilationFanMode::kOff:
        request.onOff = false;
        break;
    case VentilationFanMode::kHigh:
        request.onOff           = true;
        request.ventilationMode = VentilationMode::kManual;
        break;
    case VentilationFanMode::kAuto:
        request.onOff           = true;
        request.ventilationMode = VentilationMode::kAuto;
        break;
    }
    return request;
}

} // namespace dxh::host
