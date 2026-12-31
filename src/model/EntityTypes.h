/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent DUWI entity model for the v2 single-process design.
 * No connectedhomeip headers may be included here.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dxh::model {

/// 128-bit persistent identity assigned once to one logical device or group.
using StableUid = std::array<uint8_t, 16>;

/// Matter BDBI UniqueID representation: 32 uppercase hexadecimal characters.
std::string ToUniqueId(const StableUid & uid);

/// Parses the fixed-width uppercase/lowercase hex representation.
std::optional<StableUid> StableUidFromUniqueId(std::string_view text);

enum class EntityKind : uint8_t
{
    kDevice = 1,
    kGroup  = 2,
};

/// Canonical capability profiles used by the host and the Matter bridge.
/// A profile describes the *shape* of an entity, not its current values.
enum class ProfileId : uint16_t
{
    kUnknown = 0,

    // Lights and on/off loads.
    kOnOffLight,
    kSwitch,
    kOutlet,
    kDimmableLight,
    kColorTemperatureOnlyLight,
    kDimmableColorTemperatureLight,
    kColorLight,

    // Window coverings and window openers.
    kWindowCoveringPosition,
    kWindowCoveringBinary,
    kWindowCoveringHorizontalTilt,
    kWindowCoveringVerticalTilt,
    kWindowOpener,

    // Climate.
    kThermostat,
    kHeater,
    kVentilation,

    // Sensors.
    kTemperatureSensor,
    kHumiditySensor,
    kLightSensor,
    kCarbonDioxideSensor,
    kAirQualitySensor,
    kOccupancySensor,
    kMotionSensor,
    kMultiParameterSensor,

    // Remotes.
    kRemoteSwitch,
    kRemoteLight,
    kRemoteWindow,

    // The only group-only profile: a group with an on/off switch but no fan
    // mode or sensor data (currently DUWI group type "FA").
    kOnOffGroup,
};

const char * ProfileName(ProfileId profile);

/// Maps a DUWI DeviceTypeNo (and, where required, DeviceSubTypeNo) to its
/// canonical profile. Returns nullopt for unknown device types.
std::optional<ProfileId> MapDeviceProfile(std::string_view typeNo, std::string_view subTypeNo);

/// Maps a DUWI deviceGroupType to its canonical profile.
std::optional<ProfileId> MapGroupProfile(std::string_view groupType);

enum class OnlineState : uint8_t
{
    kUnknown = 0,
    kOffline,
    kOnline,
};

enum class Availability : uint8_t
{
    kStale = 0,
    kFresh,
};

/// Identity of a cloud entity. For a device, objectNo is DeviceNo and the
/// terminal/route columns are significant. For a group, objectNo is the
/// group number and terminalSequence/routeNum are unused.
struct SourceKey
{
    EntityKind kind = EntityKind::kDevice;
    std::string houseNo;
    std::string terminalSequence;
    uint32_t routeNum = 0;
    std::string objectNo;
};

bool operator==(const SourceKey & left, const SourceKey & right);

/// True when two source keys denote the same cloud device/group for
/// synchronization reconciliation.  Devices with a controller serial match
/// on (houseNo, terminalSequence, routeNum) regardless of objectNo (deviceNo);
/// groups and devices without a controller serial (virtual devices) match on
/// (houseNo, objectNo).
bool SameEntityIdentity(const SourceKey & left, const SourceKey & right);

/// Values match the original HAP PositionState (0=closing, 1=opening,
/// 2=stopped), which keeps source updates unambiguous at this layer.
enum class WindowMotion : uint8_t
{
    kClosing = 0,
    kOpening = 1,
    kStopped = 2,
};

/// Values match the original HAP thermostat modes (0=off, 1=heat, 2=cool,
/// 3=auto).  kDry is a DUWI-cloud-only mode ("wet", dehumidify) with no HAP
/// counterpart; Matter Thermostat exposes it as SystemMode Dry.
enum class HvacMode : uint8_t
{
    kOff  = 0,
    kHeat = 1,
    kCool = 2,
    kAuto = 3,
    kDry  = 4,
};

/// Values match the original HAP TargetAirPurifierState (0=manual, 1=auto).
/// kExhaust / kIndoorLoop are DUWI-cloud-only 5-003 work modes with no
/// HAP/Matter counterpart; like manual they present as FanMode High.
enum class VentilationMode : uint8_t
{
    kManual     = 0,
    kAuto       = 1,
    kExhaust    = 2,
    kIndoorLoop = 3,
};

/// Original HAP AirQuality enum (0 unknown, 1 excellent ... 5 poor).
/// It is not the Matter AirQuality enum; the bridge performs the explicit
/// C-11 mapping.
enum class AirQualityLevel : uint8_t
{
    kUnknown   = 0,
    kExcellent = 1,
    kGood      = 2,
    kFair      = 3,
    kInferior  = 4,
    kPoor      = 5,
};

struct HsvColor
{
    uint16_t hueDegrees        = 0;
    uint8_t saturationPercent  = 0;
};

bool operator==(const HsvColor & left, const HsvColor & right);

/// Canonical device/group state. Every field is optional: an absent field
/// means "not supplied by this update / unknown", never zero or false.
///
/// Units are fixed here to avoid duplicating HAP conversions elsewhere:
///   temperature  : 0.01 degC
///   humidity     : 0.01 %RH (0..10000)
///   brightness   : percent (0..100)
///   window lift  : percent (0=closed, 100=open)
///   tilt         : degrees (-90..90)
///   colour temp  : Kelvin
///   colour       : hue 0..360, saturation 0..100
struct EntityState
{
    std::optional<bool> onOff;
    std::optional<uint8_t> brightnessPercent;
    std::optional<uint32_t> colorTemperatureKelvin;
    std::optional<HsvColor> color;

    std::optional<uint8_t> liftPercent;
    std::optional<uint8_t> targetLiftPercent;
    std::optional<int16_t> tiltDegrees;
    std::optional<int16_t> targetTiltDegrees;
    std::optional<WindowMotion> windowMotion;

    std::optional<int32_t> temperatureCentiC;
    std::optional<int32_t> targetTemperatureCentiC;
    std::optional<uint16_t> humidityBasisPoints;
    std::optional<double> illuminanceLux;
    std::optional<double> co2Ppm;
    std::optional<double> tvocUgM3;
    std::optional<double> pm25UgM3;
    std::optional<double> pm10UgM3;
    std::optional<double> iaqValue;
    std::optional<AirQualityLevel> airQuality;
    std::optional<bool> occupied;
    std::optional<bool> motionDetected;
    std::optional<HvacMode> hvacMode;
    std::optional<VentilationMode> ventilationMode;
};

bool operator==(const EntityState & left, const EntityState & right);

/// Merges a partial update into `current`. Missing fields in `patch` leave
/// the existing value unchanged. Returns true when any field changed.
bool MergeState(EntityState & current, const EntityState & patch);

struct EntityRecord
{
    std::string hostEpoch;
    uint64_t revision        = 0;
    StableUid stableUid{};
    EntityKind kind          = EntityKind::kDevice;
    SourceKey sourceKey;
    bool present             = true;
    std::string name;
    ProfileId profile        = ProfileId::kUnknown;
    uint32_t profileRevision = 1;
    OnlineState online       = OnlineState::kUnknown;
    Availability availability = Availability::kStale;
    EntityState state;

    // Diagnostics only; the bridge must dispatch on profile, never on these.
    std::string sourceTypeNo;
    std::string sourceSubTypeNo;
    std::string model;
    std::string firmware;

    /// Owning DUWI host sequence (Go HapDevice.HostSequence).  Used as the LAN
    /// UDP command target host for devices.
    std::string hostSequence;
    /// Group member host sequences (Go DeviceGroup.SyncHostSequences); a group
    /// LAN command is sent once to every listed host.
    std::vector<std::string> syncHostSequences;
};

} // namespace dxh::model
