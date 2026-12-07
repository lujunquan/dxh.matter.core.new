/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-independent core (model, adapters, stable id).
 * No connectedhomeip headers, gn/ninja or CIPD environment required.
 */

#include <cstdio>
#include <string>
#include <variant>
#include <vector>

#include "adapters/MockDeviceAdapter.h"
#include "bridge/StableId.h"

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

void TestStableId()
{
    const std::string id = dxh::bridge::MakeStableUniqueId("duwi", "duwi-lamp-001");

    CHECK(id.size() == 32);
    CHECK(IsUpperHex(id));
    CHECK(id == dxh::bridge::MakeStableUniqueId("duwi", "duwi-lamp-001"));
    CHECK(id != dxh::bridge::MakeStableUniqueId("duwi", "duwi-lamp-002"));
    CHECK(id != dxh::bridge::MakeStableUniqueId("other-adapter", "duwi-lamp-001"));
}

void TestMockAdapterDiscovery()
{
    dxh::adapters::MockDeviceAdapter adapter;
    adapter.SetStateChangedCallback(nullptr);

    const auto devices = adapter.Discover();
    CHECK(devices.size() == 4);

    const auto * lamp = FindDevice(devices, "duwi-lamp-001");
    CHECK(lamp != nullptr);
    if (lamp != nullptr)
    {
        CHECK(dxh::model::KindOf(lamp->state) == dxh::model::DeviceKind::kOnOffLight);
        CHECK(lamp->reachable);
    }

    const auto * sensor = FindDevice(devices, "duwi-sensor-001");
    CHECK(sensor != nullptr);
    if (sensor != nullptr)
    {
        CHECK(dxh::model::KindOf(sensor->state) == dxh::model::DeviceKind::kTemperatureSensor);
        const auto & sensorState = StateOf<dxh::model::TemperatureSensorState>(*sensor);
        CHECK(sensorState.minMeasuredValue < sensorState.maxMeasuredValue);
        CHECK(sensorState.measuredValue >= sensorState.minMeasuredValue);
        CHECK(sensorState.measuredValue <= sensorState.maxMeasuredValue);
    }

    const auto * curtain = FindDevice(devices, "duwi-curtain-001");
    CHECK(curtain != nullptr);
    if (curtain != nullptr)
    {
        CHECK(dxh::model::KindOf(curtain->state) == dxh::model::DeviceKind::kWindowCovering);
        const auto & curtainState = StateOf<dxh::model::WindowCoveringState>(*curtain);
        CHECK(curtainState.liftPercent100ths == 0);
        CHECK(curtainState.targetLiftPercent100ths == 0);
        CHECK(curtainState.motion == dxh::model::WindowCoveringMotion::kStopped);
    }
}

void TestMockAdapterCommands()
{
    dxh::adapters::MockDeviceAdapter adapter;
    int notifications = 0;
    dxh::model::DeviceDescriptor lastNotification;
    adapter.SetStateChangedCallback([&](const dxh::model::DeviceDescriptor & descriptor) {
        ++notifications;
        lastNotification = descriptor;
    });

    CHECK(adapter.SetOnOff("duwi-lamp-001", true) == dxh::model::AdapterStatus::kOk);
    CHECK(notifications == 1);
    CHECK(lastNotification.physicalId == "duwi-lamp-001");
    CHECK(StateOf<dxh::model::OnOffLightState>(lastNotification).onOff);

    CHECK(adapter.SetOnOff("does-not-exist", true) == dxh::model::AdapterStatus::kNotFound);
    CHECK(adapter.SetOnOff("duwi-sensor-001", true) == dxh::model::AdapterStatus::kNotSupported);
    CHECK(adapter.SetOnOff("duwi-curtain-001", true) == dxh::model::AdapterStatus::kNotSupported);

    adapter.SimulateFirstTemperatureSensorReachability(false);
    CHECK(adapter.SetOnOff("duwi-lamp-001", false) == dxh::model::AdapterStatus::kOk);

    const auto devices = adapter.Discover();
    const auto * lamp  = FindDevice(devices, "duwi-lamp-001");
    CHECK(lamp != nullptr);
    if (lamp != nullptr)
    {
        CHECK(!StateOf<dxh::model::OnOffLightState>(*lamp).onOff);
    }

    const auto * sensor = FindDevice(devices, "duwi-sensor-001");
    CHECK(sensor != nullptr);
    if (sensor != nullptr)
    {
        CHECK(!sensor->reachable);
    }

    CHECK(adapter.SetWindowCoveringPosition("duwi-curtain-001", 4000) == dxh::model::AdapterStatus::kOk);
    CHECK(adapter.SetWindowCoveringPosition("duwi-lamp-001", 0) == dxh::model::AdapterStatus::kNotSupported);

    const auto moved          = adapter.Discover();
    const auto * curtainMoved = FindDevice(moved, "duwi-curtain-001");
    CHECK(curtainMoved != nullptr);
    if (curtainMoved != nullptr)
    {
        const auto & movedState = StateOf<dxh::model::WindowCoveringState>(*curtainMoved);
        CHECK(movedState.liftPercent100ths == 4000);
        CHECK(movedState.targetLiftPercent100ths == 4000);
    }

    CHECK(adapter.StopWindowCovering("duwi-curtain-001") == dxh::model::AdapterStatus::kOk);
}

void TestMockAdapterSimulation()
{
    dxh::adapters::MockDeviceAdapter adapter;

    const auto before         = adapter.Discover();
    const auto * sensorBefore = FindDevice(before, "duwi-sensor-001");
    CHECK(sensorBefore != nullptr);

    adapter.SimulateToggleAll();
    adapter.SimulateTemperatureDelta(100 + 1);

    const auto after         = adapter.Discover();
    const auto * lamp        = FindDevice(after, "duwi-lamp-001");
    const auto * sensorAfter = FindDevice(after, "duwi-sensor-001");
    CHECK(lamp != nullptr);
    CHECK(sensorAfter != nullptr);

    if (sensorBefore != nullptr && sensorAfter != nullptr)
    {
        const auto & beforeState = StateOf<dxh::model::TemperatureSensorState>(*sensorBefore);
        const auto & afterState  = StateOf<dxh::model::TemperatureSensorState>(*sensorAfter);
        CHECK(afterState.measuredValue != beforeState.measuredValue);
        CHECK(afterState.measuredValue <= afterState.maxMeasuredValue);
        CHECK(afterState.measuredValue >= afterState.minMeasuredValue);
    }
}

} // namespace

int main()
{
    TestStableId();
    TestMockAdapterDiscovery();
    TestMockAdapterCommands();
    TestMockAdapterSimulation();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
