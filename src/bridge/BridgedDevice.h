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
#include <app/clusters/air-quality-server/CodegenIntegration.h>
#include <app/clusters/concentration-measurement-server/CodegenIntegration.h>
#include <app/clusters/occupancy-sensor-server/CodegenIntegration.h>
#include <app/clusters/fan-control-server/fan-control-delegate.h>
#include <app/clusters/window-covering-server/WindowCoveringDelegate.h>
#include <app/CommandHandlerInterface.h>
#include <app/server-cluster/ServerClusterInterfaceRegistry.h>
#include <app/util/attribute-storage.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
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
    /// called before the bridge removes the endpoint. Returns CHIP_NO_ERROR
    /// when nothing was constructed (or it was unregistered); a registration
    /// that was never linked returns CHIP_ERROR_NOT_FOUND after the cluster
    /// object has been destroyed (used by AddDevice failure rollback).
    CHIP_ERROR Unregister();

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

/// Dimmable Light (and the dimming half of the colour-temperature/colour
/// lights): OnOff + LevelControl.CurrentLevel.
///
/// The canonical brightness is a percentage; LevelControl works in 1..254.
/// 0 % is carried by OnOff=false and *does not* overwrite CurrentLevel (the
/// previous valid level is kept, per the v1 mapping table).  A level that is
/// absent therefore means "no new level", not "level 0".
class BridgedDimmableLight final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedDimmableLight &)>;

    BridgedDimmableLight(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsOn() const { return mOn; }
    uint8_t GetCurrentLevel() const { return mCurrentLevel; }
    uint8_t GetLevelControlOptions() const { return mOptions; }
    void SetLevelControlOptions(uint8_t options) { mOptions = options; }

    /// Applies the canonical state reported by the host.
    void ApplyOnOff(bool on);
    void ApplyCurrentLevel(std::optional<uint8_t> level);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

private:
    bool mOn                  = false;
    uint8_t mCurrentLevel     = 1; ///< lowest valid LevelControl level until a real one is known
    uint8_t mOptions          = 0; ///< LevelControl.Options (Matter-side config, writable)
    ChangedCallback mChangedCallback;
};

/// Colour-temperature light (C-01 CT-only, 3-002) and the dimmable CT light
/// (3-003, 0x010C).  Both use ColorControl with the CT feature only: no
/// Hue/Saturation/XY attributes exist on these endpoints.
///
/// `HasLevel()` is true for the Dimmable CT kind (CurrentLevel from
/// LevelControl), false for the CT-only kind whose device type is the On/Off
/// Light plus the ColorControl extra server cluster.
class BridgedColorTemperatureLight final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedColorTemperatureLight &)>;

    BridgedColorTemperatureLight(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsOn() const { return mOn; }
    bool HasLevel() const { return mHasLevel; }
    uint8_t GetCurrentLevel() const { return mCurrentLevel; }
    uint16_t GetColorTemperatureMireds() const { return mColorTemperatureMireds; }
    uint8_t GetColorControlOptions() const { return mColorControlOptions; }
    void SetColorControlOptions(uint8_t options) { mColorControlOptions = options; }
    uint8_t GetLevelControlOptions() const { return mLevelControlOptions; }
    void SetLevelControlOptions(uint8_t options) { mLevelControlOptions = options; }

    std::optional<uint16_t> GetStartUpColorTemperatureMireds() const { return mStartUpColorTemperatureMireds; }
    void SetStartUpColorTemperatureMireds(std::optional<uint16_t> mireds) { mStartUpColorTemperatureMireds = mireds; }

    void ApplyOnOff(bool on);
    void ApplyCurrentLevel(std::optional<uint8_t> level);
    void ApplyColorTemperatureMireds(uint16_t mireds);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

private:
    bool mOn                              = false;
    bool mHasLevel                        = false;
    uint8_t mCurrentLevel                 = 1;
    uint16_t mColorTemperatureMireds      = 0;
    uint8_t mColorControlOptions          = 0;
    uint8_t mLevelControlOptions          = 0;
    std::optional<uint16_t> mStartUpColorTemperatureMireds;
    ChangedCallback mChangedCallback;
};

/// C-02 colour light: 0x0101 Dimmable Light + ColorControl HS + XY only
/// (no CT attributes, no CT commands).  The canonical host state is HS; XY is
/// the sRGB/D65 conversion of the same colour kept consistent with HS.
class BridgedColorLight final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedColorLight &)>;

    BridgedColorLight(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsOn() const { return mOn; }
    uint8_t GetCurrentLevel() const { return mCurrentLevel; }
    uint8_t GetLevelControlOptions() const { return mLevelControlOptions; }
    void SetLevelControlOptions(uint8_t options) { mLevelControlOptions = options; }

    uint8_t GetCurrentHue() const { return mCurrentHue; }
    uint8_t GetCurrentSaturation() const { return mCurrentSaturation; }
    uint16_t GetCurrentX() const { return mCurrentX; }
    uint16_t GetCurrentY() const { return mCurrentY; }
    void SetCurrentHue(uint8_t hue) { mCurrentHue = hue; }
    void SetCurrentSaturation(uint8_t saturation) { mCurrentSaturation = saturation; }
    void SetCurrentX(uint16_t x) { mCurrentX = x; }
    void SetCurrentY(uint16_t y) { mCurrentY = y; }
    uint8_t GetColorMode() const { return mColorMode; }
    void SetColorMode(uint8_t mode) { mColorMode = mode; }
    uint8_t GetColorControlOptions() const { return mColorControlOptions; }
    void SetColorControlOptions(uint8_t options) { mColorControlOptions = options; }

    void ApplyOnOff(bool on);
    void ApplyCurrentLevel(std::optional<uint8_t> level);
    void ApplyColor(uint8_t hue, uint8_t saturation, uint16_t currentX, uint16_t currentY);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

private:
    bool mOn                     = false;
    uint8_t mCurrentLevel        = 1;
    uint8_t mLevelControlOptions = 0;
    uint8_t mCurrentHue          = 0;
    uint8_t mCurrentSaturation   = 0;
    uint16_t mCurrentX           = 0;
    uint16_t mCurrentY           = 0;
    uint8_t mColorMode           = 0; // ColorControl.ColorMode: 0 = HS, 1 = XY
    uint8_t mColorControlOptions = 0;
    ChangedCallback mChangedCallback;
};

/// 5-001 Thermostat (0x0301, HEAT|COOL|AUTO) and 5-002 Heater (the same
/// device type with the HeatingOnly sequence).  C-03: the two occupied
/// setpoints always carry this single target and MinSetpointDeadBand is 0.
/// C-09: LocalTemperature is nullable and stays null when no real measurement
/// exists (never copied from the target).
class BridgedThermostat final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedThermostat &)>;

    BridgedThermostat(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsHeater() const { return GetKind() == model::DeviceKind::kHeater; }
    model::HvacMode GetHvacMode() const { return mHvacMode; }
    int16_t GetTargetTemperatureCentiC() const { return mTargetTemperatureCentiC; }
    std::optional<int16_t> GetLocalTemperatureCentiC() const { return mLocalTemperatureCentiC; }

    void ApplyHvacMode(model::HvacMode mode);
    void ApplyTargetTemperatureCentiC(int16_t target);
    void ApplyLocalTemperatureCentiC(std::optional<int16_t> localTemperature);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

private:
    model::HvacMode mHvacMode         = model::HvacMode::kOff;
    int16_t mTargetTemperatureCentiC  = 0;
    std::optional<int16_t> mLocalTemperatureCentiC;
    ChangedCallback mChangedCallback;
};

/// 5-003 Ventilation: Air Purifier device type with OnOff + FanControl (C-04).
/// It is also the FanControl delegate that translates controller-driven
/// FanMode / PercentSetting changes into host commands.
class BridgedVentilation final : public BridgedDevice, private chip::app::Clusters::FanControl::Delegate
{
public:
    using ChangedCallback = std::function<void(BridgedVentilation &)>;

    BridgedVentilation(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsOn() const { return mOn; }
    model::VentilationMode GetVentilationMode() const { return mVentilationMode; }
    bool IsApplyingHostState() const { return mApplyingHostState; }

    void ApplyState(bool on, model::VentilationMode ventilationMode);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

    // BridgedDevice
    void InitializeMatterClusters() override;
    void ShutdownMatterClusters() override;

private:
    // FanControl::Delegate
    chip::Protocols::InteractionModel::Status HandleStep(chip::app::Clusters::FanControl::StepDirectionEnum aDirection,
                                                          bool aWrap, bool aLowestOff) override;
    void OnFanDriveStateChanged(const chip::app::Clusters::FanControl::FanDriveState & newState) override;

    bool mOn                          = false;
    model::VentilationMode mVentilationMode = model::VentilationMode::kManual;
    bool mApplyingHostState           = false;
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

/// 0x0307 Humidity Sensor: RelativeHumidityMeasurement.MeasuredValue
/// (0.01 %RH, 0..10000; Min=0, Max=10000 fixed).
class BridgedHumiditySensor final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedHumiditySensor &)>;

    BridgedHumiditySensor(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    uint16_t GetMeasuredValue() const { return mMeasuredValue; }
    static constexpr uint16_t kMinMeasuredValue = 0;
    static constexpr uint16_t kMaxMeasuredValue = 10000;

    void ApplyMeasuredValue(uint16_t measuredValue);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

private:
    uint16_t mMeasuredValue = 0;
    ChangedCallback mChangedCallback;
};

/// 0x0106 Light Sensor: IlluminanceMeasurement.MeasuredValue
/// (10000*log10(lux)+1; Min=1, Max=65533; 0 = too low).
class BridgedLightSensor final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedLightSensor &)>;

    BridgedLightSensor(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    uint16_t GetMeasuredValue() const { return mMeasuredValue; }
    static constexpr uint16_t kMinMeasuredValue = 1;
    static constexpr uint16_t kMaxMeasuredValue = 65533;

    void ApplyMeasuredValue(uint16_t measuredValue);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

private:
    uint16_t mMeasuredValue = 0;
    ChangedCallback mChangedCallback;
};

/// 7-007 Air Quality Sensor (0x002C).  The AirQuality cluster is code-driven
/// but its SDK codegen init callback is a weak no-op: this class creates the
/// AirQuality::Instance itself (features FAIR|MODERATE|VERYPOOR because the
/// C-11 mapping can produce Matter values 2 / 3 / 5).
class BridgedAirQualitySensor final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedAirQualitySensor &)>;

    BridgedAirQualitySensor(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    uint8_t GetAirQuality() const { return mAirQuality; }

    void ApplyAirQuality(uint8_t airQuality);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

    void InitializeMatterClusters() override;
    void ShutdownMatterClusters() override;

private:
    uint8_t mAirQuality = 0;
    std::unique_ptr<chip::app::Clusters::AirQuality::Instance> mCluster;
    ChangedCallback mChangedCallback;
};

/// C-07 CO2-only sensor (0x002C Air Quality Sensor + AirQuality derived from
/// CO2 + Carbon Dioxide Concentration Measurement with the MEA feature only).
class BridgedCarbonDioxideSensor final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedCarbonDioxideSensor &)>;

    BridgedCarbonDioxideSensor(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    float GetCo2Ppm() const { return mCo2Ppm; }
    uint8_t GetAirQuality() const { return mAirQuality; }

    void ApplyState(float co2Ppm, uint8_t airQuality);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

    void InitializeMatterClusters() override;
    void ShutdownMatterClusters() override;

private:
    using Co2Cluster = chip::app::Clusters::ConcentrationMeasurement::Instance<true, false, false, false, false, false>;

    float mCo2Ppm      = 0.0f;
    uint8_t mAirQuality = 0;
    std::unique_ptr<chip::app::Clusters::AirQuality::Instance> mAirQualityCluster;
    std::unique_ptr<Co2Cluster> mCo2Cluster;
    ChangedCallback mChangedCallback;
};

/// 7-008 Occupancy Sensor and C-08 7-009 Motion Sensor: Occupancy Sensor
/// device type 0x0107 + OccupancySensing with the PIR feature.
///
/// The SDK codegen integration registers OccupancySensing with
/// features = OccupancyEvent only, so OccupancySensorTypeBitmap would derive
/// to 0.  This class replaces that instance with its own cluster configured
/// with Feature::kPassiveInfrared (the feature adds the PIR bit so the
/// derived OccupancySensorType=PIR and Bitmap=0x01, per C-08).
class BridgedOccupancySensor final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedOccupancySensor &)>;

    BridgedOccupancySensor(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsOccupied() const { return mOccupied; }

    void ApplyOccupied(bool occupied);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

    void InitializeMatterClusters() override;
    void ShutdownMatterClusters() override;

private:
    bool mOccupied = false;
    chip::app::LazyRegisteredServerCluster<chip::app::Clusters::OccupancySensingCluster> mCluster;
    ChangedCallback mChangedCallback;
};

/// LF-only Window Covering endpoint for WindowCoveringBinary (7-?) and C-06
/// RemoteWindow.  FeatureMap = Lift only (0x1): no position attributes, no
/// PositionAwareLift.  The stock ember WindowCovering callbacks do not invoke
/// the delegate for LF-only (C-06 trap), so this class registers a
/// per-endpoint CommandHandlerInterface for UpOrOpen/DownOrClose/StopMotion.
class BridgedWindowCoveringBinary final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedWindowCoveringBinary &)>;

    BridgedWindowCoveringBinary(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsRemote() const { return GetKind() == model::DeviceKind::kRemoteWindow; }
    uint8_t GetConfigStatus() const { return mConfigStatus; }
    uint8_t GetOperationalStatus() const { return mOperationalStatus; }
    uint8_t GetMode() const { return mMode; }
    model::WindowCoveringMotion GetMotion() const { return mMotion; }

    void ApplyMotion(model::WindowCoveringMotion motion);
    void ApplyMode(uint8_t mode) { mMode = mode; }

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

    void InitializeMatterClusters() override;
    void ShutdownMatterClusters() override;

private:
    class CoveringCommandHandler final : public chip::app::CommandHandlerInterface
    {
    public:
        CoveringCommandHandler(BridgedWindowCoveringBinary & owner, chip::EndpointId endpoint);
        void InvokeCommand(HandlerContext & context) override;

    private:
        BridgedWindowCoveringBinary & mOwner;
    };

    void HandleInvoke(chip::app::CommandHandlerInterface::HandlerContext & context);
    void OnReachabilityChanged(bool reachable) override;

    std::unique_ptr<CoveringCommandHandler> mCommandHandler;
    uint8_t mConfigStatus                  = 0;
    uint8_t mOperationalStatus             = 0;
    uint8_t mMode                          = 0;
    model::WindowCoveringMotion mMotion    = model::WindowCoveringMotion::kStopped;
    ChangedCallback mChangedCallback;
};

/// C-05 remote action endpoints: RemoteSwitch (0x010F Mounted On/Off Control)
/// and RemoteLight (0x0100 On/Off Light).  The OnOff attribute only reflects
/// the last accepted action (never cloud load state).  A per-endpoint
/// CommandHandlerInterface handles On/Off/Toggle directly so a repeated
/// same-value action is never swallowed by the stock OnOff server.
class BridgedRemoteOnOff final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedRemoteOnOff &)>;

    BridgedRemoteOnOff(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    bool IsOn() const { return mOn; }
    void ApplyLastAction(bool on);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

    void InitializeMatterClusters() override;
    void ShutdownMatterClusters() override;

private:
    class RemoteCommandHandler final : public chip::app::CommandHandlerInterface
    {
    public:
        RemoteCommandHandler(BridgedRemoteOnOff & owner, chip::EndpointId endpoint);
        void InvokeCommand(HandlerContext & context) override;

    private:
        BridgedRemoteOnOff & mOwner;
    };

    void HandleInvoke(chip::app::CommandHandlerInterface::HandlerContext & context);

    bool mOn                               = false;
    std::unique_ptr<RemoteCommandHandler> mCommandHandler;
    ChangedCallback mChangedCallback;
};

/// 7-012 Multi-Parameter Sensor: 0x002C Air Quality Sensor with optional
/// TemperatureMeasurement / RelativeHumidityMeasurement / AirQuality / CO2 /
/// TVOC / PM2.5 / PM10 clusters on one endpoint.  Every measurement field is
/// optional; the cluster instances exist regardless and hold null when the
/// record has no value for that measurement.
class BridgedMultiParameterSensor final : public BridgedDevice
{
public:
    using ChangedCallback = std::function<void(BridgedMultiParameterSensor &)>;
    using MeasurementCluster = chip::app::Clusters::ConcentrationMeasurement::Instance<true, false, false, false, false, false>;

    BridgedMultiParameterSensor(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    const std::optional<int16_t> & GetTemperatureMeasuredValue() const { return mTemperatureMeasuredValue; }
    const std::optional<uint16_t> & GetHumidityMeasuredValue() const { return mHumidityMeasuredValue; }
    uint8_t GetAirQuality() const { return mAirQuality; }
    const std::optional<float> & GetCo2Ppm() const { return mCo2Ppm; }
    const std::optional<float> & GetTvocUgM3() const { return mTvocUgM3; }
    const std::optional<float> & GetPm25UgM3() const { return mPm25UgM3; }
    const std::optional<float> & GetPm10UgM3() const { return mPm10UgM3; }

    void ApplyState(const model::MultiParameterSensorState & state);

    void SetChangedCallback(ChangedCallback callback) { mChangedCallback = std::move(callback); }

    void InitializeMatterClusters() override;
    void ShutdownMatterClusters() override;

private:
    void PushState();

    std::optional<int16_t> mTemperatureMeasuredValue;
    std::optional<uint16_t> mHumidityMeasuredValue;
    std::optional<float> mCo2Ppm;
    std::optional<float> mTvocUgM3;
    std::optional<float> mPm25UgM3;
    std::optional<float> mPm10UgM3;
    uint8_t mAirQuality = 0;

    std::unique_ptr<chip::app::Clusters::AirQuality::Instance> mAirQualityCluster;
    std::unique_ptr<MeasurementCluster> mCo2Cluster;
    std::unique_ptr<MeasurementCluster> mTvocCluster;
    std::unique_ptr<MeasurementCluster> mPm25Cluster;
    std::unique_ptr<MeasurementCluster> mPm10Cluster;
    ChangedCallback mChangedCallback;
};

class BridgedWindowCovering final : public BridgedDevice, private chip::app::Clusters::WindowCovering::WindowCoveringDelegate

{
public:
    using ChangedCallback = std::function<void(BridgedWindowCovering &)>;

    /// Returns the Matter status of the command forwarded to the adapter.
    using CommandHandler = chip::Protocols::InteractionModel::Status (*)(BridgedWindowCovering &);
    /// `tilt == true` for a tilt movement (GoToTiltPercentage, or the tilt
    /// half of UpOrOpen/DownOrClose on a position-aware-tilt endpoint).
    using MovementHandler = chip::Protocols::InteractionModel::Status (*)(BridgedWindowCovering &, bool tilt);

    BridgedWindowCovering(const model::DeviceDescriptor & descriptor, std::string uniqueId);

    /// Installs the adapter-facing handlers. Passing nullptr disables command
    /// forwarding (used during shutdown).
    static void SetCommandHandlers(MovementHandler movement, CommandHandler stop);

    uint16_t GetCurrentPositionLiftPercent100ths() const { return mCurrentPositionLiftPercent100ths; }
    uint16_t GetTargetPositionLiftPercent100ths() const { return mTargetPositionLiftPercent100ths; }
    uint16_t GetCurrentPositionTiltPercent100ths() const { return mCurrentPositionTiltPercent100ths; }
    uint16_t GetTargetPositionTiltPercent100ths() const { return mTargetPositionTiltPercent100ths; }
    bool HasTilt() const { return mHasTilt; }
    uint32_t GetFeatureMap() const { return mFeatureMap; }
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
    void ApplyTargetPositionTiltPercent100ths(uint16_t value);
    void ApplyCurrentPositionTiltPercent100ths(uint16_t value);
    void ApplyConfigStatus(uint8_t value);
    void ApplyOperationalStatus(uint8_t value);
    void ApplyType(uint8_t value);
    void ApplyEndProductType(uint8_t value);
    void ApplyMode(uint8_t value);

    /// Applies state reported by the adapter. The tilt arguments are only
    /// significant for a kWindowCoveringTilt device (ignored otherwise).
    void ApplyPosition(uint16_t current, uint16_t target, uint16_t currentTilt, uint16_t targetTilt,
                       model::WindowCoveringMotion motion);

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

    static MovementHandler sMovementHandler;
    static CommandHandler sStopHandler;

    uint16_t mCurrentPositionLiftPercent100ths = 0;
    uint16_t mTargetPositionLiftPercent100ths  = 0;
    uint16_t mCurrentPositionTiltPercent100ths = 0;
    uint16_t mTargetPositionTiltPercent100ths  = 0;
    bool mHasTilt                              = false;
    uint32_t mFeatureMap                       = 0x5;
    uint8_t mType                              = 4;  // WindowCovering::Type::kDrapery
    uint8_t mEndProductType                    = 16; // WindowCovering::EndProductType::kCentralCurtain
    uint8_t mConfigStatus                      = 0;
    uint8_t mOperationalStatus                 = 0;
    uint8_t mMode                              = 0;
    model::WindowCoveringMotion mMotion        = model::WindowCoveringMotion::kStopped;
    ChangedCallback mChangedCallback;
};

} // namespace dxh::bridge
