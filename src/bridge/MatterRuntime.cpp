/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "MatterRuntime.h"

#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/clusters/illuminance-measurement-server/CodegenIntegration.h>
#include <app/clusters/relative-humidity-measurement-server/CodegenIntegration.h>
#include <app/clusters/temperature-measurement-server/CodegenIntegration.h>
#include <app/reporting/reporting.h>
#include <lib/support/CHIPMem.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/PlatformManager.h>

#include <algorithm>
#include <set>
#include <utility>
#include <variant>

#include "BridgeEndpointManager.h"
#include "BridgedAttributeAccess.h"
#include "BridgedDevice.h"

using namespace chip;
using namespace chip::app::Clusters;
using chip::Protocols::InteractionModel::Status;

namespace dxh::bridge {

namespace {

bool IsZeroUid(const model::StableUid & uid)
{
    return std::all_of(uid.begin(), uid.end(), [](uint8_t byte) { return byte == 0; });
}

/// Compares the fields whose change has an effect on the bridged endpoint.
/// Diagnostics (sourceKey, profileRevision, model/firmware, ...) do not.
bool SameAppliedContent(const model::EntityRecord & left, const model::EntityRecord & right)
{
    return left.kind == right.kind && left.stableUid == right.stableUid && left.present == right.present &&
        left.name == right.name && left.profile == right.profile && left.online == right.online &&
        left.availability == right.availability && left.state == right.state;
}

void AddStats(MatterRuntime::ApplyStats & total, const MatterRuntime::ApplyStats & delta)
{
    total.added += delta.added;
    total.updated += delta.updated;
    total.removed += delta.removed;
    total.unchanged += delta.unchanged;
    total.unsupported += delta.unsupported;
    total.skippedUnpublishable += delta.skippedUnpublishable;
    total.stale += delta.stale;
    total.failed += delta.failed;
}

const char * RecordMapErrorName(RecordMapError error)
{
    switch (error)
    {
    case RecordMapError::kNone:
        return "none";
    case RecordMapError::kUnsupportedKind:
        return "unsupported_kind";
    case RecordMapError::kUnsupportedProfile:
        return "unsupported_profile";
    case RecordMapError::kMissingRequiredState:
        return "missing_required_state";
    case RecordMapError::kInvalidState:
        return "invalid_state";
    }
    return "unknown";
}

/// Context object for PostApplySnapshot(): owns the copied snapshot until the
/// scheduled work function has run and deleted it.
struct PostedSnapshot
{
    std::string hostEpoch;
    uint64_t revision = 0;
    std::vector<model::EntityRecord> records;
};

} // namespace

MatterRuntime & MatterRuntime::Instance()
{
    static MatterRuntime instance;
    return instance;
}

MatterRuntime::MatterRuntime() = default;

MatterRuntime::~MatterRuntime() = default;

void MatterRuntime::Initialize()
{
    if (mInitialized)
    {
        return;
    }

    mTotalStats  = ApplyStats{};
    mInitialized = true;

    // Matter commands (OnOff attribute writes / WindowCovering movement and
    // stop) are routed to this runtime; the actual host hand-off is the
    // CommandSink installed with SetCommandSink().
    SetOnOffWriteHandler(&MatterRuntime::HandleOnOffWrite);
    SetBrightnessWriteHandler(&MatterRuntime::HandleBrightnessWrite);
    SetColorTemperatureWriteHandler(&MatterRuntime::HandleColorTemperatureWrite);
    SetColorWriteHandler(&MatterRuntime::HandleColorWrite);
    SetThermostatModeWriteHandler(&MatterRuntime::HandleThermostatModeWrite);
    SetThermostatTargetTemperatureWriteHandler(&MatterRuntime::HandleThermostatTargetTemperatureWrite);
    SetVentilationWriteHandler(&MatterRuntime::HandleVentilationWrite);
    SetWindowMotionWriteHandler(&MatterRuntime::HandleWindowMotionWrite);
    BridgedWindowCovering::SetCommandHandlers(&MatterRuntime::HandleWindowCoveringMovement,
                                              &MatterRuntime::HandleWindowCoveringStop);

    ChipLogProgress(DeviceLayer,
                    "MatterRuntime initialized: profiles are OnOffLight/Switch/Outlet, DimmableLight, TemperatureSensor, "
                    "WindowCoveringPosition and WindowCoveringTilt");
}

void MatterRuntime::Shutdown()
{
    if (!mInitialized)
    {
        return;
    }

    SetOnOffWriteHandler(nullptr);
    SetBrightnessWriteHandler(nullptr);
    SetColorTemperatureWriteHandler(nullptr);
    SetColorWriteHandler(nullptr);
    SetThermostatModeWriteHandler(nullptr);
    SetThermostatTargetTemperatureWriteHandler(nullptr);
    SetVentilationWriteHandler(nullptr);
    SetWindowMotionWriteHandler(nullptr);
    BridgedWindowCovering::SetCommandHandlers(nullptr, nullptr);
    mCommandSink = nullptr;

    ApplyStats stats;
    std::vector<model::StableUid> uids;
    uids.reserve(mEntries.size());
    for (const auto & item : mEntries)
    {
        uids.push_back(item.first);
    }
    for (const auto & uid : uids)
    {
        (void) RemoveEntry(uid, stats);
    }

    mEntries.clear();
    mSeenRevisions.clear();
    mHostEpoch.clear();
    mHasSnapshotRevision  = false;
    mLastSnapshotRevision = 0;
    mInitialized          = false;

    ChipLogProgress(DeviceLayer, "MatterRuntime shut down (%u endpoint(s) removed)", stats.removed);
}

void MatterRuntime::TrackHostEpoch(std::string_view hostEpoch)
{
    if (hostEpoch.empty() || mHostEpoch == hostEpoch)
    {
        return;
    }

    mHostEpoch.assign(hostEpoch);
    // Revision ordering is only meaningful inside one hostEpoch: a new
    // HostRuntime session starts its per-record revisions from the beginning
    // again.  Endpoints are kept and re-matched by stableUid.
    mSeenRevisions.clear();
    mHasSnapshotRevision  = false;
    mLastSnapshotRevision = 0;
    ChipLogProgress(DeviceLayer, "MatterRuntime: new hostEpoch %s (revision ordering reset, endpoints kept by stableUid)",
                    mHostEpoch.c_str());
}

MatterRuntime::ApplyStats MatterRuntime::ApplySnapshot(std::string_view hostEpoch, uint64_t revision,
                                                       const std::vector<model::EntityRecord> & records)
{
    ApplyStats stats;
    if (!mInitialized)
    {
        stats.notInitialized = true;
        return stats;
    }
    if (hostEpoch.empty())
    {
        // HostRuntime::Snapshot() returns CatalogSnapshot{} before Initialize().
        // An empty epoch must not be treated as "empty complete snapshot"
        // (which would retire every endpoint).
        stats.rejectedSnapshot = true;
        ChipLogError(DeviceLayer, "MatterRuntime: ApplySnapshot rejected a snapshot with an empty hostEpoch");
        return stats;
    }

    TrackHostEpoch(hostEpoch);

    if (mHasSnapshotRevision && revision < mLastSnapshotRevision)
    {
        stats.rejectedSnapshot = true;
        ChipLogError(DeviceLayer, "MatterRuntime: ignoring stale snapshot revision %llu (last accepted %llu)",
                     static_cast<unsigned long long>(revision), static_cast<unsigned long long>(mLastSnapshotRevision));
        return stats;
    }
    mLastSnapshotRevision = revision;
    mHasSnapshotRevision  = true;

    std::set<model::StableUid> listed;
    for (const model::EntityRecord & record : records)
    {
        listed.insert(record.stableUid);
        ApplyRecordInternal(record, stats);
    }

    // A CatalogSnapshot is a complete view (HostRuntime::Snapshot()).
    // Endpoints this runtime still owns whose stableUid does not appear in the
    // snapshot at all are no longer in the host catalog: retire them.  Removal
    // is keyed by stableUid and never by slot/index; records applied one by
    // one through ApplyRecord() do not come here.
    std::vector<model::StableUid> absent;
    for (const auto & item : mEntries)
    {
        if (listed.count(item.first) == 0)
        {
            absent.push_back(item.first);
        }
    }
    for (const auto & uid : absent)
    {
        (void) RemoveEntry(uid, stats);
    }

    AddStats(mTotalStats, stats);
    return stats;
}

MatterRuntime::ApplyStats MatterRuntime::ApplyRecord(const model::EntityRecord & record)
{
    ApplyStats stats;
    if (!mInitialized)
    {
        stats.notInitialized = true;
        return stats;
    }

    TrackHostEpoch(record.hostEpoch);
    ApplyRecordInternal(record, stats);
    AddStats(mTotalStats, stats);
    return stats;
}

void MatterRuntime::ApplyRecordInternal(const model::EntityRecord & record, ApplyStats & stats)
{
    const model::StableUid & uid = record.stableUid;

    if (IsZeroUid(uid))
    {
        ++stats.failed;
        ChipLogError(DeviceLayer, "MatterRuntime: ignoring an entity record with an all-zero stableUid");
        return;
    }

    const auto seenIt = mSeenRevisions.find(uid);
    if (seenIt != mSeenRevisions.end() && record.revision < seenIt->second)
    {
        ++stats.stale;
        return;
    }

    auto entryIt = mEntries.find(uid);

    if (!record.present)
    {
        if (entryIt == mEntries.end())
        {
            ++stats.unchanged;
        }
        else
        {
            entryIt->second.record = record;
            (void) RemoveEntry(uid, stats);
        }
        mSeenRevisions[uid] = record.revision;
        return;
    }

    // A previous RemoveDevice() failure already tore down the cluster
    // registrations (the SDK endpoint clear failed afterwards).  Finish that
    // removal before treating the stableUid as an active entity again.
    if (entryIt != mEntries.end() && entryIt->second.removePending)
    {
        entryIt->second.record = record;
        if (!RemoveEntry(uid, stats))
        {
            mSeenRevisions[uid] = record.revision;
            return;
        }
        entryIt = mEntries.end();
    }

    const std::optional<model::DeviceKind> kind = DeviceKindForProfile(record.profile);
    const bool kindSupported = kind.has_value() &&
        (record.kind == model::EntityKind::kDevice ||
         (record.kind == model::EntityKind::kGroup && IsGroupRecordProfile(record.profile)));
    if (!kindSupported)
    {
        ++stats.unsupported;
        // Log once per (stableUid, profile) per host epoch to avoid spamming
        // every repeated snapshot with the same skipped entity.
        static std::map<model::StableUid, model::ProfileId> loggedUnsupported;
        const auto logged = loggedUnsupported.find(uid);
        if (logged == loggedUnsupported.end() || logged->second != record.profile)
        {
                        loggedUnsupported[uid] = record.profile;
                        ChipLogProgress(DeviceLayer,
                            "MatterRuntime: skipping unsupported %s entity %s profile=%s (this build supports OnOffLight, "
                            "Switch, Outlet, DimmableLight, TemperatureSensor and WindowCovering position/tilt devices)",
                            record.kind == model::EntityKind::kGroup ? "group" : "device", model::ToUniqueId(uid).c_str(),
                            model::ProfileName(record.profile));
        }
        mSeenRevisions[uid] = record.revision;
        return;
    }

    const RecordMapResult mapped = MapRecordToDeviceDescriptor(record);
    const bool stateValid        = mapped.ok();
    if (!stateValid)
    {
        ++stats.skippedUnpublishable;
        ChipLogError(DeviceLayer, "MatterRuntime: %s record %s (profile=%s) has no publishable state (%s); %s", "device",
                     model::ToUniqueId(uid).c_str(), model::ProfileName(record.profile), RecordMapErrorName(mapped.error),
                     entryIt == mEntries.end() ? "no endpoint is created" : "keeping last valid state and Reachable=false");
    }

    if (entryIt != mEntries.end())
    {
        Entry & entry = entryIt->second;

        if (SameAppliedContent(entry.record, record))
        {
            // Repeated record/snapshot: nothing to do, but refresh the
            // revision bookkeeping so a later older record is still stale.
            entry.record        = record;
            mSeenRevisions[uid] = record.revision;
            ++stats.unchanged;
            return;
        }

        // An empty name must never overwrite the current NodeLabel.
        if (!record.name.empty() && record.name != entry.device->GetName())
        {
            entry.device->SetName(record.name.c_str());
        }

        if (stateValid)
        {
            ApplyState(*entry.device, *mapped.descriptor);
        }
        entry.device->SetReachable(stateValid && mapped.descriptor->reachable);

        entry.record        = record;
        entry.removePending = false;
        mSeenRevisions[uid] = record.revision;
        ++stats.updated;
        return;
    }

    // No endpoint exists for this stableUid.
    if (!stateValid)
    {
        // Missing/invalid mandatory state: do not publish the endpoint.
        mSeenRevisions[uid] = record.revision;
        return;
    }

    const std::string uniqueId            = model::ToUniqueId(uid);
    std::unique_ptr<BridgedDevice> device = CreateDevice(*mapped.descriptor, uniqueId);
    if (device == nullptr)
    {
        ++stats.failed;
        return;
    }

    const int slot = BridgeEndpointManager::Instance().AddDevice(device.get());
    if (slot < 0)
    {
        ChipLogError(DeviceLayer, "MatterRuntime: could not add endpoint for %s (reason=%s)", uniqueId.c_str(),
                     BridgeEndpointManager::AddDeviceErrorName(BridgeEndpointManager::Instance().GetLastAddError()));
        ++stats.failed;
        // Do not record the revision: a later identical snapshot can retry
        // (e.g. after a capacity slot or the endpointId space became free).
        return;
    }

    // TemperatureMeasurement is a code-driven cluster: seed its range and the
    // measured value after the endpoint (and its cluster) exists.  This is
    // the same sequencing BridgeApplication uses for the mock path.
    if (device->GetKind() == model::DeviceKind::kTemperatureSensor)
    {
        auto & sensor = static_cast<BridgedTemperatureSensor &>(*device);
        LogErrorOnFailure(TemperatureMeasurement::SetMeasuredValueRange(sensor.GetEndpointId(), sensor.GetMinMeasuredValue(),
                                                                        sensor.GetMaxMeasuredValue()));
        LogErrorOnFailure(TemperatureMeasurement::SetMeasuredValue(sensor.GetEndpointId(), sensor.GetMeasuredValue()));
    }
    if (device->GetKind() == model::DeviceKind::kHumiditySensor)
    {
        auto & sensor = static_cast<BridgedHumiditySensor &>(*device);
        LogErrorOnFailure(RelativeHumidityMeasurement::SetMeasuredValue(sensor.GetEndpointId(), sensor.GetMeasuredValue()));
    }
    if (device->GetKind() == model::DeviceKind::kLightSensor)
    {
        auto & sensor = static_cast<BridgedLightSensor &>(*device);
        LogErrorOnFailure(IlluminanceMeasurement::SetMeasuredValue(sensor.GetEndpointId(), sensor.GetMeasuredValue()));
    }

    Entry entry;
    entry.record = record;
    entry.device = std::move(device);
    mEntries.emplace(uid, std::move(entry));
    mSeenRevisions[uid] = record.revision;
    ++stats.added;
}

bool MatterRuntime::RemoveEntry(const model::StableUid & stableUid, ApplyStats & stats)
{
    const auto it = mEntries.find(stableUid);
    if (it == mEntries.end())
    {
        return true;
    }

    const int slot = BridgeEndpointManager::Instance().RemoveDevice(it->second.device.get());
    if (slot < 0)
    {
        it->second.removePending = true;
        ++stats.failed;
        ChipLogError(DeviceLayer, "MatterRuntime: failed to remove the endpoint for %s; will retry",
                     model::ToUniqueId(stableUid).c_str());
        return false;
    }

    mEntries.erase(it);
    ++stats.removed;
    return true;
}

std::unique_ptr<BridgedDevice> MatterRuntime::CreateDevice(const model::DeviceDescriptor & descriptor, const std::string & uniqueId)
{
    switch (model::KindOf(descriptor.state))
    {
    case model::DeviceKind::kOnOffLight: {
        auto device = std::make_unique<BridgedOnOffDevice>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedOnOffDevice & light) {
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), OnOff::Id, OnOff::Attributes::OnOff::Id);
        });
        return device;
    }
    case model::DeviceKind::kSwitch:
    case model::DeviceKind::kOutlet: {
        auto device = std::make_unique<BridgedOnOffDevice>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedOnOffDevice & light) {
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), OnOff::Id, OnOff::Attributes::OnOff::Id);
        });
        return device;
    }
    case model::DeviceKind::kDimmableLight: {
        auto device = std::make_unique<BridgedDimmableLight>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedDimmableLight & light) {
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), OnOff::Id, OnOff::Attributes::OnOff::Id);
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), LevelControl::Id,
                                                   LevelControl::Attributes::CurrentLevel::Id);
        });
        return device;
    }
    case model::DeviceKind::kColorTemperatureOnlyLight:
    case model::DeviceKind::kDimmableColorTemperatureLight: {
        auto device = std::make_unique<BridgedColorTemperatureLight>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedColorTemperatureLight & light) {
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), OnOff::Id, OnOff::Attributes::OnOff::Id);
            if (light.HasLevel())
            {
                MatterReportingAttributeChangeCallback(light.GetEndpointId(), LevelControl::Id,
                                                       LevelControl::Attributes::CurrentLevel::Id);
            }
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), ColorControl::Id,
                                                   ColorControl::Attributes::ColorTemperatureMireds::Id);
        });
        return device;
    }
    case model::DeviceKind::kColorLight: {
        auto device = std::make_unique<BridgedColorLight>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedColorLight & light) {
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), OnOff::Id, OnOff::Attributes::OnOff::Id);
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), LevelControl::Id,
                                                   LevelControl::Attributes::CurrentLevel::Id);
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), ColorControl::Id,
                                                   ColorControl::Attributes::CurrentHue::Id);
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), ColorControl::Id,
                                                   ColorControl::Attributes::CurrentSaturation::Id);
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), ColorControl::Id,
                                                   ColorControl::Attributes::CurrentX::Id);
            MatterReportingAttributeChangeCallback(light.GetEndpointId(), ColorControl::Id,
                                                   ColorControl::Attributes::CurrentY::Id);
        });
        return device;
    }
    case model::DeviceKind::kThermostat:
    case model::DeviceKind::kHeater: {
        auto device = std::make_unique<BridgedThermostat>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedThermostat & thermostat) {
            const EndpointId endpoint = thermostat.GetEndpointId();
            MatterReportingAttributeChangeCallback(endpoint, Thermostat::Id, Thermostat::Attributes::LocalTemperature::Id);
            MatterReportingAttributeChangeCallback(endpoint, Thermostat::Id, Thermostat::Attributes::SystemMode::Id);
            MatterReportingAttributeChangeCallback(endpoint, Thermostat::Id,
                                                   Thermostat::Attributes::OccupiedHeatingSetpoint::Id);
            if (!thermostat.IsHeater())
            {
                MatterReportingAttributeChangeCallback(endpoint, Thermostat::Id,
                                                       Thermostat::Attributes::OccupiedCoolingSetpoint::Id);
                MatterReportingAttributeChangeCallback(endpoint, Thermostat::Id,
                                                       Thermostat::Attributes::MinSetpointDeadBand::Id);
            }
        });
        return device;
    }
    case model::DeviceKind::kVentilation: {
        auto device = std::make_unique<BridgedVentilation>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedVentilation & ventilation) {
            MatterReportingAttributeChangeCallback(ventilation.GetEndpointId(), OnOff::Id, OnOff::Attributes::OnOff::Id);
        });
        return device;
    }
    case model::DeviceKind::kHumiditySensor: {
        auto device = std::make_unique<BridgedHumiditySensor>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedHumiditySensor & sensor) {
            LogErrorOnFailure(RelativeHumidityMeasurement::SetMeasuredValue(sensor.GetEndpointId(), sensor.GetMeasuredValue()));
        });
        return device;
    }
    case model::DeviceKind::kLightSensor: {
        auto device = std::make_unique<BridgedLightSensor>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedLightSensor & sensor) {
            LogErrorOnFailure(IlluminanceMeasurement::SetMeasuredValue(sensor.GetEndpointId(), sensor.GetMeasuredValue()));
        });
        return device;
    }
    case model::DeviceKind::kAirQualitySensor: {
        return std::make_unique<BridgedAirQualitySensor>(descriptor, uniqueId);
    }
    case model::DeviceKind::kCarbonDioxideSensor: {
        return std::make_unique<BridgedCarbonDioxideSensor>(descriptor, uniqueId);
    }
    case model::DeviceKind::kOccupancySensor:
    case model::DeviceKind::kMotionSensor: {
        return std::make_unique<BridgedOccupancySensor>(descriptor, uniqueId);
    }
    case model::DeviceKind::kTemperatureSensor: {
        auto device = std::make_unique<BridgedTemperatureSensor>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedTemperatureSensor & sensor) {
            // Code-driven cluster: publishing the mirrored value reports it.
            LogErrorOnFailure(TemperatureMeasurement::SetMeasuredValue(sensor.GetEndpointId(), sensor.GetMeasuredValue()));
        });
        return device;
    }
    case model::DeviceKind::kWindowCovering:
    case model::DeviceKind::kWindowCoveringTilt: {
        auto device = std::make_unique<BridgedWindowCovering>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedWindowCovering & windowCovering) { windowCovering.PublishState(); });
        return device;
    }
    case model::DeviceKind::kWindowCoveringBinary:
    case model::DeviceKind::kRemoteWindow: {
        return std::make_unique<BridgedWindowCoveringBinary>(descriptor, uniqueId);
    }
    case model::DeviceKind::kRemoteSwitch:
    case model::DeviceKind::kRemoteLight: {
        return std::make_unique<BridgedRemoteOnOff>(descriptor, uniqueId);
    }
    case model::DeviceKind::kOnOffGroup: {
        auto device = std::make_unique<BridgedOnOffDevice>(descriptor, uniqueId);
        device->SetChangedCallback([](BridgedOnOffDevice & group) {
            MatterReportingAttributeChangeCallback(group.GetEndpointId(), OnOff::Id, OnOff::Attributes::OnOff::Id);
        });
        return device;
    }
    case model::DeviceKind::kMultiParameterSensor: {
        return std::make_unique<BridgedMultiParameterSensor>(descriptor, uniqueId);
    }
    default:
        // Colour-control profiles have no endpoint template yet (see the
        // MatterRuntimeMapping.h supported list).
        break;
    }
    return nullptr;
}

void MatterRuntime::ApplyState(BridgedDevice & device, const model::DeviceDescriptor & descriptor)
{
    switch (device.GetKind())
    {
    case model::DeviceKind::kOnOffLight: {
        const auto & state = std::get<model::OnOffLightState>(descriptor.state);
        static_cast<BridgedOnOffDevice &>(device).ApplyOnOff(state.onOff);
        break;
    }
    case model::DeviceKind::kSwitch: {
        const auto & state = std::get<model::SwitchState>(descriptor.state);
        static_cast<BridgedOnOffDevice &>(device).ApplyOnOff(state.onOff);
        break;
    }
    case model::DeviceKind::kOutlet: {
        const auto & state = std::get<model::OutletState>(descriptor.state);
        static_cast<BridgedOnOffDevice &>(device).ApplyOnOff(state.onOff);
        break;
    }
    case model::DeviceKind::kDimmableLight: {
        const auto & state = std::get<model::DimmableLightState>(descriptor.state);
        auto & light       = static_cast<BridgedDimmableLight &>(device);
        light.ApplyOnOff(state.onOff);
        light.ApplyCurrentLevel(state.currentLevel);
        break;
    }
    case model::DeviceKind::kColorTemperatureOnlyLight: {
        const auto & state = std::get<model::ColorTemperatureOnlyLightState>(descriptor.state);
        auto & light       = static_cast<BridgedColorTemperatureLight &>(device);
        light.ApplyOnOff(state.onOff);
        light.ApplyColorTemperatureMireds(state.colorTemperatureMireds);
        break;
    }
    case model::DeviceKind::kDimmableColorTemperatureLight: {
        const auto & state = std::get<model::DimmableColorTemperatureLightState>(descriptor.state);
        auto & light       = static_cast<BridgedColorTemperatureLight &>(device);
        light.ApplyOnOff(state.onOff);
        light.ApplyCurrentLevel(state.currentLevel);
        light.ApplyColorTemperatureMireds(state.colorTemperatureMireds);
        break;
    }
    case model::DeviceKind::kColorLight: {
        const auto & state = std::get<model::ColorLightState>(descriptor.state);
        auto & light       = static_cast<BridgedColorLight &>(device);
        light.ApplyOnOff(state.onOff);
        light.ApplyCurrentLevel(state.currentLevel);
        light.ApplyColor(state.hue, state.saturation, state.currentX, state.currentY);
        break;
    }
    case model::DeviceKind::kThermostat: {
        const auto & state = std::get<model::ThermostatState>(descriptor.state);
        auto & thermostat  = static_cast<BridgedThermostat &>(device);
        thermostat.ApplyHvacMode(state.hvacMode);
        thermostat.ApplyTargetTemperatureCentiC(state.targetTemperatureCentiC);
        thermostat.ApplyLocalTemperatureCentiC(state.localTemperatureCentiC);
        break;
    }
    case model::DeviceKind::kHeater: {
        const auto & state = std::get<model::HeaterState>(descriptor.state);
        auto & thermostat  = static_cast<BridgedThermostat &>(device);
        thermostat.ApplyHvacMode(state.hvacMode);
        thermostat.ApplyTargetTemperatureCentiC(state.targetTemperatureCentiC);
        thermostat.ApplyLocalTemperatureCentiC(state.localTemperatureCentiC);
        break;
    }
    case model::DeviceKind::kVentilation: {
        const auto & state = std::get<model::VentilationState>(descriptor.state);
        static_cast<BridgedVentilation &>(device).ApplyState(state.onOff, state.ventilationMode);
        break;
    }
    case model::DeviceKind::kHumiditySensor: {
        const auto & state = std::get<model::HumiditySensorState>(descriptor.state);
        static_cast<BridgedHumiditySensor &>(device).ApplyMeasuredValue(state.measuredValue);
        break;
    }
    case model::DeviceKind::kLightSensor: {
        const auto & state = std::get<model::LightSensorState>(descriptor.state);
        static_cast<BridgedLightSensor &>(device).ApplyMeasuredValue(state.measuredValue);
        break;
    }
    case model::DeviceKind::kAirQualitySensor: {
        const auto & state = std::get<model::AirQualitySensorState>(descriptor.state);
        static_cast<BridgedAirQualitySensor &>(device).ApplyAirQuality(state.airQuality);
        break;
    }
    case model::DeviceKind::kCarbonDioxideSensor: {
        const auto & state = std::get<model::CarbonDioxideSensorState>(descriptor.state);
        static_cast<BridgedCarbonDioxideSensor &>(device).ApplyState(state.co2Ppm, state.airQuality);
        break;
    }
    case model::DeviceKind::kOccupancySensor: {
        const auto & state = std::get<model::OccupancySensorState>(descriptor.state);
        static_cast<BridgedOccupancySensor &>(device).ApplyOccupied(state.occupied);
        break;
    }
    case model::DeviceKind::kMotionSensor: {
        const auto & state = std::get<model::MotionSensorState>(descriptor.state);
        static_cast<BridgedOccupancySensor &>(device).ApplyOccupied(state.motionDetected);
        break;
    }
    case model::DeviceKind::kTemperatureSensor: {
        const auto & state = std::get<model::TemperatureSensorState>(descriptor.state);
        static_cast<BridgedTemperatureSensor &>(device).ApplyMeasuredValue(state.measuredValue);
        break;
    }
    case model::DeviceKind::kWindowCovering: {
        const auto & state = std::get<model::WindowCoveringState>(descriptor.state);
        static_cast<BridgedWindowCovering &>(device).ApplyPosition(state.liftPercent100ths, state.targetLiftPercent100ths, 0, 0,
                                                                   state.motion);
        break;
    }
    case model::DeviceKind::kWindowCoveringTilt: {
        const auto & state = std::get<model::WindowCoveringTiltState>(descriptor.state);
        static_cast<BridgedWindowCovering &>(device).ApplyPosition(state.liftPercent100ths, state.targetLiftPercent100ths,
                                                                   state.tiltPercent100ths, state.targetTiltPercent100ths,
                                                                   state.motion);
        break;
    }
    case model::DeviceKind::kWindowCoveringBinary: {
        const auto & state = std::get<model::WindowCoveringBinaryState>(descriptor.state);
        static_cast<BridgedWindowCoveringBinary &>(device).ApplyMotion(state.motion);
        break;
    }
    case model::DeviceKind::kOnOffGroup: {
        const auto & state = std::get<model::OnOffGroupState>(descriptor.state);
        static_cast<BridgedOnOffDevice &>(device).ApplyOnOff(state.onOff);
        break;
    }
    case model::DeviceKind::kMultiParameterSensor: {
        const auto & state = std::get<model::MultiParameterSensorState>(descriptor.state);
        static_cast<BridgedMultiParameterSensor &>(device).ApplyState(state);
        break;
    }
    case model::DeviceKind::kRemoteSwitch:
    case model::DeviceKind::kRemoteLight:
    case model::DeviceKind::kRemoteWindow:
        // C-05/C-06 virtual action endpoints: the record has no device state.
        // The OnOff / OperationalStatus mirror holds the last accepted action.
        break;
    default:
        break;
    }
}

bool MatterRuntime::PostApplyRecord(const model::EntityRecord & record)
{
    auto * copy = Platform::New<model::EntityRecord>(record);
    if (copy == nullptr)
    {
        ChipLogError(DeviceLayer, "MatterRuntime: out of memory while posting an entity record");
        return false;
    }

    const CHIP_ERROR err =
        DeviceLayer::PlatformMgr().ScheduleWork(&MatterRuntime::ApplyPostedRecord, reinterpret_cast<intptr_t>(copy));
    if (err != CHIP_NO_ERROR)
    {
        Platform::Delete(copy);
        ChipLogError(DeviceLayer, "MatterRuntime: ScheduleWork(ApplyRecord) failed: %" CHIP_ERROR_FORMAT, err.Format());
        return false;
    }
    return true;
}

bool MatterRuntime::PostApplySnapshot(std::string hostEpoch, uint64_t revision, std::vector<model::EntityRecord> records)
{
    auto * posted = Platform::New<PostedSnapshot>();
    if (posted == nullptr)
    {
        ChipLogError(DeviceLayer, "MatterRuntime: out of memory while posting a snapshot");
        return false;
    }
    posted->hostEpoch = std::move(hostEpoch);
    posted->revision  = revision;
    posted->records   = std::move(records);

    const CHIP_ERROR err =
        DeviceLayer::PlatformMgr().ScheduleWork(&MatterRuntime::ApplyPostedSnapshot, reinterpret_cast<intptr_t>(posted));
    if (err != CHIP_NO_ERROR)
    {
        Platform::Delete(posted);
        ChipLogError(DeviceLayer, "MatterRuntime: ScheduleWork(ApplySnapshot) failed: %" CHIP_ERROR_FORMAT, err.Format());
        return false;
    }
    return true;
}

void MatterRuntime::ApplyPostedRecord(intptr_t context)
{
    auto * record = reinterpret_cast<model::EntityRecord *>(context);
    Instance().ApplyRecord(*record);
    Platform::Delete(record);
}

void MatterRuntime::ApplyPostedSnapshot(intptr_t context)
{
    auto * posted = reinterpret_cast<PostedSnapshot *>(context);
    Instance().ApplySnapshot(posted->hostEpoch, posted->revision, posted->records);
    Platform::Delete(posted);
}

void MatterRuntime::SetCommandSink(CommandSink sink)
{
    mCommandSink = std::move(sink);
}

Status MatterRuntime::DispatchCommand(const CommandRequest & request)
{
    // Copy before invoking: the sink may replace itself reentrantly.
    const CommandSink sink = mCommandSink;
    if (!sink)
    {
        ChipLogError(DeviceLayer, "MatterRuntime: no CommandSink installed; rejecting command for %s",
                     model::ToUniqueId(request.stableUid).c_str());
        return Status::Failure;
    }

    // true only means accepted for forwarding; state still has to arrive via
    // ApplyRecord()/ApplySnapshot().
    return sink(request) ? Status::Success : Status::Failure;
}

Status MatterRuntime::HandleOnOffWrite(BridgedDevice & device, bool on)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid = *stableUid;
    request.onOff     = on;
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleBrightnessWrite(BridgedDevice & device, uint8_t brightnessPercent)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }
    if (brightnessPercent == 0 || brightnessPercent > 100)
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid         = *stableUid;
    request.brightnessPercent = brightnessPercent;
    if (device.GetKind() == model::DeviceKind::kColorLight)
    {
        // The host's kColorLight command requires color and brightnessPercent
        // together: complete the current mirrored HS colour.
        auto & light                              = static_cast<BridgedColorLight &>(device);
        const std::optional<uint16_t> hueDegrees  = model::MatterHueToDegrees(light.GetCurrentHue());
        const std::optional<uint8_t> saturation   = model::MatterSaturationToPercent(light.GetCurrentSaturation());
        VerifyOrReturnValue(hueDegrees.has_value() && saturation.has_value(), Status::Failure);
        request.color = model::HsvColor{ *hueDegrees, *saturation };
    }
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleColorTemperatureWrite(BridgedDevice & device, uint32_t colorTemperatureKelvin)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }
    if (!model::KelvinToMatterMired(colorTemperatureKelvin).has_value())
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid              = *stableUid;
    request.colorTemperatureKelvin = colorTemperatureKelvin;
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleColorWrite(BridgedDevice & device, model::HsvColor color, uint8_t brightnessPercent)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }
    if (color.hueDegrees > 360 || color.saturationPercent > 100 || brightnessPercent == 0 || brightnessPercent > 100)
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid         = *stableUid;
    request.color             = color;
    request.brightnessPercent = brightnessPercent;
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleThermostatModeWrite(BridgedDevice & device, model::HvacMode hvacMode)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }
    if (static_cast<uint8_t>(hvacMode) > static_cast<uint8_t>(model::HvacMode::kDry))
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid = *stableUid;
    request.hvacMode  = hvacMode;
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleThermostatTargetTemperatureWrite(BridgedDevice & device, int32_t targetTemperatureCentiC)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }
    if (targetTemperatureCentiC < model::kMatterTemperatureMinCentiC ||
        targetTemperatureCentiC > model::kMatterTemperatureMaxCentiC)
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid                = *stableUid;
    request.targetTemperatureCentiC  = targetTemperatureCentiC;
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleVentilationWrite(BridgedDevice & device, bool onOff,
                                              std::optional<model::VentilationMode> ventilationMode)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }
    if (ventilationMode.has_value() &&
        static_cast<uint8_t>(*ventilationMode) > static_cast<uint8_t>(model::VentilationMode::kIndoorLoop))
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid = *stableUid;
    request.onOff     = onOff;
    if (onOff && ventilationMode.has_value())
    {
        request.ventilationMode = *ventilationMode;
    }
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleWindowMotionWrite(BridgedDevice & device, model::WindowMotion motion)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid    = *stableUid;
    request.windowMotion = motion;
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleWindowCoveringMovement(BridgedWindowCovering & device, bool tilt)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }

    if (tilt)
    {
        const std::optional<int16_t> tiltDegrees = model::MatterTiltToTiltDegrees(device.GetTargetPositionTiltPercent100ths());
        if (!tiltDegrees.has_value())
        {
            return Status::Failure;
        }
        CommandRequest request;
        request.stableUid   = *stableUid;
        request.tiltDegrees = *tiltDegrees;
        return Instance().DispatchCommand(request);
    }

    // UpOrOpen/DownOrClose/GoToLiftPercentage all set
    // TargetPositionLiftPercent100ths before they invoke this delegate
    // (WindowCoveringCluster.cpp).  Matter lift 0=open..10000=closed -> the
    // canonical EntityState liftPercent 0=closed..100=open.
    const std::optional<uint8_t> liftPercent = model::MatterLiftToOpenPercent(device.GetTargetPositionLiftPercent100ths());
    if (!liftPercent.has_value())
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid   = *stableUid;
    request.liftPercent = *liftPercent;
    return Instance().DispatchCommand(request);
}

Status MatterRuntime::HandleWindowCoveringStop(BridgedWindowCovering & device)
{
    const std::optional<model::StableUid> stableUid = model::StableUidFromUniqueId(device.GetUniqueId());
    if (!stableUid.has_value() || Instance().mEntries.count(*stableUid) == 0)
    {
        return Status::Failure;
    }

    CommandRequest request;
    request.stableUid    = *stableUid;
    request.windowMotion = model::WindowMotion::kStopped;
    return Instance().DispatchCommand(request);
}

} // namespace dxh::bridge
