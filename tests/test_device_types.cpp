/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent contract tests for the shared device description model
 * (src/model/DeviceTypes.h): DeviceKindName, the DeviceState variant tag and
 * DeviceDescriptor construction.  No connectedhomeip headers, gn/ninja or
 * CIPD environment required.
 */

#include <cstdio>
#include <string>
#include <variant>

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

} // namespace

int main()
{
    TestDeviceKindsAndStateTags();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
