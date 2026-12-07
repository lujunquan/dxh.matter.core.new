/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent domain model shared by adapters and the bridge layer.
 * No connectedhomeip headers may be included here.
 */

#pragma once

#include <cstdint>
#include <string>
#include <type_traits>
#include <variant>

namespace dxh::model {

/// Device categories that the bridge currently maps to Matter device types.
enum class DeviceKind : uint8_t
{
    kOnOffLight        = 1,
    kTemperatureSensor = 2,
    kWindowCovering    = 3,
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

/// The variant alternative doubles as the device-kind tag, so the kind and
/// the state fields can never disagree.
using DeviceState = std::variant<OnOffLightState, TemperatureSensorState, WindowCoveringState>;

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
    }
    return "unknown";
}

} // namespace dxh::model
