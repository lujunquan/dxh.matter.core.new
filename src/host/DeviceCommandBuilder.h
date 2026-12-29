/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent DUWI cloud control-command builder (C++17).
 *
 * This header turns one canonical device/group control request into the
 * `commands` array elements of the DUWI cloud API:
 *
 *    POST /device/batchCommandOperate       {houseNo, deviceNo, commands}
 *    POST /deviceGroup/batchCommandOperate  {houseNo, deviceGroupNo, commands}
 *
 * The returned vector is passed verbatim to
 * duwi::CloudApi::DeviceBatchCommandOperate /
 * CloudApi::DeviceGroupBatchCommandOperate.  Nothing in this file performs
 * I/O, reads the clock or any global state, touches SQLite/Matter/HostRuntime,
 * or chooses a transport: the caller picks the target (device vs group) and,
 * for remote-key commands only, the encoding that matches the path it has
 * chosen via CommandBuildOptions.  There is NO same-value short-circuit: a
 * builder call is a pure function and every call builds the same commands for
 * the same request (in particular a remote key can be sent again and again).
 *
 * Evidence (the authoritative Go baseline, dxh.homekit.core):
 *   src/internal/core/internal/hapdevice_{Light,Switch,Outlet,DimmingLight,
 *     ColoredTemperatureLight,DimmerColoredTemperatureLight,ColoredLight,
 *     WindowCurtain,WindowCurtain_Horizontal,WindowCurtain_Vertical,Window,
 *     WindowNoPercent,Thermostat,Heater,VentilationSystem,RemoteSwitch,
 *     RemoteLight,RemoteWindow}.go and the matching *Group.go files, every
 *     OnValueRemoteUpdate / OnSetRemoteValue handler;
 *   hapdeviceGroup.go `deviceGroupTypeCommandKeys` (field order below);
 *   src/internal/smarthome/apiservice/base.go CommandsOperate /
 *     CommandDeviceGroupOperate (Commands []map[string]interface{}).
 * Go builds each command as map[string]interface{}; encoding/json sorts map
 * keys, so each element is exactly {"code": <string>, "value": ...} and the
 * color object is {"h":..,"s":..,"v":..}.  JsonValue preserves insertion
 * order and both orders are produced here.
 *
 * Canonical request
 * =================
 * The request is the controllable subset of model::EntityState, in the same
 * canonical units (EntityTypes.h).  Every member is optional; an absent member
 * means "not requested" and is never replaced by 0, false or a snapshot.
 * Unlike the Go HAP handlers, the builder never reads the current HAP value to
 * fill a missing field (no `a.Lightbulb.Hue.Value()` fallback) and never
 * drops/debounces requests.
 *
 *   field                      unit / range             cloud code(s)
 *   -------------------------  -----------------------  ------------------------
 *   onOff                      bool                     switch | ac_switch |
 *                                                       fh_switch | fa_switch |
 *                                                       remote key (C-05/C-06)
 *   brightnessPercent          percent 0..100           light (dimmable) or
 *                                                       color.v (kColorLight)
 *   colorTemperatureKelvin     Kelvin (NOT mired)       color_temp
 *   color (HsvColor)           h 0..360, s 0..100      color.h, color.s
 *   windowMotion               WindowMotion            control open/close/stop
 *   liftPercent                percent 0..100           control_percent
 *                              (0 closed, 100 open)
 *   tiltDegrees                degrees -90..90         angle_degree (horizontal)
 *                                                       light_angle (vertical)
 *                                                       => raw 0..180 (+90)
 *   hvacMode                   model::HvacMode          ac_switch+ac_mode
 *                                                       (thermostat) or
 *                                                       fh_switch (heater)
 *   targetTemperatureCentiC    0.01 degC (canonical)    ac_set_temp | fh_set_temp
 *                              -> degC JSON number
 *   ventilationMode            model::VentilationMode   fa_work_mode
 *
 * Output order ("Go order") is the order of `deviceGroupTypeCommandKeys`
 * (hapdeviceGroup.go) and of the Go handlers; it is fixed and independent of
 * which request members are set:
 *
 *   lights                    switch, light, color_temp
 *                             colour light: switch, color
 *   window coverings          control, control_percent,
 *                             angle_degree | light_angle
 *   thermostat                ac_switch, ac_mode, ac_set_temp
 *   heater                    fh_switch, fh_set_temp
 *   ventilation               fa_switch, fa_work_mode
 *   FA group (kOnOffGroup)    fa_switch
 *   remotes                   one remote-key command
 *
 * Colour light (C-02): 3-004..3-006 and the RGB/RGBW/RGBCW groups only have
 * Hue/Saturation/Brightness, never colour temperature.  A kColorLight request
 * must give `color` (hue/saturation) AND `brightnessPercent` together; the
 * builder then emits {"code":"color","value":{"h":h,"s":s,"v":brightness}}.
 * Brightness is NOT sent as `light` for this profile and `color_temp` is not
 * a supported action.
 *
 * Colour-temperature-only light (C-01): 3-002 and the "Color" group only have
 * On/Off + colour temperature.  Only switch and color_temp can be built; a
 * brightness request is an unsupported action (there is no LevelControl and
 * no brightness may be faked).
 *
 * Window coverings: `windowMotion` is the explicit direction command
 * (kOpening -> control "open", kClosing -> "close", kStopped -> "stop") and
 * `liftPercent` is the absolute position (`control_percent`).  Tilt goes to
 * angle_degree for the horizontal-tilt profile (4-003 / Blind) and light_angle
 * for the vertical-tilt profile (4-004 / VerticalBlind); the canonical
 * -90..90 value is written as the raw 0..180 value (raw = tilt + 90), exactly
 * the inverse of the Go handler's `v + 90`.  kWindowCoveringBinary (the two
 * "no percent" subtypes 4-001-010 / 4-002-006) accepts only windowMotion: no
 * control_percent/lift and no tilt.  kWindowOpener is 4-005: control_percent
 * plus control.  (The Go HAP path for a position covering only ever sends
 * control_percent; the cloud's `control` field including "stop" is supported
 * here because Matter StopMotion must have a command and the cloud value
 * mapper already accepts open/close/stop.  See the report for this extension.)
 *
 * Thermostat (5-001 / AC): hvacMode is a complete mode selection, mirroring
 * the Go TargetHeatingCoolingState handler and C-03:
 *   kOff -> ac_switch "off" only
 *   kHeat -> ac_switch "on", ac_mode "hot"
 *   kCool -> ac_switch "on", ac_mode "cold"
 *   kAuto -> ac_switch "on", ac_mode "auto"
 * `onOff` is the plain switch request (ac_switch on/off).  When both onOff and
 * hvacMode are supplied they must agree (onOff == (hvacMode != kOff));
 * otherwise kInvalidValue.  targetTemperatureCentiC is one setpoint and
 * becomes a single ac_set_temp number in degC (C-03: no second setpoint, one
 * command only).
 *
 * Heater (5-002 / FH): the Go write path only has fh_switch on/off.  `onOff`
 * is that switch; `hvacMode` is also accepted, with kHeat == on and kOff ==
 * off only (kCool/kAuto are invalid for a heater); both must agree when
 * present.  targetTemperatureCentiC becomes fh_set_temp in degC.
 *
 * Ventilation (5-003): C-04.  The Go baseline has exactly two cloud codes,
 * fa_switch and fa_work_mode, and no fan-speed code.  onOff -> fa_switch
 * on/off; ventilationMode maps by NAME, per C-04: kManual -> fa_work_mode
 * "manual" (displayed as FanMode High / PercentSetting 100), kAuto ->
 * fa_work_mode "auto".  There are no low/medium speeds; fan percent is only
 * the 0/100 on/off semantics (see MakeVentilationFanRequest).  NOTE: the Go
 * OnSetRemoteValue callback for TargetAirPurifierState maps its numeric
 * argument 0->"auto" and 1->"manual", while its read path (and the HAP Go
 * library: Manual=0, Auto=1) is the opposite; this builder follows the C-04
 * semantic names, not that inverted numeric write mapping.
 *
 * FA group (kOnOffGroup): C-10.  Only onOff -> fa_switch.  fa_work_mode and
 * sensors are not present on that group.
 *
 * Remote keys (C-05/C-06): these are action triggers, NOT load state.
 *   kRemoteSwitch / kRemoteLight: onOff true -> custom_key1, false ->
 *     custom_key2.  There is no `switch` command for these profiles.
 *   kRemoteWindow: windowMotion kOpening -> custom_key1, kClosing ->
 *     custom_key3; kStopped is not a key on the remote ("unsupported action").
 *     There is no control_percent/lift for this profile.
 * The Go baseline picks between two wire shapes from the network/control mode:
 *   cloud/plain (Go `command["code"]="custom_key1"; command["value"]=struct{}{}`):
 *       {"code":"custom_key1","value":{}}
 *   LAN (Go `command["code"]="remote_execute"; command["value"]="custom_key1"`):
 *       {"code":"remote_execute","value":"custom_key1"}
 * This builder does not choose a path.  The caller passes
 * CommandBuildOptions::remoteKeyForm = kCustomKeyCode (default, the cloud
 * batchCommandOperate shape) or kRemoteExecute (the LAN shape).  The key
 * value is always the cloud key name; the LAN-side RemoteInfo conversion stays
 * outside this file.  A repeated identical request always produces the same
 * command again (no deduplication, no state).
 *
 * Errors
 * ======
 * Errors are structured and no command is returned on any error (the result's
 * value stays an empty vector; no pseudo-command is generated):
 *   kUnknownProfile      ProfileId is kUnknown or an unknown numeric value
 *   kUnsupportedProfile  known profile with no controllable actions (the eight
 *                        sensor profiles), the group-only profile passed to
 *                        BuildDeviceCommands, or a device-only profile passed
 *                        to BuildGroupCommands
 *   kUnsupportedAction   a request field the profile does not support
 *                        (field names the request member)
 *   kMissingField        no field at all, or a companion field is missing
 *                        (kColorLight needs color + brightnessPercent)
 *   kOutOfRange          numeric value outside the ranges documented above
 *   kInvalidValue        an invalid enum discriminant, conflicting
 *                        onOff/hvacMode, or an unknown RemoteKeyForm
 * `field` is the canonical request member ("onOff", "brightnessPercent",
 * "color", "color.hueDegrees", "windowMotion", ...) or "$profile"/"$request".
 * Errors are reported in this order: profile, unsupported field (declaration
 * order of DeviceCommandRequest), missing companion / range / invalid value.
 *
 * Group devices: for the same profile the Go device and group handlers build
 * the same code/value objects and differ only in which API method is called
 * (DeviceBatchCommandOperate vs DeviceGroupBatchCommandOperate).
 * BuildGroupCommands therefore reuses the exact same builder; it additionally
 * checks that the profile is reachable from model::MapGroupProfile
 * (IsGroupProfile).  The 14 group types map to: Light (kDimmableLight),
 * Color (kColorTemperatureOnlyLight), LightColor
 * (kDimmableColorTemperatureLight), RGB/RGBW/RGBCW (kColorLight),
 * Retractable/Roller (kWindowCoveringPosition), Blind
 * (kWindowCoveringHorizontalTilt), VerticalBlind
 * (kWindowCoveringVerticalTilt), Breaker (kSwitch), AC (kThermostat),
 * FH (kHeater), FA (kOnOffGroup).  There is no group type for kVentilation.
 *
 * The input is a typed C++ request: JSON-level wrong types cannot be
 * represented.  The equivalent "type error" cases are invalid enum
 * discriminants (e.g. a static_cast HvacMode that is not one of 0..3), which
 * yield kInvalidValue.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "duwi/JsonValue.h"
#include "model/EntityTypes.h"

namespace dxh::host {

/// One canonical control request for one device or one device group.
///
/// The members mirror the controllable subset of model::EntityState (same
/// types and units).  Absent members are "not requested".  A request is a
/// complete statement of what the caller wants to change: the builder is
/// stateless and never fills in a missing colour component from a state
/// snapshot.
struct DeviceCommandRequest
{
    /// switch on/off; for Thermostat/Heater see hvacMode below; for the two
    /// remote switch/light profiles this is the action trigger (C-05).
    std::optional<bool> onOff;

    /// Brightness 0..100 (percent).  For dimmable lights -> `light`; for
    /// kColorLight it is the `v` member of the `color` object and must be
    /// supplied together with `color`.
    std::optional<std::uint8_t> brightnessPercent;

    /// Colour temperature in Kelvin (NOT mired), cloud `color_temp`.  Must
    /// yield a valid Matter mired value (model::KelvinToMatterMired).
    std::optional<std::uint32_t> colorTemperatureKelvin;

    /// Hue 0..360 degrees + saturation 0..100 (C-02).  The kColorLight profile
    /// also needs brightnessPercent for `v`; no other profile accepts color.
    std::optional<model::HsvColor> color;

    /// Window direction: kOpening -> "open", kClosing -> "close",
    /// kStopped -> "stop" (cloud `control`).  On kRemoteWindow it is the key
    /// action instead (kOpening -> custom_key1, kClosing -> custom_key3).
    std::optional<model::WindowMotion> windowMotion;

    /// Target lift 0..100 (percent; 0 = closed, 100 = open) -> cloud
    /// `control_percent`.  Not accepted by kWindowCoveringBinary or any
    /// remote profile.
    std::optional<std::uint8_t> liftPercent;

    /// Tilt in canonical degrees, -90..90.  Written to the cloud as the raw
    /// 0..180 value (raw = tilt + 90) into angle_degree (horizontal) or
    /// light_angle (vertical).
    std::optional<std::int16_t> tiltDegrees;

    /// Thermostat mode (all four values) / heater mode (kHeat or kOff only).
    /// With onOff both must agree (onOff == (hvacMode != kOff)).
    std::optional<model::HvacMode> hvacMode;

    /// Target temperature in 0.01 degC (canonical EntityState unit).  Emitted
    /// as a degC JSON number in ac_set_temp/fh_set_temp (centiC / 100).
    std::optional<std::int32_t> targetTemperatureCentiC;

    /// Ventilation work mode (kManual -> "manual", kAuto -> "auto"), C-04.
    /// Only kVentilation accepts it (not kOnOffGroup, the FA group).
    std::optional<model::VentilationMode> ventilationMode;
};

/// Wire shape of a remote-key command (C-05/C-06).  This encodes the caller's
/// route choice; the builder itself never selects a route.
enum class RemoteKeyForm : std::uint8_t
{
    /// Cloud batchCommandOperate shape used by the Go host when the cloud API
    /// is chosen: {"code":"custom_key1","value":{}} (Go's struct{}{}).
    kCustomKeyCode = 0,
    /// LAN shape used by Go lanDeviceOperate:
    /// {"code":"remote_execute","value":"custom_key1"}.
    kRemoteExecute = 1,
};

struct CommandBuildOptions
{
    /// Only consulted for kRemoteSwitch / kRemoteLight / kRemoteWindow.
    RemoteKeyForm remoteKeyForm = RemoteKeyForm::kCustomKeyCode;
};

enum class CommandBuildErrorCode : std::uint8_t
{
    kNone = 0,
    kUnknownProfile,
    kUnsupportedProfile,
    kUnsupportedAction,
    kMissingField,
    kOutOfRange,
    kInvalidValue,
};

const char * CommandBuildErrorCodeName(CommandBuildErrorCode code) noexcept;

struct CommandBuildError
{
    CommandBuildErrorCode code = CommandBuildErrorCode::kNone;
    std::string field;  ///< request field ("color.hueDegrees"), or "$profile"/"$request"
    std::string detail; ///< human-readable diagnostic; never parsed

    bool ok() const noexcept { return code == CommandBuildErrorCode::kNone; }
    explicit operator bool() const noexcept { return !ok(); }
    std::string ToString() const;
};

template <typename T>
struct CommandBuildResult
{
    T value{};
    CommandBuildError error;

    bool ok() const noexcept { return error.ok(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// True for the profiles reachable from model::MapGroupProfile (the 14 group
/// types): kDimmableLight, kColorTemperatureOnlyLight,
/// kDimmableColorTemperatureLight, kColorLight, kWindowCoveringPosition,
/// kWindowCoveringHorizontalTilt, kWindowCoveringVerticalTilt, kSwitch,
/// kThermostat, kHeater, kOnOffGroup.  False for all other profiles (including
/// kUnknown).
bool IsGroupProfile(model::ProfileId profile) noexcept;

/// Builds the `commands` array elements for one device.
/// Rejects kOnOffGroup (group-only profile) with kUnsupportedProfile.
CommandBuildResult<std::vector<duwi::JsonValue>> BuildDeviceCommands(model::ProfileId profile, const DeviceCommandRequest & request,
                                                                     const CommandBuildOptions & options = CommandBuildOptions{});

/// Builds the `commands` array elements for one device group (same commands
/// as the device path for a shared profile; Go uses code/value maps identical
/// to the device family).  Only profiles for which IsGroupProfile() is true
/// are accepted; other known profiles yield kUnsupportedProfile.
CommandBuildResult<std::vector<duwi::JsonValue>> BuildGroupCommands(model::ProfileId profile, const DeviceCommandRequest & request,
                                                                    const CommandBuildOptions & options = CommandBuildOptions{});

/// C-04: the only three fan states reachable through the baseline's
/// fa_switch / fa_work_mode pair.  There is no fan-speed percentage code in
/// the Go baseline; no low/medium speed or arbitrary percent is exposed.
enum class VentilationFanMode : std::uint8_t
{
    kOff  = 0, ///< onOff=false -> fa_switch "off"
    kHigh = 1, ///< onOff=true + ventilationMode kManual -> fa_switch "on", fa_work_mode "manual"
    kAuto = 2, ///< onOff=true + ventilationMode kAuto   -> fa_switch "on", fa_work_mode "auto"
};

/// Convenience constructor for the C-04 fan mapping above.  The result is an
/// ordinary DeviceCommandRequest for kVentilation.
DeviceCommandRequest MakeVentilationFanRequest(VentilationFanMode mode);

} // namespace dxh::host
