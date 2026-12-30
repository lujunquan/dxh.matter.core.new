/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the v2 SDK-independent entity model.
 */

#include <cstdio>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "bridge/EndpointIdAllocator.h"
#include "model/EntityTypes.h"
#include "model/UnitConversions.h"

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

using dxh::model::EntityKind;
using dxh::model::EntityState;
using dxh::model::ProfileId;

void TestStableUidFormatting()
{
    dxh::model::StableUid uid{};
    for (size_t i = 0; i < uid.size(); ++i)
    {
        uid[i] = static_cast<uint8_t>(i);
    }

    const std::string text = dxh::model::ToUniqueId(uid);
    CHECK(text.size() == 32);
    CHECK(text == "000102030405060708090A0B0C0D0E0F");

    const auto parsed = dxh::model::StableUidFromUniqueId(text);
    CHECK(parsed.has_value());
    if (parsed)
    {
        CHECK(*parsed == uid);
    }

    CHECK(!dxh::model::StableUidFromUniqueId("0001").has_value());
    CHECK(!dxh::model::StableUidFromUniqueId("000102030405060708090A0B0C0D0E0G").has_value());
    CHECK(dxh::model::StableUidFromUniqueId("000102030405060708090a0b0c0d0e0f").has_value());
}

void TestDeviceProfileMapping()
{
    struct Case
    {
        const char * typeNo;
        const char * subTypeNo;
        ProfileId expected;
    };

    const std::vector<Case> cases = {
        { "1-001", "", ProfileId::kOnOffLight },
        { "1-004", "", ProfileId::kOnOffLight },
        { "3-007", "", ProfileId::kOnOffLight },
        { "1-003", "", ProfileId::kSwitch },
        { "1-006", "", ProfileId::kSwitch },
        { "3-009", "", ProfileId::kSwitch },
        { "1-002", "", ProfileId::kOutlet },
        { "1-005", "", ProfileId::kOutlet },
        { "3-008", "", ProfileId::kOutlet },
        { "3-001", "", ProfileId::kDimmableLight },
        { "3-002", "", ProfileId::kColorTemperatureOnlyLight },
        { "3-003", "", ProfileId::kDimmableColorTemperatureLight },
        { "3-004", "", ProfileId::kColorLight },
        { "3-005", "", ProfileId::kColorLight },
        { "3-006", "", ProfileId::kColorLight },
        { "4-001", "4-001-010", ProfileId::kWindowCoveringBinary },
        { "4-001", "4-001-999", ProfileId::kWindowCoveringPosition },
        { "4-002", "4-002-006", ProfileId::kWindowCoveringBinary },
        { "4-002", "", ProfileId::kWindowCoveringPosition },
        { "4-003", "", ProfileId::kWindowCoveringHorizontalTilt },
        { "4-004", "", ProfileId::kWindowCoveringVerticalTilt },
        { "4-005", "", ProfileId::kWindowOpener },
        { "5-001", "", ProfileId::kThermostat },
        { "5-002", "", ProfileId::kHeater },
        { "5-003", "", ProfileId::kVentilation },
        { "7-001", "", ProfileId::kTemperatureSensor },
        { "7-002", "", ProfileId::kHumiditySensor },
        { "7-003", "", ProfileId::kLightSensor },
        { "7-006", "", ProfileId::kCarbonDioxideSensor },
        { "7-007", "", ProfileId::kAirQualitySensor },
        { "7-008", "", ProfileId::kOccupancySensor },
        { "7-013", "", ProfileId::kOccupancySensor },
        { "7-009", "", ProfileId::kMotionSensor },
        { "7-012", "", ProfileId::kMultiParameterSensor },
        { "6-001", "", ProfileId::kMultiParameterSensor },
        { "6-002", "", ProfileId::kMultiParameterSensor },
        { "6-003", "", ProfileId::kMultiParameterSensor },
        { "6-004", "", ProfileId::kMultiParameterSensor },
        { "6-005", "", ProfileId::kMultiParameterSensor },
        { "9-002", "9-002-004", ProfileId::kRemoteSwitch },
        { "9-002", "9-002-005", ProfileId::kRemoteLight },
        { "9-002", "9-002-002", ProfileId::kRemoteWindow },
        { "9-002", "9-002-003", ProfileId::kRemoteWindow },
        { "9-002", "9-002-012", ProfileId::kRemoteWindow },
        { "9-002", "9-002-013", ProfileId::kRemoteWindow },
    };

    for (const auto & item : cases)
    {
        const auto profile = dxh::model::MapDeviceProfile(item.typeNo, item.subTypeNo);
        CHECK(profile.has_value());
        if (profile)
        {
            CHECK(*profile == item.expected);
        }
        if (profile && *profile != item.expected)
        {
            std::fprintf(stderr, "  mapping %s/%s gave %s, expected %s\n", item.typeNo, item.subTypeNo,
                         dxh::model::ProfileName(*profile), dxh::model::ProfileName(item.expected));
        }
    }

    CHECK(!dxh::model::MapDeviceProfile("", "").has_value());
    CHECK(!dxh::model::MapDeviceProfile("3-777", "").has_value());
    CHECK(!dxh::model::MapDeviceProfile("9-002", "9-002-999").has_value());
    CHECK(!dxh::model::MapDeviceProfile("8-001", "").has_value());
}

void TestGroupProfileMapping()
{
    struct Case
    {
        const char * groupType;
        ProfileId expected;
    };

    const std::vector<Case> cases = {
        { "Light", ProfileId::kDimmableLight },
        { "Color", ProfileId::kColorTemperatureOnlyLight },
        { "LightColor", ProfileId::kDimmableColorTemperatureLight },
        { "RGB", ProfileId::kColorLight },
        { "RGBW", ProfileId::kColorLight },
        { "RGBCW", ProfileId::kColorLight },
        { "Retractable", ProfileId::kWindowCoveringPosition },
        { "Roller", ProfileId::kWindowCoveringPosition },
        { "Blind", ProfileId::kWindowCoveringHorizontalTilt },
        { "VerticalBlind", ProfileId::kWindowCoveringVerticalTilt },
        { "Breaker", ProfileId::kSwitch },
        { "AC", ProfileId::kThermostat },
        { "FH", ProfileId::kHeater },
        { "FA", ProfileId::kOnOffGroup },
    };

    for (const auto & item : cases)
    {
        const auto profile = dxh::model::MapGroupProfile(item.groupType);
        CHECK(profile.has_value());
        if (profile)
        {
            CHECK(*profile == item.expected);
        }
    }

    CHECK(!dxh::model::MapGroupProfile("RGBCWSegment").has_value());
    CHECK(!dxh::model::MapGroupProfile("unknown").has_value());
}

void TestPartialStateMerge()
{
    EntityState current;
    current.onOff             = true;
    current.brightnessPercent = 42;
    current.temperatureCentiC = 2345;

    EntityState patch;
    patch.temperatureCentiC = 2400;

    CHECK(dxh::model::MergeState(current, patch));
    CHECK(current.onOff.has_value());
    CHECK(current.onOff.value());
    CHECK(current.brightnessPercent.has_value());
    CHECK(current.brightnessPercent.value() == 42);
    CHECK(current.temperatureCentiC.has_value());
    CHECK(current.temperatureCentiC.value() == 2400);

    // An empty patch and a patch whose value is unchanged must both be no-ops.
    CHECK(!dxh::model::MergeState(current, EntityState{}));
    EntityState sameTemperature;
    sameTemperature.temperatureCentiC = 2400;
    CHECK(!dxh::model::MergeState(current, sameTemperature));

    // An absent field never writes zero/absent defaults into the current state.
    EntityState patchWithOnlyLift;
    patchWithOnlyLift.liftPercent = 0;
    CHECK(dxh::model::MergeState(current, patchWithOnlyLift));
    CHECK(current.liftPercent.has_value());
    CHECK(current.liftPercent.value() == 0);
    CHECK(current.onOff.has_value());
    CHECK(current.brightnessPercent.has_value());
    CHECK(current.temperatureCentiC.has_value());
}

void TestStateEqualityAndEnums()
{
    EntityState first;
    first.onOff = false;
    first.windowMotion = dxh::model::WindowMotion::kStopped;
    EntityState second = first;
    CHECK(first == second);

    second.brightnessPercent = 0;
    CHECK(!(first == second));

    CHECK(static_cast<uint8_t>(EntityKind::kDevice) == 1);
    CHECK(static_cast<uint8_t>(EntityKind::kGroup) == 2);
    CHECK(static_cast<uint8_t>(dxh::model::HvacMode::kAuto) == 3);
    CHECK(static_cast<uint8_t>(dxh::model::HvacMode::kDry) == 4);
    CHECK(static_cast<uint8_t>(dxh::model::VentilationMode::kAuto) == 1);
    CHECK(static_cast<uint8_t>(dxh::model::VentilationMode::kExhaust) == 2);
    CHECK(static_cast<uint8_t>(dxh::model::VentilationMode::kIndoorLoop) == 3);
    CHECK(static_cast<uint8_t>(dxh::model::AirQualityLevel::kPoor) == 5);
}

void TestMatterUnitConversions()
{
    const auto temp = dxh::model::CelsiusToMatterTemperature(21.234);
    CHECK(temp.has_value());
    CHECK(temp.value_or(0) == 2123);
    CHECK(dxh::model::CelsiusToMatterTemperature(-273.15).value_or(0) == -27315);
    CHECK(dxh::model::CelsiusToMatterTemperature(327.66).value_or(0) == 32766);
    CHECK(!dxh::model::CelsiusToMatterTemperature(-274.0).has_value());
    CHECK(!dxh::model::CelsiusToMatterTemperature(327.67).has_value());

    CHECK(dxh::model::HumidityPercentToMatter(50.006).value_or(0) == 5001);
    CHECK(dxh::model::HumidityPercentToMatter(100.0).value_or(0) == 10000);
    CHECK(!dxh::model::HumidityPercentToMatter(-0.1).has_value());
    CHECK(!dxh::model::HumidityPercentToMatter(100.01).has_value());

    CHECK(dxh::model::BrightnessPercentToMatterLevel(1).value_or(0) == 1);
    CHECK(dxh::model::BrightnessPercentToMatterLevel(50).value_or(0) == 126);
    CHECK(dxh::model::BrightnessPercentToMatterLevel(100).value_or(0) == 254);
    CHECK(!dxh::model::BrightnessPercentToMatterLevel(0).has_value());
    CHECK(!dxh::model::BrightnessPercentToMatterLevel(101).has_value());

    CHECK(dxh::model::HueDegreesToMatter(180).value_or(0) == 127);
    CHECK(dxh::model::HueDegreesToMatter(360).value_or(1) == 0);
    CHECK(dxh::model::HueDegreesToMatter(0).value_or(1) == 0);
    CHECK(!dxh::model::HueDegreesToMatter(361).has_value());
    CHECK(dxh::model::SaturationPercentToMatter(100).value_or(0) == 254);
    CHECK(dxh::model::SaturationPercentToMatter(50).value_or(0) == 127);
    CHECK(!dxh::model::SaturationPercentToMatter(101).has_value());

    CHECK(dxh::model::KelvinToMatterMired(6500).value_or(0) == 154);
    CHECK(dxh::model::KelvinToMatterMired(2700).value_or(0) == 371);
    CHECK(!dxh::model::KelvinToMatterMired(0).has_value());
    CHECK(!dxh::model::KelvinToMatterMired(10).has_value());
    CHECK(!dxh::model::KelvinToMatterMired(1).has_value());
    CHECK(dxh::model::MatterMiredToKelvin(154).value_or(0) == 6500);
    CHECK(!dxh::model::MatterMiredToKelvin(0).has_value());
    CHECK(dxh::model::MatterMiredToKelvin(65279).has_value());
    CHECK(!dxh::model::MatterMiredToKelvin(65280).has_value());

    CHECK(dxh::model::OpenPercentToMatterLift(0).value_or(0) == 10000);
    CHECK(dxh::model::OpenPercentToMatterLift(100).value_or(1) == 0);
    CHECK(dxh::model::OpenPercentToMatterLift(25).value_or(0) == 7500);
    CHECK(dxh::model::MatterLiftToOpenPercent(7500).value_or(0) == 25);
    CHECK(dxh::model::MatterLiftToOpenPercent(10000).value_or(1) == 0);
    CHECK(dxh::model::MatterLiftToOpenPercent(0).value_or(0) == 100);
    CHECK(!dxh::model::MatterLiftToOpenPercent(10001).has_value());

    CHECK(dxh::model::IlluminanceLuxToMatter(0.0).value_or(1) == 0);
    CHECK(dxh::model::IlluminanceLuxToMatter(0.5).value_or(1) == 0);
    CHECK(dxh::model::IlluminanceLuxToMatter(1.0).value_or(0) == 1);
    CHECK(dxh::model::IlluminanceLuxToMatter(10.0).value_or(0) == 10001);
    CHECK(dxh::model::IlluminanceLuxToMatter(100000.0).value_or(0) == 50001);
    CHECK(!dxh::model::IlluminanceLuxToMatter(-1.0).has_value());

    const auto good = dxh::model::AirQualityLevelToMatter(dxh::model::AirQualityLevel::kGood);
    CHECK(good.has_value());
    CHECK(good.value_or(dxh::model::MatterAirQuality{}).value == 2);
    CHECK(good.value_or(dxh::model::MatterAirQuality{}).requiresFair);
    CHECK(!good.value_or(dxh::model::MatterAirQuality{}).requiresModerate);

    const auto poor = dxh::model::AirQualityLevelToMatter(dxh::model::AirQualityLevel::kPoor);
    CHECK(poor.value_or(dxh::model::MatterAirQuality{}).value == 5);
    CHECK(poor.value_or(dxh::model::MatterAirQuality{}).requiresVeryPoor);
    CHECK(dxh::model::AirQualityLevelToMatter(dxh::model::AirQualityLevel::kUnknown)
              .value_or(dxh::model::MatterAirQuality{})
              .value == 0);

    CHECK(dxh::model::IaqValueToAirQualityLevel(0.0).value_or(dxh::model::AirQualityLevel::kUnknown) ==
          dxh::model::AirQualityLevel::kExcellent);
    CHECK(dxh::model::IaqValueToAirQualityLevel(1.2).value_or(dxh::model::AirQualityLevel::kUnknown) ==
          dxh::model::AirQualityLevel::kGood);
    CHECK(dxh::model::IaqValueToAirQualityLevel(2.4).value_or(dxh::model::AirQualityLevel::kUnknown) ==
          dxh::model::AirQualityLevel::kFair);
    CHECK(dxh::model::IaqValueToAirQualityLevel(4.0).value_or(dxh::model::AirQualityLevel::kUnknown) ==
          dxh::model::AirQualityLevel::kInferior);
    CHECK(dxh::model::IaqValueToAirQualityLevel(6.0).value_or(dxh::model::AirQualityLevel::kUnknown) ==
          dxh::model::AirQualityLevel::kPoor);
    CHECK(!dxh::model::IaqValueToAirQualityLevel(-1.0).has_value());
}

dxh::model::StableUid TestUid(uint32_t number)
{
    dxh::model::StableUid uid{};
    uid[0] = 0xA5;
    uid[12] = static_cast<uint8_t>((number >> 24) & 0xFF);
    uid[13] = static_cast<uint8_t>((number >> 16) & 0xFF);
    uid[14] = static_cast<uint8_t>((number >> 8) & 0xFF);
    uid[15] = static_cast<uint8_t>(number & 0xFF);
    return uid;
}

void TestEndpointIdAllocator()
{
    using Allocator = dxh::bridge::EndpointIdAllocator;

    Allocator allocator;
    CHECK(allocator.Acquire(dxh::model::StableUid{}).error == Allocator::Error::kInvalidUid);
    for (uint32_t i = 0; i < 255; ++i)
    {
        const auto result = allocator.Acquire(TestUid(i));
        CHECK(result.error == Allocator::Error::kNone);
        CHECK(result.isNew);
        CHECK(result.endpointId == 3 + i);
    }
    CHECK(allocator.ActiveCount() == 255);
    CHECK(allocator.AssignedCount() == 255);

    const auto full = allocator.Acquire(TestUid(999));
    CHECK(full.error == Allocator::Error::kCapacityExhausted);
    CHECK(allocator.ActiveCount() == 255);

    // Re-obtaining an already active id is idempotent.
    const auto same = allocator.Acquire(TestUid(20));
    CHECK(same.error == Allocator::Error::kNone);
    CHECK(!same.isNew);
    CHECK(same.endpointId == 23);

    CHECK(allocator.Release(TestUid(20)));
    CHECK(allocator.ActiveCount() == 254);
    CHECK(!allocator.IsActive(TestUid(20)));
    CHECK(allocator.Lookup(TestUid(20)).value_or(0) == 23);

    // Same stableUid re-acquired gets its old endpointId; a different one
    // gets the next never-used id and must not inherit the freed id.
    const auto reacquired = allocator.Acquire(TestUid(20));
    CHECK(reacquired.endpointId == 23);
    CHECK(!reacquired.isNew);
    allocator.Release(TestUid(20));
    const auto next = allocator.Acquire(TestUid(255));
    CHECK(next.error == Allocator::Error::kNone);
    CHECK(next.isNew);
    CHECK(next.endpointId == 258);
    CHECK(next.endpointId != 23);
    CHECK(allocator.ActiveCount() == 255);
    CHECK(!allocator.Release(TestUid(9999)));

    // A small id-space can be exhausted independently of active capacity.
    Allocator tiny(10, 0xFFFD, 0xFFFE);
    CHECK(tiny.Acquire(TestUid(5000)).endpointId == 0xFFFD);
    CHECK(tiny.Acquire(TestUid(5001)).endpointId == 0xFFFE);
    CHECK(tiny.Acquire(TestUid(5002)).error == Allocator::Error::kIdSpaceExhausted);

    // Recovery from persisted publication rows.
    Allocator restored(3);
    CHECK(restored.Restore(TestUid(7000), 300, true) == Allocator::RestoreResult::kOk);
    CHECK(restored.Restore(TestUid(7001), 301, false) == Allocator::RestoreResult::kOk);
    CHECK(restored.Restore(dxh::model::StableUid{}, 303, true) == Allocator::RestoreResult::kInvalidUid);
    CHECK(restored.ActiveCount() == 1);
    CHECK(restored.NextEndpointId() == 302);
    CHECK(restored.Restore(TestUid(7000), 302, true) == Allocator::RestoreResult::kDuplicateUid);
    CHECK(restored.Restore(TestUid(7002), 300, false) == Allocator::RestoreResult::kDuplicateId);
    CHECK(restored.Restore(TestUid(7003), 2, true) == Allocator::RestoreResult::kInvalidId);

    restored.ResetForFactoryReset();
    CHECK(restored.ActiveCount() == 0);
    CHECK(restored.AssignedCount() == 0);
    CHECK(restored.Acquire(TestUid(8000)).endpointId == 3);
}

} // namespace

int main()
{
    TestStableUidFormatting();
    TestDeviceProfileMapping();
    TestGroupProfileMapping();
    TestPartialStateMerge();
    TestStateEqualityAndEnums();
    TestMatterUnitConversions();
    TestEndpointIdAllocator();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
