/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Matter-side representation of a bridged physical device. These classes own
 * the Bridged Device Basic Information cluster and the mirrored state that is
 * exposed through dynamic endpoints.
 */

#pragma once

#include <app/clusters/bridged-device-basic-information-server/BridgedDeviceBasicInformationCluster.h>
#include <app/clusters/window-covering-server/WindowCoveringDelegate.h>
#include <app/server-cluster/ServerClusterInterfaceRegistry.h>
#include <app/util/attribute-storage.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>

#include "model/DeviceTypes.h"

namespace dxh::bridge {

class BridgedDevice : public chip::app::Clusters::BridgedDeviceBasicInformationDelegate
{
public:
    static constexpr size_t kNameSize     = 32;
    static constexpr size_t kUniqueIdSize = 32;

    BridgedDevice(const model::DeviceDescriptor & descriptor, std::string uniqueId);
    ~BridgedDevice() override = default;

    // Endpoint bookkeeping, owned by BridgeEndpointManager.
    void SetEndpointId(chip::EndpointId endpointId) { mEndpointId = endpointId; }
    chip::EndpointId GetEndpointId() const { return mEndpointId; }
    void SetParentEndpointId(chip::EndpointId endpointId) { mParentEndpointId = endpointId; }
    chip::EndpointId GetParentEndpointId() const { return mParentEndpointId; }

    const std::string & GetPhysicalId() const { return mPhysicalId; }
    model::DeviceKind GetKind() const { return mKind; }
    bool GetInitialReachable() const { return mInitialReachable; }

    bool IsReachable();
    void SetReachable(bool reachable);

    void SetName(const char * name);
    const char * GetName() const { return mName; }
    const char * GetUniqueId() const { return mUniqueId; }

    const std::string & GetLocation() const { return mLocation; }
    void SetLocation(std::string location);

    uint32_t GetConfigurationVersion();
    void IncreaseConfigurationVersion();

    chip::app::ServerClusterRegistration &
    CreateBridgedDeviceInfo(chip::EndpointId endpointId,
                            chip::app::Clusters::BridgedDeviceBasicInformationCluster::MutableData && mutableData,
                            chip::app::Clusters::BridgedDeviceBasicInformationCluster::FixedData && fixedData);

    /// Removes the Bridged Device Basic Information registration. Must be
    /// called before the bridge removes the endpoint.
    void Unregister();

    /// Called after the dynamic endpoint and Bridged Device Basic Information
    /// cluster have been registered. Subclasses seed their Matter cluster
    /// state here.
    virtual void InitializeMatterClusters() {}

    /// Called before the dynamic endpoint is removed. Subclasses release
    /// per-endpoint Matter registrations here.
    virtual void ShutdownMatterClusters() {}

    // BridgedDeviceBasicInformationDelegate
    chip::Protocols::InteractionModel::Status OnNodeLabelChanged(const std::string & newNodeLabel) override;

protected:
    /// Invoked when the Bridged Device Basic Information reachability changes.
    virtual void OnReachabilityChanged(bool reachable) { (void) reachable; }

    char mName[kNameSize + 1]         = {};
    char mUniqueId[kUniqueIdSize + 1] = {};
    std::string mPhysicalId;
    std::string mLocation;
    model::DeviceKind mKind            = model::DeviceKind::kOnOffLight;
    bool mInitialReachable             = false;
    chip::EndpointId mEndpointId       = chip::kInvalidEndpointId;
    chip::EndpointId mParentEndpointId = chip::kInvalidEndpointId;

private:
    chip::app::LazyRegisteredServerCluster<chip::app::Clusters::BridgedDeviceBasicInformationCluster> mBridgedDevice;
};

class BridgedOnOffDevice final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedOnOffDevice &)>;

    BridgedOnOffDevice(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsOn() const { return mOn; }

    /// Applies state reported by the physical device (or by the mock adapter).
    /// Triggers the change callback only when the value actually changed.
    void ApplyOnOff(bool on);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

private:
    bool mOn = false;
    ChangedCallback mChangedCallback;
};

class BridgedTemperatureSensor final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedTemperatureSensor &)>;

    BridgedTemperatureSensor(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    int16_t GetMeasuredValue() const { return mMeasuredValue; }
    int16_t GetMinMeasuredValue() const { return mMinMeasuredValue; }
    int16_t GetMaxMeasuredValue() const { return mMaxMeasuredValue; }

    /// Applies state reported by the physical device and clamps it to the
    /// declared min/max range.
    void ApplyMeasuredValue(int16_t measuredValue);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

private:
    int16_t mMinMeasuredValue = 0;
    int16_t mMaxMeasuredValue = 0;
    int16_t mMeasuredValue    = 0;
    ChangedCallback mChangedCallback;
};

class BridgedWindowCovering final : public BridgedDevice, private chip::app::Clusters::WindowCovering::WindowCoveringDelegate
{
public:
    using ChangedCallback = std::function<void(BridgedWindowCovering &)>;

    /// Returns the Matter status of the command forwarded to the adapter.
    using CommandHandler = chip::Protocols::InteractionModel::Status (*)(BridgedWindowCovering &);

    BridgedWindowCovering(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    /// Installs the adapter-facing handlers. Passing nullptr disables command
    /// forwarding (used during shutdown).
    static void SetCommandHandlers(CommandHandler movement, CommandHandler stop);

    uint16_t GetCurrentPositionLiftPercent100ths() const { return mCurrentPositionLiftPercent100ths; }
    uint16_t GetTargetPositionLiftPercent100ths() const { return mTargetPositionLiftPercent100ths; }
    uint8_t GetType() const { return mType; }
    uint8_t GetEndProductType() const { return mEndProductType; }
    uint8_t GetConfigStatus() const { return mConfigStatus; }
    uint8_t GetOperationalStatus() const { return mOperationalStatus; }
    uint8_t GetMode() const { return mMode; }
    model::WindowCoveringMotion GetMotion() const { return mMotion; }

    /// Stores attributes written by the WindowCovering server. The server
    /// updates TargetPositionLiftPercent100ths before invoking HandleMovement().
    void ApplyTargetPositionLiftPercent100ths(uint16_t value);
    void ApplyCurrentPositionLiftPercent100ths(uint16_t value);
    void ApplyConfigStatus(uint8_t value);
    void ApplyOperationalStatus(uint8_t value);
    void ApplyType(uint8_t value);
    void ApplyEndProductType(uint8_t value);
    void ApplyMode(uint8_t value);

    /// Applies state reported by the adapter.
    void ApplyPosition(uint16_t current, uint16_t target, model::WindowCoveringMotion motion);

    /// Pushes current state to the Matter data model and triggers reporting.
    void PublishState();

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

    // BridgedDevice
    void InitializeMatterClusters() override;
    void ShutdownMatterClusters() override;

private:
    // WindowCoveringDelegate
    CHIP_ERROR HandleMovement(chip::app::Clusters::WindowCovering::WindowCoveringType type) override;
    CHIP_ERROR HandleStopMotion() override;

    // BridgedDevice
    void OnReachabilityChanged(bool reachable) override;

    static CommandHandler sMovementHandler;
    static CommandHandler sStopHandler;

    uint16_t mCurrentPositionLiftPercent100ths = 0;
    uint16_t mTargetPositionLiftPercent100ths  = 0;
    uint8_t mType                              = 4;  // WindowCovering::Type::kDrapery
    uint8_t mEndProductType                    = 16; // WindowCovering::EndProductType::kCentralCurtain
    uint8_t mConfigStatus                      = 0;
    uint8_t mOperationalStatus                 = 0;
    uint8_t mMode                              = 0;
    model::WindowCoveringMotion mMotion        = model::WindowCoveringMotion::kStopped;
    ChangedCallback mChangedCallback;
};

} // namespace dxh::bridge
