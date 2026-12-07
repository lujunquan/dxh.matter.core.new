/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "MockDeviceAdapter.h"

#include <algorithm>

namespace dxh::adapters {

namespace {

constexpr int16_t kMinTemperature = -4000; // -40.00 C
constexpr int16_t kMaxTemperature = 12500; // 125.00 C

constexpr uint16_t kWindowCoveringOpen   = 0;
constexpr uint16_t kWindowCoveringClosed = 10000;

model::DeviceDescriptor MakeOnOffLight(const char * physicalId, const char * name, const char * location, bool on)
{
    model::DeviceDescriptor descriptor;
    descriptor.physicalId      = physicalId;
    descriptor.name            = name;
    descriptor.location        = location;
    descriptor.kind            = model::DeviceKind::kOnOffLight;
    descriptor.state.reachable = true;
    descriptor.state.onOff     = on;
    return descriptor;
}

model::DeviceDescriptor MakeTemperatureSensor(const char * physicalId, const char * name, const char * location,
                                              int16_t measuredValue)
{
    model::DeviceDescriptor descriptor;
    descriptor.physicalId             = physicalId;
    descriptor.name                   = name;
    descriptor.location               = location;
    descriptor.kind                   = model::DeviceKind::kTemperatureSensor;
    descriptor.state.reachable        = true;
    descriptor.state.measuredValue    = measuredValue;
    descriptor.state.minMeasuredValue = kMinTemperature;
    descriptor.state.maxMeasuredValue = kMaxTemperature;
    return descriptor;
}

model::DeviceDescriptor MakeWindowCovering(const char * physicalId, const char * name, const char * location,
                                           uint16_t liftPercent100ths)
{
    model::DeviceDescriptor descriptor;
    descriptor.physicalId                    = physicalId;
    descriptor.name                          = name;
    descriptor.location                      = location;
    descriptor.kind                          = model::DeviceKind::kWindowCovering;
    descriptor.state.reachable               = true;
    descriptor.state.liftPercent100ths       = liftPercent100ths;
    descriptor.state.targetLiftPercent100ths = liftPercent100ths;
    descriptor.state.windowCoveringMotion    = model::WindowCoveringMotion::kStopped;
    return descriptor;
}

} // namespace

MockDeviceAdapter::MockDeviceAdapter()
{
    mDevices.push_back(MakeOnOffLight("duwi-lamp-001", "DUWI Lamp 1", "Living Room", false));
    mDevices.push_back(MakeOnOffLight("duwi-lamp-002", "DUWI Lamp 2", "Bedroom", true));
    mDevices.push_back(MakeTemperatureSensor("duwi-sensor-001", "DUWI Temperature 1", "Living Room", 2150));
    mDevices.push_back(MakeWindowCovering("duwi-curtain-001", "DUWI Curtain 1", "Living Room", kWindowCoveringOpen));
}

std::vector<model::DeviceDescriptor> MockDeviceAdapter::Discover()
{
    return mDevices;
}

model::AdapterStatus MockDeviceAdapter::SetOnOff(const std::string & physicalId, bool on)
{
    auto * device = Find(physicalId);
    if (device == nullptr)
    {
        return model::AdapterStatus::kNotFound;
    }
    if (device->kind != model::DeviceKind::kOnOffLight)
    {
        return model::AdapterStatus::kNotSupported;
    }
    if (!device->state.reachable)
    {
        return model::AdapterStatus::kTransportError;
    }

    device->state.onOff = on;
    Notify(*device);
    return model::AdapterStatus::kOk;
}

model::AdapterStatus MockDeviceAdapter::SetWindowCoveringPosition(const std::string & physicalId, uint16_t percent100ths)
{
    auto * device = Find(physicalId);
    if (device == nullptr)
    {
        return model::AdapterStatus::kNotFound;
    }
    if (device->kind != model::DeviceKind::kWindowCovering)
    {
        return model::AdapterStatus::kNotSupported;
    }
    if (!device->state.reachable)
    {
        return model::AdapterStatus::kTransportError;
    }

    const uint16_t target                 = std::min<uint16_t>(percent100ths, kWindowCoveringClosed);
    device->state.targetLiftPercent100ths = target;

    if (target == device->state.liftPercent100ths)
    {
        device->state.windowCoveringMotion = model::WindowCoveringMotion::kStopped;
        return model::AdapterStatus::kOk;
    }

    // The mock moves instantly. A real adapter will report intermediate
    // positions and kOpening/kClosing before reaching the target.
    device->state.liftPercent100ths    = target;
    device->state.windowCoveringMotion = model::WindowCoveringMotion::kStopped;
    Notify(*device);
    return model::AdapterStatus::kOk;
}

model::AdapterStatus MockDeviceAdapter::StopWindowCovering(const std::string & physicalId)
{
    auto * device = Find(physicalId);
    if (device == nullptr)
    {
        return model::AdapterStatus::kNotFound;
    }
    if (device->kind != model::DeviceKind::kWindowCovering)
    {
        return model::AdapterStatus::kNotSupported;
    }
    if (!device->state.reachable)
    {
        return model::AdapterStatus::kTransportError;
    }

    const bool changed = device->state.windowCoveringMotion != model::WindowCoveringMotion::kStopped ||
        device->state.targetLiftPercent100ths != device->state.liftPercent100ths;

    device->state.targetLiftPercent100ths = device->state.liftPercent100ths;
    device->state.windowCoveringMotion    = model::WindowCoveringMotion::kStopped;

    if (changed)
    {
        Notify(*device);
    }
    return model::AdapterStatus::kOk;
}

void MockDeviceAdapter::SimulateToggleAll()
{
    for (auto & device : mDevices)
    {
        if (device.kind != model::DeviceKind::kOnOffLight)
        {
            continue;
        }
        device.state.onOff = !device.state.onOff;
        Notify(device);
    }
}

void MockDeviceAdapter::SimulateTemperatureDelta(int16_t delta)
{
    for (auto & device : mDevices)
    {
        if (device.kind != model::DeviceKind::kTemperatureSensor)
        {
            continue;
        }
        const int32_t updated      = static_cast<int32_t>(device.state.measuredValue) + delta;
        device.state.measuredValue = static_cast<int16_t>(std::clamp(updated, static_cast<int32_t>(device.state.minMeasuredValue),
                                                                     static_cast<int32_t>(device.state.maxMeasuredValue)));
        Notify(device);
    }
}

void MockDeviceAdapter::SimulateFirstTemperatureSensorReachability(bool reachable)
{
    for (auto & device : mDevices)
    {
        if (device.kind != model::DeviceKind::kTemperatureSensor)
        {
            continue;
        }
        device.state.reachable = reachable;
        Notify(device);
        return;
    }
}

model::DeviceDescriptor * MockDeviceAdapter::Find(const std::string & physicalId)
{
    for (auto & device : mDevices)
    {
        if (device.physicalId == physicalId)
        {
            return &device;
        }
    }
    return nullptr;
}

void MockDeviceAdapter::Notify(const model::DeviceDescriptor & descriptor)
{
    if (mCallback)
    {
        mCallback(descriptor);
    }
}

} // namespace dxh::adapters
