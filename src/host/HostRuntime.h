/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * HostRuntime phase 1: the synchronous cloud-snapshot synchronization core.
 *
 * WHAT THIS IS (AND IS NOT)
 * =========================
 * This is deliberately only the first slice of the HostRuntime described in
 * docs/DESIGN.md section 2.3-2.5: it ties together the already finished
 * HostConfig/AppConfig, duwi::CloudApi, host::StateStore, host::EntityCatalog,
 * platform::SecureRandom and host::DeviceStateMapper to reconcile the cloud
 * device and group lists into the entity catalog and SQLite.  It is a
 * synchronous, single-threaded component that tests can drive with
 * SynchronizeOnce().  Phase 2 wires the RPS DeviceValue/DeviceGroupValue push
 * channel, phase 3 wires the LAN UDP device-status push into the same
 * catalog/state-store path and phase 5 wires the DUWI cloud MQTT channel
 * (MqttCloudService: connect/subscribe/decrypt/replies; see "MQTT CLOUD
 * SERVICE" below and docs/MQTT.md).  It is NOT a replacement for the old
 * hostd: control-mode routing, the general host event loop, binding-table
 * persistence, command retry timers, cloud OTA download and the Matter bridge
 * connection are later phases (Gate 1+).
 *
 * LIFECYCLE
 * =========
 *   HostRuntime runtime(options);
 *   runtime.Initialize();          // StateStore::Open + LoadEntities
 *   ... SynchronizeOnce() ...
 *   runtime.Stop();                // flush dirty writes, StateStore::Close
 *
 * Initialize() allocates a fresh hostEpoch from the injected factory (default:
 * platform::GenerateHostEpoch) and rebuilds an EntityCatalog with that epoch.
 * Every loaded entity keeps its persisted stableUid; the catalog assigns the
 * new session's hostEpoch/revision (a loaded record starts at revision 1).
 * Records restored from SQLite always get availability=kStale; only a
 * successful synchronization makes them kFresh again.  Initialize() by itself
 * emits no entity events: take Snapshot() and then install a sink.  After
 * Stop() the runtime is stopped and a later Initialize() starts a new session
 * with a new epoch.  Initialize() on a ready runtime returns
 * kAlreadyInitialized.  Every operation is non-reentrant: calling
 * SynchronizeOnce()/FlushPendingWrites()/Stop() from inside an event sink
 * returns kBusy.
 *
 * SNAPSHOT RECONCILIATION
 * ========================
 * SynchronizeOnce() calls HostLogin() once (the first time; CloudApi then
 * refreshes its own token and retries 10005/10006 internally) and fetches
 * GetDevices(routeNum) and GetDeviceGroups(routeNum) (default routeNum "1",
 * matching Go's hs.Code="1").  Both calls are completed and mapped before any
 * catalog change is applied, so a transport error, a CloudApi protocol error,
 * a mapper error or a duplicate sync identity leaves every record at its
 * last valid value.  On any such failure the availability of all known
 * records is set to kStale (and persisted), the outbox stays intact and the
 * error is returned in HostRuntimeSyncResult::status.  A successful snapshot
 * sets availability kFresh for the entities listed.
 *
 * Identity for reconciliation is model::SameEntityIdentity(): devices with a
 * controller serial (terminalSequence) match on (houseNo, terminalSequence,
 * routeNum) regardless of deviceNo/objectNo; groups and virtual devices
 * without a serial match on (houseNo, objectNo).  A matching local record is
 * the same device: its basic information (source key/objectNo, name, online,
 * routing metadata, sourceTypeNo/sourceSubTypeNo) is updated.  When the
 * cloud profile equals the stored profile the state is merged through
 * EntityCatalog::ApplyState(); when the profile differs the existing profile
 * and state are kept (a type change never silently replaces DeviceTypeList
 * under the same stableUid) and a result warning is emitted.
 *
 * Devices with isUse != 1 are filtered out (Go baseline:
 * hapdevice.go only accepts IsUse == 1).  Because such a device is absent
 * from the successful source list it is handled exactly like a device that
 * disappeared: deleted from the local catalog and StateStore.  Groups have
 * no isUse field and are always included.
 *
 * An unknown deviceTypeNo/deviceSubTypeNo (no Matter profile in
 * model::MapDeviceProfile) or an unknown deviceGroupType is recorded as an
 * unsupported diagnostic (result.warnings + devicesSkippedUnsupported /
 * groupsSkippedUnsupported counters, logged once per type/subtype) and
 * skipped; it is never published and does not fail the snapshot.  Mapping
 * errors of a supported type (wrong type, invalid enum, out of range) still
 * fail the whole snapshot before any change is applied.
 *
 * Partial states use model::MergeState semantics through
 * EntityCatalog::ApplyState(): a field that is missing from a later cloud
 * value never clears an existing value and no 0/false is invented.  An empty
 * mapped name and online=kUnknown are also treated as "not supplied" and do
 * not overwrite the stored name/online state.
 *
 * A new record is added to EntityCatalog only when
 * model::IsStatePublishable(profile, state) is true.  Otherwise it is kept
 * as a "pending" record: it gets a persistent stableUid, is stored in
 * StateStore (so a restart keeps the identity) but is absent from
 * Snapshot()/events and therefore is never published as an endpoint.  On a
 * later snapshot, once its merged state is publishable, it is Add()ed to the
 * catalog under that same stableUid.  Pending records that disappear from
 * the cloud are deleted.  They are exposed separately through
 * PendingRecords()/PendingCount() for diagnostics.
 *
 * The synced snapshot is authoritative for membership: after applying it,
 * every local catalog or pending record whose identity is not in the
 * snapshot (including legacy present=false rows and duplicates of a matched
 * identity) is removed from EntityCatalog and deleted from StateStore
 * (StateStore::DeleteEntities).  A consumer sees the absence in the next
 * Snapshot() and retires the endpoint; the t_endpoint_publication row remains
 * as an inactive tombstone so the endpointId is never reused for another
 * stableUid.  A successful empty snapshot therefore deletes every known
 * entity.
 *
 * Repeated SynchronizeOnce() calls with unchanged input do not change a
 * record or bump a revision.
 *
 * PERSISTENCE AND EVENTS
 * ======================
 * Every record changed by a synchronization is put into a dirty set and
 * written after the reconcile with one StateStore::SaveEntities() batch
 * (therefore one SQLite transaction); records removed by reconciliation are
 * kept in a deleted set and removed with StateStore::DeleteEntities() in the
 * same flush.  If that write fails the result is kPersistenceFailed,
 * PersistencePending() stays true and the dirty/deleted sets are retained.
 * FlushPendingWrites() - or the start of the next SynchronizeOnce() - retries
 * the same batch before any cloud work; until it succeeds no new cloud call
 * is made.  Stop() also retries it and refuses to stop when the flush still
 * fails.
 *
 * EntityCatalog's event sink is owned by HostRuntime: catalog mutations are
 * captured as shared_ptr<const EntityRecord> in an outbox and delivered to
 * the user sink only after the persistence batch committed.  If no sink is
 * installed the events stay queued (SetEventSink with a non-empty sink
 * immediately delivers them).  Sink callbacks run synchronously on the
 * calling thread, outside the catalog mutation, and reentrant mutating calls
 * receive kBusy.  The phase-1 outbox is unbounded (the bounded EventQueue and
 * MatterRuntime hand-off belong to Gate 2).  Initialization emits no events.
 *
 * RPS STATUS PUSH
 * ===============
 * HostRuntimeOptions::rps is an RpsClientOptions.  RPS is enabled only when
 * rps.url is non-empty; MakeHostRuntimeOptions() fills url/appKey/secretKey
 * from AppConfig.duwiRpsConfig (scheme + "://" + host + "/", the Go url.URL
 * shape).  HostRuntime always installs its own bindCredentials provider
 * (CloudApi::SessionInfo() -> accessToken/houseNo) and its own onEvent
 * callback; values in those two option fields are ignored.  The first
 * successful HostLogin in SynchronizeOnce() creates and Start()s the
 * RpsClient; a client whose run ended is Start()ed again by a later
 * SynchronizeOnce().  There is no background retry/backoff (its wiring is a
 * later phase).  Stop() stops and drops the RpsClient.
 *
 * RpsClient invokes its event sink on the RPS thread.  HostRuntime's sink
 * only copies the RpsEvent into a mutex-protected queue; it never touches
 * the catalog, StateStore or the entity event sink.  The host thread applies
 * queued events through DrainRpsEvents() (SynchronizeOnce() drains the queue
 * at its start as well); ApplyRpsEvent() is the synchronous injection seam
 * for tests.  Both are serialized with every other mutating call and return
 * kBusy on reentrancy.  No Host event-loop thread is started in this phase:
 * a caller that uses a real RpsClient must call DrainRpsEvents() regularly.
 *
 * Only a RpsEvent whose type is kDeviceValue or kDeviceGroupValue, whose
 * code is "success", whose msg is present and not JSON null, and which is
 * received while the event stream is bound is considered.  The bound view
 * (IsRpsBound()) starts false and follows the RpsClient event sequence:
 * kBound sets it, kConnected/kLinkAccepted/kFailure/kDisconnected clear it.
 * A value event that fails any of these gates is counted in skippedEvents
 * and warned; lifecycle events only move the bound view.  Neither fails the
 * runtime.
 *
 * msg may be a JSON array of item objects or one item object.  Each item
 * must carry a non-empty string "deviceNo" (kDeviceValue) or
 * "deviceGroupNo" (kDeviceGroupValue).  Lookup is by sourceKey.objectNo
 * among *present* catalog records only; pending records and tombstones are
 * not RPS targets (the Go baseline only updates its published HapDevices
 * map).  Unknown/ambiguous ids, missing or wrongly typed fields, unknown
 * state keys (ignored by the mapper) and malformed values never throw: they
 * increment counters in HostRuntimeRpsStats and add a string to
 * HostRuntimeRpsResult::warnings; the result stays ok (unless a persistence
 * flush below fails).  The state value handed to the mapper is the item
 * itself - the Go handlers read RPS fields flat - or its object member
 * "value" when present.  MapDeviceValue()/MapGroupValue() are called with
 * the profile of the found record; the returned patch goes through
 * EntityCatalog::ApplyState() (model::MergeState: omitted fields never clear
 * existing state).  On an accepted item availability is set to kFresh.
 * Every revision increase uses the catalog, marks the record dirty and is
 * saved through the same StateStore batch plus deferred outbox delivery as
 * SynchronizeOnce().  A failed save returns kPersistenceFailed with the
 * dirty set retained for FlushPendingWrites()/the next SynchronizeOnce().
 *
 * Stop() stops the RpsClient first (no callback can run after
 * RpsClient::Stop() returns) and discards not-yet-drained queued events.
 *
 * LAN UDP STATUS PUSH
 * ===================
 * HostRuntimeOptions::lan is optional.  When it has a value, HostRuntime
 * starts the delivered LanUdpService after a successful HostLogin and only
 * when CloudApi::SessionInfo().lanSecretKey is non-empty.  HostRuntime always
 * overwrites LanUdpServiceOptions::onEvent (mutex queue) and
 * lanSecretKeyProvider (CloudApi SessionInfo.lanSecretKey) in its private
 * copy; the static lanSecretKey is cleared and caller-supplied values of
 * those fields are ignored.  The other LanUdpServiceOptions fields pass
 * through (defaults: multicast 239.0.0.188, port 54283).  MakeHostRuntimeOptions()
 * leaves lan disengaged (AppConfig has no LAN switch); assign a
 * default-constructed LanUdpServiceOptions to opt in.  Stop() stops and joins
 * LAN before closing the store.
 *
 * The LanUdpService sink runs on its receive thread and only copies the
 * LanUdpEvent into a mutex-protected queue; the host thread applies queued
 * events with DrainLanEvents() (SynchronizeOnce() drains at its start).
 * ApplyLanEvent() is the synchronous injection seam.  Reentrancy is kBusy.
 *
 * Filters mirror the Go baseline: sourceAddress equal to one of this host's
 * non-loopback IPv4 addresses is dropped (Go udp_service.go compares with
 * GetHostIp(); the set is collected with getifaddrs() at Initialize()).
 * Loopback interfaces are excluded, the set is a snapshot (interface/IP
 * changes after Initialize() need Stop()+Initialize(); there is no
 * network-change handler in this phase), and it is empty when getifaddrs()
 * fails or no non-loopback IPv4 address exists - the filter is then
 * fail-open, like Go's GetHostIp() returning "".  A deviceId equal to the
 * service sendDeviceId (default FFFFFFFFFFFF, Go
 * UDP_SEND_DEVICE_ID) is dropped, and heartbeat / empty-payload frames are
 * dropped (msgType 2 with empty payload is Go's heartbeat branch; msgType 0
 * with empty payload is the heartbeat request).  The event.json must be a
 * DuwiCommand object whose "type" is one of Go's IsDeviceCommandType values
 * (device.power, device.light, device.curtain, device.hvac, device.remote,
 * device.video, device.switch_panel, device.protocol,
 * device.security_sensor).  Its data needs a non-empty string "sequence", a
 * non-negative numeric "route" and an object "property"; deviceNo is
 * sequence + "-" + route (Go's strconv.Itoa) and is looked up by
 * sourceKey.objectNo among present catalog devices.  Terminal/system reply
 * commands (sys.reply, terminal.host/terminal.slave), command routing,
 * discovery replies and control-mode selection are not handled; the Go LAN
 * baseline has no group state-sync path either.  property is passed to
 * MapDeviceValue(record.profile, property) and the patch through
 * EntityCatalog::ApplyState(); a successful item sets availability kFresh
 * and uses the same dirty/StateStore/outbox path as the other sources.
 * Unknown/ambiguous ids, malformed commands and mapping errors only add
 * HostRuntimeLanStats counters plus warning strings.  Go's "auto + network
 * normal" control-mode suppression is not applied in this phase.
 *
 * No ACK is sent: Go's UDP service never auto-replies to ackRequested
 * frames (NewUDPReplyPackage has no callers), and this phase does not call
 * SendAck/SendHeartbeat.  Heartbeat sending, discovery and periodic behavior
 * are out of scope (LanUdpService keeps those send APIs for a later command
 * phase).  The LAN queue is unbounded; there is no host event loop yet, so
 * callers must call DrainLanEvents() regularly like RPS.
 *
 * COMMANDS
 * ========
 * ExecuteCommand() turns one canonical DeviceCommandRequest for a present
 * catalog entity into BuildDeviceCommands(record.profile, request) or
 * BuildGroupCommands(...) and then calls
 * CloudApi::DeviceBatchCommandOperate(sourceKey.objectNo, commands) for a
 * device or DeviceGroupBatchCommandOperate(...) for a group.  kAccepted means
 * only that the cloud batch call returned success (the host accepted it): it
 * never changes EntityState, revision, availability or the entity event
 * outbox.  Actual state arrives later through a cloud snapshot, RPS or LAN.
 * Builder kUnsupportedProfile/kUnsupportedAction/kUnknownProfile map to
 * kUnsupported; kMissingField/kOutOfRange/kInvalidValue map to kRejected.
 * kUnknownUid, kNotPublishable (pending record) and kNotPresent (legacy
 * present=false record) are distinct; a cloud business error is kRejected and a transport/protocol
 * error is kIndeterminate (the request may have been delivered).
 *
 * A request is stableUid + DeviceCommandRequest; an empty requestId is
 * generated atomically ("cmd-<hostEpoch>-<n>") and a caller value is used
 * verbatim.  There is no deadline field and no timer in this phase: kTimeout
 * is reserved and never produced (callers own their deadline policy).
 *
 * ExecuteCommand() is synchronous and performs the CloudApi call inline, so
 * it must not be called on the Matter thread or reentrantly.  SubmitCommand()
 * is the asynchronous form: validation/builder/catalog read happen on the
 * calling host thread, then a captured target is queued to one worker thread
 * that only calls the thread-safe CloudApi and never touches the catalog.
 * Completed results are put in a mutex-protected completion queue.
 * HostCommandCallback is invoked on the host thread by
 * DrainCommandCompletions() (never on the worker).  Stop() joins the command
 * worker (waiting for its queued work) and does NOT discard already-completed
 * results: DrainCommandCompletions() may still be called after Stop() to
 * receive them; a later Initialize() discards leftovers.  HostRuntime itself
 * remains single-threaded: ExecuteCommand/SubmitCommand/DrainCommandCompletions
 * and Stop must be called from the host thread; the internal worker performs
 * no HostRuntime state mutation.  PendingCommandCount() counts queued,
 * in-flight and not-yet-drained completions.
 *
 * THREADING
 * =========
 * HostRuntime is NOT thread-safe for entity/catalog/StateStore state.  All
 * public calls and entity sink callbacks happen on one host thread (the future
 * Host event loop); only the small RPS/LAN queue-admission mutexes and the
 * command queue/worker mutexes are taken.  CloudApi serializes its own calls
 * internally.  The RPS/LAN receive-thread sinks may only enqueue, and the
 * SubmitCommand worker only calls CloudApi and enqueues a completion; neither
 * reads or writes catalog/state-store state.  ExecuteCommand/SubmitCommand/
 * Stop/Drain*Completions must be called on the host thread.  Do not use
 * Snapshot() or the entity sink from the Matter thread.
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "duwi/CloudApi.h"
#include "duwi/JsonValue.h"
#include "host/DeviceCommandBuilder.h"
#include "host/EntityCatalog.h"
#include "host/LanUdpService.h"
#include "host/MqttCloudService.h"
#include "host/RpsClient.h"
#include "host/StateStore.h"
#include "model/EntityTypes.h"

namespace dxh::platform {
struct HostConfig;
struct AppConfig;
} // namespace dxh::platform

namespace dxh::host {

enum class HostRuntimeErrorCode : uint8_t
{
    kNone = 0,
    kInvalidOptions,
    kNotInitialized,
    kAlreadyInitialized,
    kBusy,
    kRandomFailed,
    kStateStoreOpenFailed,
    kStateStoreLoadFailed,
    kCatalogRestoreFailed,
    kLoginFailed,
    kDevicesFetchFailed,
    kGroupsFetchFailed,
    kStateMappingFailed,
    kInvalidSourceKey,
    kDuplicateSourceKey,
    kProfileChanged,
    kCatalogRejected,
    kPersistenceFailed,
    kStateStoreCloseFailed,
    kInternalError,
};

/// Stable, human-readable name for logs and test diagnostics.
const char * HostRuntimeErrorCodeName(HostRuntimeErrorCode code) noexcept;

struct HostRuntimeStatus
{
    HostRuntimeErrorCode code = HostRuntimeErrorCode::kNone;
    std::string detail;          ///< diagnostic text; never parsed
    duwi::CloudError cloudError; ///< set when a CloudApi call failed

    bool ok() const noexcept { return code == HostRuntimeErrorCode::kNone; }
    explicit operator bool() const noexcept { return ok(); }
};

/// Counters for one SynchronizeOnce() call.  They are diagnostic; state is
/// observed through Snapshot()/Find()/PendingRecords().
struct HostRuntimeSyncStats
{
    size_t devicesListed         = 0; ///< rows in the device list response (before isUse filter)
    size_t groupsListed          = 0;
    size_t devicesSkippedByIsUse = 0;
    size_t devicesSkippedUnsupported = 0; ///< unknown deviceTypeNo/subtype (no Matter profile), not published
    size_t groupsSkippedUnsupported  = 0; ///< unknown deviceGroupType, not published
    size_t created               = 0; ///< new publishable records added to the catalog
    size_t pendingCreated        = 0; ///< new records saved as pending (not publishable)
    size_t publishedPending      = 0; ///< pending records that became publishable this sync
    size_t updated               = 0; ///< existing catalog records whose revision changed
    size_t unchanged             = 0; ///< existing catalog records with no change
    size_t restored              = 0; ///< legacy present=false rows that reappeared in the cloud snapshot
    size_t deleted               = 0; ///< local catalog/pending records removed because absent from the snapshot
    size_t pendingTotal          = 0; ///< pending records after this sync
};

struct HostRuntimeSyncResult
{
    HostRuntimeStatus status;
    HostRuntimeSyncStats stats;
    uint64_t snapshotRevision        = 0; ///< EntityCatalog::SnapshotRevision() after the call
    std::vector<std::string> warnings;    ///< e.g. skipped unsupported device/group types; never parsed

    bool ok() const noexcept { return status.ok(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Counters for one ApplyRpsEvent()/DrainRpsEvents() call.  Lifecycle event
/// types only update the bound view; a kDeviceValue/kDeviceGroupValue that
/// fails the bound+success+non-null msg gate is counted in skippedEvents.
/// Bad items are reported through warnings instead of a failed status.
struct HostRuntimeRpsStats
{
    size_t eventsSeen     = 0; ///< events handed to the RPS apply path
    size_t skippedEvents  = 0; ///< value gate or lifecycle events that made no change
    size_t itemsSeen      = 0; ///< items in an accepted value event's msg (array elements or the single object)
    size_t applied        = 0; ///< items matched a present catalog record and mapped successfully
    size_t changed        = 0; ///< applied items that changed a record revision
    size_t unchanged      = 0; ///< applied items that changed nothing
    size_t unknownIds     = 0; ///< no present catalog record with that objectNo
    size_t ambiguousIds   = 0; ///< more than one present catalog record with that objectNo
    size_t malformedItems = 0; ///< non-object item, missing/empty/wrong-type id, or unusable msg shape
    size_t mappingErrors  = 0; ///< MapDeviceValue()/MapGroupValue() rejected the state fields
    size_t skippedByControlMode = 0; ///< data event ignored because host_control_mode is "lan"
};

struct HostRuntimeRpsResult
{
    HostRuntimeStatus status;
    HostRuntimeRpsStats stats;
    std::vector<std::string> warnings; ///< human-readable; never parsed

    bool ok() const noexcept { return status.ok(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Counters for one ApplyLanEvent()/DrainLanEvents() call.  Events dropped
/// before a device command is entered (self-IP/deviceId filter, heartbeat,
/// empty payload, unusable JSON, non-device command type) also count in
/// skippedEvents; the specific counters below break them down.
struct HostRuntimeLanStats
{
    size_t eventsSeen         = 0; ///< events handed to the LAN apply path
    size_t skippedEvents      = 0; ///< events that ended before a device command was entered
    size_t filteredSelfIp     = 0; ///< sourceAddress is one of this host's non-loopback IPv4 addresses
    size_t filteredDeviceId   = 0; ///< deviceId equals the configured sendDeviceId
    size_t heartbeatEvents    = 0; ///< Go heartbeat shape (msgType 2 + empty payload)
    size_t emptyPayloadEvents = 0; ///< events with an empty payload (includes heartbeat frames)
    size_t commandsSeen       = 0; ///< recognized IsDeviceCommandType device-command events
    size_t applied            = 0; ///< commands matched a present catalog device and mapped successfully
    size_t changed            = 0; ///< applied commands that changed a record revision
    size_t unchanged          = 0; ///< applied commands that changed nothing
    size_t unknownIds         = 0; ///< no present catalog device with that sequence-route deviceNo
    size_t ambiguousIds       = 0; ///< more than one present catalog device with that deviceNo
    size_t malformedItems     = 0; ///< bad command data shape / property / sequence / route
    size_t mappingErrors      = 0; ///< MapDeviceValue() rejected the property object
    size_t skippedByControlMode = 0; ///< event ignored because host_control_mode=auto and network is normal
};

struct HostRuntimeLanResult
{
    HostRuntimeStatus status;
    HostRuntimeLanStats stats;
    std::vector<std::string> warnings; ///< human-readable; never parsed

    bool ok() const noexcept { return status.ok(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Counters for one ApplyMqttMessage()/DrainMqttEvents() call.  Events are
/// decrypted by MqttCloudService before they reach this layer; malformed JSON
/// or a missing/incorrect DuwiCommand shape counts in malformed.  Handled
/// commands send their Go-shaped reply (repliesPublished/repliesFailed);
/// ignored counts recognized-but-out-of-scope or mismatched-sequence input.
struct HostRuntimeMqttStats
{
    size_t eventsSeen       = 0; ///< decrypted messages handed to the MQTT apply path
    size_t commandsSeen     = 0; ///< messages that parsed as a DuwiCommand object with object data
    size_t handled          = 0; ///< recognized commands/fields that were acted on
    size_t ignored          = 0; ///< recognized input with no action (mismatched sequence, no Go handler)
    size_t malformed        = 0; ///< unusable JSON or command shape
    size_t repliesPublished = 0; ///< reply DuwiCommands encrypted and published
    size_t repliesFailed    = 0; ///< reply publish failed (MQTT disabled/not connected/encrypt error)
};

/// Result of one ApplyMqttMessage()/DrainMqttEvents() call.  Command handlers
/// only publish Go-shaped replies and record follow-up requests here; they
/// never mutate catalog/StateStore state.  The composition root (HostBridge)
/// consumes the flags: resyncRequested triggers a new SynchronizeOnce();
/// terminalUnbindRequested/deviceClearRequested/rebootRequested and
/// otaUpgradeVersion/Url mirror Go command_handler.go actions whose
/// Matter/OS-level effects are outside the MQTT channel.
struct HostRuntimeMqttResult
{
    HostRuntimeStatus status;
    HostRuntimeMqttStats stats;
    std::vector<std::string> warnings; ///< human-readable; never parsed

    bool resyncRequested           = false; ///< device service data_change_notice: re-sync the cloud device list
    bool terminalUnbindRequested   = false; ///< system terminal_unbind/terminal_clear matched: full host reset
    bool deviceClearRequested      = false; ///< terminal service device_clear (route=1): unbind Matter controllers only
    bool rebootRequested           = false; ///< system terminal_reboot matched this host
    std::optional<std::string> otaUpgradeVersion; ///< system ota_upgrade matched this host
    std::optional<std::string> otaUpgradeUrl;

    bool ok() const noexcept { return status.ok(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Transport selected for one command (Go DeviceBatchCommandOperate /
/// DeviceGroupBatchCommandOperate): auto + network normal -> cloud HTTP;
/// auto + network abnormal or host_control_mode=lan -> LAN UDP.
enum class HostCommandRoute : std::uint8_t
{
    kCloud = 0,
    kLan,
};

const char * HostCommandRouteName(HostCommandRoute route) noexcept;

/// Outcome of one ExecuteCommand()/SubmitCommand() request.
enum class HostCommandStatus : std::uint8_t
{
    kNone = 0,       ///< not resolved yet (default/incomplete result)
    kAccepted,       ///< CloudApi batch call returned success: host accepted it
    kRejected,       ///< builder validation error or a definite cloud/local failure
    kUnsupported,    ///< builder: unsupported profile or unsupported action
    kIndeterminate,  ///< transport/protocol error: request may have been delivered
    kTimeout,        ///< reserved; never produced in this phase (no timer/deadline)
    kUnknownUid,     ///< no catalog or pending record has this stableUid
    kNotPresent,     ///< catalog record is a tombstone (present=false)
    kNotPublishable, ///< record is pending, or its state is not publishable
    kNotInitialized, ///< HostRuntime::Initialize() has not completed
    kBusy,           ///< reentrant ExecuteCommand() during another operation
};

const char * HostCommandStatusName(HostCommandStatus status) noexcept;

struct HostCommandRequest
{
    /// Empty -> HostRuntime generates "cmd-<hostEpoch>-<n>" atomically.
    /// A non-empty value is used verbatim (caller correlation).
    std::string requestId;

    model::StableUid stableUid{};

    /// Canonical typed request: DeviceCommandBuilder turns this into the
    /// `commands` array elements.  No route/control-mode choice is made here.
    DeviceCommandRequest command;
};

struct HostCommandResult
{
    std::string requestId;
    model::StableUid stableUid{};
    HostCommandStatus status = HostCommandStatus::kNone;
    HostCommandRoute route = HostCommandRoute::kCloud; ///< transport chosen for this request
    std::string detail;          ///< diagnostic text; never parsed
    duwi::CloudError cloudError; ///< set for CloudApi failures

    /// Builder output (audit): empty when validation/builder failed.  The
    /// array order is the DeviceCommandBuilder/Go order.
    std::size_t commandCount = 0;
    std::vector<duwi::JsonValue> commands;

    /// kAccepted only: host accepted and the cloud batch call returned
    /// success.  This says nothing about device state (never mutated here).
    bool ok() const noexcept { return status == HostCommandStatus::kAccepted; }
    explicit operator bool() const noexcept { return ok(); }
};

/// Async completion callback: invoked on the host thread by
/// DrainCommandCompletions(), never by the command worker thread.
using HostCommandCallback = std::function<void(const HostCommandResult &)>;

using StableUidFactory = std::function<std::optional<model::StableUid>()>;
using HostEpochFactory = std::function<std::optional<std::string>()>;

struct HostRuntimeOptions
{
    /// Path of the domain SQLite StateStore.  Must not be empty.
    std::string stateStorePath;

    /// Fully populated CloudApiOptions.  Tests inject `transport` (and a
    /// clock/randomCode) here; HostRuntime never bypasses TLS itself.
    duwi::CloudApiOptions cloud;

    /// Passed unchanged to GetDevices()/GetDeviceGroups().  "1" is the Go
    /// baseline's hs.Code.
    std::string routeNum = "1";

    /// HostSequence (HostConfig k2 after decryption).  Used by MQTT command
    /// handlers to match sequence fields and as the binding-table key;
    /// MakeHostRuntimeOptions sets it.
    std::string hostSequence;

    /// Host short code (HostConfig k1) persisted into the binding row.
    std::string shortCode;

    /// Host service version reported by report_host_info and used by OTA
    /// version checks; MakeHostRuntimeOptions sets ResolveHostVersion().
    std::string hostVersion = "dev";

    /// Initial LAN/cloud routing view when no network monitor result exists
    /// yet (Go's HostSystem starts with a probe result; tests set this or use
    /// SetNetworkNormal()).
    bool networkNormal = false;

    /// Optional network-health probe (true = cloud reachable).  Empty means
    /// no monitor thread is started and networkNormal stays at its initial
    /// value unless SetNetworkNormal() is called.  When set, the probe runs on
    /// its own thread every networkProbeNormalInterval (when true) or
    /// networkProbeAbnormalInterval (when false).
    std::function<bool()> networkProbe;
    std::chrono::milliseconds networkProbeNormalInterval{ 20000 };
    std::chrono::milliseconds networkProbeAbnormalInterval{ 3000 };

    /// Deterministic test seams.  Empty means platform::GenerateStableUid /
    /// platform::GenerateHostEpoch (OpenSSL CSPRNG).  A factory may return
    /// nullopt, a zero stableUid or an already used stableUid; HostRuntime
    /// retries a bounded number of times and then fails with kRandomFailed.
    StableUidFactory stableUidFactory;
    HostEpochFactory hostEpochFactory;

    /// RPS WebSocket push channel (phase 2).  Enable by setting a non-empty
    /// url (host::MakeHostRuntimeOptions() builds it from AppConfig's
    /// duwiRpsConfig).  HostRuntime overwrites bindCredentials (CloudApi
    /// SessionInfo accessToken/houseNo) and onEvent (RPS-thread queue) in its
    /// private copy of these options; caller-supplied values for those two
    /// fields are ignored.  keepAliveInterval, webSocketOptions,
    /// randomBytes and nowMs are passed through.
    RpsClientOptions rps;

    /// LAN UDP listener (phase 3).  Disabled while nullopt.  Assign a
    /// default-constructed LanUdpServiceOptions to enable it with the Go
    /// defaults (bind 0.0.0.0:54283, multicast 239.0.0.188, sendDeviceId
    /// FFFFFFFFFFFF); tests may override bindPort=0,
    /// joinMulticastGroup=false, bindAddress="127.0.0.1" and
    /// acceptPlaintextJson.  HostRuntime always overwrites onEvent (mutex
    /// queue), lanSecretKeyProvider (CloudApi SessionInfo.lanSecretKey) and
    /// clears the static lanSecretKey in its private copy; caller values for
    /// those fields are ignored.  All other LanUdpServiceOptions fields pass
    /// through.
    std::optional<LanUdpServiceOptions> lan;

    /// MQTT cloud service (phase 5).  Disabled while nullopt; the baseline's
    /// cloud service connects independently of the HTTP login, so
    /// Initialize() starts it and Stop() stops it.  MakeHostRuntimeOptions()
    /// fills it from AppConfig duwiMqttBrokerConfig + HostConfig
    /// (hostSequence/secretKeyHex/productModel).  HostRuntime overwrites
    /// onMessage (bounded mutex queue) in its private copy.
    std::optional<MqttCloudServiceOptions> mqtt;

    /// Bounded queue size for decrypted MQTT messages waiting for
    /// DrainMqttEvents(); extra messages are dropped and counted.
    std::size_t maxQueuedMqttEvents = 256;
};

/// Builds runtime options from the decrypted host and application config
/// (HostConfig k1..k6 + AppConfig duwiApiConfig), using the already existing
/// platform::MakeCloudApiOptions().  The transport/clock/random seams stay
/// empty for the caller to inject.  If stateStorePath is empty and
/// appConfig.duwiSqliteConfig has a path, it is combined with `schema`
/// exactly like the Go baseline: <path>/<schema> (when `schema` is empty,
/// `path` is used verbatim as a file path).  HostRuntime::Initialize()
/// creates the parent directory before opening the StateStore.
HostRuntimeOptions MakeHostRuntimeOptions(const platform::HostConfig & hostConfig, const platform::AppConfig & appConfig,
                                          std::string stateStorePath = std::string());

/// Host service version: $DXH_VERSION, else the DXH_HOST_VERSION compile
/// define, else "dev".
std::string ResolveHostVersion();

/// Builds the RpsClientOptions::bindCredentials provider from CloudApi's
/// in-memory session (SessionInfo().accessToken + houseNo): the returned
/// provider yields nullopt until HostLogin() has succeeded and whenever
/// either field is empty.  HostRuntime uses this for its RpsClient.
RpsBindCredentialsProvider MakeCloudRpsBindCredentialsProvider(duwi::CloudApi & cloud);

/// Provider for LanUdpServiceOptions::lanSecretKeyProvider backed by
/// CloudApi::SessionInfo().lanSecretKey (empty until HostLogin has returned
/// one; the key is never stored or logged here).  HostRuntime uses this for
/// its LanUdpService.
LanUdpSecretKeyProvider MakeCloudLanSecretKeyProvider(duwi::CloudApi & cloud);

/// This host's non-loopback IPv4 addresses, collected with getifaddrs().
/// HostRuntime uses this set for the Go self-IP filter (snapshot taken at
/// Initialize()); exposed for tests/tooling.  Empty when getifaddrs() fails
/// or there is no non-loopback IPv4 address.
std::vector<std::string> CollectLocalIpv4Addresses();

class HostRuntime
{
public:
    explicit HostRuntime(HostRuntimeOptions options);
    ~HostRuntime();

    HostRuntime(const HostRuntime &)             = delete;
    HostRuntime & operator=(const HostRuntime &) = delete;

    /// Opens the StateStore, generates a fresh hostEpoch, loads every stored
    /// entity and rebuilds the EntityCatalog with that epoch.  No entity
    /// events are emitted for the restored snapshot.
    HostRuntimeStatus Initialize();

    /// Stops the LAN UDP listener and the RpsClient first (their
    /// not-yet-drained queued events are dropped), flushes pending
    /// persistence (if necessary) and closes the StateStore.  If the flush
    /// still fails the runtime stays initialized (with LAN/RPS stopped) and
    /// the error is returned so the caller can retry.  Idempotent when
    /// already stopped.
    HostRuntimeStatus Stop();

    bool IsInitialized() const noexcept;

    /// One synchronous full snapshot: login (if needed) -> GetDevices ->
    /// GetDeviceGroups -> map -> reconcile -> persist -> deliver events.
    HostRuntimeSyncResult SynchronizeOnce();

    /// Retries the pending persistence batch (if any) and, on success,
    /// delivers the queued entity events.  Returns kNotInitialized when the
    /// runtime is stopped.
    HostRuntimeStatus FlushPendingWrites();

    /// Synchronous RPS injection seam (host thread): applies one event.
    /// Only bound + success + non-null value events touch the catalog; every
    /// other event type is counted in skippedEvents.  Malformed items/unknown
    /// ids add a warning and never fail the call.  Returns kBusy when called
    /// reentrantly, kNotInitialized when stopped, kPersistenceFailed when the
    /// write batch could not be saved (dirty set retained for retry).
    HostRuntimeRpsResult ApplyRpsEvent(const RpsEvent & event);

    /// Applies every event queued by the RpsClient callback thread.  Must be
    /// called from the host thread (without a host event loop this is the
    /// caller's polling point).  SynchronizeOnce() also drains at its start.
    HostRuntimeRpsResult DrainRpsEvents();

    /// Number of RPS events waiting for DrainRpsEvents() (thread-safe).
    size_t PendingRpsEventCount() const;

    /// RpsClient::Start() succeeded for the current session and Stop() has
    /// not dropped it.  Does not imply the socket is still connected.
    bool IsRpsStarted() const noexcept { return mRpsStarted; }
    /// RpsClient's own thread-safe running view (call on the host thread);
    /// false when no client exists.
    bool IsRpsRunning() const noexcept { return mRps != nullptr && mRps->IsRunning(); }
    /// Host-observed bound view updated by ApplyRpsEvent()/DrainRpsEvents().
    bool IsRpsBound() const noexcept { return mRpsBound; }

    /// Synchronous LAN injection seam (host thread): applies one LanUdpEvent.
    /// Filters self-IP/deviceId/heartbeat/empty payload, then parses the
    /// DuwiCommand JSON and merges the device property through the catalog.
    /// Unknown ids/malformed commands/mapping errors only add counters and
    /// warnings.  Returns kBusy when called reentrantly, kNotInitialized when
    /// stopped, kPersistenceFailed when the write batch could not be saved.
    HostRuntimeLanResult ApplyLanEvent(const LanUdpEvent & event);

    /// Applies every LAN event queued by the LanUdpService callback thread.
    /// Call from the host thread; SynchronizeOnce() also drains at its start.
    HostRuntimeLanResult DrainLanEvents();

    /// Number of LAN events waiting for DrainLanEvents() (thread-safe).
    size_t PendingLanEventCount() const;

    /// LanUdpService::Start() succeeded for the current session and Stop()
    /// has not dropped it.  Does not imply the socket is still running.
    bool IsLanStarted() const noexcept { return mLanStarted; }
    /// LanUdpService's own running view (call on the host thread).
    bool IsLanRunning() const noexcept { return mLan != nullptr && mLan->IsRunning(); }
    /// Bound local UDP port while a LAN service object exists (0 otherwise).
    std::uint16_t LanBoundPort() const noexcept { return mLan != nullptr ? mLan->BoundPort() : 0; }
    /// Last LanUdpService Start()/receive error text (empty when unknown).
    std::string LanLastError() const { return mLan != nullptr ? mLan->LastError() : std::string(); }

    // --- MQTT cloud service (phase 5) ---------------------------------------
    //
    // HostRuntimeOptions::mqtt enables the DUWI cloud MQTT channel.  The
    // service worker thread decrypts inbound payloads and only enqueues
    // plaintext messages; the host thread applies them with DrainMqttEvents()
    // (HostBridge's PollHostOnce does) or the synchronous ApplyMqttMessage()
    // seam.  Handlers mirror Go core command_handler.go: they publish
    // Go-shaped replies through the MQTT service and report follow-up actions
    // in HostRuntimeMqttResult.  Control-mode changes are kept in memory
    // (HostControlMode()); the binding-table persistence and the Matter/OS
    // equivalents of unbind/device-clear/reboot/OTA remain outside this
    // channel.
    HostRuntimeMqttResult ApplyMqttMessage(const MqttCloudMessage & message);
    HostRuntimeMqttResult DrainMqttEvents();
    std::size_t PendingMqttEventCount() const;
    std::size_t DroppedMqttEventCount() const;
    bool IsMqttStarted() const noexcept { return mMqttStarted; }
    bool IsMqttRunning() const noexcept { return mMqtt != nullptr && mMqtt->IsRunning(); }
    bool IsMqttConnected() const noexcept { return mMqtt != nullptr && mMqtt->IsConnected(); }
    bool IsMqttSubscribed() const noexcept { return mMqtt != nullptr && mMqtt->IsSubscribed(); }
    std::string MqttLastError() const { return mMqtt != nullptr ? mMqtt->LastError() : std::string(); }
    std::string MqttBrokerAddress() const;
    MqttCloudServiceStats MqttServiceStats() const;
    /// Last host_control_mode accepted from the cloud ("auto" or "lan").
    std::string HostControlMode() const;
    std::string HostSequence() const { return mOptions.hostSequence; }
    std::string HostVersion() const { return mOptions.hostVersion; }
    /// Publishes one DuwiCommand JSON (encrypted) on a DUWI MQTT channel.
    /// False when MQTT is disabled/not running/not connected or encryption or
    /// the socket write fails.
    bool PublishMqttCommand(duwi::DuwiMqttPublishChannel channel, const duwi::JsonValue & command);

    // --- control mode, network state and factory-reset actions (phase 6) -----

    /// Current LAN/cloud routing view ("auto" uses it; "lan" ignores it).
    bool IsNetworkNormal() const noexcept { return mNetworkNormal.load(); }
    /// Sets the network-health view (host thread, network monitor thread, or
    /// test seam).  Thread-safe; logs state transitions.
    void SetNetworkNormal(bool normal);

    /// Destructive host-state reset used by MQTT terminal_unbind /
    /// terminal_clear (clearBinding=true): deletes every entity and endpoint
    /// publication from StateStore, empties the in-memory catalog (next
    /// Snapshot() is an empty complete view with a bumped revision), clears
    /// pending/dirty/outbox state, and when clearBinding is true also deletes
    /// binding rows and resets the control mode to "auto".  clearBinding=false
    /// keeps the binding rows (HostRuntime API option; no production caller
    /// since device_clear became a Matter-controller unbind that keeps host
    /// entities - see HostBridge::PollHostOnce).  Host thread only; reentrant
    /// calls return kBusy.  Matter fabric/endpoint teardown is the composition
    /// root's job (HostBridge applies the empty snapshot and resets the
    /// allocator).
    HostRuntimeStatus ClearHostEntities(bool clearBinding);

    /// Synchronous command submission on the host thread: validates/builder
    /// maps the request then performs the CloudApi batch-command call inline
    /// (blocking).  Never changes EntityState, revision, availability or the
    /// entity event outbox.  kAccepted means only that the cloud call returned
    /// success (host accepted); the device state must arrive separately.
    HostCommandResult ExecuteCommand(const HostCommandRequest & request);

    /// Asynchronous command submission: validation/builder run on the calling
    /// (host) thread, then a captured target is queued to one worker thread
    /// that only calls the thread-safe CloudApi.  Returns the requestId
    /// (generated when request.requestId was empty) or an empty string when
    /// the runtime is not ready / busy.  The callback is invoked on the host
    /// thread by DrainCommandCompletions() (never on the worker), for both
    /// accepted and validation/cloud-failure results.
    std::string SubmitCommand(HostCommandRequest request, HostCommandCallback onComplete = {});

    /// Submitted commands that are queued, in-flight, or completed but not
    /// yet drained (thread-safe with respect to the worker thread).
    std::size_t PendingCommandCount() const;
    bool HasPendingCommands() const { return PendingCommandCount() != 0; }

    /// Delivers completed command results on the calling (host) thread and
    /// returns how many completions were consumed (0 when none or when called
    /// reentrantly from a callback/operation).  May be called after Stop() to
    /// retrieve results accepted before Stop; a later Initialize() discards
    /// undrained completions.
    std::size_t DrainCommandCompletions();

    CatalogSnapshot Snapshot() const;
    std::optional<model::EntityRecord> Find(const model::StableUid & uid) const;
    /// Looks up a catalog/pending record by sync identity (controller serial
    /// + route for LAN devices, objectNo otherwise; see
    /// model::SameEntityIdentity()).
    std::optional<model::EntityRecord> FindBySource(const model::SourceKey & sourceKey) const;

    /// Pending records (not in EntityCatalog) sorted by stableUid.
    /// Diagnostic view only.
    std::vector<model::EntityRecord> PendingRecords() const;
    size_t PendingCount() const noexcept;

    std::string HostEpoch() const;
    bool PersistencePending() const noexcept { return !mDirty.empty() || !mDeleted.empty(); }
    size_t DirtyCount() const noexcept { return mDirty.size() + mDeleted.size(); }
    size_t QueuedEventCount() const noexcept { return mOutbox.size(); }

    /// Installs (or clears) the entity event sink.  An installed non-empty
    /// sink synchronously receives any queued events immediately.  Safe to
    /// call from inside a sink; mutating reentrant calls return kBusy.
    void SetEventSink(EntityCatalog::EventSink sink);

    // --- Durable endpoint publication (StateStore-backed) -------------------
    //
    // These three calls are the composition root's minimal access to the
    // StateStore `t_endpoint_publication` table: one durable row per published
    // stableUid -> endpointId (plus its active/retired flag).  They run on the
    // host thread like every other HostRuntime call and are serialized with
    // catalog/StateStore work.  They do NOT change the entity catalog, the
    // entity outbox or any revision: endpoint publication is a separate
    // durable relation owned by the bridge's EndpointIdAllocator.
    //
    // Startup recovery contract (composition root):
    //   1. HostRuntime::Initialize()
    //   2. LoadEndpointPublications() -> for every row (active or retired)
    //      BridgeEndpointManager::RestoreEndpointPublication(...)
    //   3. only then apply the first snapshot to MatterRuntime, so Acquire()
    //      returns the restored endpointId for the same stableUid.
    // A row's endpointId is immutable for a stableUid once written
    // (StateStore enforces it); retired rows keep their endpointId reserved.

    /// Loads every persisted endpoint publication row (active and retired,
    /// ordered by endpointId) into `out`.  `out` is cleared on every call.
    /// Host thread only.  Returns kNotOpen before Initialize()/after Stop() or
    /// when no StateStore is available, and kTransactionError with a "busy"
    /// detail when called reentrantly from an entity/command callback.
    StateStoreStatus LoadEndpointPublications(std::vector<StoredEndpointPublication> & out) const;

    /// Inserts or updates one endpoint publication row.  Host thread only;
    /// same reentrancy/availability rules as LoadEndpointPublications().  The
    /// StateStore rejects an endpointId change for an existing stableUid
    /// (kInvalidArgument) and an endpointId/uniqueId owned by another
    /// stableUid (kConstraintViolation).  Failures are returned, never
    /// swallowed; the caller must retry.
    StateStoreStatus SaveEndpointPublication(const StoredEndpointPublication & publication);

    /// Sets the active flag of an existing publication row without touching
    /// its endpointId.  Host thread only; same reentrancy/availability rules
    /// as LoadEndpointPublications().  Returns kNotFound when the stableUid
    /// has no row (caller may then SaveEndpointPublication a full row).
    StateStoreStatus SetEndpointPublicationActive(const model::StableUid & stableUid, bool active);

private:
    enum class State : uint8_t
    {
        kStopped = 0,
        kReady,
    };

    HostRuntimeSyncResult SynchronizeOnceLocked();
    HostRuntimeStatus FlushPendingWritesLocked();
    HostRuntimeStatus PersistDirtyLocked();
    void MarkAllStaleLocked(HostRuntimeSyncResult & result);
    void NoteUnsupportedTypeLocked(bool isGroup, const std::string & typeNo, const std::string & subTypeNo);
    void DispatchEvents();
    void EnqueueRpsEvent(const RpsEvent & event);
    void StopRpsLocked();
    void EnsureRpsStartedLocked();
    void ApplyRpsEventStateLocked(const RpsEvent & event, HostRuntimeRpsStats & stats, std::vector<std::string> & warnings);
    HostRuntimeRpsResult DrainRpsEventsLocked();
    HostRuntimeStatus CommitPendingChangesLocked();
    void EnqueueLanEvent(const LanUdpEvent & event);
    void StopLanLocked();
    void EnsureLanStartedLocked();
    void ApplyLanEventStateLocked(const LanUdpEvent & event, HostRuntimeLanStats & stats, std::vector<std::string> & warnings);
    HostRuntimeLanResult DrainLanEventsLocked();
    void EnqueueMqttMessage(const MqttCloudMessage & message);
    void StopMqttLocked();
    void EnsureMqttStartedLocked();
    void LoadBindingLocked();
    void PersistBindingFromSessionLocked(const duwi::CloudSessionInfo & session);
    void PersistHostControlModeLocked(const std::string & mode, HostRuntimeMqttResult * result);
    HostRuntimeStatus ClearHostEntitiesLocked(bool clearBinding);
    void StartNetworkMonitorLocked();
    void StopNetworkMonitorLocked();
    void NetworkMonitorLoop();
    HostCommandRoute SelectCommandRouteLocked() const noexcept;
    bool PrepareLanCommandLocked(const model::EntityRecord & record, bool isGroup,
                                 const std::vector<duwi::JsonValue> & commands,
                                 std::vector<std::pair<std::string, duwi::JsonValue>> & targets, bool & ackRequested,
                                 std::string & detail);
    HostCommandStatus SendLanPayloads(const std::vector<std::pair<std::string, duwi::JsonValue>> & targets,
                                      bool ackRequested, std::string & detail) const;
    void ApplyMqttMessageStateLocked(const MqttCloudMessage & message, HostRuntimeMqttResult & result);
    void HandleMqttSystemCommandLocked(const duwi::JsonValue & data, const std::string & traceId, HostRuntimeMqttResult & result);
    void HandleMqttTerminalPropertyLocked(const duwi::JsonValue & data, HostRuntimeMqttResult & result);
    void HandleMqttTerminalServiceLocked(const duwi::JsonValue & data, HostRuntimeMqttResult & result);
    void HandleMqttDeviceServiceLocked(const duwi::JsonValue & data, HostRuntimeMqttResult & result);
    HostRuntimeMqttResult DrainMqttEventsLocked();
    bool PublishMqttReplyLocked(duwi::DuwiMqttPublishChannel channel, const std::string & traceId, const std::string & type,
                                const duwi::JsonValue & data, HostRuntimeMqttResult & result);
    void ReportHostInfoLocked(HostRuntimeMqttResult & result);
    std::string NewTraceIdLocked();
    HostCommandResult PrepareCommandLocked(const HostCommandRequest & request, std::string & objectNo, bool & isGroup,
                                           HostCommandRoute route, model::EntityRecord & recordOut);
    std::string NextCommandRequestIdLocked();
    void CommandWorkerLoop();
    void StopCommandWorkerLocked();

    std::optional<model::EntityRecord> FindLocked(const model::StableUid & uid) const;
    std::optional<model::EntityRecord> FindBySourceLocked(const model::SourceKey & sourceKey) const;
    std::optional<model::EntityRecord> FindByIdentityLocked(const model::SourceKey & sourceKey) const;
    std::size_t FindPendingIndexBySourceLocked(const model::SourceKey & sourceKey) const;
    std::size_t FindPendingIndexByIdentityLocked(const model::SourceKey & sourceKey) const;
    std::optional<model::EntityRecord> FindPresentTargetByObjectNoLocked(const std::string & objectNo, model::EntityKind kind,
                                                                         bool & ambiguous) const;

    struct CommandWork
    {
        HostCommandResult result;
        bool isGroup = false;
        std::string objectNo;
        HostCommandCallback callback;
        HostCommandRoute route = HostCommandRoute::kCloud;
        bool lanAckRequested = false;
        /// hostIp + per-target LAN DuwiCommand payload (one entry for a
        /// device; one entry per online group host).
        std::vector<std::pair<std::string, duwi::JsonValue>> lanTargets;
    };

    struct CommandCompletion
    {
        HostCommandResult result;
        HostCommandCallback callback;
    };

    HostRuntimeOptions mOptions;
    State mState = State::kStopped;
    std::unique_ptr<duwi::CloudApi> mCloud;
    std::unique_ptr<StateStore> mStore;
    std::unique_ptr<EntityCatalog> mCatalog;
    std::vector<model::EntityRecord> mPending;
    std::set<model::StableUid> mDirty;
    std::set<model::StableUid> mDeleted;
    std::deque<std::shared_ptr<const model::EntityRecord>> mOutbox;
    EntityCatalog::EventSink mUserSink;
    std::unique_ptr<RpsClient> mRps;
    mutable std::mutex mRpsQueueMutex;
    std::deque<RpsEvent> mRpsQueue;
    bool mRpsStarted = false;
    bool mRpsBound   = false;
    std::unique_ptr<LanUdpService> mLan;
    mutable std::mutex mLanQueueMutex;
    std::deque<LanUdpEvent> mLanQueue;
    bool mLanStarted = false;
    std::vector<std::string> mLocalIpv4Addresses;
    std::atomic<std::uint64_t> mNextCommandSequence{ 0 };
    mutable std::mutex mCommandMutex;
    std::condition_variable mCommandCondition;
    std::deque<CommandWork> mCommandWorkQueue;
    std::deque<CommandCompletion> mCommandCompletions;
    std::thread mCommandWorker;
    bool mCommandWorkerStarted         = false;
    bool mCommandWorkerStopRequested   = false;
    bool mCommandWorkerBusy            = false;
    bool mDeliveringCommandCompletions = false;
    bool mHasCloudSession              = false;
    bool mInProgress                   = false;
    bool mDispatching                  = false;

    std::unique_ptr<MqttCloudService> mMqtt;
    mutable std::mutex mMqttQueueMutex;
    std::deque<MqttCloudMessage> mMqttQueue;
    bool mMqttStarted          = false;
    std::size_t mMqttDroppedEvents = 0;
    std::string mHostControlMode = "auto";
    std::uint64_t mTraceCounter  = 0;

    std::atomic<bool> mNetworkNormal{ false };
    std::function<bool()> mNetworkProbe;
    std::thread mNetworkThread;
    std::mutex mNetworkMutex;
    std::condition_variable mNetworkCv;
    bool mNetworkStopRequested = false;

    mutable std::mutex mBindingMutex;
    std::string mPersistedLanSecretKey;
    std::map<std::string, std::string> mHostIpBySequence;
    bool mLanLifecycleStarted = false;
    std::set<std::string> mReportedUnsupportedTypes;
};

} // namespace dxh::host
