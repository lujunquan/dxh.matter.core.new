/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Portions of this file are derived from the Matter SDK bridge example
 * (examples/bridge-app/linux/Device.cpp), Copyright (c) 2021-2022 Project
 * CHIP Authors, licensed under Apache-2.0.
 */

#include "BridgedDevice.h"

#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/CommandHandlerInterfaceRegistry.h>
#include <app/clusters/basic-information/CodegenIntegration.h>
#include <app/clusters/fan-control-server/CodegenIntegration.h>
#include <app/clusters/relative-humidity-measurement-server/CodegenIntegration.h>
#include <app/clusters/temperature-measurement-server/CodegenIntegration.h>
#include <app/clusters/window-covering-server/WindowCoveringCluster.h>
#include <app/reporting/reporting.h>
#include <data-model-providers/codegen/CodegenDataModelProvider.h>
#include <lib/support/BitMask.h>
#include <lib/support/CHIPMemString.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/DefaultTimerDelegate.h>

#include <algorithm>
#include <utility>
#include <variant>

#include "BridgedAttributeAccess.h"
#include "model/UnitConversions.h"

using namespace chip;
using namespace chip::app::Clusters;
using chip::Protocols::InteractionModel::Status;

namespace dxh::bridge {

namespace {

// Forwards ConfigurationVersion increases to the device's Basic Information
// cluster, as required for bridged devices that use codegen data model
// clusters.
class BridgeConfigurationVersionDelegate : public chip::app::Clusters::ConfigurationVersionDelegate
{
public:
    CHIP_ERROR IncreaseConfigurationVersion() override
    {
        auto * cluster = app::Clusters::BasicInformation::GetClusterInstance();
        VerifyOrReturnError(cluster != nullptr, CHIP_ERROR_NOT_FOUND);
        return cluster->IncreaseConfigurationVersion();
    }
};

BridgeConfigurationVersionDelegate gConfigurationVersionDelegate;

constexpr uint16_t kPercent100thsClosed    = 10000;
constexpr uint8_t kConfigStatusOperational = 0x01;

uint16_t ClampPercent100ths(uint16_t value)
{
    return std::min(value, kPercent100thsClosed);
}

bool OnOffStateFromDescriptor(const model::DeviceDescriptor & descriptor)
{
    if (const auto * state = std::get_if<model::OnOffLightState>(&descriptor.state))
    {
        return state->onOff;
    }
    if (const auto * state = std::get_if<model::SwitchState>(&descriptor.state))
    {
        return state->onOff;
    }
    if (const auto * state = std::get_if<model::OutletState>(&descriptor.state))
    {
        return state->onOff;
    }
    if (const auto * state = std::get_if<model::OnOffGroupState>(&descriptor.state))
    {
        return state->onOff;
    }
    return false;
}

WindowCovering::OperationalState ToOperationalState(model::WindowCoveringMotion motion)
{
    switch (motion)
    {
    case model::WindowCoveringMotion::kOpening:
        return WindowCovering::OperationalState::MovingUpOrOpen;
    case model::WindowCoveringMotion::kClosing:
        return WindowCovering::OperationalState::MovingDownOrClose;
    case model::WindowCoveringMotion::kStopped:
        break;
    }
    return WindowCovering::OperationalState::Stall;
}

} // namespace

BridgedDevice::BridgedDevice(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    mPhysicalId(descriptor.physicalId), mLocation(descriptor.location), mKind(model::KindOf(descriptor.state)),
    mInitialReachable(descriptor.reachable)
{
    Platform::CopyString(mName, descriptor.name.c_str());
    if (uniqueId.size() > kUniqueIdSize)
    {
        uniqueId.resize(kUniqueIdSize);
    }
    Platform::CopyString(mUniqueId, uniqueId.c_str());
}

CHIP_ERROR BridgedDevice::Unregister()
{
    if (!mBridgedDevice.IsConstructed())
    {
        return CHIP_NO_ERROR;
    }

    const CHIP_ERROR err = chip::app::CodegenDataModelProvider::Instance().Registry().Unregister(&mBridgedDevice.Cluster());
    mBridgedDevice.Destroy();
    return err;
}

Status BridgedDevice::OnNodeLabelChanged(const std::string & newNodeLabel)
{
    if (mName == newNodeLabel)
    {
        return Status::Success;
    }
    Platform::CopyString(mName, newNodeLabel.c_str());
    // The Bridged Device Basic Information cluster reports its own attribute
    // changes, so no explicit reporting callback is needed here.
    return Status::Success;
}

chip::app::ServerClusterRegistration &
BridgedDevice::CreateBridgedDeviceInfo(chip::EndpointId endpointId,
                                       chip::app::Clusters::BridgedDeviceBasicInformationCluster::MutableData && mutableData,
                                       chip::app::Clusters::BridgedDeviceBasicInformationCluster::FixedData && fixedData)
{
    VerifyOrDie(!mBridgedDevice.IsConstructed());

    static chip::app::DefaultTimerDelegate timerDelegate;

    const uint32_t version = mutableData.configurationVersion.has_value() ? mutableData.configurationVersion->version : 1;
    mutableData.configurationVersion.emplace(chip::app::Clusters::BridgedDeviceBasicInformationCluster::Versioning{
        .version = version, .delegate = gConfigurationVersionDelegate });

    mBridgedDevice.Create(
        endpointId, std::move(mutableData), std::move(fixedData),
        chip::app::Clusters::BridgedDeviceBasicInformationCluster::Context{ .delegate = *this, .timerDelegate = timerDelegate });
    return mBridgedDevice.Registration();
}

bool BridgedDevice::IsReachable()
{
    return mBridgedDevice.IsConstructed() && mBridgedDevice.Cluster().GetReachable();
}

void BridgedDevice::SetReachable(bool reachable)
{
    VerifyOrReturn(mBridgedDevice.IsConstructed());
    VerifyOrReturn(mBridgedDevice.Cluster().GetReachable() != reachable);

    mBridgedDevice.Cluster().SetReachable(reachable);
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: %s", mName, reachable ? "ONLINE" : "OFFLINE");
    OnReachabilityChanged(reachable);
}

void BridgedDevice::SetName(const char * name)
{
    if (name == nullptr)
    {
        return;
    }
    Platform::CopyString(mName, name);
    if (mBridgedDevice.IsConstructed())
    {
        mBridgedDevice.Cluster().SetNodeLabel(CharSpan::fromCharString(mName));
    }
}

void BridgedDevice::SetLocation(std::string location)
{
    if (mLocation == location)
    {
        return;
    }
    mLocation = std::move(location);
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: location=\"%s\"", mName, mLocation.c_str());
}

uint32_t BridgedDevice::GetConfigurationVersion()
{
    VerifyOrReturnValue(mBridgedDevice.IsConstructed(), 1);
    return mBridgedDevice.Cluster().GetConfigurationVersion().value_or(1);
}

void BridgedDevice::IncreaseConfigurationVersion()
{
    VerifyOrReturn(mBridgedDevice.IsConstructed());
    LogErrorOnFailure(mBridgedDevice.Cluster().IncreaseConfigurationVersion());
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: configuration version=%u", mName, GetConfigurationVersion());
}

BridgedOnOffDevice::BridgedOnOffDevice(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId)), mOn(OnOffStateFromDescriptor(descriptor))
{}

void BridgedOnOffDevice::ApplyOnOff(bool on)
{
    if (mOn == on)
    {
        return;
    }
    mOn = on;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: %s", mName, on ? "ON" : "OFF");

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedDimmableLight::BridgedDimmableLight(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    const auto & state = std::get<model::DimmableLightState>(descriptor.state);
    mOn                = state.onOff;
    if (state.currentLevel.has_value())
    {
        mCurrentLevel = std::clamp<uint8_t>(*state.currentLevel, 1, 254);
    }
}

void BridgedDimmableLight::ApplyOnOff(bool on)
{
    if (mOn == on)
    {
        return;
    }
    mOn = on;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: %s", mName, on ? "ON" : "OFF");

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedDimmableLight::ApplyCurrentLevel(std::optional<uint8_t> level)
{
    if (!level.has_value())
    {
        // Canonical brightness 0 %: OnOff carries the off state and the last
        // valid CurrentLevel stays untouched.
        return;
    }
    const uint8_t clamped = std::clamp<uint8_t>(*level, 1, 254);
    if (clamped == mCurrentLevel)
    {
        return;
    }
    mCurrentLevel = clamped;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: current level=%u", mName, mCurrentLevel);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedColorTemperatureLight::BridgedColorTemperatureLight(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    if (const auto * state = std::get_if<model::DimmableColorTemperatureLightState>(&descriptor.state))
    {
        mHasLevel = true;
        mOn       = state->onOff;
        if (state->currentLevel.has_value())
        {
            mCurrentLevel = std::clamp<uint8_t>(*state->currentLevel, 1, 254);
        }
        mColorTemperatureMireds = state->colorTemperatureMireds;
        return;
    }

    const auto & state      = std::get<model::ColorTemperatureOnlyLightState>(descriptor.state);
    mOn                     = state.onOff;
    mColorTemperatureMireds = state.colorTemperatureMireds;
}

void BridgedColorTemperatureLight::ApplyOnOff(bool on)
{
    if (mOn == on)
    {
        return;
    }
    mOn = on;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: %s", mName, on ? "ON" : "OFF");

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedColorTemperatureLight::ApplyCurrentLevel(std::optional<uint8_t> level)
{
    if (!mHasLevel || !level.has_value())
    {
        return;
    }
    const uint8_t clamped = std::clamp<uint8_t>(*level, 1, 254);
    if (clamped == mCurrentLevel)
    {
        return;
    }
    mCurrentLevel = clamped;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: current level=%u", mName, mCurrentLevel);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedColorTemperatureLight::ApplyColorTemperatureMireds(uint16_t mireds)
{
    if (mireds == mColorTemperatureMireds)
    {
        return;
    }
    mColorTemperatureMireds = mireds;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: color temperature=%u mireds", mName, mColorTemperatureMireds);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedColorLight::BridgedColorLight(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    const auto & state = std::get<model::ColorLightState>(descriptor.state);
    mOn                = state.onOff;
    if (state.currentLevel.has_value())
    {
        mCurrentLevel = std::clamp<uint8_t>(*state.currentLevel, 1, 254);
    }
    mCurrentHue        = state.hue;
    mCurrentSaturation = state.saturation;
    mCurrentX          = state.currentX;
    mCurrentY          = state.currentY;
}

void BridgedColorLight::ApplyOnOff(bool on)
{
    if (mOn == on)
    {
        return;
    }
    mOn = on;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: %s", mName, on ? "ON" : "OFF");

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedColorLight::ApplyCurrentLevel(std::optional<uint8_t> level)
{
    if (!level.has_value())
    {
        // 0 % brightness -> OnOff=false; keep the last valid level.
        return;
    }
    const uint8_t clamped = std::clamp<uint8_t>(*level, 1, 254);
    if (clamped == mCurrentLevel)
    {
        return;
    }
    mCurrentLevel = clamped;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: current level=%u", mName, mCurrentLevel);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedColorLight::ApplyColor(uint8_t hue, uint8_t saturation, uint16_t currentX, uint16_t currentY)
{
    if (hue == mCurrentHue && saturation == mCurrentSaturation && currentX == mCurrentX && currentY == mCurrentY)
    {
        return;
    }
    mCurrentHue        = hue;
    mCurrentSaturation = saturation;
    mCurrentX          = currentX;
    mCurrentY          = currentY;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: color hue=%u saturation=%u x=%u y=%u", mName, mCurrentHue,
                    mCurrentSaturation, mCurrentX, mCurrentY);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedThermostat::BridgedThermostat(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    if (const auto * state = std::get_if<model::ThermostatState>(&descriptor.state))
    {
        mHvacMode                = state->hvacMode;
        mTargetTemperatureCentiC = state->targetTemperatureCentiC;
        mLocalTemperatureCentiC  = state->localTemperatureCentiC;
        return;
    }
    const auto & state       = std::get<model::HeaterState>(descriptor.state);
    mHvacMode                = state.hvacMode;
    mTargetTemperatureCentiC = state.targetTemperatureCentiC;
    mLocalTemperatureCentiC  = state.localTemperatureCentiC;
}

void BridgedThermostat::ApplyHvacMode(model::HvacMode mode)
{
    if (mHvacMode == mode)
    {
        return;
    }
    mHvacMode = mode;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: hvacMode=%u", mName, static_cast<unsigned>(mHvacMode));

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedThermostat::ApplyTargetTemperatureCentiC(int16_t target)
{
    if (mTargetTemperatureCentiC == target)
    {
        return;
    }
    mTargetTemperatureCentiC = target;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: target temperature=%d", mName, mTargetTemperatureCentiC);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedThermostat::ApplyLocalTemperatureCentiC(std::optional<int16_t> localTemperature)
{
    if (mLocalTemperatureCentiC == localTemperature)
    {
        return;
    }
    mLocalTemperatureCentiC = localTemperature;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: local temperature=%s", mName,
                    mLocalTemperatureCentiC.has_value() ? "value" : "null");

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedVentilation::BridgedVentilation(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId)), FanControl::Delegate(chip::kInvalidEndpointId)
{
    const auto & state = std::get<model::VentilationState>(descriptor.state);
    mOn                = state.onOff;
    mVentilationMode   = state.ventilationMode;
}

void BridgedVentilation::ApplyState(bool on, model::VentilationMode ventilationMode)
{
    const bool changed = (mOn != on) || (mVentilationMode != ventilationMode);
    mOn                = on;
    mVentilationMode   = ventilationMode;

    const EndpointId endpoint = GetEndpointId();
    if (endpoint != kInvalidEndpointId)
    {
        auto * fan = FanControl::FindClusterOnEndpoint(endpoint);
        if (fan != nullptr)
        {
            // Setting the code-driven FanControl attributes must not be
            // mistaken for a controller command (OnFanDriveStateChanged).
            mApplyingHostState = true;
            if (!on)
            {
                (void) fan->SetFanMode(FanControl::FanModeEnum::kOff);
                (void) fan->SetPercentCurrent(0);
            }
            else if (ventilationMode == model::VentilationMode::kAuto)
            {
                (void) fan->SetFanMode(FanControl::FanModeEnum::kAuto);
                (void) fan->SetPercentCurrent(100);
            }
            else
            {
                (void) fan->SetFanMode(FanControl::FanModeEnum::kHigh);
                (void) fan->SetPercentSetting(chip::app::DataModel::MakeNullable<chip::Percent>(100));
                (void) fan->SetPercentCurrent(100);
            }
            mApplyingHostState = false;

            const chip::app::DataModel::Nullable<chip::Percent> percentSetting = fan->GetPercentSetting();
            ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: fan mode=%u sequence=%u percentSetting=%d percentCurrent=%u",
                            mName, static_cast<unsigned>(fan->GetFanMode()),
                            static_cast<unsigned>(fan->GetFanModeSequence()),
                            percentSetting.IsNull() ? -1 : static_cast<int>(percentSetting.Value()),
                            static_cast<unsigned>(fan->GetPercentCurrent()));
        }
    }

    if (changed && mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedVentilation::InitializeMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint != kInvalidEndpointId)
    {
        FanControl::SetDefaultDelegate(endpoint, this);
        // The initial host state must reach the code-driven FanControl cluster
        // (ApplyState is only called on later host record updates).
        ApplyState(mOn, mVentilationMode);
    }
}

void BridgedVentilation::ShutdownMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint != kInvalidEndpointId)
    {
        FanControl::SetDefaultDelegate(endpoint, nullptr);
    }
}

chip::Protocols::InteractionModel::Status BridgedVentilation::HandleStep(FanControl::StepDirectionEnum aDirection, bool aWrap,
                                                                          bool aLowestOff)
{
    (void) aDirection;
    (void) aWrap;
    (void) aLowestOff;
    // Step feature is not declared (FeatureMap = AUT only).
    return Status::Failure;
}

void BridgedVentilation::OnFanDriveStateChanged(const FanControl::FanDriveState & newState)
{
    if (mApplyingHostState)
    {
        return;
    }

    bool on = false;
    std::optional<model::VentilationMode> mode;
    switch (newState.mode)
    {
    case FanControl::FanModeEnum::kOff:
        on = false;
        break;
    case FanControl::FanModeEnum::kAuto:
        on   = true;
        mode = model::VentilationMode::kAuto;
        break;
    case FanControl::FanModeEnum::kLow:
    case FanControl::FanModeEnum::kMedium:
    case FanControl::FanModeEnum::kHigh:
    case FanControl::FanModeEnum::kOn:
    case FanControl::FanModeEnum::kSmart:
        on   = true;
        mode = model::VentilationMode::kManual;
        break;
    default:
        return;
    }

    (void) ForwardVentilationWrite(*this, on, mode);
}

BridgedTemperatureSensor::BridgedTemperatureSensor(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    const auto & state = std::get<model::TemperatureSensorState>(descriptor.state);
    mMinMeasuredValue  = state.minMeasuredValue;
    mMaxMeasuredValue  = state.maxMeasuredValue;
    mMeasuredValue     = std::clamp(state.measuredValue, state.minMeasuredValue, state.maxMeasuredValue);
}

void BridgedTemperatureSensor::ApplyMeasuredValue(int16_t measuredValue)
{
    const int16_t clamped = std::clamp(measuredValue, mMinMeasuredValue, mMaxMeasuredValue);
    if (clamped == mMeasuredValue)
    {
        return;
    }
    mMeasuredValue = clamped;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: measured value=%d", mName, mMeasuredValue);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedHumiditySensor::BridgedHumiditySensor(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    mMeasuredValue = std::get<model::HumiditySensorState>(descriptor.state).measuredValue;
}

void BridgedHumiditySensor::ApplyMeasuredValue(uint16_t measuredValue)
{
    const uint16_t clamped = std::min<uint16_t>(measuredValue, kMaxMeasuredValue);
    if (clamped == mMeasuredValue)
    {
        return;
    }
    mMeasuredValue = clamped;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: measured humidity=%u", mName, mMeasuredValue);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedLightSensor::BridgedLightSensor(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    mMeasuredValue = std::get<model::LightSensorState>(descriptor.state).measuredValue;
}

void BridgedLightSensor::ApplyMeasuredValue(uint16_t measuredValue)
{
    const uint16_t clamped = std::min<uint16_t>(measuredValue, kMaxMeasuredValue);
    if (clamped == mMeasuredValue)
    {
        return;
    }
    mMeasuredValue = clamped;
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: measured illuminance=%u", mName, mMeasuredValue);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedAirQualitySensor::BridgedAirQualitySensor(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    mAirQuality = std::get<model::AirQualitySensorState>(descriptor.state).airQuality;
}

void BridgedAirQualitySensor::InitializeMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint == kInvalidEndpointId)
    {
        return;
    }

    // C-11 can map to Matter values 2 (Fair), 3 (Moderate) and 5 (VeryPoor).
    chip::BitMask<AirQuality::Feature, uint32_t> features(AirQuality::Feature::kFair, AirQuality::Feature::kModerate,
                                                           AirQuality::Feature::kVeryPoor);
    mCluster = std::make_unique<AirQuality::Instance>(endpoint, features);
    LogErrorOnFailure(mCluster->Init());
    const chip::Protocols::InteractionModel::Status status =
        mCluster->UpdateAirQuality(static_cast<AirQuality::AirQualityEnum>(mAirQuality));
    if (status != chip::Protocols::InteractionModel::Status::Success)
    {
        ChipLogError(DeviceLayer, "BridgedDevice[%s]: air quality update rejected (status %u)", mName, static_cast<unsigned>(status));
    }
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: air quality=%u", mName, static_cast<unsigned>(mCluster->GetAirQuality()));
}

void BridgedAirQualitySensor::ShutdownMatterClusters()
{
    mCluster.reset();
}

void BridgedAirQualitySensor::ApplyAirQuality(uint8_t airQuality)
{
    if (mAirQuality == airQuality)
    {
        return;
    }
    mAirQuality = airQuality;
    if (mCluster != nullptr)
    {
        (void) mCluster->UpdateAirQuality(static_cast<AirQuality::AirQualityEnum>(mAirQuality));
    }
    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedCarbonDioxideSensor::BridgedCarbonDioxideSensor(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    const auto & state = std::get<model::CarbonDioxideSensorState>(descriptor.state);
    mCo2Ppm            = state.co2Ppm;
    mAirQuality        = state.airQuality;
}

void BridgedCarbonDioxideSensor::InitializeMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint == kInvalidEndpointId)
    {
        return;
    }

    // C-07 derives only Good(1) / Poor(4): no optional AirQuality feature bits.
    chip::BitMask<AirQuality::Feature, uint32_t> noExtraFeatures;
    mAirQualityCluster = std::make_unique<AirQuality::Instance>(endpoint, noExtraFeatures);
    LogErrorOnFailure(mAirQualityCluster->Init());
    (void) mAirQualityCluster->UpdateAirQuality(static_cast<AirQuality::AirQualityEnum>(mAirQuality));

    mCo2Cluster = std::make_unique<Co2Cluster>(endpoint, CarbonDioxideConcentrationMeasurement::Id,
                                               ConcentrationMeasurement::MeasurementMediumEnum::kAir,
                                               ConcentrationMeasurement::MeasurementUnitEnum::kPpm);
    (void) mCo2Cluster->SetMinMeasuredValue(chip::app::DataModel::MakeNullable(0.0f));
    (void) mCo2Cluster->SetMaxMeasuredValue(chip::app::DataModel::MakeNullable(10000.0f));
    LogErrorOnFailure(mCo2Cluster->Init());
    (void) mCo2Cluster->SetMeasuredValue(chip::app::DataModel::MakeNullable(mCo2Ppm));
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: air quality=%u co2=%.1f ppm", mName,
                    static_cast<unsigned>(mAirQualityCluster->GetAirQuality()), static_cast<double>(mCo2Ppm));
}

void BridgedCarbonDioxideSensor::ShutdownMatterClusters()
{
    mCo2Cluster.reset();
    mAirQualityCluster.reset();
}

void BridgedCarbonDioxideSensor::ApplyState(float co2Ppm, uint8_t airQuality)
{
    const bool changed = (mCo2Ppm != co2Ppm) || (mAirQuality != airQuality);
    mCo2Ppm            = co2Ppm;
    mAirQuality        = airQuality;

    if (mCo2Cluster != nullptr)
    {
        (void) mCo2Cluster->SetMeasuredValue(chip::app::DataModel::MakeNullable(mCo2Ppm));
    }
    if (mAirQualityCluster != nullptr)
    {
        (void) mAirQualityCluster->UpdateAirQuality(static_cast<AirQuality::AirQualityEnum>(mAirQuality));
    }
    if (changed && mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedOccupancySensor::BridgedOccupancySensor(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    if (const auto * motion = std::get_if<model::MotionSensorState>(&descriptor.state))
    {
        mOccupied = motion->motionDetected;
    }
    else
    {
        mOccupied = std::get<model::OccupancySensorState>(descriptor.state).occupied;
    }
}

void BridgedOccupancySensor::InitializeMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint == kInvalidEndpointId)
    {
        return;
    }

    using namespace chip::app::Clusters::OccupancySensing;

    // The codegen OccupancySensing init callback registered a cluster with
    // features = OccupancyEvent only.  Replace it with a PIR-configured
    // instance: C-08 requires OccupancySensorType=PIR and
    // OccupancySensorTypeBitmap=0x01, both derived from the feature map.
    if (auto * codegenCluster = FindClusterOnEndpoint(endpoint); codegenCluster != nullptr)
    {
        const CHIP_ERROR err =
            chip::app::CodegenDataModelProvider::Instance().Registry().Unregister(codegenCluster, chip::app::ClusterShutdownType::kClusterShutdown);
        if (err != CHIP_NO_ERROR)
        {
            ChipLogError(DeviceLayer, "BridgedDevice[%s]: could not replace the codegen OccupancySensing cluster: %" CHIP_ERROR_FORMAT,
                         mName, err.Format());
            return;
        }
    }

    OccupancySensingCluster::Config config(endpoint);
    config.WithFeatures(chip::BitFlags<Feature>(Feature::kPassiveInfrared));
    mCluster.Create(config);
    const CHIP_ERROR err = chip::app::CodegenDataModelProvider::Instance().Registry().Register(mCluster.Registration());
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(DeviceLayer, "BridgedDevice[%s]: could not register the PIR OccupancySensing cluster: %" CHIP_ERROR_FORMAT, mName,
                     err.Format());
        mCluster.Destroy();
        return;
    }
    mCluster.Cluster().SetOccupancy(mOccupied);
    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: occupancy featureMap=0x%x occupied=%d", mName,
                    static_cast<unsigned>(mCluster.Cluster().GetFeatureMap().Raw()), mCluster.Cluster().IsOccupied() ? 1 : 0);
}

void BridgedOccupancySensor::ShutdownMatterClusters()
{
    if (mCluster.IsConstructed())
    {
        (void) chip::app::CodegenDataModelProvider::Instance().Registry().Unregister(&mCluster.Cluster(),
                                                                           chip::app::ClusterShutdownType::kClusterShutdown);
        mCluster.Destroy();
    }
}

void BridgedOccupancySensor::ApplyOccupied(bool occupied)
{
    if (mOccupied == occupied)
    {
        return;
    }
    mOccupied = occupied;
    if (mCluster.IsConstructed())
    {
        mCluster.Cluster().SetOccupancy(mOccupied);
    }
    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

namespace
{
uint8_t OperationalStatusByteForMotion(model::WindowCoveringMotion motion)
{
    // OperationalState: Stall=0, MovingUpOrOpen=1, MovingDownOrClose=2.
    // OperationalStatus fields: kGlobal bits 0-1, kLift bits 2-3.
    uint8_t state = 0;
    switch (motion)
    {
    case model::WindowCoveringMotion::kOpening:
        state = 1;
        break;
    case model::WindowCoveringMotion::kClosing:
        state = 2;
        break;
    case model::WindowCoveringMotion::kStopped:
        break;
    }
    return static_cast<uint8_t>(state | (state << 2));
}

model::WindowCoveringMotion CoveringMotionFromWindowMotion(model::WindowMotion motion)
{
    switch (motion)
    {
    case model::WindowMotion::kOpening:
        return model::WindowCoveringMotion::kOpening;
    case model::WindowMotion::kClosing:
        return model::WindowCoveringMotion::kClosing;
    case model::WindowMotion::kStopped:
        break;
    }
    return model::WindowCoveringMotion::kStopped;
}
} // namespace

BridgedWindowCoveringBinary::BridgedWindowCoveringBinary(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    if (const auto * state = std::get_if<model::WindowCoveringBinaryState>(&descriptor.state))
    {
        mMotion = state->motion;
    }
    mOperationalStatus = OperationalStatusByteForMotion(mMotion);
}

BridgedWindowCoveringBinary::CoveringCommandHandler::CoveringCommandHandler(BridgedWindowCoveringBinary & owner,
                                                                            chip::EndpointId endpoint) :
    chip::app::CommandHandlerInterface(chip::MakeOptional(endpoint), chip::app::Clusters::WindowCovering::Id), mOwner(owner)
{}

void BridgedWindowCoveringBinary::CoveringCommandHandler::InvokeCommand(HandlerContext & context)
{
    mOwner.HandleInvoke(context);
}

void BridgedWindowCoveringBinary::InitializeMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint == kInvalidEndpointId)
    {
        return;
    }

    mCommandHandler = std::make_unique<CoveringCommandHandler>(*this, endpoint);
    const CHIP_ERROR err =
        chip::app::CommandHandlerInterfaceRegistry::Instance().RegisterCommandHandler(mCommandHandler.get());
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(DeviceLayer, "BridgedDevice[%s]: could not register the WindowCovering command handler: %" CHIP_ERROR_FORMAT,
                     mName, err.Format());
        mCommandHandler.reset();
    }

    mOperationalStatus = OperationalStatusByteForMotion(mMotion);
    if (IsReachable())
    {
        mConfigStatus |= kConfigStatusOperational;
    }
    else
    {
        mConfigStatus &= static_cast<uint8_t>(~kConfigStatusOperational);
    }
    ChipLogProgress(DeviceLayer, "WindowCovering[%s]: endpoint %u LF-only initialized (featureMap=0x1, remote=%d)", mName, endpoint,
                    IsRemote() ? 1 : 0);
}

void BridgedWindowCoveringBinary::ShutdownMatterClusters()
{
    if (mCommandHandler != nullptr)
    {
        (void) chip::app::CommandHandlerInterfaceRegistry::Instance().UnregisterCommandHandler(mCommandHandler.get());
        mCommandHandler.reset();
    }
}

void BridgedWindowCoveringBinary::OnReachabilityChanged(bool reachable)
{
    const bool wasOperational = (mConfigStatus & kConfigStatusOperational) != 0;
    if (wasOperational == reachable)
    {
        return;
    }
    if (reachable)
    {
        mConfigStatus |= kConfigStatusOperational;
    }
    else
    {
        mConfigStatus &= static_cast<uint8_t>(~kConfigStatusOperational);
    }
    const EndpointId endpoint = GetEndpointId();
    if (endpoint != kInvalidEndpointId)
    {
        MatterReportingAttributeChangeCallback(endpoint, WindowCovering::Id, WindowCovering::Attributes::ConfigStatus::Id);
    }
}

void BridgedWindowCoveringBinary::ApplyMotion(model::WindowCoveringMotion motion)
{
    const uint8_t status = OperationalStatusByteForMotion(motion);
    if (mMotion == motion && mOperationalStatus == status)
    {
        return;
    }
    mMotion            = motion;
    mOperationalStatus = status;

    const EndpointId endpoint = GetEndpointId();
    if (endpoint != kInvalidEndpointId)
    {
        MatterReportingAttributeChangeCallback(endpoint, WindowCovering::Id, WindowCovering::Attributes::OperationalStatus::Id);
    }
    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedWindowCoveringBinary::HandleInvoke(chip::app::CommandHandlerInterface::HandlerContext & context)
{
    const CommandId commandId       = context.mRequestPath.mCommandId;
    model::WindowMotion requested   = model::WindowMotion::kStopped;
    bool supported                  = false;

    if (IsRemote())
    {
        // C-06: a remote window has only the Open/Close keys (custom_key1 / custom_key3).
        switch (commandId)
        {
        case WindowCovering::Commands::UpOrOpen::Id:
            requested = model::WindowMotion::kOpening;
            supported = true;
            break;
        case WindowCovering::Commands::DownOrClose::Id:
            requested = model::WindowMotion::kClosing;
            supported = true;
            break;
        default:
            break;
        }
    }
    else
    {
        switch (commandId)
        {
        case WindowCovering::Commands::UpOrOpen::Id:
            requested = model::WindowMotion::kOpening;
            supported = true;
            break;
        case WindowCovering::Commands::DownOrClose::Id:
            requested = model::WindowMotion::kClosing;
            supported = true;
            break;
        case WindowCovering::Commands::StopMotion::Id:
            requested = model::WindowMotion::kStopped;
            supported = true;
            break;
        default:
            break;
        }
    }

    context.SetCommandHandled();
    if (!supported)
    {
        context.mCommandHandler.AddStatus(context.mRequestPath, Status::UnsupportedCommand);
        return;
    }

    const Status status = ForwardWindowMotionWrite(*this, requested);
    if (status == Status::Success)
    {
        ApplyMotion(CoveringMotionFromWindowMotion(requested));
    }
    context.mCommandHandler.AddStatus(context.mRequestPath, status);
}

BridgedRemoteOnOff::BridgedRemoteOnOff(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{}

void BridgedRemoteOnOff::ApplyLastAction(bool on)
{
    if (mOn == on)
    {
        return;
    }
    mOn = on;
    const EndpointId endpoint = GetEndpointId();
    if (endpoint != kInvalidEndpointId)
    {
        MatterReportingAttributeChangeCallback(endpoint, OnOff::Id, OnOff::Attributes::OnOff::Id);
    }
    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedRemoteOnOff::RemoteCommandHandler::RemoteCommandHandler(BridgedRemoteOnOff & owner, chip::EndpointId endpoint) :
    chip::app::CommandHandlerInterface(chip::MakeOptional(endpoint), chip::app::Clusters::OnOff::Id), mOwner(owner)
{}

void BridgedRemoteOnOff::RemoteCommandHandler::InvokeCommand(HandlerContext & context)
{
    mOwner.HandleInvoke(context);
}

void BridgedRemoteOnOff::InitializeMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint == kInvalidEndpointId)
    {
        return;
    }
    mCommandHandler = std::make_unique<RemoteCommandHandler>(*this, endpoint);
    const CHIP_ERROR err =
        chip::app::CommandHandlerInterfaceRegistry::Instance().RegisterCommandHandler(mCommandHandler.get());
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(DeviceLayer, "BridgedDevice[%s]: could not register the OnOff command handler: %" CHIP_ERROR_FORMAT, mName,
                     err.Format());
        mCommandHandler.reset();
    }
}

void BridgedRemoteOnOff::ShutdownMatterClusters()
{
    if (mCommandHandler != nullptr)
    {
        (void) chip::app::CommandHandlerInterfaceRegistry::Instance().UnregisterCommandHandler(mCommandHandler.get());
        mCommandHandler.reset();
    }
}

void BridgedRemoteOnOff::HandleInvoke(chip::app::CommandHandlerInterface::HandlerContext & context)
{
    const CommandId commandId = context.mRequestPath.mCommandId;
    bool on                  = false;
    switch (commandId)
    {
    case OnOff::Commands::On::Id:
        on = true;
        break;
    case OnOff::Commands::Off::Id:
        on = false;
        break;
    case OnOff::Commands::Toggle::Id:
        on = !mOn;
        break;
    default:
        context.SetCommandHandled();
        context.mCommandHandler.AddStatus(context.mRequestPath, Status::UnsupportedCommand);
        return;
    }

    context.SetCommandHandled();
    const Status status = ForwardOnOffWrite(*this, on);
    if (status == Status::Success)
    {
        ApplyLastAction(on);
    }
    context.mCommandHandler.AddStatus(context.mRequestPath, status);
}

BridgedMultiParameterSensor::BridgedMultiParameterSensor(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    const auto & state           = std::get<model::MultiParameterSensorState>(descriptor.state);
    mTemperatureMeasuredValue    = state.temperatureMeasuredValue;
    mHumidityMeasuredValue       = state.humidityMeasuredValue;
    mCo2Ppm                      = state.co2Ppm;
    mTvocUgM3                    = state.tvocUgM3;
    mPm25UgM3                    = state.pm25UgM3;
    mPm10UgM3                    = state.pm10UgM3;
    mAirQuality                  = state.airQuality;
}

void BridgedMultiParameterSensor::InitializeMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint == kInvalidEndpointId)
    {
        return;
    }

    // AirQuality cluster: the SDK codegen init callback is a weak no-op, so
    // create the instance ourselves (C-11 feature set).
    chip::BitMask<AirQuality::Feature, uint32_t> features(AirQuality::Feature::kFair, AirQuality::Feature::kModerate,
                                                           AirQuality::Feature::kVeryPoor);
    mAirQualityCluster = std::make_unique<AirQuality::Instance>(endpoint, features);
    LogErrorOnFailure(mAirQualityCluster->Init());

    auto createConcentration = [&](std::unique_ptr<MeasurementCluster> & cluster, chip::ClusterId clusterId,
                                   ConcentrationMeasurement::MeasurementUnitEnum unit, const std::optional<float> & value) {
        cluster = std::make_unique<MeasurementCluster>(endpoint, clusterId,
                                                       ConcentrationMeasurement::MeasurementMediumEnum::kAir, unit);
        (void) cluster->SetMinMeasuredValue(chip::app::DataModel::MakeNullable(0.0f));
        (void) cluster->SetMaxMeasuredValue(chip::app::DataModel::MakeNullable(10000.0f));
        LogErrorOnFailure(cluster->Init());
        chip::app::DataModel::Nullable<float> nullable;
        if (value.has_value())
        {
            nullable.SetNonNull(*value);
        }
        (void) cluster->SetMeasuredValue(nullable);
    };

    createConcentration(mCo2Cluster, CarbonDioxideConcentrationMeasurement::Id,
                        ConcentrationMeasurement::MeasurementUnitEnum::kPpm, mCo2Ppm);
    createConcentration(mTvocCluster, TotalVolatileOrganicCompoundsConcentrationMeasurement::Id,
                        ConcentrationMeasurement::MeasurementUnitEnum::kUgm3, mTvocUgM3);
    createConcentration(mPm25Cluster, Pm25ConcentrationMeasurement::Id,
                        ConcentrationMeasurement::MeasurementUnitEnum::kUgm3, mPm25UgM3);
    createConcentration(mPm10Cluster, Pm10ConcentrationMeasurement::Id,
                        ConcentrationMeasurement::MeasurementUnitEnum::kUgm3, mPm10UgM3);

    LogErrorOnFailure(TemperatureMeasurement::SetMeasuredValueRange(endpoint, model::kMatterTemperatureMinCentiC,
                                                                    model::kMatterTemperatureMaxCentiC));
    PushState();

    ChipLogProgress(DeviceLayer, "MultiParameter[%s]: endpoint %u initialized (temp=%d hum=%d aq=%u co2=%d tvoc=%d pm25=%d pm10=%d)",
                    mName, endpoint, mTemperatureMeasuredValue.has_value() ? 1 : 0, mHumidityMeasuredValue.has_value() ? 1 : 0,
                    static_cast<unsigned>(mAirQuality), mCo2Ppm.has_value() ? 1 : 0, mTvocUgM3.has_value() ? 1 : 0,
                    mPm25UgM3.has_value() ? 1 : 0, mPm10UgM3.has_value() ? 1 : 0);
}

void BridgedMultiParameterSensor::ShutdownMatterClusters()
{
    mPm10Cluster.reset();
    mPm25Cluster.reset();
    mTvocCluster.reset();
    mCo2Cluster.reset();
    mAirQualityCluster.reset();
}

void BridgedMultiParameterSensor::PushState()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint == kInvalidEndpointId)
    {
        return;
    }

    if (mAirQualityCluster != nullptr)
    {
        (void) mAirQualityCluster->UpdateAirQuality(static_cast<AirQuality::AirQualityEnum>(mAirQuality));
    }

    {
        chip::app::DataModel::Nullable<int16_t> value;
        if (mTemperatureMeasuredValue.has_value())
        {
            value.SetNonNull(*mTemperatureMeasuredValue);
        }
        (void) TemperatureMeasurement::SetMeasuredValue(endpoint, value);
    }
    {
        chip::app::DataModel::Nullable<uint16_t> value;
        if (mHumidityMeasuredValue.has_value())
        {
            value.SetNonNull(*mHumidityMeasuredValue);
        }
        (void) RelativeHumidityMeasurement::SetMeasuredValue(endpoint, value);
    }

    const auto pushConcentration = [](MeasurementCluster * cluster, const std::optional<float> & value) {
        if (cluster == nullptr)
        {
            return;
        }
        chip::app::DataModel::Nullable<float> nullable;
        if (value.has_value())
        {
            nullable.SetNonNull(*value);
        }
        (void) cluster->SetMeasuredValue(nullable);
    };
    pushConcentration(mCo2Cluster.get(), mCo2Ppm);
    pushConcentration(mTvocCluster.get(), mTvocUgM3);
    pushConcentration(mPm25Cluster.get(), mPm25UgM3);
    pushConcentration(mPm10Cluster.get(), mPm10UgM3);
}

void BridgedMultiParameterSensor::ApplyState(const model::MultiParameterSensorState & state)
{
    mTemperatureMeasuredValue = state.temperatureMeasuredValue;
    mHumidityMeasuredValue    = state.humidityMeasuredValue;
    mCo2Ppm                   = state.co2Ppm;
    mTvocUgM3                 = state.tvocUgM3;
    mPm25UgM3                 = state.pm25UgM3;
    mPm10UgM3                 = state.pm10UgM3;
    mAirQuality               = state.airQuality;

    PushState();
    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

BridgedWindowCovering::MovementHandler BridgedWindowCovering::sMovementHandler = nullptr;
BridgedWindowCovering::CommandHandler BridgedWindowCovering::sStopHandler      = nullptr;

BridgedWindowCovering::BridgedWindowCovering(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    if (const auto * tiltState = std::get_if<model::WindowCoveringTiltState>(&descriptor.state))
    {
        mCurrentPositionLiftPercent100ths = ClampPercent100ths(tiltState->liftPercent100ths);
        mTargetPositionLiftPercent100ths  = ClampPercent100ths(tiltState->targetLiftPercent100ths);
        mCurrentPositionTiltPercent100ths = ClampPercent100ths(tiltState->tiltPercent100ths);
        mTargetPositionTiltPercent100ths  = ClampPercent100ths(tiltState->targetTiltPercent100ths);
        mMotion                           = tiltState->motion;
        mHasTilt                          = true;
        // Lift | Tilt | PositionAwareLift | PositionAwareTilt.
        mFeatureMap = 0x17;
        mType       = static_cast<uint8_t>(WindowCovering::Type::kTiltBlindLiftAndTilt);
        mEndProductType = tiltState->vertical ? static_cast<uint8_t>(WindowCovering::EndProductType::kVerticalBlindStripCurtain)
                                              : static_cast<uint8_t>(WindowCovering::EndProductType::kInteriorVenetianBlind);
        return;
    }

    const auto & state                = std::get<model::WindowCoveringState>(descriptor.state);
    mCurrentPositionLiftPercent100ths = ClampPercent100ths(state.liftPercent100ths);
    mTargetPositionLiftPercent100ths  = ClampPercent100ths(state.targetLiftPercent100ths);
    mMotion                           = state.motion;
}

void BridgedWindowCovering::SetCommandHandlers(MovementHandler movement, CommandHandler stop)
{
    sMovementHandler = movement;
    sStopHandler     = stop;
}

void BridgedWindowCovering::ApplyTargetPositionLiftPercent100ths(uint16_t value)
{
    mTargetPositionLiftPercent100ths = ClampPercent100ths(value);
}

void BridgedWindowCovering::ApplyCurrentPositionLiftPercent100ths(uint16_t value)
{
    mCurrentPositionLiftPercent100ths = ClampPercent100ths(value);
}

void BridgedWindowCovering::ApplyTargetPositionTiltPercent100ths(uint16_t value)
{
    mTargetPositionTiltPercent100ths = ClampPercent100ths(value);
}

void BridgedWindowCovering::ApplyCurrentPositionTiltPercent100ths(uint16_t value)
{
    mCurrentPositionTiltPercent100ths = ClampPercent100ths(value);
}

void BridgedWindowCovering::ApplyConfigStatus(uint8_t value)
{
    mConfigStatus = value;
}

void BridgedWindowCovering::ApplyOperationalStatus(uint8_t value)
{
    mOperationalStatus = value;
}

void BridgedWindowCovering::ApplyType(uint8_t value)
{
    mType = value;
}

void BridgedWindowCovering::ApplyEndProductType(uint8_t value)
{
    mEndProductType = value;
}

void BridgedWindowCovering::ApplyMode(uint8_t value)
{
    mMode = value;
}

void BridgedWindowCovering::ApplyPosition(uint16_t current, uint16_t target, uint16_t currentTilt, uint16_t targetTilt,
                                          model::WindowCoveringMotion motion)
{
    const uint16_t clampedCurrent = ClampPercent100ths(current);
    const uint16_t clampedTarget  = ClampPercent100ths(target);
    const uint16_t clampedCurrentTilt = ClampPercent100ths(currentTilt);
    const uint16_t clampedTargetTilt  = ClampPercent100ths(targetTilt);

    if (clampedCurrent == mCurrentPositionLiftPercent100ths && clampedTarget == mTargetPositionLiftPercent100ths &&
        (!mHasTilt || (clampedCurrentTilt == mCurrentPositionTiltPercent100ths &&
                       clampedTargetTilt == mTargetPositionTiltPercent100ths)) &&
        motion == mMotion)
    {
        return;
    }

    mCurrentPositionLiftPercent100ths = clampedCurrent;
    mTargetPositionLiftPercent100ths  = clampedTarget;
    if (mHasTilt)
    {
        mCurrentPositionTiltPercent100ths = clampedCurrentTilt;
        mTargetPositionTiltPercent100ths  = clampedTargetTilt;
    }
    mMotion                           = motion;

    ChipLogProgress(DeviceLayer, "BridgedDevice[%s]: window covering position=%u target=%u", mName,
                    mCurrentPositionLiftPercent100ths, mTargetPositionLiftPercent100ths);

    if (mChangedCallback)
    {
        mChangedCallback(*this);
    }
}

void BridgedWindowCovering::PublishState()
{
    const EndpointId endpoint = GetEndpointId();
    VerifyOrReturn(endpoint != kInvalidEndpointId);

    WindowCovering::OperationalStateSet(endpoint, WindowCovering::OperationalStatus::kLift, ToOperationalState(mMotion));
    if (mHasTilt)
    {
        WindowCovering::OperationalStateSet(endpoint, WindowCovering::OperationalStatus::kTilt, ToOperationalState(mMotion));
    }
    MatterReportingAttributeChangeCallback(endpoint, WindowCovering::Id,
                                           WindowCovering::Attributes::CurrentPositionLiftPercent100ths::Id);
    if (mHasTilt)
    {
        MatterReportingAttributeChangeCallback(endpoint, WindowCovering::Id,
                                               WindowCovering::Attributes::CurrentPositionTiltPercent100ths::Id);
    }
}

void BridgedWindowCovering::InitializeMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    VerifyOrReturn(endpoint != kInvalidEndpointId);

    SetEndpoint(endpoint);
    WindowCovering::SetDefaultDelegate(endpoint, this);

    WindowCovering::TypeSet(endpoint, static_cast<WindowCovering::Type>(mType));
    WindowCovering::EndProductTypeSet(endpoint, static_cast<WindowCovering::EndProductType>(mEndProductType));
    WindowCovering::OperationalStateSet(endpoint, WindowCovering::OperationalStatus::kLift, ToOperationalState(mMotion));
    if (mHasTilt)
    {
        WindowCovering::OperationalStateSet(endpoint, WindowCovering::OperationalStatus::kTilt, ToOperationalState(mMotion));
    }
    WindowCovering::ConfigStatusUpdateFeatures(endpoint);

    chip::BitMask<WindowCovering::ConfigStatus> configStatus(mConfigStatus);
    configStatus.Set(WindowCovering::ConfigStatus::kOperational, IsReachable());
    WindowCovering::ConfigStatusSet(endpoint, configStatus);

    ChipLogProgress(DeviceLayer, "WindowCovering[%s]: endpoint %u initialized (type=%u endProductType=%u)", mName, endpoint, mType,
                    mEndProductType);
}

void BridgedWindowCovering::ShutdownMatterClusters()
{
    const EndpointId endpoint = GetEndpointId();
    if (endpoint != kInvalidEndpointId)
    {
        WindowCovering::SetDefaultDelegate(endpoint, nullptr);
    }
}

void BridgedWindowCovering::OnReachabilityChanged(bool reachable)
{
    const bool wasOperational = (mConfigStatus & kConfigStatusOperational) != 0;
    if (wasOperational == reachable)
    {
        return;
    }

    if (reachable)
    {
        mConfigStatus |= kConfigStatusOperational;
    }
    else
    {
        mConfigStatus &= static_cast<uint8_t>(~kConfigStatusOperational);
    }

    const EndpointId endpoint = GetEndpointId();
    if (endpoint != kInvalidEndpointId)
    {
        MatterReportingAttributeChangeCallback(endpoint, WindowCovering::Id, WindowCovering::Attributes::ConfigStatus::Id);
    }
}

CHIP_ERROR BridgedWindowCovering::HandleMovement(WindowCovering::WindowCoveringType type)
{
    VerifyOrReturnError(type == WindowCovering::WindowCoveringType::Lift || type == WindowCovering::WindowCoveringType::Tilt,
                        CHIP_ERROR_UNSUPPORTED_CHIP_FEATURE);

    const MovementHandler handler = sMovementHandler;
    VerifyOrReturnError(handler != nullptr, CHIP_ERROR_INCORRECT_STATE);

    const Status status = handler(*this, type == WindowCovering::WindowCoveringType::Tilt);
    return status == Status::Success ? CHIP_NO_ERROR : CHIP_ERROR_INTERNAL;
}

CHIP_ERROR BridgedWindowCovering::HandleStopMotion()
{
    const CommandHandler handler = sStopHandler;
    VerifyOrReturnError(handler != nullptr, CHIP_ERROR_INCORRECT_STATE);

    const Status status = handler(*this);
    return status == Status::Success ? CHIP_NO_ERROR : CHIP_ERROR_INTERNAL;
}

} // namespace dxh::bridge
