/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent DUWI cloud device/group state mapper for the v2 entity
 * model. It converts the raw JSON `value` object of a duwi::Device or
 * duwi::DeviceGroup record (as returned by apiservice/base.go) into the
 * canonical EntityState of model/EntityTypes.h, and fills the record-level
 * fields that the cloud list carries (SourceKey, name, online, ...).
 *
 * Nothing here touches the network, SQLite, the Matter SDK, or global state.
 * StableUid / hostEpoch / revision are deliberately NOT produced: their
 * allocation belongs to the HostRuntime. Callers must not use this mapper to
 * write a database.
 *
 * Field mapping
 * =============
 * The source names and JSON shapes come from the Go baseline constructors
 * (hapdevice*.go, reading the initial cloud `value`) and from
 * hapservice.go UpdateHapDeviceStatus() / setHapDeviceGroupStatus() (the
 * RPS/LAN partial updates). A field is mapped by its *profile*, so the same
 * parser covers devices and their matching group profiles (for example
 * kDimmableLight is used by 3-001, group "Light" and nothing else):
 *
 *   cloud value key     JSON type   canonical field(s) / notes
 *   ------------------  ---------   ---------------------------------------------
 *   switch              string      onOff, "on"/"off"
 *   light               number      brightnessPercent (0..100, rounded)
 *   color_temp          number      colorTemperatureKelvin (integer; validated
 *                                   with model::KelvinToMatterMired)
 *   color               object      {h: 0..360, s: 0..100, v: 0..100}
 *                                   h+s -> color, v -> brightnessPercent
 *   control             string      windowMotion: open->kOpening,
 *                                   close->kClosing, stop->kStopped
 *   control_percent     number      liftPercent AND targetLiftPercent (0..100;
 *                                   the baseline sets current and target from
 *                                   the same single value)
 *   angle_degree        number      tiltDegrees AND targetTiltDegrees
 *                                   (raw 0..180; canonical = raw - 90)
 *   light_angle         number      tiltDegrees AND targetTiltDegrees
 *                                   (vertical blind, raw 0..180 -> raw - 90)
 *   ac_switch           string      onOff, "on"/"off"; "off" also -> hvacMode
 *                                   kOff
 *   ac_mode             string      hvacMode: hot->kHeat, cold->kCool,
 *                                   auto->kAuto, wet->kDry, other non-empty
 *                                   mode names -> kAuto (when ac_switch is
 *                                   "on" or absent; "off" wins)
 *   ac_set_temp         number      targetTemperatureCentiC (degC -> *100)
 *   ac_real_temp        number      temperatureCentiC (degC -> *100)
 *   fh_switch           string      onOff and hvacMode: on->kHeat, off->kOff
 *   fh_set_temp         number      targetTemperatureCentiC
 *   fh_real_temp        number      temperatureCentiC
 *   fa_switch           string      onOff, "on"/"off"
 *   fa_work_mode        string      ventilationMode: manual->kManual,
 *                                   auto->kAuto, exhaust->kExhaust,
 *                                   indoor_loop->kIndoorLoop, other non-empty
 *                                   mode names -> kManual (never fails)
 *   fa_real_temp        number      temperatureCentiC
 *   fa_real_humidity    number      humidityBasisPoints (percent * 100)
 *   temp_value          number      temperatureCentiC (degC -> *100)
 *   humidity_value      number      humidityBasisPoints (percent * 100)
 *   bright_value        number      illuminanceLux (0..100000)
 *   co2_value           number      co2Ppm; for kCarbonDioxideSensor also
 *                                   derives airQuality (v2 C-07)
 *   tvoc_value          number      tvocUgM3 (and multi-parameter airQuality)
 *   pm25_value          number      pm25UgM3 (and multi-parameter airQuality)
 *   pm10_value          number      pm10UgM3
 *   iaq_value           number      iaqValue (and airQuality)
 *   human_state         bool        occupied
 *   trigger_state       bool        motionDetected
 *
 * Profile -> accepted cloud keys (all other keys are ignored, exactly like
 * the Go per-type switch does; object members that are absent or JSON null
 * are "not supplied", never zero/false):
 *
 *   OnOffLight, Switch, Outlet        switch
 *   DimmableLight                     switch, light
 *   ColorTemperatureOnlyLight         switch, color_temp
 *   DimmableColorTemperatureLight     switch, light, color_temp
 *   ColorLight                        switch, color
 *   WindowCoveringPosition            control, control_percent
 *   WindowCoveringBinary              control            (no control_percent:
 *                                                         no position-aware lift)
 *   WindowCoveringHorizontalTilt      control, control_percent, angle_degree
 *   WindowCoveringVerticalTilt        control, control_percent, light_angle
 *   WindowOpener                      control, control_percent
 *   Thermostat                        ac_switch, ac_mode, ac_set_temp,
 *                                     ac_real_temp
 *   Heater                            fh_switch, fh_set_temp, fh_real_temp
 *   Ventilation                       fa_switch, fa_work_mode, fa_real_temp,
 *                                     fa_real_humidity, co2_value, pm25_value
 *   TemperatureSensor                 temp_value
 *   HumiditySensor                    humidity_value
 *   LightSensor                       bright_value
 *   CarbonDioxideSensor               co2_value
 *   AirQualitySensor                  iaq_value
 *   OccupancySensor                   human_state
 *   MotionSensor                      trigger_state
 *   MultiParameterSensor              temp_value, humidity_value, co2_value,
 *                                     tvoc_value, pm25_value, pm10_value,
 *                                     iaq_value
 *   RemoteSwitch/RemoteLight/RemoteWindow   no cloud state: their OnOff /
 *                                     WindowCovering attributes are the last
 *                                     accepted local action (v2 C-05/C-06),
 *                                     not a sensor reading
 *   OnOffGroup (group "FA")           fa_switch only (v2 C-10)
 *
 * Values
 * ======
 * Fields are Optional: a missing/null field stays std::nullopt and is never
 * replaced by 0/false. A value object that is JSON null is the same as an
 * empty object; a non-object value object is a kWrongType error. Unknown
 * keys (for example the "deviceNo" member of an RPS payload) are ignored.
 *
 * JSON types are checked strictly: a string where a number is expected (or
 * the reverse) is a kWrongType error, never coerced. Integers in canonical
 * units are rounded to nearest after range validation (the Go code often
 * truncated int(float64); this mapper rounds rather than silently dropping
 * a fraction). Out-of-range numbers, non-finite numbers and unknown enum
 * strings are errors - values are never clamped/truncated into the canonical
 * range.
 *
 * Derived values:
 *   - airQuality is the HAP-scale AirQualityLevel from EntityTypes.h, not
 *     Matter's enum. kAirQualitySensor uses the baseline iaq_value bands via
 *     model::IaqValueToAirQualityLevel(). kCarbonDioxideSensor implements
 *     v2 C-07: co2 <= 1000 -> kExcellent, > 1000 -> kInferior, which the
 *     bridge's C-11 mapping turns into Matter Good(1)/Poor(4). A
 *     MultiParameterSensor combines iaq_value, pm25_value and tvoc_value
 *     with the baseline constructor rule (maximum of the three band levels).
 *     airQuality is only present when at least one contributing metric is
 *     present in the payload.
 *   - control only sets windowMotion. It does not synthesize a lift value:
 *     "open"/"close" are direction, not an actual position. (The HAP
 *     baseline's CurrentPosition=100/0 assignment is not copied.) Likewise
 *     control_percent is the single value the baseline assigns to both
 *     current and target.
 *   - hvacMode is the HAP-scale mode of EntityTypes.h. ac_switch "off"
 *     forces kOff; ac_switch "on" with a known ac_mode uses that mode
 *     (hot=heat, cold=cool, auto=auto). If ac_mode is supplied without
 *     ac_switch, it is still mapped (the baseline RPS update does that).
 *     ac_switch "on" without ac_mode leaves hvacMode absent (unknown)
 *     instead of guessing Off or Auto. fh_switch "on"/"off" maps to
 *     kHeat/kOff.
 *
 * Record mapping
 * ==============
 * MapDevice() calls the existing model::MapDeviceProfile() and MapGroup()
 * calls model::MapGroupProfile(); this file never duplicates the C-01..C-13
 * type/subtype to profile choice. An unrecognised type/subtype fails with
 * kUnknownDeviceType/kUnknownGroupType and a detail that names the input.
 *
 * MapDevice fills kind=device, SourceKey{kind, houseNo, terminalSequence,
 * routeNum, objectNo=deviceNo}, name, profile, state, online (isOnline true
 * -> kOnline, false -> kOffline), sourceTypeNo=deviceTypeNo,
 * sourceSubTypeNo=deviceSubTypeNo. MapGroup fills kind=group, SourceKey
 * {kind, houseNo, objectNo=deviceGroupNo, terminalSequence="", routeNum=0},
 * name, sourceTypeNo=deviceGroupType. A group has no DeviceGroup.isOnline
 * field, but its value object carries an "online" boolean (hapdeviceGroup.go
 * deviceGroupIsOnline): true -> kOnline, false -> kOffline, missing/null ->
 * kUnknown; a non-boolean "online" is a kWrongType error. A negative
 * device.routeNum is rejected with kOutOfRange
 * because SourceKey::routeNum is unsigned. Both set availability=kFresh:
 * the record passed in is an authoritative cloud snapshot that was just
 * accepted. A HostRuntime that serves a persisted/cached record later MUST
 * set availability=kStale itself. model/firmware are left empty because
 * duwi::Device and duwi::DeviceGroup carry no such fields; do not invent
 * them.
 *
 * Partial updates (RPS/LAN state backfill)
 * =======================================
 * Use MapDeviceValue()/MapGroupValue() to obtain a partial EntityState patch
 * that contains only the fields present in the payload, or ApplyDeviceValue
 * (profile, value, patch) / MergeDeviceValue (profile, value, current) to
 * merge the present fields into an existing state. Missing fields never
 * overwrite existing values. On any error the destination state is left
 * unchanged (the parsed patch is committed only after complete success).
 * These functions take only a ProfileId: the same profile-driven parser is
 * used for the device and group updates (their cloud field names are
 * identical for shared profiles). For MultiParameterSensor / AirQuality /
 * CO2, Apply and Merge recompute the derived airQuality from the merged
 * state, so a partial pm25_value update does not lower an airQuality that
 * another metric already established.
 */

#pragma once

#include <cstdint>
#include <string>

#include "duwi/CloudApi.h"
#include "model/EntityTypes.h"

namespace dxh::host {

enum class StateMapErrorCode : std::uint8_t
{
    kNone = 0,
    kUnknownProfile,
    kUnknownDeviceType,
    kUnknownGroupType,
    kWrongType,
    kInvalidEnum,
    kOutOfRange,
    kInvalidValue,
};

const char * StateMapErrorCodeName(StateMapErrorCode code) noexcept;

struct StateMapError
{
    StateMapErrorCode code = StateMapErrorCode::kNone;
    std::string field;  ///< cloud value key ("light"), record field ("deviceTypeNo"), or "$value"
    std::string detail; ///< human-readable diagnostic; never parsed

    bool ok() const noexcept { return code == StateMapErrorCode::kNone; }
    explicit operator bool() const noexcept { return !ok(); }
    std::string ToString() const;
};

template <typename T>
struct StateMapResult
{
    T value{};
    StateMapError error;

    bool ok() const noexcept { return error.ok(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Record-level result of MapDevice/MapGroup. It contains exactly the fields
/// the cloud record can supply; stableUid/hostEpoch/revision/present remain
/// the HostRuntime's business.
struct MappedEntity
{
    model::EntityKind kind = model::EntityKind::kDevice;
    model::SourceKey sourceKey;
    std::string name;
    model::ProfileId profile = model::ProfileId::kUnknown;
    model::EntityState state;
    model::OnlineState online = model::OnlineState::kUnknown;
    model::Availability availability = model::Availability::kFresh;
    std::string sourceTypeNo;
    std::string sourceSubTypeNo;
    std::string model;    ///< always empty: the cloud record has no such field
    std::string firmware; ///< always empty: the cloud record has no such field
    std::string hostSequence;                ///< device owning host (MapDevice)
    std::vector<std::string> syncHostSequences; ///< group member hosts (MapGroup)
};

/// Converts one cloud device record. Fails with kUnknownDeviceType (detail
/// names the type and subtype) when model::MapDeviceProfile() returns
/// nullopt, otherwise with the value error from MapDeviceValue().
StateMapResult<MappedEntity> MapDevice(const duwi::Device & device);

/// Converts one cloud group record. Fails with kUnknownGroupType when
/// model::MapGroupProfile() returns nullopt.
StateMapResult<MappedEntity> MapGroup(const duwi::DeviceGroup & group);

/// Parses the value object into a partial EntityState patch: only the fields
/// present in `value` are set. A JSON null value, or an absent field, yields
/// a nullopt member. Unknown keys are ignored. The result is not merged into
/// any baseline state.
StateMapResult<model::EntityState> MapDeviceValue(model::ProfileId profile, const duwi::JsonValue & value);

/// Same profile-driven parser; the cloud group field names are identical for
/// the shared group/device profiles. It exists as a symmetric entry point.
StateMapResult<model::EntityState> MapGroupValue(model::ProfileId profile, const duwi::JsonValue & value);

/// Applies only the fields present in `value` to `patch`. Existing patch
/// fields that are missing from `value` are preserved. On error `patch` is
/// unchanged. Returns kNone on success.
StateMapError ApplyDeviceValue(model::ProfileId profile, const duwi::JsonValue & value, model::EntityState & patch);

/// Group-shaped alias of ApplyDeviceValue (identical field mapping).
StateMapError ApplyGroupValue(model::ProfileId profile, const duwi::JsonValue & value, model::EntityState & patch);

/// Applies a partial cloud value to `current` (missing fields keep their
/// current value, and derived airQuality is recomputed over the merged
/// state) and reports whether any field changed. On error `current` is
/// unchanged.
StateMapResult<bool> MergeDeviceValue(model::ProfileId profile, const duwi::JsonValue & value,
                                      model::EntityState & current);

/// Group-shaped alias of MergeDeviceValue (identical field mapping).
StateMapResult<bool> MergeGroupValue(model::ProfileId profile, const duwi::JsonValue & value,
                                     model::EntityState & current);

} // namespace dxh::host
