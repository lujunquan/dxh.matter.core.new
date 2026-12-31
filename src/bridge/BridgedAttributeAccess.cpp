/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Derived from the Matter SDK bridge example
 * (examples/bridge-app/linux/main.cpp), Copyright (c) 2021 Project CHIP
 * Authors, licensed under Apache-2.0.
 */

#include "BridgedAttributeAccess.h"

#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/util/af-types.h>
#include <app/util/attribute-storage.h>
#include <lib/support/logging/CHIPLogging.h>

#include <cstring>
#include <limits>

#include "BridgeEndpointManager.h"
#include "BridgedDevice.h"
#include "model/UnitConversions.h"
#include "platform/Log.h"

using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;
using chip::Protocols::InteractionModel::Status;

namespace dxh::bridge {

// Cluster revisions exposed by the dynamic endpoints. Keep these aligned with
// the revisions implemented by the SDK.
constexpr uint16_t kOnOffClusterRevision                  = 4;
constexpr uint16_t kTemperatureMeasurementClusterRevision = 1;
constexpr uint32_t kTemperatureMeasurementFeatureMap      = 0;
constexpr uint16_t kWindowCoveringClusterRevision         = 8;

constexpr uint8_t kLevelControlMinLevel          = 1;
constexpr uint8_t kLevelControlMaxLevel          = 254;
constexpr uint16_t kLevelControlClusterRevision  = 7;
// LevelControl Feature::kOnOff | Feature::kLighting.
constexpr uint32_t kLevelControlFeatureMap = 0x3;
constexpr uint8_t kNullableNullValue       = 0xFF;

constexpr uint16_t kColorControlClusterRevision = 9;
// ColorControl Feature::kColorTemperature only (C-01 / 3-003).
constexpr uint32_t kColorControlCtFeatureMap    = 0x10;
constexpr uint16_t kColorControlCtCapabilities  = 0x10;
constexpr uint16_t kColorControlPhysicalMinMireds = 1;
constexpr uint16_t kColorControlPhysicalMaxMireds = 65279; // 0xFEFF
// ColorControl Feature::kHueAndSaturation | Feature::kXy (C-02).
constexpr uint32_t kColorControlHsXyFeatureMap   = 0x9;
constexpr uint16_t kColorControlHsXyCapabilities = 0x9;

constexpr uint16_t kThermostatClusterRevision = 11;
// Thermostat Feature::kHeating | kCooling | kAutoMode.
constexpr uint32_t kThermostatFeatureMap       = 0x23;
constexpr uint32_t kHeaterThermostatFeatureMap = 0x1; // Heating only sequence
constexpr uint16_t kFanControlClusterRevision  = 5;
// FanControl Feature::kAuto; FanModeSequence kOffHighAuto (C-04).
constexpr uint32_t kFanControlFeatureMap            = 0x2;
constexpr uint8_t kFanModeSequenceOffHighAuto       = 4;

OnOffWriteHandler gOnOffWriteHandler = nullptr;
BrightnessWriteHandler gBrightnessWriteHandler = nullptr;
ColorTemperatureWriteHandler gColorTemperatureWriteHandler = nullptr;
ColorWriteHandler gColorWriteHandler = nullptr;
ThermostatModeWriteHandler gThermostatModeWriteHandler = nullptr;
ThermostatTargetTemperatureWriteHandler gThermostatTargetTemperatureWriteHandler = nullptr;
VentilationWriteHandler gVentilationWriteHandler = nullptr;
WindowMotionWriteHandler gWindowMotionWriteHandler = nullptr;

Status ReadOnOffAttribute(bool on, AttributeId attributeId, uint8_t * buffer, uint16_t maxReadLength)
{
    switch (attributeId)
    {
    case OnOff::Attributes::OnOff::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = on ? 1 : 0;
        return Status::Success;
    case OnOff::Attributes::ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t revision = kOnOffClusterRevision;
        std::memcpy(buffer, &revision, sizeof(revision));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status ReadLevelControlAttribute(uint8_t currentLevel, uint8_t levelControlOptions, AttributeId attributeId, uint8_t * buffer,
                                 uint16_t maxReadLength)
{
    using namespace LevelControl::Attributes;

    switch (attributeId)
    {
    case CurrentLevel::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = currentLevel;
        return Status::Success;
    case RemainingTime::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = 0;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case MinLevel::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = kLevelControlMinLevel;
        return Status::Success;
    case MaxLevel::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = kLevelControlMaxLevel;
        return Status::Success;
    case Options::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = levelControlOptions;
        return Status::Success;
    case OnLevel::Id:
        // Nullable: null means "use the current level when switching on".
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = kNullableNullValue;
        return Status::Success;
    case StartUpCurrentLevel::Id:
        // Nullable: null means "use the value before power loss".
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = kNullableNullValue;
        return Status::Success;
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = kLevelControlFeatureMap;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kLevelControlClusterRevision;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status ReadColorControlCtAttribute(BridgedColorTemperatureLight & device, AttributeId attributeId, uint8_t * buffer,
                                   uint16_t maxReadLength)
{
    using namespace ColorControl::Attributes;

    switch (attributeId)
    {
    case ColorTemperatureMireds::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetColorTemperatureMireds();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ColorMode::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = static_cast<uint8_t>(ColorControl::ColorModeEnum::kColorTemperatureMireds);
        return Status::Success;
    case EnhancedColorMode::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = static_cast<uint8_t>(ColorControl::EnhancedColorModeEnum::kColorTemperatureMireds);
        return Status::Success;
    case Options::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetColorControlOptions();
        return Status::Success;
    case NumberOfPrimaries::Id:
        // Nullable int8u, null = "not reported" (a CT-only light has no primaries).
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = kNullableNullValue;
        return Status::Success;
    case RemainingTime::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = 0;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ColorCapabilities::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kColorControlCtCapabilities;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ColorTempPhysicalMinMireds::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kColorControlPhysicalMinMireds;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ColorTempPhysicalMaxMireds::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kColorControlPhysicalMaxMireds;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case CoupleColorTempToLevelMinMireds::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kColorControlPhysicalMinMireds;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case StartUpColorTemperatureMireds::Id: {
        // Nullable: null means "use the value before power loss".
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const std::optional<uint16_t> startUp = device.GetStartUpColorTemperatureMireds();
        const uint16_t value                 = startUp.has_value() ? *startUp : static_cast<uint16_t>(0xFFFF);
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = kColorControlCtFeatureMap;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kColorControlClusterRevision;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

/// Shared LevelControl write path for DimmableLight and Dimmable CT Light.
template <typename LightT>
Status WriteLevelControlAttributeFor(LightT & light, AttributeId attributeId, uint8_t * buffer)
{
    switch (attributeId)
    {
    case LevelControl::Attributes::CurrentLevel::Id: {
        if (*buffer == kNullableNullValue)
        {
            // Null CurrentLevel: no brightness to forward.
            return Status::Success;
        }
        const std::optional<uint8_t> percent = dxh::model::MatterLevelToBrightnessPercent(*buffer);
        VerifyOrReturnValue(percent.has_value(), Status::Failure);
        const dxh::bridge::BrightnessWriteHandler handler = dxh::bridge::gBrightnessWriteHandler;
        VerifyOrReturnValue(handler != nullptr, Status::Failure);
        return handler(static_cast<dxh::bridge::BridgedDevice &>(light), *percent);
    }
    case LevelControl::Attributes::Options::Id:
        light.SetLevelControlOptions(*buffer);
        return Status::Success;
    default:
        return Status::Failure;
    }
}

Status WriteColorControlCtAttribute(BridgedColorTemperatureLight & device, AttributeId attributeId, uint8_t * buffer)
{
    using namespace ColorControl::Attributes;

    switch (attributeId)
    {
    case ColorTemperatureMireds::Id: {
        uint16_t mireds = 0;
        std::memcpy(&mireds, buffer, sizeof(mireds));
        const std::optional<uint32_t> kelvin = dxh::model::MatterMiredToKelvin(mireds);
        VerifyOrReturnValue(kelvin.has_value(), Status::Failure);
        const dxh::bridge::ColorTemperatureWriteHandler handler = dxh::bridge::gColorTemperatureWriteHandler;
        VerifyOrReturnValue(handler != nullptr, Status::Failure);
        return handler(static_cast<dxh::bridge::BridgedDevice &>(device), *kelvin);
    }
    case Options::Id:
        device.SetColorControlOptions(*buffer);
        return Status::Success;
    case StartUpColorTemperatureMireds::Id: {
        uint16_t value = 0;
        std::memcpy(&value, buffer, sizeof(value));
        if (value == 0xFFFF)
        {
            device.SetStartUpColorTemperatureMireds(std::nullopt);
        }
        else
        {
            device.SetStartUpColorTemperatureMireds(value);
        }
        return Status::Success;
    }
    case RemainingTime::Id:
        // Written by the ember ColorControl transition state machine.
        return Status::Success;
    case ColorMode::Id:
    case EnhancedColorMode::Id:
        // Written by the ember ColorControl handleModeSwitch(); the mirror
        // reads the fixed CT mode for these endpoints.
        return Status::Success;
    default:
        return Status::Failure;
    }
}

Status ReadColorControlHsXyAttribute(BridgedColorLight & device, AttributeId attributeId, uint8_t * buffer,
                                     uint16_t maxReadLength)
{
    using namespace ColorControl::Attributes;

    switch (attributeId)
    {
    case CurrentHue::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetCurrentHue();
        return Status::Success;
    case CurrentSaturation::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetCurrentSaturation();
        return Status::Success;
    case RemainingTime::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = 0;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case CurrentX::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetCurrentX();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case CurrentY::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetCurrentY();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ColorMode::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetColorMode();
        return Status::Success;
    case EnhancedColorMode::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetColorMode();
        return Status::Success;
    case Options::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetColorControlOptions();
        return Status::Success;
    case NumberOfPrimaries::Id:
        // Nullable int8u; null means the light does not report primaries.
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = kNullableNullValue;
        return Status::Success;
    case ColorCapabilities::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kColorControlHsXyCapabilities;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = kColorControlHsXyFeatureMap;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kColorControlClusterRevision;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

/// Forward the mirror HS as a host colour request together with the current
/// brightness percentage (the host's kColorLight command requires both).
Status DispatchColorCommand(BridgedColorLight & device, const model::HsvColor & color)
{
    const std::optional<uint8_t> brightnessPercent = dxh::model::MatterLevelToBrightnessPercent(device.GetCurrentLevel());
    VerifyOrReturnValue(brightnessPercent.has_value(), Status::Failure);
    const dxh::bridge::ColorWriteHandler handler = dxh::bridge::gColorWriteHandler;
    VerifyOrReturnValue(handler != nullptr, Status::Failure);
    return handler(static_cast<dxh::bridge::BridgedDevice &>(device), color, *brightnessPercent);
}

/// Recompute the consistent XY mirror from the current HS mirror.
void SyncXyMirrorFromHueSaturation(BridgedColorLight & device)
{
    const std::optional<uint16_t> hueDegrees       = dxh::model::MatterHueToDegrees(device.GetCurrentHue());
    const std::optional<uint8_t> saturationPercent = dxh::model::MatterSaturationToPercent(device.GetCurrentSaturation());
    if (!hueDegrees.has_value() || !saturationPercent.has_value())
    {
        return;
    }
    const std::optional<dxh::model::MatterXyColor> xy =
        dxh::model::HsvColorToMatterXy(dxh::model::HsvColor{ *hueDegrees, *saturationPercent });
    if (xy.has_value())
    {
        device.SetCurrentX(xy->x);
        device.SetCurrentY(xy->y);
    }
}

Status WriteColorControlHsXyAttribute(BridgedColorLight & device, AttributeId attributeId, uint8_t * buffer)
{
    using namespace ColorControl::Attributes;

    switch (attributeId)
    {
    case CurrentHue::Id: {
        const uint8_t hue = *buffer;
        if (hue == device.GetCurrentHue())
        {
            return Status::Success;
        }
        device.SetCurrentHue(hue);
        SyncXyMirrorFromHueSaturation(device);
        const std::optional<uint16_t> hueDegrees       = dxh::model::MatterHueToDegrees(hue);
        const std::optional<uint8_t> saturationPercent = dxh::model::MatterSaturationToPercent(device.GetCurrentSaturation());
        VerifyOrReturnValue(hueDegrees.has_value() && saturationPercent.has_value(), Status::Failure);
        return DispatchColorCommand(device, dxh::model::HsvColor{ *hueDegrees, *saturationPercent });
    }
    case CurrentSaturation::Id: {
        const uint8_t saturation = *buffer;
        if (saturation == device.GetCurrentSaturation())
        {
            return Status::Success;
        }
        device.SetCurrentSaturation(saturation);
        SyncXyMirrorFromHueSaturation(device);
        const std::optional<uint16_t> hueDegrees       = dxh::model::MatterHueToDegrees(device.GetCurrentHue());
        const std::optional<uint8_t> saturationPercent = dxh::model::MatterSaturationToPercent(saturation);
        VerifyOrReturnValue(hueDegrees.has_value() && saturationPercent.has_value(), Status::Failure);
        return DispatchColorCommand(device, dxh::model::HsvColor{ *hueDegrees, *saturationPercent });
    }
    case CurrentX::Id: {
        uint16_t x = 0;
        std::memcpy(&x, buffer, sizeof(x));
        if (x == device.GetCurrentX())
        {
            return Status::Success;
        }
        device.SetCurrentX(x);
        const std::optional<dxh::model::HsvColor> hsv = dxh::model::MatterXyToHsvColor(device.GetCurrentX(), device.GetCurrentY());
        VerifyOrReturnValue(hsv.has_value(), Status::Failure);
        const std::optional<uint8_t> hueMatter   = dxh::model::HueDegreesToMatter(hsv->hueDegrees);
        const std::optional<uint8_t> saturation = dxh::model::SaturationPercentToMatter(hsv->saturationPercent);
        if (hueMatter.has_value() && saturation.has_value())
        {
            device.SetCurrentHue(*hueMatter);
            device.SetCurrentSaturation(*saturation);
        }
        return DispatchColorCommand(device, *hsv);
    }
    case CurrentY::Id: {
        uint16_t y = 0;
        std::memcpy(&y, buffer, sizeof(y));
        if (y == device.GetCurrentY())
        {
            return Status::Success;
        }
        device.SetCurrentY(y);
        const std::optional<dxh::model::HsvColor> hsv = dxh::model::MatterXyToHsvColor(device.GetCurrentX(), device.GetCurrentY());
        VerifyOrReturnValue(hsv.has_value(), Status::Failure);
        const std::optional<uint8_t> hueMatter   = dxh::model::HueDegreesToMatter(hsv->hueDegrees);
        const std::optional<uint8_t> saturation = dxh::model::SaturationPercentToMatter(hsv->saturationPercent);
        if (hueMatter.has_value() && saturation.has_value())
        {
            device.SetCurrentHue(*hueMatter);
            device.SetCurrentSaturation(*saturation);
        }
        return DispatchColorCommand(device, *hsv);
    }
    case ColorMode::Id:
    case EnhancedColorMode::Id:
        device.SetColorMode(*buffer);
        return Status::Success;
    case Options::Id:
        device.SetColorControlOptions(*buffer);
        return Status::Success;
    case RemainingTime::Id:
        return Status::Success;
    default:
        return Status::Failure;
    }
}

uint8_t ThermostatSystemModeForHvacMode(dxh::model::HvacMode mode)
{
    switch (mode)
    {
    case dxh::model::HvacMode::kOff:
        return static_cast<uint8_t>(Thermostat::SystemModeEnum::kOff);
    case dxh::model::HvacMode::kAuto:
        return static_cast<uint8_t>(Thermostat::SystemModeEnum::kAuto);
    case dxh::model::HvacMode::kCool:
        return static_cast<uint8_t>(Thermostat::SystemModeEnum::kCool);
    case dxh::model::HvacMode::kHeat:
        return static_cast<uint8_t>(Thermostat::SystemModeEnum::kHeat);
    case dxh::model::HvacMode::kDry:
        return static_cast<uint8_t>(Thermostat::SystemModeEnum::kDry);
    }
    return static_cast<uint8_t>(Thermostat::SystemModeEnum::kOff);
}

std::optional<dxh::model::HvacMode> HvacModeForThermostatSystemMode(uint8_t mode)
{
    switch (mode)
    {
    case static_cast<uint8_t>(Thermostat::SystemModeEnum::kOff):
        return dxh::model::HvacMode::kOff;
    case static_cast<uint8_t>(Thermostat::SystemModeEnum::kAuto):
        return dxh::model::HvacMode::kAuto;
    case static_cast<uint8_t>(Thermostat::SystemModeEnum::kCool):
        return dxh::model::HvacMode::kCool;
    case static_cast<uint8_t>(Thermostat::SystemModeEnum::kHeat):
        return dxh::model::HvacMode::kHeat;
    case static_cast<uint8_t>(Thermostat::SystemModeEnum::kDry):
        return dxh::model::HvacMode::kDry;
    default:
        return std::nullopt;
    }
}

Status ReadThermostatAttribute(BridgedThermostat & device, AttributeId attributeId, uint8_t * buffer,
                               uint16_t maxReadLength)
{
    using namespace Thermostat::Attributes;

    switch (attributeId)
    {
    case LocalTemperature::Id: {
        // C-09: LocalTemperature is nullable and never copied from the target.
        VerifyOrReturnValue(maxReadLength == sizeof(int16_t), Status::Failure);
        const std::optional<int16_t> local = device.GetLocalTemperatureCentiC();
        const int16_t value = local.has_value() ? *local : std::numeric_limits<int16_t>::min();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case OccupiedHeatingSetpoint::Id:
    case OccupiedCoolingSetpoint::Id: {
        // C-03: both setpoints always carry the same single target.
        VerifyOrReturnValue(maxReadLength == sizeof(int16_t), Status::Failure);
        const int16_t value = device.GetTargetTemperatureCentiC();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case MinSetpointDeadBand::Id:
        // C-03: explicitly 0 (never the 1.6.1 default 20).
        VerifyOrReturnValue(maxReadLength == sizeof(int8_t), Status::Failure);
        *buffer = 0;
        return Status::Success;
    case ControlSequenceOfOperation::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.IsHeater() ? static_cast<uint8_t>(Thermostat::ControlSequenceOfOperationEnum::kHeatingOnly)
                                    : static_cast<uint8_t>(Thermostat::ControlSequenceOfOperationEnum::kCoolingAndHeating);
        return Status::Success;
    case SystemMode::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = ThermostatSystemModeForHvacMode(device.GetHvacMode());
        return Status::Success;
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = device.IsHeater() ? kHeaterThermostatFeatureMap : kThermostatFeatureMap;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kThermostatClusterRevision;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status WriteThermostatAttribute(BridgedThermostat & device, AttributeId attributeId, uint8_t * buffer)
{
    using namespace Thermostat::Attributes;

    switch (attributeId)
    {
    case OccupiedHeatingSetpoint::Id:
    case OccupiedCoolingSetpoint::Id: {
        int16_t value = 0;
        std::memcpy(&value, buffer, sizeof(value));
        if (value < dxh::model::kMatterTemperatureMinCentiC || value > dxh::model::kMatterTemperatureMaxCentiC)
        {
            return Status::ConstraintError;
        }
        if (value == device.GetTargetTemperatureCentiC())
        {
            // Already this target (e.g. the second write of a SetpointRaiseLower
            // pair, or a no-op write): no second command.
            return Status::Success;
        }
        device.ApplyTargetTemperatureCentiC(value);
        const dxh::bridge::ThermostatTargetTemperatureWriteHandler handler = dxh::bridge::gThermostatTargetTemperatureWriteHandler;
        VerifyOrReturnValue(handler != nullptr, Status::Failure);
        return handler(static_cast<dxh::bridge::BridgedDevice &>(device), value);
    }
    case SystemMode::Id: {
        const std::optional<dxh::model::HvacMode> mode = HvacModeForThermostatSystemMode(*buffer);
        VerifyOrReturnValue(mode.has_value(), Status::ConstraintError);
        if (device.IsHeater() &&
            (*mode == dxh::model::HvacMode::kCool || *mode == dxh::model::HvacMode::kAuto ||
             *mode == dxh::model::HvacMode::kDry))
        {
            return Status::ConstraintError;
        }
        if (*mode == device.GetHvacMode())
        {
            return Status::Success;
        }
        device.ApplyHvacMode(*mode);
        const dxh::bridge::ThermostatModeWriteHandler handler = dxh::bridge::gThermostatModeWriteHandler;
        VerifyOrReturnValue(handler != nullptr, Status::Failure);
        return handler(static_cast<dxh::bridge::BridgedDevice &>(device), *mode);
    }
    case ControlSequenceOfOperation::Id: {
        const uint8_t expected = device.IsHeater()
            ? static_cast<uint8_t>(Thermostat::ControlSequenceOfOperationEnum::kHeatingOnly)
            : static_cast<uint8_t>(Thermostat::ControlSequenceOfOperationEnum::kCoolingAndHeating);
        return *buffer == expected ? Status::Success : Status::ConstraintError;
    }
    case MinSetpointDeadBand::Id:
        // C-03: the device's dead band is fixed at 0 (both setpoints are equal).
        return *buffer == 0 ? Status::Success : Status::ConstraintError;
    default:
        return Status::Failure;
    }
}

Status ReadFanControlAttribute(BridgedVentilation & device, AttributeId attributeId, uint8_t * buffer,
                               uint16_t maxReadLength)
{
    using namespace FanControl::Attributes;

    switch (attributeId)
    {
    case FanMode::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        uint8_t value = static_cast<uint8_t>(FanControl::FanModeEnum::kOff);
        if (device.IsOn())
        {
            value = device.GetVentilationMode() == dxh::model::VentilationMode::kAuto
                ? static_cast<uint8_t>(FanControl::FanModeEnum::kAuto)
                : static_cast<uint8_t>(FanControl::FanModeEnum::kHigh);
        }
        *buffer = value;
        return Status::Success;
    }
    case FanModeSequence::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = kFanModeSequenceOffHighAuto;
        return Status::Success;
    case PercentSetting::Id: {
        // Nullable percent: off -> 0, manual high -> 100, auto -> null (0xFF).
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        if (!device.IsOn())
        {
            *buffer = 0;
        }
        else if (device.GetVentilationMode() == dxh::model::VentilationMode::kAuto)
        {
            *buffer = kNullableNullValue;
        }
        else
        {
            *buffer = 100;
        }
        return Status::Success;
    }
    case PercentCurrent::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.IsOn() ? 100 : 0;
        return Status::Success;
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = kFanControlFeatureMap;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kFanControlClusterRevision;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status ReadTemperatureAttribute(BridgedTemperatureSensor & device, AttributeId attributeId, uint8_t * buffer,
                                uint16_t maxReadLength)
{
    using namespace TemperatureMeasurement::Attributes;

    switch (attributeId)
    {
    case MeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(int16_t), Status::Failure);
        const int16_t value = device.GetMeasuredValue();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case MinMeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(int16_t), Status::Failure);
        const int16_t value = device.GetMinMeasuredValue();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case MaxMeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(int16_t), Status::Failure);
        const int16_t value = device.GetMaxMeasuredValue();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = kTemperatureMeasurementFeatureMap;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kTemperatureMeasurementClusterRevision;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status ReadHumidityAttribute(BridgedHumiditySensor & device, AttributeId attributeId, uint8_t * buffer,
                             uint16_t maxReadLength)
{
    using namespace RelativeHumidityMeasurement::Attributes;

    switch (attributeId)
    {
    case MeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetMeasuredValue();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case MinMeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = BridgedHumiditySensor::kMinMeasuredValue;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case MaxMeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = BridgedHumiditySensor::kMaxMeasuredValue;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = 0; // no RelativeHumidityMeasurement features
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = 3;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status ReadLightSensorAttribute(BridgedLightSensor & device, AttributeId attributeId, uint8_t * buffer,
                                uint16_t maxReadLength)
{
    using namespace IlluminanceMeasurement::Attributes;

    switch (attributeId)
    {
    case MeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetMeasuredValue();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case MinMeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = BridgedLightSensor::kMinMeasuredValue;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case MaxMeasuredValue::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = BridgedLightSensor::kMaxMeasuredValue;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = 0; // no IlluminanceMeasurement features
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = 3;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status ReadMultiParameterAttribute(BridgedMultiParameterSensor & device, ClusterId clusterId, AttributeId attributeId,
                                   uint8_t * buffer, uint16_t maxReadLength)
{
    if (clusterId == TemperatureMeasurement::Id)
    {
        using namespace TemperatureMeasurement::Attributes;
        switch (attributeId)
        {
        case MeasuredValue::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(int16_t), Status::Failure);
            const int16_t value = device.GetTemperatureMeasuredValue().value_or(0);
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        case MinMeasuredValue::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(int16_t), Status::Failure);
            const int16_t value = model::kMatterTemperatureMinCentiC;
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        case MaxMeasuredValue::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(int16_t), Status::Failure);
            const int16_t value = model::kMatterTemperatureMaxCentiC;
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        case FeatureMap::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
            const uint32_t value = 0;
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        case ClusterRevision::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
            const uint16_t value = kTemperatureMeasurementClusterRevision;
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        default:
            return Status::Failure;
        }
    }
    if (clusterId == RelativeHumidityMeasurement::Id)
    {
        using namespace RelativeHumidityMeasurement::Attributes;
        switch (attributeId)
        {
        case MeasuredValue::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
            const uint16_t value = device.GetHumidityMeasuredValue().value_or(0);
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        case MinMeasuredValue::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
            const uint16_t value = 0;
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        case MaxMeasuredValue::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
            const uint16_t value = 10000;
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        case FeatureMap::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
            const uint32_t value = 0;
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        case ClusterRevision::Id: {
            VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
            const uint16_t value = 3;
            std::memcpy(buffer, &value, sizeof(value));
            return Status::Success;
        }
        default:
            return Status::Failure;
        }
    }
    return Status::Failure;
}

Status ReadWindowCoveringAttribute(BridgedWindowCovering & device, AttributeId attributeId, uint8_t * buffer,
                                   uint16_t maxReadLength)
{
    using namespace WindowCovering::Attributes;

    switch (attributeId)
    {
    case Type::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetType();
        return Status::Success;
    case ConfigStatus::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetConfigStatus();
        return Status::Success;
    case OperationalStatus::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetOperationalStatus();
        return Status::Success;
    case TargetPositionLiftPercent100ths::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetTargetPositionLiftPercent100ths();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case EndProductType::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetEndProductType();
        return Status::Success;
    case CurrentPositionLiftPercent100ths::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetCurrentPositionLiftPercent100ths();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case TargetPositionTiltPercent100ths::Id: {
        VerifyOrReturnValue(device.HasTilt(), Status::Failure);
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetTargetPositionTiltPercent100ths();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case CurrentPositionTiltPercent100ths::Id: {
        VerifyOrReturnValue(device.HasTilt(), Status::Failure);
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = device.GetCurrentPositionTiltPercent100ths();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case Mode::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetMode();
        return Status::Success;
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = device.GetFeatureMap();
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kWindowCoveringClusterRevision;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status ReadWindowCoveringBinaryAttribute(BridgedWindowCoveringBinary & device, AttributeId attributeId, uint8_t * buffer,
                                         uint16_t maxReadLength)
{
    using namespace WindowCovering::Attributes;

    switch (attributeId)
    {
    case Type::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = 4; // WindowCovering Type::kDrapery (same default as the position covering)
        return Status::Success;
    case ConfigStatus::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetConfigStatus();
        return Status::Success;
    case OperationalStatus::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetOperationalStatus();
        return Status::Success;
    case EndProductType::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = 16; // EndProductType::kCentralCurtain
        return Status::Success;
    case Mode::Id:
        VerifyOrReturnValue(maxReadLength == sizeof(uint8_t), Status::Failure);
        *buffer = device.GetMode();
        return Status::Success;
    case FeatureMap::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint32_t), Status::Failure);
        const uint32_t value = 0x1; // LF only: no PositionAwareLift / Tilt
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    case ClusterRevision::Id: {
        VerifyOrReturnValue(maxReadLength == sizeof(uint16_t), Status::Failure);
        const uint16_t value = kWindowCoveringClusterRevision;
        std::memcpy(buffer, &value, sizeof(value));
        return Status::Success;
    }
    default:
        return Status::Failure;
    }
}

Status WriteWindowCoveringBinaryAttribute(BridgedWindowCoveringBinary & device, AttributeId attributeId, uint8_t * buffer)
{
    if (attributeId == WindowCovering::Attributes::Mode::Id)
    {
        device.ApplyMode(*buffer);
        return Status::Success;
    }
    return Status::Failure;
}

Status WriteWindowCoveringAttribute(BridgedWindowCovering & device, AttributeId attributeId, uint8_t * buffer)
{
    using namespace WindowCovering::Attributes;

    switch (attributeId)
    {
    case TargetPositionLiftPercent100ths::Id: {
        uint16_t value = 0;
        std::memcpy(&value, buffer, sizeof(value));
        device.ApplyTargetPositionLiftPercent100ths(value);
        return Status::Success;
    }
    case CurrentPositionLiftPercent100ths::Id: {
        uint16_t value = 0;
        std::memcpy(&value, buffer, sizeof(value));
        device.ApplyCurrentPositionLiftPercent100ths(value);
        return Status::Success;
    }
    case TargetPositionTiltPercent100ths::Id: {
        VerifyOrReturnValue(device.HasTilt(), Status::Failure);
        uint16_t value = 0;
        std::memcpy(&value, buffer, sizeof(value));
        device.ApplyTargetPositionTiltPercent100ths(value);
        return Status::Success;
    }
    case CurrentPositionTiltPercent100ths::Id: {
        VerifyOrReturnValue(device.HasTilt(), Status::Failure);
        uint16_t value = 0;
        std::memcpy(&value, buffer, sizeof(value));
        device.ApplyCurrentPositionTiltPercent100ths(value);
        return Status::Success;
    }
    case ConfigStatus::Id:
        device.ApplyConfigStatus(*buffer);
        return Status::Success;
    case OperationalStatus::Id:
        device.ApplyOperationalStatus(*buffer);
        return Status::Success;
    case Type::Id:
        device.ApplyType(*buffer);
        return Status::Success;
    case EndProductType::Id:
        device.ApplyEndProductType(*buffer);
        return Status::Success;
    case Mode::Id:
        device.ApplyMode(*buffer);
        return Status::Success;
    default:
        return Status::Failure;
    }
}

void SetOnOffWriteHandler(OnOffWriteHandler handler)
{
    gOnOffWriteHandler = handler;
}

void SetBrightnessWriteHandler(BrightnessWriteHandler handler)
{
    gBrightnessWriteHandler = handler;
}

void SetColorTemperatureWriteHandler(ColorTemperatureWriteHandler handler)
{
    gColorTemperatureWriteHandler = handler;
}

void SetColorWriteHandler(ColorWriteHandler handler)
{
    gColorWriteHandler = handler;
}

void SetThermostatModeWriteHandler(ThermostatModeWriteHandler handler)
{
    gThermostatModeWriteHandler = handler;
}

void SetThermostatTargetTemperatureWriteHandler(ThermostatTargetTemperatureWriteHandler handler)
{
    gThermostatTargetTemperatureWriteHandler = handler;
}

void SetVentilationWriteHandler(VentilationWriteHandler handler)
{
    gVentilationWriteHandler = handler;
}

Protocols::InteractionModel::Status ForwardVentilationWrite(BridgedDevice & device, bool onOff,
                                                             std::optional<model::VentilationMode> ventilationMode)
{
    const VentilationWriteHandler handler = gVentilationWriteHandler;
    VerifyOrReturnValue(handler != nullptr, Status::Failure);
    return handler(device, onOff, ventilationMode);
}

void SetWindowMotionWriteHandler(WindowMotionWriteHandler handler)
{
    gWindowMotionWriteHandler = handler;
}

Protocols::InteractionModel::Status ForwardWindowMotionWrite(BridgedDevice & device, model::WindowMotion motion)
{
    const WindowMotionWriteHandler handler = gWindowMotionWriteHandler;
    VerifyOrReturnValue(handler != nullptr, Status::Failure);
    return handler(device, motion);
}

Protocols::InteractionModel::Status ForwardOnOffWrite(BridgedDevice & device, bool on)
{
    const OnOffWriteHandler handler = gOnOffWriteHandler;
    VerifyOrReturnValue(handler != nullptr, Status::Failure);
    return handler(device, on);
}

} // namespace dxh::bridge

// ---------------------------------------------------------------------------
// Ember external attribute callbacks. The SDK requires these exact symbols for
// attributes declared with MATTER_ATTRIBUTE_FLAG_EXTERNAL_STORAGE.

Protocols::InteractionModel::Status emberAfExternalAttributeReadCallback(EndpointId endpoint, ClusterId clusterId,
                                                                         const EmberAfAttributeMetadata * attributeMetadata,
                                                                         uint8_t * buffer, uint16_t maxReadLength)
{
    VerifyOrReturnValue(attributeMetadata != nullptr && buffer != nullptr, Status::Failure);

    auto * device = dxh::bridge::BridgeEndpointManager::Instance().FindByEndpoint(endpoint);
    VerifyOrReturnValue(device != nullptr, Status::Failure);

    if (clusterId == OnOff::Id)
    {
        switch (device->GetKind())
        {
        case dxh::model::DeviceKind::kOnOffLight:
        case dxh::model::DeviceKind::kSwitch:
        case dxh::model::DeviceKind::kOutlet:
        case dxh::model::DeviceKind::kOnOffGroup:
            return dxh::bridge::ReadOnOffAttribute(static_cast<dxh::bridge::BridgedOnOffDevice *>(device)->IsOn(),
                                                   attributeMetadata->attributeId, buffer, maxReadLength);
        case dxh::model::DeviceKind::kDimmableLight:
            return dxh::bridge::ReadOnOffAttribute(static_cast<dxh::bridge::BridgedDimmableLight *>(device)->IsOn(),
                                                   attributeMetadata->attributeId, buffer, maxReadLength);
        case dxh::model::DeviceKind::kColorTemperatureOnlyLight:
        case dxh::model::DeviceKind::kDimmableColorTemperatureLight:
            return dxh::bridge::ReadOnOffAttribute(
                static_cast<dxh::bridge::BridgedColorTemperatureLight *>(device)->IsOn(), attributeMetadata->attributeId,
                buffer, maxReadLength);
        case dxh::model::DeviceKind::kColorLight:
            return dxh::bridge::ReadOnOffAttribute(static_cast<dxh::bridge::BridgedColorLight *>(device)->IsOn(),
                                                   attributeMetadata->attributeId, buffer, maxReadLength);
        case dxh::model::DeviceKind::kVentilation:
            return dxh::bridge::ReadOnOffAttribute(static_cast<dxh::bridge::BridgedVentilation *>(device)->IsOn(),
                                                   attributeMetadata->attributeId, buffer, maxReadLength);
        case dxh::model::DeviceKind::kRemoteSwitch:
        case dxh::model::DeviceKind::kRemoteLight:
            return dxh::bridge::ReadOnOffAttribute(static_cast<dxh::bridge::BridgedRemoteOnOff *>(device)->IsOn(),
                                                   attributeMetadata->attributeId, buffer, maxReadLength);
        default:
            break;
        }
        return Status::Failure;
    }

    if (clusterId == LevelControl::Id && device->GetKind() == dxh::model::DeviceKind::kDimmableLight)
    {
        auto & light = *static_cast<dxh::bridge::BridgedDimmableLight *>(device);
        return dxh::bridge::ReadLevelControlAttribute(light.GetCurrentLevel(), light.GetLevelControlOptions(),
                                                      attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == LevelControl::Id && device->GetKind() == dxh::model::DeviceKind::kDimmableColorTemperatureLight)
    {
        auto & light = *static_cast<dxh::bridge::BridgedColorTemperatureLight *>(device);
        return dxh::bridge::ReadLevelControlAttribute(light.GetCurrentLevel(), light.GetLevelControlOptions(),
                                                      attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == LevelControl::Id && device->GetKind() == dxh::model::DeviceKind::kColorLight)
    {
        auto & light = *static_cast<dxh::bridge::BridgedColorLight *>(device);
        return dxh::bridge::ReadLevelControlAttribute(light.GetCurrentLevel(), light.GetLevelControlOptions(),
                                                      attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == ColorControl::Id &&
        (device->GetKind() == dxh::model::DeviceKind::kColorTemperatureOnlyLight ||
         device->GetKind() == dxh::model::DeviceKind::kDimmableColorTemperatureLight))
    {
        return dxh::bridge::ReadColorControlCtAttribute(*static_cast<dxh::bridge::BridgedColorTemperatureLight *>(device),
                                                        attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == ColorControl::Id && device->GetKind() == dxh::model::DeviceKind::kColorLight)
    {
        return dxh::bridge::ReadColorControlHsXyAttribute(*static_cast<dxh::bridge::BridgedColorLight *>(device),
                                                          attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == Thermostat::Id &&
        (device->GetKind() == dxh::model::DeviceKind::kThermostat || device->GetKind() == dxh::model::DeviceKind::kHeater))
    {
        return dxh::bridge::ReadThermostatAttribute(*static_cast<dxh::bridge::BridgedThermostat *>(device),
                                                    attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == FanControl::Id && device->GetKind() == dxh::model::DeviceKind::kVentilation)
    {
        return dxh::bridge::ReadFanControlAttribute(*static_cast<dxh::bridge::BridgedVentilation *>(device),
                                                    attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == TemperatureMeasurement::Id && device->GetKind() == dxh::model::DeviceKind::kTemperatureSensor)
    {
        return dxh::bridge::ReadTemperatureAttribute(*static_cast<dxh::bridge::BridgedTemperatureSensor *>(device),
                                                     attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (device->GetKind() == dxh::model::DeviceKind::kMultiParameterSensor &&
        (clusterId == TemperatureMeasurement::Id || clusterId == RelativeHumidityMeasurement::Id))
    {
        return dxh::bridge::ReadMultiParameterAttribute(*static_cast<dxh::bridge::BridgedMultiParameterSensor *>(device), clusterId,
                                                         attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == RelativeHumidityMeasurement::Id && device->GetKind() == dxh::model::DeviceKind::kHumiditySensor)
    {
        return dxh::bridge::ReadHumidityAttribute(*static_cast<dxh::bridge::BridgedHumiditySensor *>(device),
                                                  attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == IlluminanceMeasurement::Id && device->GetKind() == dxh::model::DeviceKind::kLightSensor)
    {
        return dxh::bridge::ReadLightSensorAttribute(*static_cast<dxh::bridge::BridgedLightSensor *>(device),
                                                     attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == WindowCovering::Id &&
        (device->GetKind() == dxh::model::DeviceKind::kWindowCovering ||
         device->GetKind() == dxh::model::DeviceKind::kWindowCoveringTilt))
    {
        return dxh::bridge::ReadWindowCoveringAttribute(*static_cast<dxh::bridge::BridgedWindowCovering *>(device),
                                                        attributeMetadata->attributeId, buffer, maxReadLength);
    }

    if (clusterId == WindowCovering::Id &&
        (device->GetKind() == dxh::model::DeviceKind::kWindowCoveringBinary ||
         device->GetKind() == dxh::model::DeviceKind::kRemoteWindow))
    {
        return dxh::bridge::ReadWindowCoveringBinaryAttribute(*static_cast<dxh::bridge::BridgedWindowCoveringBinary *>(device),
                                                              attributeMetadata->attributeId, buffer, maxReadLength);
    }

    return Status::Failure;
}

Protocols::InteractionModel::Status emberAfExternalAttributeWriteCallback(EndpointId endpoint, ClusterId clusterId,
                                                                          const EmberAfAttributeMetadata * attributeMetadata,
                                                                          uint8_t * buffer)
{
    VerifyOrReturnValue(attributeMetadata != nullptr && buffer != nullptr, Status::Failure);

    auto * device = dxh::bridge::BridgeEndpointManager::Instance().FindByEndpoint(endpoint);
    VerifyOrReturnValue(device != nullptr, Status::Failure);

    if (clusterId == WindowCovering::Id &&
        (device->GetKind() == dxh::model::DeviceKind::kWindowCovering ||
         device->GetKind() == dxh::model::DeviceKind::kWindowCoveringTilt))
    {
        return dxh::bridge::WriteWindowCoveringAttribute(*static_cast<dxh::bridge::BridgedWindowCovering *>(device),
                                                         attributeMetadata->attributeId, buffer);
    }

    if (clusterId == WindowCovering::Id &&
        (device->GetKind() == dxh::model::DeviceKind::kWindowCoveringBinary ||
         device->GetKind() == dxh::model::DeviceKind::kRemoteWindow))
    {
        return dxh::bridge::WriteWindowCoveringBinaryAttribute(*static_cast<dxh::bridge::BridgedWindowCoveringBinary *>(device),
                                                               attributeMetadata->attributeId, buffer);
    }

    if (clusterId == LevelControl::Id && device->GetKind() == dxh::model::DeviceKind::kDimmableLight)
    {
        return dxh::bridge::WriteLevelControlAttributeFor(*static_cast<dxh::bridge::BridgedDimmableLight *>(device),
                                                          attributeMetadata->attributeId, buffer);
    }

    if (clusterId == LevelControl::Id && device->GetKind() == dxh::model::DeviceKind::kDimmableColorTemperatureLight)
    {
        return dxh::bridge::WriteLevelControlAttributeFor(
            *static_cast<dxh::bridge::BridgedColorTemperatureLight *>(device), attributeMetadata->attributeId, buffer);
    }

    if (clusterId == LevelControl::Id && device->GetKind() == dxh::model::DeviceKind::kColorLight)
    {
        return dxh::bridge::WriteLevelControlAttributeFor(*static_cast<dxh::bridge::BridgedColorLight *>(device),
                                                          attributeMetadata->attributeId, buffer);
    }

    if (clusterId == ColorControl::Id &&
        (device->GetKind() == dxh::model::DeviceKind::kColorTemperatureOnlyLight ||
         device->GetKind() == dxh::model::DeviceKind::kDimmableColorTemperatureLight))
    {
        return dxh::bridge::WriteColorControlCtAttribute(*static_cast<dxh::bridge::BridgedColorTemperatureLight *>(device),
                                                         attributeMetadata->attributeId, buffer);
    }

    if (clusterId == ColorControl::Id && device->GetKind() == dxh::model::DeviceKind::kColorLight)
    {
        return dxh::bridge::WriteColorControlHsXyAttribute(*static_cast<dxh::bridge::BridgedColorLight *>(device),
                                                           attributeMetadata->attributeId, buffer);
    }

    if (clusterId == Thermostat::Id &&
        (device->GetKind() == dxh::model::DeviceKind::kThermostat || device->GetKind() == dxh::model::DeviceKind::kHeater))
    {
        return dxh::bridge::WriteThermostatAttribute(*static_cast<dxh::bridge::BridgedThermostat *>(device),
                                                     attributeMetadata->attributeId, buffer);
    }

    if (clusterId != OnOff::Id)
    {
        return Status::Failure;
    }
    if (attributeMetadata->attributeId != OnOff::Attributes::OnOff::Id)
    {
        return Status::Failure;
    }

    VerifyOrReturnValue(device->IsReachable(), Status::Failure);

    const dxh::bridge::OnOffWriteHandler handler = dxh::bridge::gOnOffWriteHandler;
    VerifyOrReturnValue(handler != nullptr, Status::Failure);

    const bool on = (*buffer != 0);
    DXH_LOG_INFO("Matter write: OnOff=%d for \"%s\"", on ? 1 : 0, device->GetName());
    return handler(*device, on);
}
