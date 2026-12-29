/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent contract regression tests for the v2 (C++ single-process)
 * migration baseline. No connectedhomeip headers, gn/ninja or CIPD environment
 * required.
 *
 * These tests deliberately cover only the part of the design that already has
 * an executable SDK-free representation in this repository:
 *   - Stable UniqueID vectors (must never drift once exposed to controllers)
 *   - the three existing DeviceKind variants and their state accessors
 *   - MockDeviceAdapter discovery snapshot, failure statuses and boundaries
 *
 * They do NOT claim coverage of HostRuntime / duwi / platform, nor of the
 * Matter endpoint templates. See docs/test/FEATURE_MATRIX.md for status and
 * docs/test/TEST_PLAN.md for the pending fixture-replay / integration layers.
 */

#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include "adapters/MockDeviceAdapter.h"
#include "bridge/StableId.h"
#include "model/DeviceTypes.h"

namespace {

int gChecks   = 0;
int gFailures = 0;

void Check(bool condition, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!condition)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)

template <typename State>
const State & StateOf(const dxh::model::DeviceDescriptor & device)
{
    return std::get<State>(device.state);
}

const dxh::model::DeviceDescriptor * FindDevice(const std::vector<dxh::model::DeviceDescriptor> & devices,
                                                const std::string & physicalId)
{
    for (const auto & device : devices)
    {
        if (device.physicalId == physicalId)
        {
            return &device;
        }
    }
    return nullptr;
}

bool IsUpperHex(const std::string & value)
{
    for (const char c : value)
    {
        const bool digit = c >= '0' && c <= '9';
        const bool upper = c >= 'A' && c <= 'F';
        if (!digit && !upper)
        {
            return false;
        }
    }
    return true;
}

// Pinning the two FNV streams keeps a future "cleanup" of StableId from
// silently changing every UniqueID already exposed to a controller.
void TestStableIdGoldenVectors()
{
    struct Vector
    {
        const char * adapterName;
        const char * physicalId;
        const char * expected;
    };

    const Vector vectors[] = {
        { "duwi", "duwi-lamp-001", "B94A1285DBA121A796F14435D72B9F79" },
        { "duwi", "duwi-lamp-002", "B94A1385DBA1235AB57EBB6906FD99C6" },
        { "duwi", "duwi-sensor-001", "D62698E37A13F37B4A9C3EB5F1CFB179" },
        { "duwi", "duwi-curtain-001", "B8A9F77B524477F586B4976FCF2936C3" },
        { "other-adapter", "duwi-lamp-001", "46665842652EF0466C868C6235240EF2" },
    };

    for (const auto & vector : vectors)
    {
        const std::string actual = dxh::bridge::MakeStableUniqueId(vector.adapterName, vector.physicalId);
        CHECK(actual == vector.expected);
        CHECK(actual.size() == 32);
        CHECK(IsUpperHex(actual));
    }

    std::set<std::string> uniqueIds;
    for (const auto & vector : vectors)
    {
        uniqueIds.insert(dxh::bridge::MakeStableUniqueId(vector.adapterName, vector.physicalId));
    }
    CHECK(uniqueIds.size() == 5);
}

void TestDeviceKindsAndStateTags()
{
    CHECK(dxh::model::DeviceKindName(dxh::model::DeviceKind::kOnOffLight) == std::string("on-off-light"));
    CHECK(dxh::model::DeviceKindName(dxh::model::DeviceKind::kTemperatureSensor) == std::string("temperature-sensor"));
    CHECK(dxh::model::DeviceKindName(dxh::model::DeviceKind::kWindowCovering) == std::string("window-covering"));
    CHECK(dxh::model::DeviceKindName(static_cast<dxh::model::DeviceKind>(99)) == std::string("unknown"));

    dxh::model::OnOffLightState onOff;
    onOff.onOff                                                 = true;
    dxh::model::TemperatureSensorState temperature;
    temperature.measuredValue                                   = -1234;
    temperature.minMeasuredValue                                = -4000;
    temperature.maxMeasuredValue                                = 12500;
    dxh::model::WindowCoveringState covering;
    covering.liftPercent100ths                                  = 5000;
    covering.targetLiftPercent100ths                            = 6000;
    covering.motion                                             = dxh::model::WindowCoveringMotion::kClosing;

    const dxh::model::DeviceState onOffState{ onOff };
    const dxh::model::DeviceState temperatureState{ temperature };
    const dxh::model::DeviceState coveringState{ covering };

    CHECK(dxh::model::KindOf(onOffState) == dxh::model::DeviceKind::kOnOffLight);
    CHECK(dxh::model::KindOf(temperatureState) == dxh::model::DeviceKind::kTemperatureSensor);
    CHECK(dxh::model::KindOf(coveringState) == dxh::model::DeviceKind::kWindowCovering);

    // A variant alternative is the kind tag: there is no second enum that can
    // disagree with the payload (DeviceTypes.h contract).
    CHECK(StateOf<dxh::model::OnOffLightState>(dxh::model::DeviceDescriptor{ {}, {}, {}, true, onOffState }).onOff);
    CHECK(StateOf<dxh::model::TemperatureSensorState>(
              dxh::model::DeviceDescriptor{ {}, {}, {}, true, temperatureState }).measuredValue == -1234);
    CHECK(StateOf<dxh::model::WindowCoveringState>(
              dxh::model::DeviceDescriptor{ {}, {}, {}, true, coveringState }).liftPercent100ths == 5000);
}

void TestMockDiscoverySnapshot()
{
    dxh::adapters::MockDeviceAdapter adapter;
    CHECK(adapter.Name() == std::string("duwi"));

    const auto devices = adapter.Discover();
    CHECK(devices.size() == 4);
    if (devices.size() != 4)
    {
        return;
    }

    // Ordering is part of the presentation baseline: BridgeApplication walks
    // this vector in order and endpoint ids follow it today. Changing the
    // order changes endpoint numbering (see docs/test/FEATURE_MATRIX.md).
    CHECK(devices[0].physicalId == "duwi-lamp-001");
    CHECK(devices[1].physicalId == "duwi-lamp-002");
    CHECK(devices[2].physicalId == "duwi-sensor-001");
    CHECK(devices[3].physicalId == "duwi-curtain-001");

    CHECK(devices[0].name == "DUWI Lamp 1");
    CHECK(devices[1].name == "DUWI Lamp 2");
    CHECK(devices[2].name == "DUWI Temperature 1");
    CHECK(devices[3].name == "DUWI Curtain 1");

    for (const auto & device : devices)
    {
        CHECK(device.reachable);
    }
    CHECK(dxh::model::KindOf(devices[0].state) == dxh::model::DeviceKind::kOnOffLight);
    CHECK(dxh::model::KindOf(devices[1].state) == dxh::model::DeviceKind::kOnOffLight);
    CHECK(dxh::model::KindOf(devices[2].state) == dxh::model::DeviceKind::kTemperatureSensor);
    CHECK(dxh::model::KindOf(devices[3].state) == dxh::model::DeviceKind::kWindowCovering);

    CHECK(!StateOf<dxh::model::OnOffLightState>(devices[0]).onOff);
    CHECK(StateOf<dxh::model::OnOffLightState>(devices[1]).onOff);

    const auto & temperature = StateOf<dxh::model::TemperatureSensorState>(devices[2]);
    CHECK(temperature.measuredValue == 2150); // 21.50 C in 0.01 C units
    CHECK(temperature.minMeasuredValue == -4000);
    CHECK(temperature.maxMeasuredValue == 12500);

    const auto & covering = StateOf<dxh::model::WindowCoveringState>(devices[3]);
    CHECK(covering.liftPercent100ths == 0);       // 0 == fully open (Matter)
    CHECK(covering.targetLiftPercent100ths == 0);
    CHECK(covering.motion == dxh::model::WindowCoveringMotion::kStopped);
}

void TestMockFailureStatuses()
{
    dxh::adapters::MockDeviceAdapter adapter;

    CHECK(adapter.SetOnOff("does-not-exist", true) == dxh::model::AdapterStatus::kNotFound);
    CHECK(adapter.SetOnOff("duwi-sensor-001", true) == dxh::model::AdapterStatus::kNotSupported);
    CHECK(adapter.SetOnOff("duwi-curtain-001", true) == dxh::model::AdapterStatus::kNotSupported);

    CHECK(adapter.SetWindowCoveringPosition("does-not-exist", 0) == dxh::model::AdapterStatus::kNotFound);
    CHECK(adapter.SetWindowCoveringPosition("duwi-lamp-001", 5000) == dxh::model::AdapterStatus::kNotSupported);
    CHECK(adapter.StopWindowCovering("does-not-exist") == dxh::model::AdapterStatus::kNotFound);
    CHECK(adapter.StopWindowCovering("duwi-lamp-001") == dxh::model::AdapterStatus::kNotSupported);
}

void TestWindowCoveringBoundaries()
{
    dxh::adapters::MockDeviceAdapter adapter;
    int notifications = 0;
    adapter.SetStateChangedCallback([&notifications](const dxh::model::DeviceDescriptor &) { ++notifications; });

    // Values above Matter's maximum are clamped, not wrapped.
    CHECK(adapter.SetWindowCoveringPosition("duwi-curtain-001", 10001) == dxh::model::AdapterStatus::kOk);
    CHECK(notifications == 1);

    auto devices        = adapter.Discover();
    const auto * moved  = FindDevice(devices, "duwi-curtain-001");
    CHECK(moved != nullptr);
    if (moved != nullptr)
    {
        const auto & state = StateOf<dxh::model::WindowCoveringState>(*moved);
        CHECK(state.liftPercent100ths == 10000);
        CHECK(state.targetLiftPercent100ths == 10000);
    }

    // A set to the same value is a state no-op: no notification, status ok.
    CHECK(adapter.SetWindowCoveringPosition("duwi-curtain-001", 10000) == dxh::model::AdapterStatus::kOk);
    CHECK(notifications == 1);

    CHECK(adapter.SetWindowCoveringPosition("duwi-curtain-001", 5000) == dxh::model::AdapterStatus::kOk);
    CHECK(notifications == 2);

    // Stopping while already at rest must not emit a report.
    CHECK(adapter.StopWindowCovering("duwi-curtain-001") == dxh::model::AdapterStatus::kOk);
    CHECK(notifications == 2);

    devices            = adapter.Discover();
    const auto * final = FindDevice(devices, "duwi-curtain-001");
    CHECK(final != nullptr);
    if (final != nullptr)
    {
        const auto & state = StateOf<dxh::model::WindowCoveringState>(*final);
        CHECK(state.liftPercent100ths == 5000);
        CHECK(state.targetLiftPercent100ths == 5000);
        CHECK(state.motion == dxh::model::WindowCoveringMotion::kStopped);
    }

    // The lower boundary is a normal position, not an error.
    CHECK(adapter.SetWindowCoveringPosition("duwi-curtain-001", 0) == dxh::model::AdapterStatus::kOk);
    CHECK(notifications == 3);
}

void TestTemperatureBoundaries()
{
    dxh::adapters::MockDeviceAdapter adapter;
    int notifications = 0;
    bool sawNegative  = false;
    adapter.SetStateChangedCallback([&](const dxh::model::DeviceDescriptor & descriptor) {
        ++notifications;
        const auto & state = StateOf<dxh::model::TemperatureSensorState>(descriptor);
        if (state.measuredValue < 0)
        {
            sawNegative = true;
        }
    });

    // Full-width negative delta: clamp to the declared minimum (-40.00 C).
    adapter.SimulateTemperatureDelta(static_cast<int16_t>(-32768));
    CHECK(notifications == 1);
    CHECK(sawNegative);

    auto devices             = adapter.Discover();
    const auto * afterMin    = FindDevice(devices, "duwi-sensor-001");
    CHECK(afterMin != nullptr);
    if (afterMin != nullptr)
    {
        const auto & state = StateOf<dxh::model::TemperatureSensorState>(*afterMin);
        CHECK(state.measuredValue == -4000);
        CHECK(state.measuredValue == state.minMeasuredValue);
    }

    // Full-width positive delta: clamp to the declared maximum (125.00 C).
    adapter.SimulateTemperatureDelta(static_cast<int16_t>(32767));
    CHECK(notifications == 2);

    devices                 = adapter.Discover();
    const auto * afterMax   = FindDevice(devices, "duwi-sensor-001");
    CHECK(afterMax != nullptr);
    if (afterMax != nullptr)
    {
        const auto & state = StateOf<dxh::model::TemperatureSensorState>(*afterMax);
        CHECK(state.measuredValue == 12500);
        CHECK(state.measuredValue == state.maxMeasuredValue);
    }

    // A small step in the mid range moves by exactly the delta. Use a fresh
    // adapter because the previous checks left the sensor at its maximum.
    dxh::adapters::MockDeviceAdapter fresh;
    fresh.SimulateTemperatureDelta(100);
    devices                 = fresh.Discover();
    const auto * mid        = FindDevice(devices, "duwi-sensor-001");
    CHECK(mid != nullptr);
    if (mid != nullptr)
    {
        CHECK(StateOf<dxh::model::TemperatureSensorState>(*mid).measuredValue == 2250);
    }
}

void TestReachabilityNotifications()
{
    dxh::adapters::MockDeviceAdapter adapter;
    int notifications = 0;
    adapter.SetStateChangedCallback([&notifications](const dxh::model::DeviceDescriptor &) { ++notifications; });

    adapter.SimulateFirstTemperatureSensorReachability(false);
    CHECK(notifications == 1);

    auto devices         = adapter.Discover();
    const auto * offline = FindDevice(devices, "duwi-sensor-001");
    CHECK(offline != nullptr);
    if (offline != nullptr)
    {
        CHECK(!offline->reachable);
    }

    adapter.SimulateFirstTemperatureSensorReachability(true);
    CHECK(notifications == 2);

    devices              = adapter.Discover();
    const auto * online  = FindDevice(devices, "duwi-sensor-001");
    CHECK(online != nullptr);
    if (online != nullptr)
    {
        CHECK(online->reachable);
    }
}

} // namespace

int main()
{
    TestStableIdGoldenVectors();
    TestDeviceKindsAndStateTags();
    TestMockDiscoverySnapshot();
    TestMockFailureStatuses();
    TestWindowCoveringBoundaries();
    TestTemperatureBoundaries();
    TestReachabilityNotifications();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
