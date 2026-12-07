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
#include <app/clusters/basic-information/CodegenIntegration.h>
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

void BridgedDevice::Unregister()
{
    if (mBridgedDevice.IsConstructed())
    {
        LogErrorOnFailure(chip::app::CodegenDataModelProvider::Instance().Registry().Unregister(&mBridgedDevice.Cluster()));
        mBridgedDevice.Destroy();
    }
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
    BridgedDevice(descriptor, std::move(uniqueId)), mOn(std::get<model::OnOffLightState>(descriptor.state).onOff)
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

BridgedWindowCovering::CommandHandler BridgedWindowCovering::sMovementHandler = nullptr;
BridgedWindowCovering::CommandHandler BridgedWindowCovering::sStopHandler     = nullptr;

BridgedWindowCovering::BridgedWindowCovering(const model::DeviceDescriptor & descriptor, std::string uniqueId) :
    BridgedDevice(descriptor, std::move(uniqueId))
{
    const auto & state                = std::get<model::WindowCoveringState>(descriptor.state);
    mCurrentPositionLiftPercent100ths = ClampPercent100ths(state.liftPercent100ths);
    mTargetPositionLiftPercent100ths  = ClampPercent100ths(state.targetLiftPercent100ths);
    mMotion                           = state.motion;
}

void BridgedWindowCovering::SetCommandHandlers(CommandHandler movement, CommandHandler stop)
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

void BridgedWindowCovering::ApplyPosition(uint16_t current, uint16_t target, model::WindowCoveringMotion motion)
{
    const uint16_t clampedCurrent = ClampPercent100ths(current);
    const uint16_t clampedTarget  = ClampPercent100ths(target);

    if (clampedCurrent == mCurrentPositionLiftPercent100ths && clampedTarget == mTargetPositionLiftPercent100ths &&
        motion == mMotion)
    {
        return;
    }

    mCurrentPositionLiftPercent100ths = clampedCurrent;
    mTargetPositionLiftPercent100ths  = clampedTarget;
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
    MatterReportingAttributeChangeCallback(endpoint, WindowCovering::Id,
                                           WindowCovering::Attributes::CurrentPositionLiftPercent100ths::Id);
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
    VerifyOrReturnError(type == WindowCovering::WindowCoveringType::Lift, CHIP_ERROR_UNSUPPORTED_CHIP_FEATURE);

    const CommandHandler handler = sMovementHandler;
    VerifyOrReturnError(handler != nullptr, CHIP_ERROR_INCORRECT_STATE);

    const Status status = handler(*this);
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
