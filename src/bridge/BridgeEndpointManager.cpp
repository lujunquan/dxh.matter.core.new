/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Dynamic endpoint declarations are derived from the Matter SDK bridge
 * example (examples/bridge-app/linux/main.cpp), Copyright (c) 2021 Project
 * CHIP Authors, licensed under Apache-2.0.
 */

#include "BridgeEndpointManager.h"

#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/util/endpoint-config-api.h>
#include <data-model-providers/codegen/CodegenDataModelProvider.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/Span.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>

#include <cstring>
#include <utility>

using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;

namespace dxh::bridge {

namespace {

constexpr uint16_t kDeviceVersionDefault = 1;

// Device type ids from the Matter device library.
constexpr DeviceTypeId kDeviceTypeBridgedNode       = 0x0013;
constexpr DeviceTypeId kDeviceTypeAirPurifier       = 0x002D;
constexpr DeviceTypeId kDeviceTypeAirQualitySensor  = 0x002C;
constexpr DeviceTypeId kDeviceTypeOnOffLight        = 0x0100;
constexpr DeviceTypeId kDeviceTypeDimmableLight     = 0x0101;
constexpr DeviceTypeId kDeviceTypeLightSensor       = 0x0106;
constexpr DeviceTypeId kDeviceTypeOccupancySensor   = 0x0107;
constexpr DeviceTypeId kDeviceTypeOnOffPlugInUnit   = 0x010A;
constexpr DeviceTypeId kDeviceTypeColorTemperatureLight = 0x010C;
constexpr DeviceTypeId kDeviceTypeMountedOnOff      = 0x010F;
constexpr DeviceTypeId kDeviceTypeWindowCovering    = 0x0202;
constexpr DeviceTypeId kDeviceTypeThermostat        = 0x0301;
constexpr DeviceTypeId kDeviceTypeTemperatureSensor = 0x0302;
constexpr DeviceTypeId kDeviceTypeHumiditySensor    = 0x0307;

// Current ZCL struct encoding uses a fixed-size array of 254 bytes.
constexpr int kDescriptorAttributeArraySize = 254;

// ---------------------------------------------------------------------------
// On/Off light endpoint
//   OnOff, Descriptor, Bridged Device Basic Information (registered at runtime)

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kOnOffAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(OnOff::Attributes::OnOff::Id, BOOLEAN, 1, 0), DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kDescriptorAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::DeviceTypeList::Id, ARRAY, kDescriptorAttributeArraySize, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::ServerList::Id, ARRAY, kDescriptorAttributeArraySize, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::ClientList::Id, ARRAY, kDescriptorAttributeArraySize, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::PartsList::Id, ARRAY, kDescriptorAttributeArraySize, 0),
#if CHIP_CONFIG_USE_ENDPOINT_UNIQUE_ID
    DECLARE_DYNAMIC_ATTRIBUTE(Descriptor::Attributes::EndpointUniqueID::Id, ARRAY, 32, 0),
#endif
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

constexpr CommandId kOnOffIncomingCommands[] = {
    OnOff::Commands::Off::Id,
    OnOff::Commands::On::Id,
    OnOff::Commands::Toggle::Id,
    OnOff::Commands::OffWithEffect::Id,
    OnOff::Commands::OnWithRecallGlobalScene::Id,
    OnOff::Commands::OnWithTimedOff::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kOnOffClusters)
DECLARE_DYNAMIC_CLUSTER(OnOff::Id, kOnOffAttributes, ZAP_CLUSTER_MASK(SERVER), kOnOffIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kOnOffEndpoint, kOnOffClusters);

// ---------------------------------------------------------------------------
// Dimmable light endpoint
//   OnOff, LevelControl, Descriptor, BDBI (registered at runtime)
//
// Dimming assigns LevelControl.CurrentLevel 1..254.  It is declared nullable
// because "0 % brightness" is carried by OnOff=false and must not overwrite
// the last valid level (the bridge keeps the previous CurrentLevel then).

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kLevelControlAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(LevelControl::Attributes::CurrentLevel::Id, INT8U, 1, MATTER_ATTRIBUTE_FLAG_NULLABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(LevelControl::Attributes::RemainingTime::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(LevelControl::Attributes::MinLevel::Id, INT8U, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(LevelControl::Attributes::MaxLevel::Id, INT8U, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(LevelControl::Attributes::Options::Id, BITMAP8, 1, MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(LevelControl::Attributes::OnLevel::Id, INT8U, 1,
                             MATTER_ATTRIBUTE_FLAG_NULLABLE | MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(LevelControl::Attributes::StartUpCurrentLevel::Id, INT8U, 1,
                             MATTER_ATTRIBUTE_FLAG_NULLABLE | MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(LevelControl::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

constexpr CommandId kLevelControlIncomingCommands[] = {
    LevelControl::Commands::MoveToLevel::Id,
    LevelControl::Commands::Move::Id,
    LevelControl::Commands::Step::Id,
    LevelControl::Commands::Stop::Id,
    LevelControl::Commands::MoveToLevelWithOnOff::Id,
    LevelControl::Commands::MoveWithOnOff::Id,
    LevelControl::Commands::StepWithOnOff::Id,
    LevelControl::Commands::StopWithOnOff::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kDimmableLightClusters)
DECLARE_DYNAMIC_CLUSTER(OnOff::Id, kOnOffAttributes, ZAP_CLUSTER_MASK(SERVER), kOnOffIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(LevelControl::Id, kLevelControlAttributes, ZAP_CLUSTER_MASK(SERVER), kLevelControlIncomingCommands,
                            nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kDimmableLightEndpoint, kDimmableLightClusters);

// ---------------------------------------------------------------------------
// ColorControl (CT-only) extra server cluster for C-01 / 3-003.
//
// * C-01 (3-002, CT-only light): 0x0100 On/Off Light + this ColorControl
//   cluster only (no LevelControl; no fake brightness).
// * 3-003 (Dimmable CT light): 0x010C Color Temperature Light + LevelControl.
//
// The feature set is CT only (FeatureMap 0x10): ColorMode/EnhancedColorMode
// report ColorTemperatureMireds, ColorCapabilities is 0x10 and the HS/XY
// attributes are deliberately NOT in this endpoint template.  Physical range
// is the full Matter mired range 1..65279 because the cloud has no capability
// range fields.

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kColorControlCtAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::ColorTemperatureMireds::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::ColorMode::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::Options::Id, BITMAP8, 1, MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::NumberOfPrimaries::Id, INT8U, 1, MATTER_ATTRIBUTE_FLAG_NULLABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::RemainingTime::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::EnhancedColorMode::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::ColorCapabilities::Id, BITMAP16, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::ColorTempPhysicalMinMireds::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::ColorTempPhysicalMaxMireds::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::CoupleColorTempToLevelMinMireds::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::StartUpColorTemperatureMireds::Id, INT16U, 2,
                             MATTER_ATTRIBUTE_FLAG_NULLABLE | MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

constexpr CommandId kColorControlCtIncomingCommands[] = {
    ColorControl::Commands::MoveToColorTemperature::Id,
    ColorControl::Commands::MoveColorTemperature::Id,
    ColorControl::Commands::StepColorTemperature::Id,
    ColorControl::Commands::StopMoveStep::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kColorTemperatureOnlyClusters)
DECLARE_DYNAMIC_CLUSTER(OnOff::Id, kOnOffAttributes, ZAP_CLUSTER_MASK(SERVER), kOnOffIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(ColorControl::Id, kColorControlCtAttributes, ZAP_CLUSTER_MASK(SERVER),
                            kColorControlCtIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kColorTemperatureOnlyEndpoint, kColorTemperatureOnlyClusters);

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kDimmableColorTemperatureClusters)
DECLARE_DYNAMIC_CLUSTER(OnOff::Id, kOnOffAttributes, ZAP_CLUSTER_MASK(SERVER), kOnOffIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(LevelControl::Id, kLevelControlAttributes, ZAP_CLUSTER_MASK(SERVER), kLevelControlIncomingCommands,
                            nullptr),
    DECLARE_DYNAMIC_CLUSTER(ColorControl::Id, kColorControlCtAttributes, ZAP_CLUSTER_MASK(SERVER),
                            kColorControlCtIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kDimmableColorTemperatureEndpoint, kDimmableColorTemperatureClusters);

// ---------------------------------------------------------------------------
// C-02 colour light: 0x0101 Dimmable Light + ColorControl with HS and XY only.
// No CT attributes: FeatureMap/ColorCapabilities is 0x9 (HS | XY); no
// ColorTemperatureMireds, no CT commands.  This is deliberately NOT the
// 0x010D Extended Color Light device type (which requires XY+CT).

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kColorControlHsXyAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::CurrentHue::Id, INT8U, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::CurrentSaturation::Id, INT8U, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::RemainingTime::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::CurrentX::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::CurrentY::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::ColorMode::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::Options::Id, BITMAP8, 1, MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::NumberOfPrimaries::Id, INT8U, 1, MATTER_ATTRIBUTE_FLAG_NULLABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::EnhancedColorMode::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::ColorCapabilities::Id, BITMAP16, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(ColorControl::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

constexpr CommandId kColorControlHsXyIncomingCommands[] = {
    ColorControl::Commands::MoveToHue::Id,
    ColorControl::Commands::MoveHue::Id,
    ColorControl::Commands::StepHue::Id,
    ColorControl::Commands::MoveToSaturation::Id,
    ColorControl::Commands::MoveSaturation::Id,
    ColorControl::Commands::StepSaturation::Id,
    ColorControl::Commands::MoveToHueAndSaturation::Id,
    ColorControl::Commands::MoveToColor::Id,
    ColorControl::Commands::MoveColor::Id,
    ColorControl::Commands::StepColor::Id,
    ColorControl::Commands::StopMoveStep::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kColorLightClusters)
DECLARE_DYNAMIC_CLUSTER(OnOff::Id, kOnOffAttributes, ZAP_CLUSTER_MASK(SERVER), kOnOffIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(LevelControl::Id, kLevelControlAttributes, ZAP_CLUSTER_MASK(SERVER), kLevelControlIncomingCommands,
                            nullptr),
    DECLARE_DYNAMIC_CLUSTER(ColorControl::Id, kColorControlHsXyAttributes, ZAP_CLUSTER_MASK(SERVER),
                            kColorControlHsXyIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kColorLightEndpoint, kColorLightClusters);

// ---------------------------------------------------------------------------
// Thermostat endpoints (5-001 AC, 5-002 Heater)
//
// C-03: features HEAT|COOL|AUTO (0x23) for the AC; the two occupied
// setpoints are the same single target and MinSetpointDeadBand is 0.
// C-09: LocalTemperature is nullable and reported as null when there is no
// real measurement.  The Heater is the same Thermostat device type with the
// HeatingOnly sequence: HEAT feature only and no COOL/AUTO attributes.

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kThermostatAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::LocalTemperature::Id, INT16S, 2, MATTER_ATTRIBUTE_FLAG_NULLABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::OccupiedCoolingSetpoint::Id, INT16S, 2,
                             MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::OccupiedHeatingSetpoint::Id, INT16S, 2,
                             MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::MinSetpointDeadBand::Id, INT8S, 1, MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::ControlSequenceOfOperation::Id, ENUM8, 1,
                             MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::SystemMode::Id, ENUM8, 1, MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kHeaterThermostatAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::LocalTemperature::Id, INT16S, 2, MATTER_ATTRIBUTE_FLAG_NULLABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::OccupiedHeatingSetpoint::Id, INT16S, 2,
                             MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::ControlSequenceOfOperation::Id, ENUM8, 1,
                             MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::SystemMode::Id, ENUM8, 1, MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(Thermostat::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

constexpr CommandId kThermostatIncomingCommands[] = {
    Thermostat::Commands::SetpointRaiseLower::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kThermostatClusters)
DECLARE_DYNAMIC_CLUSTER(Thermostat::Id, kThermostatAttributes, ZAP_CLUSTER_MASK(SERVER), kThermostatIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kThermostatEndpoint, kThermostatClusters);

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kHeaterThermostatClusters)
DECLARE_DYNAMIC_CLUSTER(Thermostat::Id, kHeaterThermostatAttributes, ZAP_CLUSTER_MASK(SERVER), kThermostatIncomingCommands,
                        nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kHeaterThermostatEndpoint, kHeaterThermostatClusters);

// ---------------------------------------------------------------------------
// Ventilation (5-003): Air Purifier device type, OnOff + FanControl.
//
// C-04: the four unconditional FanControl attributes + AUT feature, with
// FanModeSequence=OffHighAuto.  FanControl is a code-driven cluster, so the
// dynamic attribute metadata here is what the SDK reads through the ember
// store before the cluster instance exists (FeatureMap/FanModeSequence), and
// what makes the attributes exist for the data model.

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kFanControlAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(FanControl::Attributes::FanMode::Id, ENUM8, 1, MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(FanControl::Attributes::FanModeSequence::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(FanControl::Attributes::PercentSetting::Id, INT8U, 1,
                             MATTER_ATTRIBUTE_FLAG_NULLABLE | MATTER_ATTRIBUTE_FLAG_WRITABLE),
    DECLARE_DYNAMIC_ATTRIBUTE(FanControl::Attributes::PercentCurrent::Id, INT8U, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(FanControl::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kVentilationClusters)
DECLARE_DYNAMIC_CLUSTER(OnOff::Id, kOnOffAttributes, ZAP_CLUSTER_MASK(SERVER), kOnOffIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(FanControl::Id, kFanControlAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kVentilationEndpoint, kVentilationClusters);

// ---------------------------------------------------------------------------
// Temperature sensor endpoint

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kTemperatureAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(TemperatureMeasurement::Attributes::MeasuredValue::Id, INT16S, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(TemperatureMeasurement::Attributes::MinMeasuredValue::Id, INT16S, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(TemperatureMeasurement::Attributes::MaxMeasuredValue::Id, INT16S, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(TemperatureMeasurement::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kTemperatureClusters)
DECLARE_DYNAMIC_CLUSTER(TemperatureMeasurement::Id, kTemperatureAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kTemperatureEndpoint, kTemperatureClusters);

// ---------------------------------------------------------------------------
// Humidity sensor endpoint (0x0307, Relative Humidity Measurement — a
// code-driven cluster just like TemperatureMeasurement).

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kHumidityAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(RelativeHumidityMeasurement::Attributes::MeasuredValue::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(RelativeHumidityMeasurement::Attributes::MinMeasuredValue::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(RelativeHumidityMeasurement::Attributes::MaxMeasuredValue::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(RelativeHumidityMeasurement::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kHumidityClusters)
DECLARE_DYNAMIC_CLUSTER(RelativeHumidityMeasurement::Id, kHumidityAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kHumidityEndpoint, kHumidityClusters);

// ---------------------------------------------------------------------------
// Light sensor endpoint (0x0106, Illuminance Measurement — code-driven).

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kLightSensorAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(IlluminanceMeasurement::Attributes::MeasuredValue::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(IlluminanceMeasurement::Attributes::MinMeasuredValue::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(IlluminanceMeasurement::Attributes::MaxMeasuredValue::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(IlluminanceMeasurement::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kLightSensorClusters)
DECLARE_DYNAMIC_CLUSTER(IlluminanceMeasurement::Id, kLightSensorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kLightSensorEndpoint, kLightSensorClusters);

// ---------------------------------------------------------------------------
// Air Quality Sensor endpoint (0x002C, 7-007) — AirQuality cluster.
// The AirQuality cluster's codegen init callback is a weak no-op in the SDK
// (the app creates an AirQuality::Instance itself), so BridgedAirQualitySensor
// registers its own instance in InitializeMatterClusters().

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kAirQualityAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(AirQuality::Attributes::AirQuality::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(AirQuality::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kAirQualityClusters)
DECLARE_DYNAMIC_CLUSTER(AirQuality::Id, kAirQualityAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kAirQualityEndpoint, kAirQualityClusters);

// ---------------------------------------------------------------------------
// C-07 CO2-only sensor: Air Quality Sensor 0x002C with AirQuality (derived
// from CO2) + Carbon Dioxide Concentration Measurement (MEA feature only,
// MeasurementMedium Air + MeasurementUnit PPM).

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kCo2ConcentrationAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(CarbonDioxideConcentrationMeasurement::Attributes::MeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(CarbonDioxideConcentrationMeasurement::Attributes::MinMeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(CarbonDioxideConcentrationMeasurement::Attributes::MaxMeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(CarbonDioxideConcentrationMeasurement::Attributes::MeasurementUnit::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(CarbonDioxideConcentrationMeasurement::Attributes::MeasurementMedium::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(CarbonDioxideConcentrationMeasurement::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kCarbonDioxideClusters)
DECLARE_DYNAMIC_CLUSTER(AirQuality::Id, kAirQualityAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(CarbonDioxideConcentrationMeasurement::Id, kCo2ConcentrationAttributes, ZAP_CLUSTER_MASK(SERVER),
                            nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kCarbonDioxideEndpoint, kCarbonDioxideClusters);

// ---------------------------------------------------------------------------
// 7-012 Multi-Parameter Sensor: one endpoint, Air Quality Sensor 0x002C with
// all measurement clusters whose state fields are present in the record:
// TemperatureMeasurement + RelativeHumidityMeasurement + AirQuality +
// CO2 / TVOC / PM2.5 / PM10 concentration measurements (MEA only).

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kTvocConcentrationAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(TotalVolatileOrganicCompoundsConcentrationMeasurement::Attributes::MeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(TotalVolatileOrganicCompoundsConcentrationMeasurement::Attributes::MinMeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(TotalVolatileOrganicCompoundsConcentrationMeasurement::Attributes::MaxMeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(TotalVolatileOrganicCompoundsConcentrationMeasurement::Attributes::MeasurementUnit::Id, ENUM8, 1,
                              0),
    DECLARE_DYNAMIC_ATTRIBUTE(TotalVolatileOrganicCompoundsConcentrationMeasurement::Attributes::MeasurementMedium::Id, ENUM8, 1,
                              0),
    DECLARE_DYNAMIC_ATTRIBUTE(TotalVolatileOrganicCompoundsConcentrationMeasurement::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kPm25ConcentrationAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(Pm25ConcentrationMeasurement::Attributes::MeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm25ConcentrationMeasurement::Attributes::MinMeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm25ConcentrationMeasurement::Attributes::MaxMeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm25ConcentrationMeasurement::Attributes::MeasurementUnit::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm25ConcentrationMeasurement::Attributes::MeasurementMedium::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm25ConcentrationMeasurement::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kPm10ConcentrationAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(Pm10ConcentrationMeasurement::Attributes::MeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm10ConcentrationMeasurement::Attributes::MinMeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm10ConcentrationMeasurement::Attributes::MaxMeasuredValue::Id, SINGLE, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm10ConcentrationMeasurement::Attributes::MeasurementUnit::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm10ConcentrationMeasurement::Attributes::MeasurementMedium::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(Pm10ConcentrationMeasurement::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kMultiParameterClusters)
DECLARE_DYNAMIC_CLUSTER(TemperatureMeasurement::Id, kTemperatureAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(RelativeHumidityMeasurement::Id, kHumidityAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(AirQuality::Id, kAirQualityAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(CarbonDioxideConcentrationMeasurement::Id, kCo2ConcentrationAttributes, ZAP_CLUSTER_MASK(SERVER),
                            nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(TotalVolatileOrganicCompoundsConcentrationMeasurement::Id, kTvocConcentrationAttributes,
                            ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Pm25ConcentrationMeasurement::Id, kPm25ConcentrationAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr,
                            nullptr),
    DECLARE_DYNAMIC_CLUSTER(Pm10ConcentrationMeasurement::Id, kPm10ConcentrationAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr,
                            nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kMultiParameterEndpoint, kMultiParameterClusters);

// ---------------------------------------------------------------------------
// Occupancy Sensor endpoint (0x0107, 7-008 occupancy / C-08 7-009 motion).
// OccupancySensing is code-driven; its codegen init callback registers
// features = OccupancyEvent only.  BridgedOccupancySensor replaces that
// instance with a PIR-configured one (C-08 requires the PIR feature so that
// OccupancySensorType / Bitmap derive to PIR / 0x01).

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kOccupancyAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(OccupancySensing::Attributes::Occupancy::Id, BITMAP8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(OccupancySensing::Attributes::OccupancySensorType::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(OccupancySensing::Attributes::OccupancySensorTypeBitmap::Id, BITMAP8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(OccupancySensing::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kOccupancyClusters)
DECLARE_DYNAMIC_CLUSTER(OccupancySensing::Id, kOccupancyAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kOccupancyEndpoint, kOccupancyClusters);

// ---------------------------------------------------------------------------
// Window covering endpoint

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kWindowCoveringAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::Type::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::ConfigStatus::Id, BITMAP8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::OperationalStatus::Id, BITMAP8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::TargetPositionLiftPercent100ths::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::EndProductType::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::CurrentPositionLiftPercent100ths::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::Mode::Id, BITMAP8, 1, ZAP_ATTRIBUTE_MASK(WRITABLE)),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::FeatureMap::Id, BITMAP32, 4, 0), DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

constexpr CommandId kWindowCoveringIncomingCommands[] = {
    WindowCovering::Commands::UpOrOpen::Id,
    WindowCovering::Commands::DownOrClose::Id,
    WindowCovering::Commands::StopMotion::Id,
    WindowCovering::Commands::GoToLiftPercentage::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kWindowCoveringClusters)
DECLARE_DYNAMIC_CLUSTER(WindowCovering::Id, kWindowCoveringAttributes, ZAP_CLUSTER_MASK(SERVER), kWindowCoveringIncomingCommands,
                        nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kWindowCoveringEndpoint, kWindowCoveringClusters);

// ---------------------------------------------------------------------------
// Window covering endpoint with Lift + Tilt (position aware) features.
// Adds the two tilt position attributes and GoToTiltPercentage to the same
// WindowCovering cluster; the feature map read by the cluster is 0x17
// (LF | TL | PA_LF | PA_TL) for this endpoint class.

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kWindowCoveringTiltAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::Type::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::ConfigStatus::Id, BITMAP8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::OperationalStatus::Id, BITMAP8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::TargetPositionLiftPercent100ths::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::EndProductType::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::CurrentPositionLiftPercent100ths::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::TargetPositionTiltPercent100ths::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::CurrentPositionTiltPercent100ths::Id, INT16U, 2, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::Mode::Id, BITMAP8, 1, ZAP_ATTRIBUTE_MASK(WRITABLE)),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::FeatureMap::Id, BITMAP32, 4, 0), DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

constexpr CommandId kWindowCoveringTiltIncomingCommands[] = {
    WindowCovering::Commands::UpOrOpen::Id,
    WindowCovering::Commands::DownOrClose::Id,
    WindowCovering::Commands::StopMotion::Id,
    WindowCovering::Commands::GoToLiftPercentage::Id,
    WindowCovering::Commands::GoToTiltPercentage::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kWindowCoveringTiltClusters)
DECLARE_DYNAMIC_CLUSTER(WindowCovering::Id, kWindowCoveringTiltAttributes, ZAP_CLUSTER_MASK(SERVER),
                        kWindowCoveringTiltIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kWindowCoveringTiltEndpoint, kWindowCoveringTiltClusters);

// ---------------------------------------------------------------------------
// LF-only WindowCovering (4-001-010/4-002-006 WindowCoveringBinary and C-06
// RemoteWindow): FeatureMap = 0x1 (Lift only, no PositionAwareLift, no
// position attributes).  The stock ember WindowCovering callbacks do not call
// the delegate for LF-only (C-06 LF-only trap), so the bridge installs its
// own per-endpoint CommandHandlerInterface for UpOrOpen/DownOrClose/StopMotion.

DECLARE_DYNAMIC_ATTRIBUTE_LIST_BEGIN(kWindowCoveringBinaryAttributes)
DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::Type::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::ConfigStatus::Id, BITMAP8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::OperationalStatus::Id, BITMAP8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::EndProductType::Id, ENUM8, 1, 0),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::Mode::Id, BITMAP8, 1, ZAP_ATTRIBUTE_MASK(WRITABLE)),
    DECLARE_DYNAMIC_ATTRIBUTE(WindowCovering::Attributes::FeatureMap::Id, BITMAP32, 4, 0),
    DECLARE_DYNAMIC_ATTRIBUTE_LIST_END();

constexpr CommandId kWindowCoveringBinaryIncomingCommands[] = {
    WindowCovering::Commands::UpOrOpen::Id,
    WindowCovering::Commands::DownOrClose::Id,
    WindowCovering::Commands::StopMotion::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kWindowCoveringBinaryClusters)
DECLARE_DYNAMIC_CLUSTER(WindowCovering::Id, kWindowCoveringBinaryAttributes, ZAP_CLUSTER_MASK(SERVER),
                        kWindowCoveringBinaryIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kWindowCoveringBinaryEndpoint, kWindowCoveringBinaryClusters);

// ---------------------------------------------------------------------------
// C-05 remote action endpoints (RemoteSwitch 0x010F / RemoteLight 0x0100).
// Same OnOff cluster template as the OnOff light, but the accepted command
// list is only On/Off/Toggle and the bridge installs its own
// CommandHandlerInterface so a repeated same-value action is never swallowed
// by the stock OnOff server short-circuit.

constexpr CommandId kRemoteOnOffIncomingCommands[] = {
    OnOff::Commands::Off::Id,
    OnOff::Commands::On::Id,
    OnOff::Commands::Toggle::Id,
    kInvalidCommandId,
};

DECLARE_DYNAMIC_CLUSTER_LIST_BEGIN(kRemoteOnOffClusters)
DECLARE_DYNAMIC_CLUSTER(OnOff::Id, kOnOffAttributes, ZAP_CLUSTER_MASK(SERVER), kRemoteOnOffIncomingCommands, nullptr),
    DECLARE_DYNAMIC_CLUSTER(Descriptor::Id, kDescriptorAttributes, ZAP_CLUSTER_MASK(SERVER), nullptr, nullptr),
    DECLARE_DYNAMIC_CLUSTER_LIST_END;

DECLARE_DYNAMIC_ENDPOINT(kRemoteOnOffEndpoint, kRemoteOnOffClusters);

// ---------------------------------------------------------------------------

const EmberAfDeviceType kOnOffDeviceTypes[] = {
    { kDeviceTypeOnOffLight, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kSwitchDeviceTypes[] = {
    { kDeviceTypeMountedOnOff, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kOutletDeviceTypes[] = {
    { kDeviceTypeOnOffPlugInUnit, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kDimmableLightDeviceTypes[] = {
    { kDeviceTypeDimmableLight, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kColorTemperatureOnlyDeviceTypes[] = {
    { kDeviceTypeOnOffLight, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kDimmableColorTemperatureDeviceTypes[] = {
    { kDeviceTypeColorTemperatureLight, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kColorLightDeviceTypes[] = {
    { kDeviceTypeDimmableLight, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kThermostatDeviceTypes[] = {
    { kDeviceTypeThermostat, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kHeaterDeviceTypes[] = {
    { kDeviceTypeThermostat, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kVentilationDeviceTypes[] = {
    { kDeviceTypeAirPurifier, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kTemperatureDeviceTypes[] = {
    { kDeviceTypeTemperatureSensor, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kHumidityDeviceTypes[] = {
    { kDeviceTypeHumiditySensor, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kLightSensorDeviceTypes[] = {
    { kDeviceTypeLightSensor, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kAirQualitySensorDeviceTypes[] = {
    { kDeviceTypeAirQualitySensor, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kOccupancySensorDeviceTypes[] = {
    { kDeviceTypeOccupancySensor, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

const EmberAfDeviceType kWindowCoveringDeviceTypes[] = {
    { kDeviceTypeWindowCovering, kDeviceVersionDefault },
    { kDeviceTypeBridgedNode, kDeviceVersionDefault },
};

} // namespace

BridgeEndpointManager & BridgeEndpointManager::Instance()
{
    static BridgeEndpointManager instance;
    return instance;
}

void BridgeEndpointManager::Initialize()
{
    const uint16_t fixedEndpointCount = emberAfFixedEndpointCount();
    VerifyOrReturn(fixedEndpointCount > 0, ChipLogError(DeviceLayer, "No fixed endpoints defined by the data model"));

    const EndpointId lastFixedEndpoint = emberAfEndpointFromIndex(static_cast<uint16_t>(fixedEndpointCount - 1));
    mFirstDynamicEndpoint              = static_cast<EndpointId>(lastFixedEndpoint + 1);

    if (mFirstDynamicEndpoint != EndpointIdAllocator::kFirstEndpointId)
    {
        ChipLogError(DeviceLayer,
                     "First dynamic endpoint %u does not match the endpointId allocation base %u: the ZAP fixed endpoint layout "
                     "and EndpointIdAllocator disagree",
                     mFirstDynamicEndpoint, EndpointIdAllocator::kFirstEndpointId);
    }

    // The last fixed endpoint is the ZAP placeholder that carries every cluster
    // used by dynamic endpoints. Disable it so that it is not exposed.
    emberAfEndpointEnableDisable(lastFixedEndpoint, false);

    ChipLogProgress(DeviceLayer,
                    "Dynamic bridged endpoints: %zu slots (placeholder endpoint %u disabled); endpointIds persist from %u to "
                    "0x%04X",
                    kMaxDevices, lastFixedEndpoint, EndpointIdAllocator::kFirstEndpointId, EndpointIdAllocator::kLastEndpointId);
}

int BridgeEndpointManager::FindFreeSlot() const
{
    for (size_t slot = 0; slot < kMaxDevices; ++slot)
    {
        if (mDevices[slot] == nullptr)
        {
            return static_cast<int>(slot);
        }
    }
    return -1;
}

void BridgeEndpointManager::ResetSlotData(size_t slot)
{
    // Zero the DataVersion storage before releasing it so no stale version can
    // be observed after the endpoint is gone.
    for (DataVersion & version : mDataVersions[slot])
    {
        version = 0;
    }
    mDataVersions[slot].clear();
    mDevices[slot]    = nullptr;
    mStableUids[slot] = {};
}

bool BridgeEndpointManager::ClearSdkEndpoint(uint16_t slot, EndpointId endpointId)
{
    // emberAfClearDynamicEndpoint() only clears an ENABLED endpoint and returns
    // 0 otherwise. A 0 return must not be mistaken for a successful clear.
    if (emberAfClearDynamicEndpoint(slot) == endpointId)
    {
        return true;
    }

    if (emberAfGetDynamicIndexFromEndpoint(endpointId) != slot)
    {
        // The failed call never wrote slot metadata (the normal validation
        // error path), or this slot no longer holds endpoints for this id.
        return true;
    }

    // With CHIP_CONFIG_USE_ENDPOINT_UNIQUE_ID enabled, a late failure inside
    // emberAfSetDynamicEndpointWithEpUniqueId (the EndpointUniqueID buffer
    // being too small) can leave the slot populated but disabled. The normal
    // clear path skips such a slot, so enable it once and run the SDK's own
    // shutdown path to remove the leftovers this AddDevice attempt created.
    ChipLogError(DeviceLayer, "Dynamic endpoint %u in slot %u is disabled but still registered; forcing cleanup", endpointId, slot);
    if (!emberAfEndpointEnableDisable(endpointId, true))
    {
        ChipLogError(DeviceLayer, "Could not enable orphaned endpoint %u (slot %u) for cleanup", endpointId, slot);
        return false;
    }
    if (emberAfClearDynamicEndpoint(slot) != endpointId)
    {
        ChipLogError(DeviceLayer, "Orphaned endpoint %u (slot %u) could not be cleared", endpointId, slot);
        return false;
    }
    return true;
}

int BridgeEndpointManager::AddDevice(BridgedDevice * device)
{
    mLastAddError = AddDeviceError::kNone;
    VerifyOrReturnValue(device != nullptr, -1);

    if (mFirstDynamicEndpoint == kInvalidEndpointId)
    {
        ChipLogError(DeviceLayer, "BridgeEndpointManager::Initialize() has not run; refusing to add \"%s\"", device->GetName());
        mLastAddError = AddDeviceError::kNotInitialized;
        return -1;
    }

    // Duplicate adds must not consume another slot or endpointId. Re-adding the
    // same object is idempotent; a different object with the same UniqueID is
    // a caller error.
    for (size_t i = 0; i < kMaxDevices; ++i)
    {
        if (mDevices[i] == nullptr)
        {
            continue;
        }
        if (mDevices[i] == device)
        {
            ChipLogProgress(DeviceLayer, "Device \"%s\" is already added at slot %zu", device->GetName(), i);
            return static_cast<int>(i);
        }
        if (std::strcmp(mDevices[i]->GetUniqueId(), device->GetUniqueId()) == 0)
        {
            ChipLogError(DeviceLayer, "Device \"%s\" repeats the UniqueId already added at slot %zu", device->GetName(), i);
            mLastAddError = AddDeviceError::kDuplicateDevice;
            return -1;
        }
    }

    // The manager's current identity is the FNV-derived 32-hex UniqueID
    // (MakeStableUniqueId). Parse exactly that value into the StableUid the
    // allocator keys on; the UniqueID algorithm and its output are unchanged.
    // HostRuntime will later supply the persisted StableUid directly.
    const auto stableUid = model::StableUidFromUniqueId(device->GetUniqueId());
    if (!stableUid.has_value())
    {
        ChipLogError(DeviceLayer, "Device \"%s\" has no valid 32-hex UniqueId; refusing to allocate an endpoint",
                     device->GetName());
        mLastAddError = AddDeviceError::kInvalidStableUid;
        return -1;
    }

    const EmberAfEndpointType * endpointType = nullptr;
    Span<const EmberAfDeviceType> deviceTypes;

    switch (device->GetKind())
    {
    case model::DeviceKind::kOnOffLight:
        endpointType = &kOnOffEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kOnOffDeviceTypes);
        break;
    case model::DeviceKind::kSwitch:
        endpointType = &kOnOffEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kSwitchDeviceTypes);
        break;
    case model::DeviceKind::kOutlet:
        endpointType = &kOnOffEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kOutletDeviceTypes);
        break;
    case model::DeviceKind::kDimmableLight:
        endpointType = &kDimmableLightEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kDimmableLightDeviceTypes);
        break;
    case model::DeviceKind::kColorTemperatureOnlyLight:
        endpointType = &kColorTemperatureOnlyEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kColorTemperatureOnlyDeviceTypes);
        break;
    case model::DeviceKind::kDimmableColorTemperatureLight:
        endpointType = &kDimmableColorTemperatureEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kDimmableColorTemperatureDeviceTypes);
        break;
    case model::DeviceKind::kColorLight:
        endpointType = &kColorLightEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kColorLightDeviceTypes);
        break;
    case model::DeviceKind::kThermostat:
        endpointType = &kThermostatEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kThermostatDeviceTypes);
        break;
    case model::DeviceKind::kHeater:
        endpointType = &kHeaterThermostatEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kHeaterDeviceTypes);
        break;
    case model::DeviceKind::kVentilation:
        endpointType = &kVentilationEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kVentilationDeviceTypes);
        break;
    case model::DeviceKind::kTemperatureSensor:
        endpointType = &kTemperatureEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kTemperatureDeviceTypes);
        break;
    case model::DeviceKind::kHumiditySensor:
        endpointType = &kHumidityEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kHumidityDeviceTypes);
        break;
    case model::DeviceKind::kLightSensor:
        endpointType = &kLightSensorEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kLightSensorDeviceTypes);
        break;
    case model::DeviceKind::kAirQualitySensor:
        endpointType = &kAirQualityEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kAirQualitySensorDeviceTypes);
        break;
    case model::DeviceKind::kCarbonDioxideSensor:
        endpointType = &kCarbonDioxideEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kAirQualitySensorDeviceTypes);
        break;
    case model::DeviceKind::kMultiParameterSensor:
        endpointType = &kMultiParameterEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kAirQualitySensorDeviceTypes);
        break;
    case model::DeviceKind::kOccupancySensor:
    case model::DeviceKind::kMotionSensor:
        endpointType = &kOccupancyEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kOccupancySensorDeviceTypes);
        break;
    case model::DeviceKind::kWindowCovering:
        endpointType = &kWindowCoveringEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kWindowCoveringDeviceTypes);
        break;
    case model::DeviceKind::kWindowCoveringTilt:
        endpointType = &kWindowCoveringTiltEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kWindowCoveringDeviceTypes);
        break;
    case model::DeviceKind::kWindowCoveringBinary:
    case model::DeviceKind::kRemoteWindow:
        endpointType = &kWindowCoveringBinaryEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kWindowCoveringDeviceTypes);
        break;
    case model::DeviceKind::kRemoteSwitch:
        endpointType = &kRemoteOnOffEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kSwitchDeviceTypes);
        break;
    case model::DeviceKind::kRemoteLight:
        endpointType = &kRemoteOnOffEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kOnOffDeviceTypes);
        break;
    case model::DeviceKind::kOnOffGroup:
        endpointType = &kOnOffEndpoint;
        deviceTypes  = Span<const EmberAfDeviceType>(kOutletDeviceTypes);
        break;
    default:
        // Remaining kinds have no endpoint template in this first wave.
        break;
    }

    if (endpointType == nullptr)
    {
        ChipLogError(DeviceLayer, "Unsupported device kind %u for \"%s\"", static_cast<unsigned>(device->GetKind()),
                     device->GetName());
        mLastAddError = AddDeviceError::kEndpointCreateFailed;
        return -1;
    }

    // Derived from the endpoint template at runtime (not a hard-coded cluster
    // cap): the DataVersion span below must cover every server cluster.
    const uint8_t serverClusterCount = emberAfClusterCountForEndpointType(endpointType, /* server = */ true);
    if (serverClusterCount == 0)
    {
        ChipLogError(DeviceLayer, "Endpoint template for \"%s\" has no server clusters", device->GetName());
        mLastAddError = AddDeviceError::kEndpointCreateFailed;
        return -1;
    }

    const int slotIndex = FindFreeSlot();
    if (slotIndex < 0)
    {
        ChipLogError(DeviceLayer, "Endpoint capacity exhausted: all %zu dynamic slots are in use", kMaxDevices);
        mLastAddError = AddDeviceError::kNoFreeSlot;
        return -1;
    }
    const size_t slot = static_cast<size_t>(slotIndex);

    const EndpointIdAllocator::AcquireResult acquired = mEndpointIdAllocator.Acquire(*stableUid);
    if (acquired.error != EndpointIdAllocator::Error::kNone)
    {
        if (acquired.error == EndpointIdAllocator::Error::kInvalidUid)
        {
            ChipLogError(DeviceLayer, "Device \"%s\" has the all-zero StableUid; refusing to allocate an endpoint",
                         device->GetName());
            mLastAddError = AddDeviceError::kInvalidStableUid;
            return -1;
        }

        ChipLogError(DeviceLayer, "No endpointId for \"%s\": %s", device->GetName(),
                     acquired.error == EndpointIdAllocator::Error::kIdSpaceExhausted ? "the 16-bit endpointId space is exhausted"
                                                                                     : "all 255 endpointIds are active");
        mLastAddError = acquired.error == EndpointIdAllocator::Error::kIdSpaceExhausted
                            ? AddDeviceError::kEndpointIdSpaceExhausted
                            : AddDeviceError::kCapacityExhausted;
        return -1;
    }
    const EndpointId endpointId = static_cast<EndpointId>(acquired.endpointId);

    // The SDK stores the pointer returned by data() for the lifetime of the
    // endpoint (emberAfSetDynamicEndpoint does not copy it). Size the vector
    // from the template, keep it unmodified while the endpoint exists, and
    // zero it before the SDK initialises its DataVersions.
    std::vector<DataVersion> & dataVersions = mDataVersions[slot];
    dataVersions.assign(serverClusterCount, 0);
    const Span<DataVersion> dataVersionSpan(dataVersions.data(), dataVersions.size());

    device->SetEndpointId(endpointId);
    device->SetParentEndpointId(kAggregatorEndpointId);

    // Publish the device before the SDK creates the endpoint: the code-driven
    // cluster init callbacks triggered by emberAfSetDynamicEndpoint read
    // dynamic attributes through emberAfReadAttribute -> our external
    // attribute callback -> BridgeEndpointManager::FindByEndpoint().  For
    // example FanControl::LoadFeatureMap() and FanModeSequence::GetDefault()
    // must see this device during registration (C-04 needs FanModeSequence
    // OffHighAuto and the AUT feature map).  Failures reset the slot below.
    mDevices[slot]    = device;
    mStableUids[slot] = *stableUid;

#if CHIP_CONFIG_USE_ENDPOINT_UNIQUE_ID
    const CHIP_ERROR endpointErr = emberAfSetDynamicEndpointWithEpUniqueId(
        static_cast<uint16_t>(slot), endpointId, endpointType, dataVersionSpan, deviceTypes,
        CharSpan::fromCharString(device->GetUniqueId()), kAggregatorEndpointId);
#else
    const CHIP_ERROR endpointErr = emberAfSetDynamicEndpoint(static_cast<uint16_t>(slot), endpointId, endpointType,
                                                              dataVersionSpan, deviceTypes, kAggregatorEndpointId);
#endif

    if (endpointErr != CHIP_NO_ERROR)
    {
        ChipLogError(DeviceLayer, "Failed to create dynamic endpoint %u (slot %zu) for \"%s\": %" CHIP_ERROR_FORMAT,
                     endpointId, slot, device->GetName(), endpointErr.Format());
        if (!ClearSdkEndpoint(static_cast<uint16_t>(slot), endpointId))
        {
            ChipLogError(DeviceLayer,
                         "SDK still reports endpoint %u in slot %zu after the failed add; manager state is rolled back",
                         endpointId, slot);
        }
        ResetSlotData(slot);
        device->SetEndpointId(kInvalidEndpointId);
        device->SetParentEndpointId(kInvalidEndpointId);
        // Roll the allocator's active flag back but keep the endpointId as a
        // tombstone for this StableUid: a failed attempt never hands its id to
        // a different uid, and retrying the same uid gets the same id again.
        (void) mEndpointIdAllocator.Release(*stableUid);
        mLastAddError = endpointErr == CHIP_ERROR_ENDPOINT_EXISTS ? AddDeviceError::kEndpointIdConflict
                                                                    : AddDeviceError::kEndpointCreateFailed;
        return -1;
    }

    // The Bridged Device Basic Information cluster is a code-driven cluster
    // registered on the same endpoint after the endpoint exists.
    const CHIP_ERROR registrationErr = CodegenDataModelProvider::Instance().Registry().Register(
        device->CreateBridgedDeviceInfo(endpointId,
                                        {
                                            .reachable = device->GetInitialReachable(),
                                            .nodeLabel = device->GetName(),
                                        },
                                        {
                                            .uniqueId = device->GetUniqueId(),
                                        }));

    if (registrationErr != CHIP_NO_ERROR)
    {
        ChipLogError(DeviceLayer,
                     "Failed to register Bridged Device Basic Information for \"%s\" at endpoint %u: %" CHIP_ERROR_FORMAT,
                     device->GetName(), endpointId, registrationErr.Format());
        // The cluster object is constructed even when Register() fails; this
        // destroys it (and unregisters it if it did get linked).
        (void) device->Unregister();
        if (!ClearSdkEndpoint(static_cast<uint16_t>(slot), endpointId))
        {
            ChipLogError(DeviceLayer,
                         "SDK still reports endpoint %u in slot %zu after the BDBI failure; manager state is rolled back",
                         endpointId, slot);
        }
        ResetSlotData(slot);
        device->SetEndpointId(kInvalidEndpointId);
        device->SetParentEndpointId(kInvalidEndpointId);
        (void) mEndpointIdAllocator.Release(*stableUid);
        mLastAddError = AddDeviceError::kBridgedDeviceInfoRegistrationFailed;
        return -1;
    }

    device->InitializeMatterClusters();
    RecordPublication(*stableUid, endpointId, true);

    ChipLogProgress(DeviceLayer, "Added %s device \"%s\" at endpoint %u (slot %zu)", model::DeviceKindName(device->GetKind()),
                    device->GetName(), endpointId, slot);
    return slotIndex;
}

int BridgeEndpointManager::RemoveDevice(BridgedDevice * device)
{
    VerifyOrReturnValue(device != nullptr, -1);

    for (size_t slot = 0; slot < kMaxDevices; ++slot)
    {
        if (mDevices[slot] != device)
        {
            continue;
        }

        const EndpointId endpointId      = device->GetEndpointId();
        const model::StableUid stableUid = mStableUids[slot];

        device->ShutdownMatterClusters();
        LogErrorOnFailure(device->Unregister());

        if (!ClearSdkEndpoint(static_cast<uint16_t>(slot), endpointId))
        {
            // Keep the slot bookkeeping so a later retry can finish the
            // removal; do not release the allocator id or emit a tombstone.
            ChipLogError(DeviceLayer, "Failed to clear dynamic endpoint %u (slot %zu) for \"%s\"; keeping the slot for retry",
                         endpointId, slot, device->GetName());
            return -1;
        }

        ResetSlotData(slot);
        device->SetEndpointId(kInvalidEndpointId);
        device->SetParentEndpointId(kInvalidEndpointId);

        if (!mEndpointIdAllocator.Release(stableUid))
        {
            ChipLogError(DeviceLayer, "EndpointIdAllocator had no active record for \"%s\" (endpoint %u)", device->GetName(),
                         endpointId);
        }
        RecordPublication(stableUid, endpointId, false);

        ChipLogProgress(DeviceLayer, "Removed device \"%s\" from endpoint %u (slot %zu)", device->GetName(), endpointId, slot);
        return static_cast<int>(slot);
    }

    return -1;
}

EndpointIdAllocator::RestoreResult BridgeEndpointManager::RestoreEndpointPublication(const model::StableUid & stableUid,
                                                                                    uint16_t endpointId, bool active)
{
    for (size_t slot = 0; slot < kMaxDevices; ++slot)
    {
        if (mDevices[slot] != nullptr && mStableUids[slot] == stableUid)
        {
            return EndpointIdAllocator::RestoreResult::kDuplicateUid;
        }
    }
    // Restore() validates every precondition before mutating, so a rejected
    // row leaves the allocator exactly as it was.
    return mEndpointIdAllocator.Restore(stableUid, endpointId, active);
}

const char * BridgeEndpointManager::AddDeviceErrorName(AddDeviceError error)
{
    switch (error)
    {
    case AddDeviceError::kNone:
        return "none";
    case AddDeviceError::kNotInitialized:
        return "not_initialized";
    case AddDeviceError::kInvalidStableUid:
        return "invalid_stable_uid";
    case AddDeviceError::kDuplicateDevice:
        return "duplicate_device";
    case AddDeviceError::kNoFreeSlot:
        return "capacity_exhausted";
    case AddDeviceError::kCapacityExhausted:
        return "capacity_exhausted";
    case AddDeviceError::kEndpointIdSpaceExhausted:
        return "endpoint_id_space_exhausted";
    case AddDeviceError::kEndpointIdConflict:
        return "endpoint_id_conflict";
    case AddDeviceError::kEndpointCreateFailed:
        return "endpoint_create_failed";
    case AddDeviceError::kBridgedDeviceInfoRegistrationFailed:
        return "bdbi_registration_failed";
    }
    return "unknown";
}

void BridgeEndpointManager::SetEndpointPublicationCallback(std::function<void(const EndpointPublicationChange &)> callback)
{
    mPublicationJournal.SetCallback(std::move(callback));
}

std::vector<EndpointPublicationChange> BridgeEndpointManager::TakePendingEndpointPublicationChanges()
{
    return mPublicationJournal.TakePending();
}

void BridgeEndpointManager::RecordPublication(const model::StableUid & stableUid, uint16_t endpointId, bool active)
{
    if (active)
    {
        mPublicationJournal.RecordActivated(stableUid, endpointId);
    }
    else
    {
        mPublicationJournal.RecordRetired(stableUid, endpointId);
    }
}

BridgedDevice * BridgeEndpointManager::FindByEndpoint(EndpointId endpoint) const
{
    const uint16_t index = emberAfGetDynamicIndexFromEndpoint(endpoint);
    if (index >= kMaxDevices)
    {
        return nullptr;
    }
    return mDevices[index];
}

BridgedDevice * BridgeEndpointManager::FindByPhysicalId(const std::string & physicalId) const
{
    for (const auto * device : mDevices)
    {
        if (device != nullptr && device->GetPhysicalId() == physicalId)
        {
            return const_cast<BridgedDevice *>(device);
        }
    }
    return nullptr;
}

} // namespace dxh::bridge
