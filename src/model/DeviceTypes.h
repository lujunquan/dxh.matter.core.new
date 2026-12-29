/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent domain model shared by adapters and the bridge layer.
 * No connectedhomeip headers may be included here.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>

#include "model/EntityTypes.h"

namespace dxh::model {

/// Device categories that the bridge currently maps to Matter device types.
enum class DeviceKind : uint8_t
{
    kOnOffLight        = 1,
    kTemperatureSensor = 2,
    kWindowCovering    = 3,
    /// Standard device types that share the On/Off cluster template with the
    /// On/Off Light but expose a different DeviceTypeList entry.
    kSwitch            = 4, ///< 0x010F Mounted On/Off Control
    kOutlet            = 5, ///< 0x010A On/Off Plug-in Unit
    kDimmableLight     = 6, ///< 0x0101 Dimmable Light (OnOff + LevelControl)
    /// C-01: 0x0100 On/Off Light + ColorControl (CT-only extra server cluster).
    kColorTemperatureOnlyLight = 7,
    /// 0x010C Color Temperature Light (OnOff + LevelControl + ColorControl CT).
    kDimmableColorTemperatureLight = 8,
    /// C-02: 0x0101 Dimmable Light + ColorControl (HS+XY extra server cluster).
    kColorLight                = 9,
    /// 0x0202 Window Covering with Lift+Tilt (position aware) features.
    kWindowCoveringTilt = 10,
    /// 0x0301 Thermostat with HEAT + COOL + AUTO features (5-001 AC, C-03).
    kThermostat = 11,
    /// 0x0301 Thermostat with the HeatingOnly sequence (5-002 Heater).
    kHeater = 12,
    /// 0x002D Air Purifier + OnOff + FanControl (5-003 Ventilation, C-04).
    kVentilation = 13,
    /// 0x0307 Humidity Sensor (Relative Humidity Measurement).
    kHumiditySensor = 14,
    /// 0x0106 Light Sensor (Illuminance Measurement).
    kLightSensor = 15,
    /// C-07: 0x002C Air Quality Sensor + CO2 Concentration Measurement.
    kCarbonDioxideSensor = 16,
    /// 7-007: 0x002C Air Quality Sensor (AirQuality cluster).
    kAirQualitySensor = 17,
    /// 7-008: 0x0107 Occupancy Sensor (OccupancySensing).
    kOccupancySensor = 18,
    /// C-08: 0x0107 Occupancy Sensor + OccupancySensing with the PIR feature.
    kMotionSensor = 19,
    /// 7-012: 0x002C Air Quality Sensor with several measurement clusters.
    kMultiParameterSensor = 20,
    /// 4-001-010/4-002-006: Window Covering 0x0202 with the LF feature only.
    kWindowCoveringBinary = 21,
    /// C-05: 0x010F Mounted On/Off Control virtual action endpoint.
    kRemoteSwitch = 22,
    /// C-05: 0x0100 On/Off Light virtual action endpoint.
    kRemoteLight = 23,
    /// C-06: 0x0202 Window Covering LF-only virtual action endpoint.
    kRemoteWindow = 24,
    /// C-10: FA group minimal On/Off switch (0x010A On/Off Plug-in Unit).
    kOnOffGroup = 25,
};

/// Movement direction reported by a window covering. The numeric values match
/// the Matter WindowCovering OperationalStatus fields (Stall/UpOrOpen/DownOrClose).
enum class WindowCoveringMotion : uint8_t
{
    kStopped = 0,
    kOpening = 1,
    kClosing = 2,
};

/// Result type of an adapter command. Kept separate from CHIP_ERROR so that
/// adapters can be built and tested without the Matter SDK.
enum class AdapterStatus : uint8_t
{
    kOk = 0,
    kNotSupported,
    kInvalidArgument,
    kNotFound,
    kTransportError,
};

/// Kind-specific state reported by a physical device. Adapters fill exactly
/// the alternative that matches the kind of the device they discovered.

struct OnOffLightState
{
    static constexpr DeviceKind kKind = DeviceKind::kOnOffLight;
    bool onOff                        = false;
};

/// Temperature is expressed in 0.01 degrees Celsius, matching the Matter
/// TemperatureMeasurement cluster.
struct TemperatureSensorState
{
    static constexpr DeviceKind kKind = DeviceKind::kTemperatureSensor;
    int16_t measuredValue             = 0;
    int16_t minMeasuredValue          = 0;
    int16_t maxMeasuredValue          = 0;
};

/// Window Covering positions use Percent100ths: 0 is fully open and 10000
/// is fully closed, matching the Matter WindowCovering cluster.
struct WindowCoveringState
{
    static constexpr DeviceKind kKind = DeviceKind::kWindowCovering;
    uint16_t liftPercent100ths        = 0;
    uint16_t targetLiftPercent100ths  = 0;
    WindowCoveringMotion motion       = WindowCoveringMotion::kStopped;
};

/// On/Off switch (Mounted On/Off Control). Same state shape as the on/off
/// light; the distinct alternative is what selects the device type.
struct SwitchState
{
    static constexpr DeviceKind kKind = DeviceKind::kSwitch;
    bool onOff                        = false;
};

/// On/Off Plug-in Unit. Same state shape as the on/off light.
struct OutletState
{
    static constexpr DeviceKind kKind = DeviceKind::kOutlet;
    bool onOff                        = false;
};

/// Dimmable Light: OnOff + LevelControl.CurrentLevel (1..254).
/// `currentLevel == std::nullopt` means "no new level": the canonical
/// brightness was 0 %, which is expressed by OnOff=false and must not
/// overwrite the last valid level (v1 mapping table).
struct DimmableLightState
{
    static constexpr DeviceKind kKind = DeviceKind::kDimmableLight;
    bool onOff                        = false;
    std::optional<uint8_t> currentLevel;
};

/// C-01 CT-only light: OnOff + ColorControl.ColorTemperatureMireds.
struct ColorTemperatureOnlyLightState
{
    static constexpr DeviceKind kKind   = DeviceKind::kColorTemperatureOnlyLight;
    bool onOff                          = false;
    uint16_t colorTemperatureMireds     = 0;
};

/// Color Temperature Light: OnOff + LevelControl + ColorControl CT.
struct DimmableColorTemperatureLightState
{
    static constexpr DeviceKind kKind = DeviceKind::kDimmableColorTemperatureLight;
    bool onOff                        = false;
    std::optional<uint8_t> currentLevel;
    uint16_t colorTemperatureMireds   = 0;
};

/// C-02 colour light: OnOff + LevelControl + ColorControl HS and XY.
struct ColorLightState
{
    static constexpr DeviceKind kKind = DeviceKind::kColorLight;
    bool onOff                        = false;
    std::optional<uint8_t> currentLevel;
    uint8_t hue                       = 0; ///< ColorControl.CurrentHue 0..254
    uint8_t saturation                = 0; ///< ColorControl.CurrentSaturation 0..254
    uint16_t currentX                 = 0; ///< ColorControl.CurrentX 0..65279
    uint16_t currentY                 = 0; ///< ColorControl.CurrentY 0..65279
};

/// Window Covering with the Lift+Tilt feature pair. Tilt is expressed in
/// Matter TiltPercent100ths exactly like lift (0 = fully open, 10000 = fully
/// closed); the canonical degree value is converted by UnitConversions.
struct WindowCoveringTiltState
{
    static constexpr DeviceKind kKind  = DeviceKind::kWindowCoveringTilt;
    uint16_t liftPercent100ths         = 0;
    uint16_t targetLiftPercent100ths   = 0;
    uint16_t tiltPercent100ths         = 0;
    uint16_t targetTiltPercent100ths   = 0;
    WindowCoveringMotion motion        = WindowCoveringMotion::kStopped;
    /// True for the vertical-blind profile (4-004, light_angle); false for the
    /// horizontal-blind profile (4-003, angle_degree). Used only to choose the
    /// descriptive WindowCovering Type/EndProductType attributes.
    bool vertical = false;
};

/// 5-001 AC Thermostat (0x0301, features HEAT|COOL|AUTO).  Both occupied
/// setpoints carry the same single target, MinSetpointDeadBand is 0 (C-03)
/// and LocalTemperature is optional/nullable (C-09: never copied from the
/// setpoint).
struct ThermostatState
{
    static constexpr DeviceKind kKind = DeviceKind::kThermostat;
    HvacMode hvacMode                 = HvacMode::kOff;
    int16_t targetTemperatureCentiC   = 0;
    std::optional<int16_t> localTemperatureCentiC;
};

/// 5-002 Heater: Thermostat device type with ControlSequenceOfOperation =
/// HeatingOnly (HEAT feature only; SystemMode Off/Heat).
struct HeaterState
{
    static constexpr DeviceKind kKind = DeviceKind::kHeater;
    HvacMode hvacMode                 = HvacMode::kOff;
    int16_t targetTemperatureCentiC   = 0;
    std::optional<int16_t> localTemperatureCentiC;
};

/// 5-003 Ventilation: Air Purifier device type with OnOff + FanControl (C-04).
struct VentilationState
{
    static constexpr DeviceKind kKind = DeviceKind::kVentilation;
    bool onOff                        = false;
    VentilationMode ventilationMode   = VentilationMode::kManual;
};

/// 0x0307 Humidity Sensor: RelativeHumidityMeasurement.MeasuredValue
/// (hundredths of a percent RH, 0..10000).
struct HumiditySensorState
{
    static constexpr DeviceKind kKind = DeviceKind::kHumiditySensor;
    uint16_t measuredValue            = 0;
};

/// 0x0106 Light Sensor: IlluminanceMeasurement.MeasuredValue
/// (10000*log10(lux)+1; 0 means "too low").
struct LightSensorState
{
    static constexpr DeviceKind kKind = DeviceKind::kLightSensor;
    uint16_t measuredValue            = 0;
};

/// C-07 `7-006` CO2-only sensor: 0x002C Air Quality Sensor + Carbon Dioxide
/// Concentration Measurement.  AirQuality is derived from CO2 (C-07):
/// <= 1000 ppm -> Good(1), > 1000 ppm -> Poor(4).
struct CarbonDioxideSensorState
{
    static constexpr DeviceKind kKind = DeviceKind::kCarbonDioxideSensor;
    float co2Ppm                      = 0.0f;
    uint8_t airQuality                = 0; ///< Matter AirQualityEnum value (1 or 4)
};

/// 7-007 Air Quality Sensor: AirQuality cluster value mapped from the HAP
/// airQuality level by the C-11 table.
struct AirQualitySensorState
{
    static constexpr DeviceKind kKind = DeviceKind::kAirQualitySensor;
    uint8_t airQuality                = 0; ///< Matter AirQualityEnum value
};

/// 7-008 Occupancy Sensor: OccupancySensing with the PIR feature.
struct OccupancySensorState
{
    static constexpr DeviceKind kKind = DeviceKind::kOccupancySensor;
    bool occupied                     = false;
};

/// C-08 `7-009` Motion Sensor: Occupancy Sensor + OccupancySensing with the
/// PIR feature; the Occupancy bit mirrors trigger_state.
struct MotionSensorState
{
    static constexpr DeviceKind kKind = DeviceKind::kMotionSensor;
    bool motionDetected               = false;
};

/// LF-only Window Covering (WindowCoveringBinary): only the direction state is
/// known; there is no position percentage (no PositionAwareLift feature).
struct WindowCoveringBinaryState
{
    static constexpr DeviceKind kKind  = DeviceKind::kWindowCoveringBinary;
    WindowCoveringMotion motion        = WindowCoveringMotion::kStopped;
};

/// C-05 virtual action endpoints: the OnOff attribute is only the last
/// accepted action, never cloud device state.  No state is stored in the
/// record; the last action lives in the BridgedDevice mirror.
struct RemoteSwitchState
{
    static constexpr DeviceKind kKind = DeviceKind::kRemoteSwitch;
};

struct RemoteLightState
{
    static constexpr DeviceKind kKind = DeviceKind::kRemoteLight;
};

/// C-06 remote window: only Open/Close key actions, no position percentage.
struct RemoteWindowState
{
    static constexpr DeviceKind kKind = DeviceKind::kRemoteWindow;
};

/// C-10 FA group: minimal On/Off switch state (fa_switch).
struct OnOffGroupState
{
    static constexpr DeviceKind kKind = DeviceKind::kOnOffGroup;
    bool onOff                        = false;
};

/// 7-012 Multi-Parameter Sensor: Air Quality Sensor 0x002C with optional
/// TemperatureMeasurement / RelativeHumidityMeasurement / CO2 / TVOC / PM2.5
/// / PM10 / AirQuality clusters.  Every measurement field is optional (the
/// record may carry any subset); airQuality is the C-11 Matter enum value.
struct MultiParameterSensorState
{
    static constexpr DeviceKind kKind = DeviceKind::kMultiParameterSensor;
    std::optional<int16_t> temperatureMeasuredValue; ///< TemperatureMeasurement.MeasuredValue
    std::optional<uint16_t> humidityMeasuredValue;   ///< RelativeHumidityMeasurement.MeasuredValue (0.01 %RH)
    std::optional<float> co2Ppm;
    std::optional<float> tvocUgM3;
    std::optional<float> pm25UgM3;
    std::optional<float> pm10UgM3;
    uint8_t airQuality = 0; ///< Matter AirQualityEnum value (0 Unknown .. 6 ExtremelyPoor)
};

/// The variant alternative doubles as the device-kind tag, so the kind and
/// the state fields can never disagree.
using DeviceState = std::variant<OnOffLightState, TemperatureSensorState, WindowCoveringState, SwitchState, OutletState,
                                 DimmableLightState, ColorTemperatureOnlyLightState, DimmableColorTemperatureLightState,
                                 ColorLightState, WindowCoveringTiltState, ThermostatState, HeaterState, VentilationState,
                                 HumiditySensorState, LightSensorState, CarbonDioxideSensorState, AirQualitySensorState,
                                 OccupancySensorState, MotionSensorState, WindowCoveringBinaryState, RemoteSwitchState,
                                 RemoteLightState, RemoteWindowState, OnOffGroupState, MultiParameterSensorState>;

inline DeviceKind KindOf(const DeviceState & state)
{
    return std::visit([](const auto & value) { return std::decay_t<decltype(value)>::kKind; }, state);
}

/// Snapshot of one physical device as seen by an adapter.
struct DeviceDescriptor
{
    /// Stable identifier inside the adapter's ecosystem. Must survive reboots,
    /// firmware upgrades and re-pairing.
    std::string physicalId;

    /// User-facing name, used as the Bridged Device Basic Information node label.
    std::string name;

    /// Room or zone name. Reserved for the future Actions/room mapping.
    std::string location;

    /// Common to every device kind.
    bool reachable = false;

    DeviceState state;
};

inline const char * DeviceKindName(DeviceKind kind)
{
    switch (kind)
    {
    case DeviceKind::kOnOffLight:
        return "on-off-light";
    case DeviceKind::kTemperatureSensor:
        return "temperature-sensor";
    case DeviceKind::kWindowCovering:
        return "window-covering";
    case DeviceKind::kSwitch:
        return "switch";
    case DeviceKind::kOutlet:
        return "outlet";
    case DeviceKind::kDimmableLight:
        return "dimmable-light";
    case DeviceKind::kColorTemperatureOnlyLight:
        return "color-temperature-only-light";
    case DeviceKind::kDimmableColorTemperatureLight:
        return "dimmable-color-temperature-light";
    case DeviceKind::kColorLight:
        return "color-light";
    case DeviceKind::kWindowCoveringTilt:
        return "window-covering-tilt";
    case DeviceKind::kThermostat:
        return "thermostat";
    case DeviceKind::kHeater:
        return "heater";
    case DeviceKind::kVentilation:
        return "ventilation";
    case DeviceKind::kHumiditySensor:
        return "humidity-sensor";
    case DeviceKind::kLightSensor:
        return "light-sensor";
    case DeviceKind::kCarbonDioxideSensor:
        return "carbon-dioxide-sensor";
    case DeviceKind::kAirQualitySensor:
        return "air-quality-sensor";
    case DeviceKind::kOccupancySensor:
        return "occupancy-sensor";
    case DeviceKind::kMotionSensor:
        return "motion-sensor";
    case DeviceKind::kMultiParameterSensor:
        return "multi-parameter-sensor";
    case DeviceKind::kWindowCoveringBinary:
        return "window-covering-binary";
    case DeviceKind::kRemoteSwitch:
        return "remote-switch";
    case DeviceKind::kRemoteLight:
        return "remote-light";
    case DeviceKind::kRemoteWindow:
        return "remote-window";
    case DeviceKind::kOnOffGroup:
        return "on-off-group";
    }
    return "unknown";
}

} // namespace dxh::model
