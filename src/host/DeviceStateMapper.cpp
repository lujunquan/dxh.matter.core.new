/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "host/DeviceStateMapper.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "model/UnitConversions.h"

namespace dxh::host {

const char * StateMapErrorCodeName(StateMapErrorCode code) noexcept
{
    switch (code)
    {
    case StateMapErrorCode::kNone:
        return "none";
    case StateMapErrorCode::kUnknownProfile:
        return "unknown-profile";
    case StateMapErrorCode::kUnknownDeviceType:
        return "unknown-device-type";
    case StateMapErrorCode::kUnknownGroupType:
        return "unknown-group-type";
    case StateMapErrorCode::kWrongType:
        return "wrong-type";
    case StateMapErrorCode::kInvalidEnum:
        return "invalid-enum";
    case StateMapErrorCode::kOutOfRange:
        return "out-of-range";
    case StateMapErrorCode::kInvalidValue:
        return "invalid-value";
    }
    return "unknown";
}

std::string StateMapError::ToString() const
{
    std::string text = StateMapErrorCodeName(code);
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

namespace {

using duwi::JsonValue;
using model::AirQualityLevel;
using model::EntityState;
using model::HvacMode;
using model::VentilationMode;
using model::WindowMotion;

struct ParseContext
{
    const JsonValue & value;
    EntityState state;
    StateMapError error;

    /// Returns the member only when it is present and not JSON null. A
    /// missing or null field means "not supplied".
    const JsonValue * Find(std::string_view key) const
    {
        const JsonValue * field = value.Find(key);
        if (field == nullptr || field->IsNull())
        {
            return nullptr;
        }
        return field;
    }

    bool Fail(StateMapErrorCode code, std::string field, std::string detail)
    {
        if (error.ok())
        {
            error.code   = code;
            error.field  = std::move(field);
            error.detail = std::move(detail);
        }
        return false;
    }
};

bool ReadDouble(ParseContext & ctx, const JsonValue & field, std::string_view key, double & out)
{
    if (!field.IsNumber())
    {
        return ctx.Fail(StateMapErrorCode::kWrongType, std::string(key), "expected a JSON number");
    }
    const std::optional<double> parsed = field.TryDouble();
    if (!parsed.has_value() || !std::isfinite(*parsed))
    {
        return ctx.Fail(StateMapErrorCode::kOutOfRange, std::string(key),
                        "number \"" + field.NumberText() + "\" is not a finite double");
    }
    out = *parsed;
    return true;
}

bool ReadRoundedInteger(ParseContext & ctx, const JsonValue & field, std::string_view key, double minimum, double maximum,
                        std::string_view range, long long & out)
{
    double number = 0.0;
    if (!ReadDouble(ctx, field, key, number))
    {
        return false;
    }
    const double rounded = std::round(number);
    if (rounded < minimum || rounded > maximum)
    {
        return ctx.Fail(StateMapErrorCode::kOutOfRange, std::string(key),
                        "value " + field.NumberText() + " is outside " + std::string(range));
    }
    out = static_cast<long long>(rounded);
    return true;
}

bool ParseSwitch(ParseContext & ctx, std::string_view key, std::optional<bool> & target)
{
    const JsonValue * field = ctx.Find(key);
    if (field == nullptr)
    {
        return true;
    }
    if (!field->IsString())
    {
        return ctx.Fail(StateMapErrorCode::kWrongType, std::string(key), "expected the JSON string \"on\" or \"off\"");
    }
    const std::string text = field->AsString();
    if (text == "on")
    {
        target = true;
        return true;
    }
    if (text == "off")
    {
        target = false;
        return true;
    }
    return ctx.Fail(StateMapErrorCode::kInvalidEnum, std::string(key), "expected \"on\" or \"off\", got \"" + text + "\"");
}

bool ParseBoolField(ParseContext & ctx, std::string_view key, std::optional<bool> & target)
{
    const JsonValue * field = ctx.Find(key);
    if (field == nullptr)
    {
        return true;
    }
    if (!field->IsBool())
    {
        return ctx.Fail(StateMapErrorCode::kWrongType, std::string(key), "expected a JSON boolean");
    }
    target = field->AsBool();
    return true;
}

bool ParseBrightnessPercent(ParseContext & ctx, std::string_view key, std::optional<uint8_t> & target)
{
    const JsonValue * field = ctx.Find(key);
    if (field == nullptr)
    {
        return true;
    }
    long long value = 0;
    if (!ReadRoundedInteger(ctx, *field, key, 0.0, 100.0, "0..100", value))
    {
        return false;
    }
    target = static_cast<uint8_t>(value);
    return true;
}

bool ParseColorTemperature(ParseContext & ctx, std::string_view key, std::optional<uint32_t> & target)
{
    const JsonValue * field = ctx.Find(key);
    if (field == nullptr)
    {
        return true;
    }
    long long kelvin = 0;
    if (!ReadRoundedInteger(ctx, *field, key, 0.0, 4294967295.0, "0..4294967295", kelvin))
    {
        return false;
    }
    const std::optional<uint32_t> mired = model::KelvinToMatterMired(static_cast<uint32_t>(kelvin));
    if (!mired.has_value())
    {
        return ctx.Fail(StateMapErrorCode::kOutOfRange, std::string(key),
                        "color temperature " + field->NumberText() + " is outside the Matter mired range");
    }
    target = static_cast<uint32_t>(kelvin);
    return true;
}

bool ParseTemperature(ParseContext & ctx, std::string_view key, std::optional<int32_t> & target)
{
    const JsonValue * field = ctx.Find(key);
    if (field == nullptr)
    {
        return true;
    }
    double celsius = 0.0;
    if (!ReadDouble(ctx, *field, key, celsius))
    {
        return false;
    }
    // The helper rounds with std::lround. Guard with a little slack around
    // its int16 range before calling it so a huge finite value cannot reach
    // lround out of range.
    const double centi = celsius * 100.0;
    if (!std::isfinite(centi) || centi < static_cast<double>(model::kMatterTemperatureMinCentiC) - 0.5 ||
        centi > static_cast<double>(model::kMatterTemperatureMaxCentiC) + 0.5)
    {
        return ctx.Fail(StateMapErrorCode::kOutOfRange, std::string(key),
                        "temperature " + field->NumberText() + " degC is outside the Matter range");
    }
    const std::optional<int16_t> converted = model::CelsiusToMatterTemperature(celsius);
    if (!converted.has_value())
    {
        return ctx.Fail(StateMapErrorCode::kOutOfRange, std::string(key),
                        "temperature " + field->NumberText() + " degC is not representable");
    }
    target = static_cast<int32_t>(*converted);
    return true;
}

bool ParseHumidity(ParseContext & ctx, std::string_view key, std::optional<uint16_t> & target)
{
    const JsonValue * field = ctx.Find(key);
    if (field == nullptr)
    {
        return true;
    }
    double percent = 0.0;
    if (!ReadDouble(ctx, *field, key, percent))
    {
        return false;
    }
    if (percent < 0.0 || percent > 100.0)
    {
        return ctx.Fail(StateMapErrorCode::kOutOfRange, std::string(key),
                        "humidity " + field->NumberText() + " is outside 0..100");
    }
    const std::optional<uint16_t> converted = model::HumidityPercentToMatter(percent);
    if (!converted.has_value())
    {
        return ctx.Fail(StateMapErrorCode::kOutOfRange, std::string(key), "humidity is not representable");
    }
    target = *converted;
    return true;
}

bool ParseNonNegativeDouble(ParseContext & ctx, std::string_view key, std::optional<double> & target, double maximum,
                            std::string_view range)
{
    const JsonValue * field = ctx.Find(key);
    if (field == nullptr)
    {
        return true;
    }
    double value = 0.0;
    if (!ReadDouble(ctx, *field, key, value))
    {
        return false;
    }
    if (value < 0.0 || value > maximum)
    {
        return ctx.Fail(StateMapErrorCode::kOutOfRange, std::string(key),
                        "value " + field->NumberText() + " is outside " + std::string(range));
    }
    target = value;
    return true;
}

bool ParseColor(ParseContext & ctx)
{
    const JsonValue * color = ctx.Find("color");
    if (color == nullptr)
    {
        return true;
    }
    if (!color->IsObject())
    {
        return ctx.Fail(StateMapErrorCode::kWrongType, "color", "expected a JSON object with h, s and v");
    }

    const auto member = [color](std::string_view name) -> const JsonValue * {
        const JsonValue * field = color->Find(name);
        if (field == nullptr || field->IsNull())
        {
            return nullptr;
        }
        return field;
    };

    const JsonValue * hueField       = member("h");
    const JsonValue * saturationField = member("s");
    const JsonValue * valueField     = member("v");

    if ((hueField == nullptr) != (saturationField == nullptr))
    {
        return ctx.Fail(StateMapErrorCode::kInvalidValue, "color", "h and s must be supplied together");
    }
    if (hueField != nullptr)
    {
        long long hue        = 0;
        long long saturation = 0;
        if (!ReadRoundedInteger(ctx, *hueField, "color.h", 0.0, 360.0, "0..360", hue))
        {
            return false;
        }
        if (!ReadRoundedInteger(ctx, *saturationField, "color.s", 0.0, 100.0, "0..100", saturation))
        {
            return false;
        }
        ctx.state.color = model::HsvColor{ static_cast<uint16_t>(hue), static_cast<uint8_t>(saturation) };
    }
    if (valueField != nullptr)
    {
        long long brightness = 0;
        if (!ReadRoundedInteger(ctx, *valueField, "color.v", 0.0, 100.0, "0..100", brightness))
        {
            return false;
        }
        ctx.state.brightnessPercent = static_cast<uint8_t>(brightness);
    }
    return true;
}

bool ParseWindowMotion(ParseContext & ctx)
{
    const JsonValue * field = ctx.Find("control");
    if (field == nullptr)
    {
        return true;
    }
    if (!field->IsString())
    {
        return ctx.Fail(StateMapErrorCode::kWrongType, "control", "expected a JSON string");
    }
    const std::string text = field->AsString();
    if (text == "open")
    {
        ctx.state.windowMotion = WindowMotion::kOpening;
        return true;
    }
    if (text == "close")
    {
        ctx.state.windowMotion = WindowMotion::kClosing;
        return true;
    }
    if (text == "stop")
    {
        ctx.state.windowMotion = WindowMotion::kStopped;
        return true;
    }
    return ctx.Fail(StateMapErrorCode::kInvalidEnum, "control", "expected \"open\", \"close\" or \"stop\", got \"" + text + "\"");
}

bool ParseControlPercent(ParseContext & ctx)
{
    const JsonValue * field = ctx.Find("control_percent");
    if (field == nullptr)
    {
        return true;
    }
    long long value = 0;
    if (!ReadRoundedInteger(ctx, *field, "control_percent", 0.0, 100.0, "0..100", value))
    {
        return false;
    }
    // The baseline assigns this one cloud value to both CurrentPosition and
    // TargetPosition. There is no separate target field in the cloud payload.
    ctx.state.liftPercent       = static_cast<uint8_t>(value);
    ctx.state.targetLiftPercent = static_cast<uint8_t>(value);
    return true;
}

bool ParseTilt(ParseContext & ctx, std::string_view key)
{
    const JsonValue * field = ctx.Find(key);
    if (field == nullptr)
    {
        return true;
    }
    long long raw = 0;
    if (!ReadRoundedInteger(ctx, *field, key, 0.0, 180.0, "0..180", raw))
    {
        return false;
    }
    // The DUWI payload is 0..180 and the HAP baseline applies raw - 90.
    const int16_t tilt = static_cast<int16_t>(raw - 90);
    ctx.state.tiltDegrees       = tilt;
    ctx.state.targetTiltDegrees = tilt;
    return true;
}

bool ParseAcSwitchAndMode(ParseContext & ctx)
{
    // Read both fields first so ac_switch "off" wins regardless of iteration
    // order: the cloud value has no ordering (Go maps are unordered).
    const JsonValue * switchField = ctx.Find("ac_switch");
    const JsonValue * modeField   = ctx.Find("ac_mode");

    std::optional<bool> on;
    if (switchField != nullptr)
    {
        if (!ParseSwitch(ctx, "ac_switch", on))
        {
            return false;
        }
        ctx.state.onOff = on;
    }
    if (modeField != nullptr)
    {
        if (!modeField->IsString())
        {
            return ctx.Fail(StateMapErrorCode::kWrongType, "ac_mode", "expected a JSON string");
        }
        const std::string mode = modeField->AsString();
        std::optional<HvacMode> mapped;
        if (mode == "auto")
        {
            mapped = HvacMode::kAuto;
        }
        else if (mode == "cold")
        {
            mapped = HvacMode::kCool;
        }
        else if (mode == "hot")
        {
            mapped = HvacMode::kHeat;
        }
        else if (mode == "wet")
        {
            mapped = HvacMode::kDry;
        }
        else if (mode.empty())
        {
            return ctx.Fail(StateMapErrorCode::kInvalidEnum, "ac_mode", "expected a mode name, got \"\"");
        }
        else
        {
            // The DUWI cloud AC mode vocabulary is not closed: it already
            // reports "wet" besides auto/cold/hot.  Present any other
            // non-empty mode as auto (the Go baseline switch fallback)
            // instead of failing the whole cloud snapshot.
            mapped = HvacMode::kAuto;
        }
        if (!on.has_value() || *on)
        {
            ctx.state.hvacMode = mapped;
        }
    }
    if (on.has_value() && !*on)
    {
        ctx.state.hvacMode = HvacMode::kOff;
    }
    return true;
}

bool ParseFhSwitch(ParseContext & ctx)
{
    const JsonValue * field = ctx.Find("fh_switch");
    if (field == nullptr)
    {
        return true;
    }
    if (!field->IsString())
    {
        return ctx.Fail(StateMapErrorCode::kWrongType, "fh_switch", "expected the JSON string \"on\" or \"off\"");
    }
    const std::string text = field->AsString();
    if (text == "on")
    {
        ctx.state.onOff    = true;
        ctx.state.hvacMode = HvacMode::kHeat;
        return true;
    }
    if (text == "off")
    {
        ctx.state.onOff    = false;
        ctx.state.hvacMode = HvacMode::kOff;
        return true;
    }
    return ctx.Fail(StateMapErrorCode::kInvalidEnum, "fh_switch", "expected \"on\" or \"off\", got \"" + text + "\"");
}

bool ParseVentilationMode(ParseContext & ctx)
{
    const JsonValue * field = ctx.Find("fa_work_mode");
    if (field == nullptr)
    {
        return true;
    }
    if (!field->IsString())
    {
        return ctx.Fail(StateMapErrorCode::kWrongType, "fa_work_mode", "expected a JSON string");
    }
    const std::string text = field->AsString();
    if (text == "auto")
    {
        ctx.state.ventilationMode = VentilationMode::kAuto;
        return true;
    }
    if (text == "manual")
    {
        ctx.state.ventilationMode = VentilationMode::kManual;
        return true;
    }
    if (text == "exhaust")
    {
        ctx.state.ventilationMode = VentilationMode::kExhaust;
        return true;
    }
    if (text == "indoor_loop")
    {
        ctx.state.ventilationMode = VentilationMode::kIndoorLoop;
        return true;
    }
    if (text.empty())
    {
        return ctx.Fail(StateMapErrorCode::kInvalidEnum, "fa_work_mode", "expected a work mode name, got \"\"");
    }
    // The DUWI cloud work-mode vocabulary is not closed: besides auto/manual
    // it already reports exhaust and indoor_loop on 5-003 devices.  Any other
    // non-empty mode is still a "running, not auto" mode, so present it like
    // manual (FanMode High) instead of failing the whole cloud snapshot.
    ctx.state.ventilationMode = VentilationMode::kManual;
    return true;
}

void RaiseLevel(std::optional<AirQualityLevel> & level, const std::optional<AirQualityLevel> & candidate)
{
    if (!candidate.has_value())
    {
        return;
    }
    if (!level.has_value() || static_cast<uint8_t>(*candidate) > static_cast<uint8_t>(*level))
    {
        level = candidate;
    }
}

std::optional<AirQualityLevel> AirQualityFromIaq(double iaq)
{
    return model::IaqValueToAirQualityLevel(iaq);
}

std::optional<AirQualityLevel> AirQualityFromCo2(double co2)
{
    // v2 C-07 is stated in Matter AirQuality terms: co2 <= 1000 -> Good(1),
    // > 1000 -> Poor(4). EntityState::airQuality is the HAP-scale enum, so
    // use the levels whose C-11 mapping (model::AirQualityLevelToMatter)
    // emits those Matter values: kExcellent -> 1 and kInferior -> 4.
    if (co2 <= 1000.0)
    {
        return AirQualityLevel::kExcellent;
    }
    return AirQualityLevel::kInferior;
}

std::optional<AirQualityLevel> AirQualityFromTvoc(double tvoc)
{
    // hapdevice_MultiParameterSensor.go constructor bands.
    if (tvoc < 0.6)
    {
        return AirQualityLevel::kExcellent;
    }
    if (tvoc < 2.0)
    {
        return AirQualityLevel::kFair;
    }
    if (tvoc < 5.0)
    {
        return AirQualityLevel::kInferior;
    }
    return AirQualityLevel::kPoor;
}

std::optional<AirQualityLevel> AirQualityFromPm25(double pm25)
{
    // hapdevice_MultiParameterSensor.go constructor bands.
    if (pm25 < 35.0)
    {
        return AirQualityLevel::kExcellent;
    }
    if (pm25 < 75.0)
    {
        return AirQualityLevel::kGood;
    }
    if (pm25 < 115.0)
    {
        return AirQualityLevel::kFair;
    }
    if (pm25 < 150.0)
    {
        return AirQualityLevel::kInferior;
    }
    return AirQualityLevel::kPoor;
}

/// Recomputes the derived airQuality from the raw metrics currently in
/// `state`. It leaves airQuality untouched when the payload does not carry
/// any contributing metric.
void DeriveAirQuality(model::ProfileId profile, EntityState & state)
{
    switch (profile)
    {
    case model::ProfileId::kAirQualitySensor:
        if (state.iaqValue.has_value())
        {
            const std::optional<AirQualityLevel> level = AirQualityFromIaq(*state.iaqValue);
            if (level.has_value())
            {
                state.airQuality = level;
            }
        }
        break;
    case model::ProfileId::kCarbonDioxideSensor:
        if (state.co2Ppm.has_value())
        {
            state.airQuality = AirQualityFromCo2(*state.co2Ppm);
        }
        break;
    case model::ProfileId::kMultiParameterSensor:
    {
        std::optional<AirQualityLevel> level;
        if (state.tvocUgM3.has_value())
        {
            RaiseLevel(level, AirQualityFromTvoc(*state.tvocUgM3));
        }
        if (state.pm25UgM3.has_value())
        {
            RaiseLevel(level, AirQualityFromPm25(*state.pm25UgM3));
        }
        if (state.iaqValue.has_value())
        {
            RaiseLevel(level, AirQualityFromIaq(*state.iaqValue));
        }
        if (level.has_value())
        {
            state.airQuality = level;
        }
        break;
    }
    default:
        break;
    }
}

bool ApplyProfileValue(ParseContext & ctx, model::ProfileId profile)
{
    switch (profile)
    {
    case model::ProfileId::kUnknown:
        return ctx.Fail(StateMapErrorCode::kUnknownProfile, "$profile", "profile kUnknown has no value mapping");

    case model::ProfileId::kOnOffLight:
    case model::ProfileId::kSwitch:
    case model::ProfileId::kOutlet:
        return ParseSwitch(ctx, "switch", ctx.state.onOff);

    case model::ProfileId::kDimmableLight:
        return ParseSwitch(ctx, "switch", ctx.state.onOff) && ParseBrightnessPercent(ctx, "light", ctx.state.brightnessPercent);

    case model::ProfileId::kColorTemperatureOnlyLight:
        return ParseSwitch(ctx, "switch", ctx.state.onOff) &&
            ParseColorTemperature(ctx, "color_temp", ctx.state.colorTemperatureKelvin);

    case model::ProfileId::kDimmableColorTemperatureLight:
        return ParseSwitch(ctx, "switch", ctx.state.onOff) &&
            ParseBrightnessPercent(ctx, "light", ctx.state.brightnessPercent) &&
            ParseColorTemperature(ctx, "color_temp", ctx.state.colorTemperatureKelvin);

    case model::ProfileId::kColorLight:
        return ParseSwitch(ctx, "switch", ctx.state.onOff) && ParseColor(ctx);

    case model::ProfileId::kWindowCoveringPosition:
    case model::ProfileId::kWindowOpener:
        return ParseWindowMotion(ctx) && ParseControlPercent(ctx);

    case model::ProfileId::kWindowCoveringBinary:
        // No control_percent: this profile has no position-aware lift and
        // must not pretend to know a percentage (v1 5.2 / v2 C-06 family).
        return ParseWindowMotion(ctx);

    case model::ProfileId::kWindowCoveringHorizontalTilt:
        return ParseWindowMotion(ctx) && ParseControlPercent(ctx) && ParseTilt(ctx, "angle_degree");

    case model::ProfileId::kWindowCoveringVerticalTilt:
        return ParseWindowMotion(ctx) && ParseControlPercent(ctx) && ParseTilt(ctx, "light_angle");

    case model::ProfileId::kThermostat:
        return ParseAcSwitchAndMode(ctx) && ParseTemperature(ctx, "ac_set_temp", ctx.state.targetTemperatureCentiC) &&
            ParseTemperature(ctx, "ac_real_temp", ctx.state.temperatureCentiC);

    case model::ProfileId::kHeater:
        return ParseFhSwitch(ctx) && ParseTemperature(ctx, "fh_set_temp", ctx.state.targetTemperatureCentiC) &&
            ParseTemperature(ctx, "fh_real_temp", ctx.state.temperatureCentiC);

    case model::ProfileId::kVentilation:
        return ParseSwitch(ctx, "fa_switch", ctx.state.onOff) && ParseVentilationMode(ctx) &&
            ParseTemperature(ctx, "fa_real_temp", ctx.state.temperatureCentiC) &&
            ParseHumidity(ctx, "fa_real_humidity", ctx.state.humidityBasisPoints) &&
            ParseNonNegativeDouble(ctx, "co2_value", ctx.state.co2Ppm, std::numeric_limits<double>::infinity(), ">= 0") &&
            ParseNonNegativeDouble(ctx, "pm25_value", ctx.state.pm25UgM3, std::numeric_limits<double>::infinity(), ">= 0");

    case model::ProfileId::kTemperatureSensor:
        return ParseTemperature(ctx, "temp_value", ctx.state.temperatureCentiC);

    case model::ProfileId::kHumiditySensor:
        return ParseHumidity(ctx, "humidity_value", ctx.state.humidityBasisPoints);

    case model::ProfileId::kLightSensor:
        return ParseNonNegativeDouble(ctx, "bright_value", ctx.state.illuminanceLux, 100000.0, "0..100000");

    case model::ProfileId::kCarbonDioxideSensor:
        return ParseNonNegativeDouble(ctx, "co2_value", ctx.state.co2Ppm, std::numeric_limits<double>::infinity(), ">= 0");

    case model::ProfileId::kAirQualitySensor:
        return ParseNonNegativeDouble(ctx, "iaq_value", ctx.state.iaqValue, std::numeric_limits<double>::infinity(), ">= 0");

    case model::ProfileId::kOccupancySensor:
        return ParseBoolField(ctx, "human_state", ctx.state.occupied);

    case model::ProfileId::kMotionSensor:
        return ParseBoolField(ctx, "trigger_state", ctx.state.motionDetected);

    case model::ProfileId::kMultiParameterSensor:
        return ParseTemperature(ctx, "temp_value", ctx.state.temperatureCentiC) &&
            ParseHumidity(ctx, "humidity_value", ctx.state.humidityBasisPoints) &&
            ParseNonNegativeDouble(ctx, "co2_value", ctx.state.co2Ppm, std::numeric_limits<double>::infinity(), ">= 0") &&
            ParseNonNegativeDouble(ctx, "tvoc_value", ctx.state.tvocUgM3, std::numeric_limits<double>::infinity(), ">= 0") &&
            ParseNonNegativeDouble(ctx, "pm25_value", ctx.state.pm25UgM3, std::numeric_limits<double>::infinity(), ">= 0") &&
            ParseNonNegativeDouble(ctx, "pm10_value", ctx.state.pm10UgM3, std::numeric_limits<double>::infinity(), ">= 0") &&
            ParseNonNegativeDouble(ctx, "iaq_value", ctx.state.iaqValue, std::numeric_limits<double>::infinity(), ">= 0");

    case model::ProfileId::kRemoteSwitch:
    case model::ProfileId::kRemoteLight:
    case model::ProfileId::kRemoteWindow:
        // C-05/C-06: these are virtual action endpoints. Their OnOff /
        // position state is the last accepted local action, never a cloud
        // sensor reading, so no cloud value field is mapped.
        return true;

    case model::ProfileId::kOnOffGroup:
        return ParseSwitch(ctx, "fa_switch", ctx.state.onOff);
    }

    return ctx.Fail(StateMapErrorCode::kUnknownProfile, "$profile", "unhandled ProfileId");
}

StateMapResult<EntityState> MapValue(model::ProfileId profile, const JsonValue & value)
{
    StateMapResult<EntityState> result;
    if (profile == model::ProfileId::kUnknown)
    {
        result.error.code   = StateMapErrorCode::kUnknownProfile;
        result.error.field  = "$profile";
        result.error.detail = "profile kUnknown has no value mapping";
        return result;
    }
    if (value.IsNull())
    {
        // A null value object carries no supplied field: an empty patch.
        return result;
    }
    if (!value.IsObject())
    {
        result.error.code   = StateMapErrorCode::kWrongType;
        result.error.field  = "$value";
        result.error.detail = "cloud value must be a JSON object (or null)";
        return result;
    }

    ParseContext ctx{ value, EntityState{}, StateMapError{} };
    if (!ApplyProfileValue(ctx, profile))
    {
        result.error = ctx.error;
        return result;
    }
    DeriveAirQuality(profile, ctx.state);
    result.value = std::move(ctx.state);
    return result;
}

StateMapError MakeError(StateMapErrorCode code, std::string field, std::string detail)
{
    StateMapError error;
    error.code   = code;
    error.field  = std::move(field);
    error.detail = std::move(detail);
    return error;
}

} // namespace

StateMapResult<EntityState> MapDeviceValue(model::ProfileId profile, const JsonValue & value)
{
    return MapValue(profile, value);
}

StateMapResult<EntityState> MapGroupValue(model::ProfileId profile, const JsonValue & value)
{
    return MapValue(profile, value);
}

StateMapError ApplyDeviceValue(model::ProfileId profile, const JsonValue & value, EntityState & patch)
{
    const StateMapResult<bool> merged = MergeDeviceValue(profile, value, patch);
    return merged.error;
}

StateMapError ApplyGroupValue(model::ProfileId profile, const JsonValue & value, EntityState & patch)
{
    return ApplyDeviceValue(profile, value, patch);
}

StateMapResult<bool> MergeDeviceValue(model::ProfileId profile, const JsonValue & value, EntityState & current)
{
    StateMapResult<bool> result;
    const StateMapResult<EntityState> patch = MapValue(profile, value);
    if (!patch.ok())
    {
        result.error = patch.error;
        return result;
    }

    EntityState next = current;
    model::MergeState(next, patch.value);
    DeriveAirQuality(profile, next);

    result.value = !(next == current);
    current      = std::move(next);
    return result;
}

StateMapResult<bool> MergeGroupValue(model::ProfileId profile, const JsonValue & value, EntityState & current)
{
    return MergeDeviceValue(profile, value, current);
}

StateMapResult<MappedEntity> MapDevice(const duwi::Device & device)
{
    StateMapResult<MappedEntity> result;
    const std::optional<model::ProfileId> profile = model::MapDeviceProfile(device.deviceTypeNo, device.deviceSubTypeNo);
    if (!profile.has_value())
    {
        result.error = MakeError(StateMapErrorCode::kUnknownDeviceType, "deviceTypeNo",
                                 "unsupported device type '" + device.deviceTypeNo + "' with subtype '" +
                                     device.deviceSubTypeNo + "'");
        return result;
    }
    if (device.routeNum < 0)
    {
        result.error = MakeError(StateMapErrorCode::kOutOfRange, "routeNum",
                                 "routeNum " + std::to_string(device.routeNum) + " is negative");
        return result;
    }

    const StateMapResult<EntityState> state = MapDeviceValue(*profile, device.value);
    if (!state.ok())
    {
        result.error = state.error;
        return result;
    }

    MappedEntity & mapped             = result.value;
    mapped.kind                       = model::EntityKind::kDevice;
    mapped.sourceKey.kind             = model::EntityKind::kDevice;
    mapped.sourceKey.houseNo          = device.houseNo;
    mapped.sourceKey.terminalSequence = device.terminalSequence;
    mapped.sourceKey.routeNum         = static_cast<uint32_t>(device.routeNum);
    mapped.sourceKey.objectNo         = device.deviceNo;
    mapped.name                       = device.deviceName;
    mapped.profile                    = *profile;
    mapped.state                      = state.value;
    mapped.online          = device.isOnline ? model::OnlineState::kOnline : model::OnlineState::kOffline;
    mapped.availability    = model::Availability::kFresh;
    mapped.sourceTypeNo    = device.deviceTypeNo;
    mapped.sourceSubTypeNo = device.deviceSubTypeNo;
    mapped.hostSequence    = device.hostSequence;
    return result;
}

StateMapResult<MappedEntity> MapGroup(const duwi::DeviceGroup & group)
{
    StateMapResult<MappedEntity> result;
    const std::optional<model::ProfileId> profile = model::MapGroupProfile(group.deviceGroupType);
    if (!profile.has_value())
    {
        result.error = MakeError(StateMapErrorCode::kUnknownGroupType, "deviceGroupType",
                                 "unsupported device group type '" + group.deviceGroupType + "'");
        return result;
    }

    // hapdeviceGroup.go deviceGroupIsOnline(): the group value object carries
    // the online bit (DeviceGroup itself has no isOnline field). Missing or
    // null is unknown; v2 does not copy the baseline's optimistic "otherwise
    // online" default. A non-boolean online is a shape error.
    model::OnlineState online = model::OnlineState::kUnknown;
    if (group.value.IsObject())
    {
        const JsonValue * onlineField = group.value.Find("online");
        if (onlineField != nullptr && !onlineField->IsNull())
        {
            if (!onlineField->IsBool())
            {
                result.error = MakeError(StateMapErrorCode::kWrongType, "online", "expected a JSON boolean");
                return result;
            }
            online = onlineField->AsBool() ? model::OnlineState::kOnline : model::OnlineState::kOffline;
        }
    }

    const StateMapResult<EntityState> state = MapGroupValue(*profile, group.value);
    if (!state.ok())
    {
        result.error = state.error;
        return result;
    }

    MappedEntity & mapped             = result.value;
    mapped.kind                       = model::EntityKind::kGroup;
    mapped.sourceKey.kind             = model::EntityKind::kGroup;
    mapped.sourceKey.houseNo          = group.houseNo;
    mapped.sourceKey.terminalSequence = std::string();
    mapped.sourceKey.routeNum         = 0;
    mapped.sourceKey.objectNo         = group.deviceGroupNo;
    mapped.name                       = group.deviceGroupName;
    mapped.profile                    = *profile;
    mapped.state                      = state.value;
    mapped.online                     = online;
    mapped.availability               = model::Availability::kFresh;
    mapped.sourceTypeNo               = group.deviceGroupType;
    mapped.sourceSubTypeNo            = std::string();
    mapped.syncHostSequences          = group.syncHostSequences;
    return result;
}

} // namespace dxh::host
