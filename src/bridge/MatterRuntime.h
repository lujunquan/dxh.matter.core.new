/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * MatterRuntime: the process-internal seam that applies HostRuntime entity
 * records (CatalogSnapshot / EntityRecord) to the dynamic bridged endpoints.
 *
 * Scope of this first wave (Gate 2 hardening + first Gate 3 device families):
 *   * kOnOffLight              -> BridgedOnOffDevice     (0x0100)
 *   * kSwitch                  -> BridgedOnOffDevice     (0x010F)
 *   * kOutlet                  -> BridgedOnOffDevice     (0x010A)
 *   * kDimmableLight           -> BridgedDimmableLight   (0x0101 + LevelControl)
 *   * kTemperatureSensor       -> BridgedTemperatureSensor
 *   * kWindowCoveringPosition  -> BridgedWindowCovering  (Lift + PositionAwareLift)
 *   * kWindowCoveringTilt      -> BridgedWindowCovering  (Lift + Tilt + both PositionAware)
 * Every other profile (including the colour-control profiles), and every
 * group record, is skipped and counted as unsupported.  No capacity claim
 * (255 endpoints) and no controller acceptance is implied by this class.
 *
 * THREADING
 * =========
 * Every Apply method, plus Initialize/Shutdown/SetCommandSink, must be called
 * on the Matter thread (the thread that owns the SDK attribute storage and
 * the dynamic endpoint registries).  They never post work themselves.
 *
 * Callers on another thread (e.g. the HostRuntime event-loop thread or the
 * HostRuntime event sink) use PostApplyRecord()/PostApplySnapshot(), which
 * copy the value and hand it to DeviceLayer::PlatformMgr().ScheduleWork().
 * The work function runs on the Matter thread and calls the same Apply* code.
 * Post* never touches a Matter object from the calling thread.
 *
 * LIFECYCLE (all on the Matter thread)
 * ====================================
 *   ApplicationInit():
 *       BridgeEndpointManager::Instance().Initialize();   // existing step
 *       MatterRuntime::Instance().Initialize();           // new step, after it
 *   after HostRuntime::Initialize() returned its snapshot:
 *       matterRuntime.ApplySnapshot(hostRuntime.Snapshot());
 *   then install the HostRuntime event sink:
 *       hostRuntime.SetEventSink([&](auto record) {
 *           if (record) matterRuntime.PostApplyRecord(*record);  // any thread
 *       });
 *   ApplicationShutdown():  matterRuntime.Shutdown();  // before SDK teardown
 *
 * The class does not initialize the SDK, does not call
 * BridgeEndpointManager::Initialize(), and does not read host state/SQLite.
 * It only consumes full EntityRecords handed over by the composition root.
 *
 * IDENTITY
 * ========
 * record.stableUid is the only identity.  The device is constructed with
 * UniqueID == model::ToUniqueId(record.stableUid) (32 uppercase hex), and
 * BridgeEndpointManager::AddDevice() parses exactly that UniqueID into the
 * StableUid it keys the persistent EndpointIdAllocator on.  It never calls
 * MakeStableUniqueId(adapterName, physicalId) for these endpoints, so the
 * endpointId (and the controller-visible UniqueID) is independent of adapter
 * naming and of discovery order: the same stableUid gets the same endpointId
 * again after a restart, and a different stableUid never reuses it.
 * DeviceDescriptor.physicalId is also ToUniqueId(stableUid) and is used only
 * for logs / diagnostics.
 *
 * RECORD SEMANTICS
 * ================
 *  * A record with present=false retires the endpoint for that stableUid
 *    (BridgeEndpointManager keeps the endpointId as a per-stableUid
 *    tombstone).  A present=false record for an unknown stableUid is a no-op.
 *  * ApplySnapshot() expects the complete HostRuntime::Snapshot(): after all
 *    records were applied, an endpoint this runtime still owns whose
 *    stableUid is absent from the snapshot is retired as well.  Records
 *    applied one by one through ApplyRecord() never delete unrelated
 *    endpoints.
 *  * Reachable = record.present && availability == kFresh &&
 *    online == kOnline.  A stale/offline/unknown-online record keeps the last
 *    valid state but sets BDBI Reachable=false (and the WindowCovering
 *    Operational config bit through the existing reachability callback).
 *    Missing values are never turned into 0/false.
 *  * A supported profile whose mandatory state field is absent (or a present
 *    value outside its canonical range) is not published when no endpoint
 *    exists yet.  For an existing endpoint the last valid state is kept and
 *    Reachable is forced to false.  The skipped record is counted.
 *  * A non-empty name updates BDBI NodeLabel (which reports the attribute
 *    change itself); an empty name never overwrites the existing name.
 *  * Records are ordered by revision per stableUid within a hostEpoch.  A
 *    record with an older revision than the last applied one is ignored
 *    (counted as stale).  A changed hostEpoch resets the revision ordering;
 *    endpoints are re-matched by stableUid, never by discovery order.
 *  * Repeated identical snapshots/records are idempotent: they change no
 *    state and count as unchanged.
 */

#pragma once

#include <protocols/interaction_model/StatusCode.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "MatterRuntimeMapping.h"
#include "model/EntityTypes.h"

namespace dxh::bridge {

class BridgedDevice;
class BridgedOnOffDevice;
class BridgedDimmableLight;
class BridgedWindowCovering;

class MatterRuntime
{
public:
    /// Counters for one Apply*() call (and, through GetStats(), accumulated
    /// numeric totals since Initialize()).
    struct ApplyStats
    {
        uint32_t added                = 0;     ///< new endpoints created
        uint32_t updated              = 0;     ///< endpoints whose name/state/reachability changed
        uint32_t removed              = 0;     ///< endpoints retired (present=false or absent from a full snapshot)
        uint32_t unchanged            = 0;     ///< repeated record or unknown tombstone: no-op
        uint32_t unsupported          = 0;     ///< profile/kind this phase cannot expose
        uint32_t skippedUnpublishable = 0;     ///< supported profile, missing/invalid required state
        uint32_t stale                = 0;     ///< old revision (same hostEpoch) ignored
        uint32_t failed               = 0;     ///< BridgeEndpointManager AddDevice/RemoveDevice failure
        bool notInitialized           = false; ///< Initialize() has not run: nothing was touched
        bool rejectedSnapshot         = false; ///< empty hostEpoch or snapshot older than the last accepted one
    };

    /// A typed command the Matter side wants the host to execute.  It is a
    /// bridge-local value object (no host header dependency).  The composition
    /// root maps it to HostRuntime::SubmitCommand() in its CommandSink, e.g.:
    ///   onOff          -> HostCommandRequest::command.onOff
    ///   brightnessPercent -> HostCommandRequest::command.brightnessPercent (1..100)
    ///   tiltDegrees    -> HostCommandRequest::command.tiltDegrees   (-90..90)
    ///   liftPercent    -> HostCommandRequest::command.liftPercent  (0=closed,100=open)
    ///   windowMotion   -> HostCommandRequest::command.windowMotion (kStopped for StopMotion)
    ///
    /// The sink is invoked synchronously on the Matter thread.  Returning
    /// true only means "accepted for forwarding" - it does NOT mean the
    /// device reached the target state.  State must come back through
    /// ApplyRecord()/ApplySnapshot() from HostRuntime; MatterRuntime never
    /// optimistically writes state.
    struct CommandRequest
    {
        model::StableUid stableUid{};
        std::optional<bool> onOff;                       ///< OnOff write (On/Off/Toggle)
        std::optional<uint8_t> brightnessPercent;        ///< LevelControl target; canonical 0..100 %
        std::optional<uint32_t> colorTemperatureKelvin;  ///< ColorControl CT target; canonical Kelvin
        std::optional<model::HsvColor> color;             ///< ColorControl HS target; canonical hue/saturation
        std::optional<int16_t> tiltDegrees;              ///< window tilt target; canonical -90..90 degrees
        std::optional<uint8_t> liftPercent;              ///< window target; canonical 0=closed .. 100=open
        std::optional<model::WindowMotion> windowMotion; ///< kStopped for StopMotion
        std::optional<model::HvacMode> hvacMode;         ///< Thermostat SystemMode target
        std::optional<int32_t> targetTemperatureCentiC;  ///< Thermostat single setpoint target (ac_set_temp / fh_set_temp)
        std::optional<model::VentilationMode> ventilationMode; ///< Ventilation fa_work_mode target
    };

    using CommandSink = std::function<bool(const CommandRequest &)>;

    static MatterRuntime & Instance();

    /// Matter thread only.  Must run after BridgeEndpointManager::Initialize()
    /// and after the Matter stack (PlatformMgr/attribute storage) is up.
    /// Installs the OnOff attribute-write and WindowCovering delegate handlers
    /// so they dispatch to the CommandSink.  Idempotent.
    void Initialize();

    /// Matter thread only.  Removes every endpoint still owned by this
    /// runtime and clears the handlers/sink.  Call before SDK shutdown.
    void Shutdown();

    bool IsInitialized() const { return mInitialized; }

    /// Matter thread only.  Applies the complete snapshot returned by
    /// HostRuntime::Snapshot().  The template overload accepts
    /// dxh::host::CatalogSnapshot directly (hostEpoch/revision/records) without
    /// making this bridge header depend on the host module.
    ApplyStats ApplySnapshot(std::string_view hostEpoch, uint64_t revision, const std::vector<model::EntityRecord> & records);

    template <typename Snapshot>
    ApplyStats ApplySnapshot(const Snapshot & snapshot)
    {
        return ApplySnapshot(std::string_view{ snapshot.hostEpoch }, snapshot.revision, snapshot.records);
    }

    /// Matter thread only.  Applies one full EntityRecord (present, name,
    /// online, availability, state).  Unknown stableUids never touch other
    /// endpoints.
    ApplyStats ApplyRecord(const model::EntityRecord & record);

    /// Any thread.  Copies the input and posts it to the Matter thread with
    /// PlatformMgr().ScheduleWork().  Returns false if the copy or the
    /// scheduler rejected the work (nothing is applied in that case).
    bool PostApplyRecord(const model::EntityRecord & record);

    bool PostApplySnapshot(std::string hostEpoch, uint64_t revision, std::vector<model::EntityRecord> records);

    template <typename Snapshot>
    bool PostApplySnapshot(const Snapshot & snapshot)
    {
        return PostApplySnapshot(std::string{ snapshot.hostEpoch }, snapshot.revision,
                                 std::vector<model::EntityRecord>(snapshot.records.begin(), snapshot.records.end()));
    }

    /// Matter thread only.  Installs (or clears) the command sink.  Without a
    /// sink, OnOff writes and WindowCovering commands return Failure.
    void SetCommandSink(CommandSink sink);
    bool HasCommandSink() const { return static_cast<bool>(mCommandSink); }

    /// Accumulated numeric counters (flags are not accumulated).
    const ApplyStats & GetStats() const { return mTotalStats; }

private:
    struct Entry
    {
        std::unique_ptr<BridgedDevice> device;
        model::EntityRecord record; ///< last record applied for this stableUid
        bool removePending = false; ///< RemoveDevice() failed; retried on the next touch
    };

    MatterRuntime();
    ~MatterRuntime();
    MatterRuntime(const MatterRuntime &)             = delete;
    MatterRuntime & operator=(const MatterRuntime &) = delete;

    void TrackHostEpoch(std::string_view hostEpoch);
    void ApplyRecordInternal(const model::EntityRecord & record, ApplyStats & stats);
    bool RemoveEntry(const model::StableUid & stableUid, ApplyStats & stats);
    std::unique_ptr<BridgedDevice> CreateDevice(const model::DeviceDescriptor & descriptor, const std::string & uniqueId);
    void ApplyState(BridgedDevice & device, const model::DeviceDescriptor & descriptor);
    chip::Protocols::InteractionModel::Status DispatchCommand(const CommandRequest & request);

    static void ApplyPostedRecord(intptr_t context);
    static void ApplyPostedSnapshot(intptr_t context);

    static chip::Protocols::InteractionModel::Status HandleOnOffWrite(BridgedDevice & device, bool on);
    static chip::Protocols::InteractionModel::Status HandleBrightnessWrite(BridgedDevice & device,
                                                                           uint8_t brightnessPercent);
    static chip::Protocols::InteractionModel::Status HandleColorTemperatureWrite(BridgedDevice & device,
                                                                                  uint32_t colorTemperatureKelvin);
    static chip::Protocols::InteractionModel::Status HandleColorWrite(BridgedDevice & device, model::HsvColor color,
                                                                       uint8_t brightnessPercent);
    static chip::Protocols::InteractionModel::Status HandleThermostatModeWrite(BridgedDevice & device, model::HvacMode hvacMode);
    static chip::Protocols::InteractionModel::Status HandleThermostatTargetTemperatureWrite(BridgedDevice & device,
                                                                                            int32_t targetTemperatureCentiC);
    static chip::Protocols::InteractionModel::Status HandleVentilationWrite(BridgedDevice & device, bool onOff,
                                                                            std::optional<model::VentilationMode> ventilationMode);
    /// LF-only WindowCovering (WindowCoveringBinary / C-06 RemoteWindow) motion action.
    static chip::Protocols::InteractionModel::Status HandleWindowMotionWrite(BridgedDevice & device,
                                                                             model::WindowMotion motion);
    static chip::Protocols::InteractionModel::Status HandleWindowCoveringMovement(BridgedWindowCovering & device, bool tilt);
    static chip::Protocols::InteractionModel::Status HandleWindowCoveringStop(BridgedWindowCovering & device);

    /// Map[stableUid] -> endpoint entry; std::array has a lexicographic operator<.
    std::map<model::StableUid, Entry> mEntries;
    /// Highest record revision applied per stableUid in the current hostEpoch.
    std::map<model::StableUid, uint64_t> mSeenRevisions;
    std::string mHostEpoch;
    uint64_t mLastSnapshotRevision = 0;
    bool mHasSnapshotRevision      = false;
    ApplyStats mTotalStats;
    CommandSink mCommandSink;
    bool mInitialized = false;
};

} // namespace dxh::bridge
