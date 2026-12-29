/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * HostBridge: first-phase composition root for the real v2 path
 * (HostRuntime + MatterRuntime).
 *
 * STARTUP (called from ApplicationInit(), Matter thread)
 * ------------------------------------------------------
 *   BridgeEndpointManager::Instance().Initialize();
 *   MatterRuntime::Instance().Initialize();            // installs its handlers
 *   auto bridge = HostBridge::CreateFromEnvironment(); // nullptr -> legacy mock
 *   bridge->Start();
 *
 * Start() creates ONE host worker thread.  That thread is the only thread
 * that touches HostRuntime, its StateStore and its CloudApi/RPS/LAN clients:
 * HostRuntime.h requires all of its calls to run on one host thread, and
 * DESIGN.md section 2.3 forbids network/SQLite work on the Matter thread.
 * The worker calls HostRuntime::Initialize()/SynchronizeOnce()/the periodic
 * Drain*()s and HostRuntime::Stop(); the Matter thread never blocks on
 * network I/O.
 *
 * The startup batch (persisted endpoint publications + the last-known
 * snapshot restored by Initialize()) is handed to the Matter thread with
 * PlatformMgr().ScheduleWork().  The Matter-thread work first restores every
 * persisted stableUid -> endpointId row with
 * BridgeEndpointManager::RestoreEndpointPublication() (active and retired
 * rows) and only then calls MatterRuntime::ApplySnapshot().
 *
 * EVENT / COMMAND / PUBLICATION WIRING
 * ------------------------------------
 *   HostRuntime::SetEventSink         -> MatterRuntime::PostApplyRecord()
 *                                        (safe from any thread)
 *   MatterRuntime::SetCommandSink     -> copy into HostBridge's queue; the
 *                                        host thread calls HostRuntime::
 *                                        SubmitCommand() (host-thread contract)
 *   endpoint journal (Matter thread)  -> HostBridge queue -> host thread calls
 *                                        HostRuntime::SaveEndpointPublication()
 *                                        or SetEndpointPublicationActive()
 *   HostRuntime::DrainCommandCompletions()/DrainRpsEvents()/DrainLanEvents()
 *                                     -> host worker loop (never Matter thread)
 *
 * A small SystemLayer timer on the Matter thread only pulls
 * BridgeEndpointManager::TakePendingEndpointPublicationChanges() and appends
 * them to the host queue (BridgeEndpointManager is Matter-thread owned).  It
 * never touches HostRuntime or SQLite.  The host worker's periodic loop
 * drains the HostRuntime queues, retries pending writes and retries a failed
 * initial SynchronizeOnce().
 *
 * SHUTDOWN (called from ApplicationShutdown(), Matter thread)
 * ----------------------------------------------------------
 *   HostBridge::Stop(): stop the publication timer -> hand over the remaining
 *   journal changes -> join the host worker (HostRuntime::Stop()) -> clear
 *   the MatterRuntime command sink; then MatterRuntime::Shutdown() removes
 *   the endpoints and clears the Matter write handlers.  Publication changes
 *   recorded by that teardown are discarded (HostRuntime is already stopped;
 *   shutdown is not a device retirement).
 *
 * SCOPE / TODO (first phase only)
 * -------------------------------
 * One initial HostRuntime::SynchronizeOnce(), retried every 30 s while it
 * fails; there is no periodic successful re-synchronisation yet.  The host
 * worker is a minimal tick loop (no general Host event loop), 27-profile
 * support, control mode routing and ARM validation are not wired here.  The
 * MQTT cloud channel itself is wired in HostRuntime (phase 5; see
 * docs/MQTT.md): PollHostOnce drains its messages, applies the Go-shaped
 * replies and triggers a re-sync on device service data_change_notice.
 * Optional OTA
 * boot recovery is described below.
 * HostRuntime::SubmitCommand() is still called from the host thread only;
 * the Matter thread merely copies the request.
 *
 * LOCAL ADMIN HTTP (Gate 4, first slice)
 * --------------------------------------
 * The real path also starts the loopback-only LocalAdminHttp server when
 * AppConfig.systemConfig.httpServiceListenPort is a valid port AND the
 * DXH_ADMIN_TOKEN environment variable is non-empty; otherwise no socket is
 * created (the no-config MockDeviceAdapter path never reaches this code).
 * The HTTP thread reads only the cached status snapshot (mutated on the host
 * worker / Matter thread) and posts commissioning-window work to the Matter
 * thread through MatterAdmin (PlatformMgr().ScheduleWork()); it never calls
 * HostRuntime or the Matter SDK itself.  HostBridge::Stop() shuts MatterAdmin
 * down (waking/cancelling waiters) before stopping the HTTP server and
 * joining the host worker.  Fabric list/remove and Matter factory reset are
 * reachable only through the same authenticated HTTP endpoint; removal needs
 * a target-bound confirmation phrase and factory reset needs a fixed phrase.
 * Factory reset covers only the Matter SDK fabric table / config; host
 * entity state, endpoint publication rows and the cloud binding are not
 * cleared by it.
 *
 * LEGACY HOMEKIT AUTO IMPORT (Gate 5, optional)
 * ---------------------------------------------
 * When the `DXH_LEGACY_HOMEKIT_DB` environment variable is non-empty, the
 * host worker thread imports that old Go HomeKit SQLite database into the
 * SAME StateStore path HostRuntime is about to open, BEFORE
 * HostRuntime::Initialize() reads the snapshot.  The import uses the same
 * stableUid factory semantics as cloud device creation (HostRuntimeOptions::
 * stableUidFactory, or platform::GenerateStableUid when that seam is empty)
 * and is idempotent through the StateStore legacy ledger.  With the variable
 * unset/empty nothing is opened beforehand and the startup flow is unchanged.
 * An import error is logged and stops this worker before HostRuntime is
 * initialized (fail closed; never a silent success).  The no-config
 * MockDeviceAdapter path is untouched because CreateFromEnvironment() returns
 * before the real path is built.
 *
 * OPTIONAL OTA BOOT RECOVERY (Gate 5)
 * -----------------------------------
 * When DXH_OTA_ROOT is set (non-empty), Start() builds a
 * platform::OtaBootGate and the host worker thread's first action is the
 * gate's OtaInstaller::RecoverAtBoot() (before the legacy import and
 * HostRuntime::Initialize()).  kBootTrial is confirmed by
 * gate.ReportHostHealthy() after HostRuntime::Initialize() succeeds and
 * gate.PollConfirmation() from the host tick after
 * DXH_OTA_CONFIRM_DELAY_SECONDS (default 30).  kRolledBack/kRestored switch
 * `current` back and then ask the Matter event loop to stop, so the service
 * manager restarts the binary from the symlink; kError is logged and the
 * normal boot continues.  With DXH_OTA_ROOT unset/empty no gate exists and
 * the existing startup path is untouched.  The no-config MockDeviceAdapter
 * path never constructs HostBridge and is untouched too.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "LocalAdminHttp.h"
#include "bridge/EndpointPublicationJournal.h"
#include "bridge/MatterRuntime.h"
#include "host/HostRuntime.h"
#include "model/EntityTypes.h"
#include "platform/Log.h"
#include "platform/LogUploader.h"
#include "platform/OtaBootGate.h"

namespace chip {
namespace System {
class Layer;
}
} // namespace chip

namespace dxh::app {

class HostBridge : public std::enable_shared_from_this<HostBridge>
{
public:
    /// Application configuration path: the `DXH_APP_CONFIG` environment
    /// value when set and non-empty, else `./config/appconfig.yaml` when it
    /// exists, otherwise `/etc/hostconfig/appconfig.yaml`.  HostConfig
    /// uses `platform::LoadDefaultHostConfig()` search order
    /// (`./config/hostconfig.yaml` first, then
    /// `/etc/hostconfig/hostconfig.yaml`).
    static std::string AppConfigPath();

    /// Optional legacy HomeKit auto-import source: the
    /// `DXH_LEGACY_HOMEKIT_DB` environment value when set and non-empty;
    /// otherwise empty (auto import disabled, startup flow unchanged).  The
    /// path must be the old Go HomeKit SQLite database (t_hapdevice), not the
    /// new StateStore.
    static std::string LegacyHomeKitDbPath();

    /// Loads HostConfig (LoadDefaultHostConfig) and AppConfig (AppConfigPath)
    /// and, when both load, builds the real-path bridge.  Returns nullptr and
    /// logs why when either configuration is not loadable: the caller then
    /// keeps the legacy MockDeviceAdapter path.  Matter thread only; this
    /// function only reads files and logs, it creates no threads and touches
    /// no Matter objects.
    static std::shared_ptr<HostBridge> CreateFromEnvironment();

    ~HostBridge();

    HostBridge(const HostBridge &)             = delete;
    HostBridge & operator=(const HostBridge &) = delete;

    /// Matter thread only.  Must be called after
    /// BridgeEndpointManager::Initialize() and MatterRuntime::Initialize().
    /// Installs the MatterRuntime command sink, starts the host worker
    /// thread and arms the endpoint-publication timer.  Returns false only
    /// when the worker thread could not be created.
    bool Start();

    /// Matter thread only.  Stops the publication timer, hands over the
    /// remaining journal entries, joins the host worker thread (which calls
    /// HostRuntime::Stop()) and clears the MatterRuntime command sink.
    /// Idempotent.
    void Stop();

    bool IsStarted() const { return mStarted.load(); }

    /// Matter thread only.  Port the local admin HTTP server is listening on
    /// (0 when it is not running: no configured port, no token, bind error).
    std::uint16_t AdminHttpPort() const;
    bool IsAdminHttpRunning() const;

private:
    struct PostedApply;
    struct CachedProfile
    {
        model::ProfileId profile = model::ProfileId::kUnknown;
        uint32_t profileRevision = 1;
    };

    explicit HostBridge(host::HostRuntimeOptions options, std::uint16_t adminHttpPort,
                        std::string legacyHomeKitDbPath, std::shared_ptr<platform::Logger> logger,
                        std::optional<platform::LogUploaderOptions> logUploaderOptions);

    /// Clears the SDK ChipLog redirect and the process-wide default logger
    /// installed by CreateFromEnvironment().  Called from ~HostBridge().
    void StopLogging();

    static void OnPublicationTimer(chip::System::Layer * layer, void * appState);
    static void ApplyPostedBatch(intptr_t context);

    bool StartAdminHttp();
    void StopAdminHttp();
    void UpdateAdminHostStatus();
    void UpdateAdminMatterStatus();
    LocalAdminStatus AdminStatusSnapshot() const;
    LocalAdminCommissioningOutcome AdminCommissioningStatus();
    LocalAdminCommissioningOutcome AdminCommissioningAction(const LocalAdminCommissioningRequest & request);
    LocalAdminOnboardingOutcome AdminOnboarding();
    LocalAdminFabricsOutcome AdminFabrics();
    LocalAdminFabricRemoveOutcome AdminFabricRemove(const LocalAdminFabricRemoveRequest & request);
    LocalAdminFactoryResetOutcome AdminFactoryReset();

    void ArmPublicationTimer();
    void StopPublicationTimer();
    void CollectPublicationChanges();
    void PostApply(std::vector<host::StoredEndpointPublication> publications, host::CatalogSnapshot snapshot,
                   bool resetEndpointAllocator = false);
    bool EnqueueCommand(const bridge::MatterRuntime::CommandRequest & request);
    host::StateStoreStatus PersistPublicationChange(const bridge::EndpointPublicationChange & change);
    void FlushPublicationQueue();
    void RememberProfile(const model::EntityRecord & record);

    void ThreadMain();
    void PollHostOnce();
    void SubmitQueuedCommand(const bridge::MatterRuntime::CommandRequest & request);
    void RetrySynchronize();
    void SynchronizeFromMqtt();
    void StartCloudOtaUpgrade(const std::string & version, const std::string & url);
    void RunCloudOtaUpgrade(std::string version, std::string url);
    void StopCloudOtaUpgrade();
    void PollCloudOtaProgress();
    void PollOtaConfirmation();
    void UpdateAdminOtaStatus();
    void RequestMatterEventLoopStop(const char * reason);

    host::HostRuntimeOptions mOptions;
    /// Owned and used by the host worker thread only (created in ThreadMain).
    std::unique_ptr<host::HostRuntime> mRuntime;

    std::thread mThread;
    std::atomic<bool> mStopRequested{ false };
    std::atomic<bool> mStarted{ false };

    /// Guards the two Matter-thread -> host-thread queues only.
    std::mutex mMutex;
    std::condition_variable mCv;
    std::deque<bridge::MatterRuntime::CommandRequest> mCommandQueue;
    std::deque<bridge::EndpointPublicationChange> mPublicationQueue;

    /// Host-thread-only last-known profile metadata, used to fill the durable
    /// publication row when HostRuntime::Find() no longer has a record for a
    /// retired stableUid (e.g. it became a pending record).
    std::map<model::StableUid, CachedProfile> mProfileCache;

    bool mSyncedOk = false;
    std::chrono::steady_clock::time_point mNextSyncAttempt{};
    bool mPublicationFailureLogged = false;

    /// Loopback local admin HTTP server (real path only).  Owned by the
    /// Matter thread; its callbacks run on the HTTP connection thread and
    /// only read the cached status snapshot or post to the Matter thread.
    std::unique_ptr<LocalAdminHttp> mAdminHttp;
    std::uint16_t mAdminHttpPort = 0;

    /// Cloud OTA worker (MQTT ota_upgrade command).  The thread downloads and
    /// installs; progress values and the exit request are handed to the host
    /// worker through mOtaProgressQueue/mOtaExitRequested.
    std::thread mOtaUpgradeThread;
    std::mutex mOtaUpgradeMutex;
    std::vector<int> mOtaProgressQueue;
    bool mOtaUpgradeRunning    = false;
    bool mOtaExitRequested     = false;

    /// Legacy HomeKit database path from DXH_LEGACY_HOMEKIT_DB.  Empty
    /// disables the pre-Initialize import.  Host worker thread only.
    std::string mLegacyHomeKitDbPath;

    /// Optional OTA boot gate from DXH_OTA_ROOT.  Null when the variable is
    /// unset/empty (then no OTA filesystem access happens at all).  Created
    /// on the Matter thread in Start() (environment read only) and used by
    /// the host worker thread; its state is copied into mAdminStatus.
    std::unique_ptr<platform::OtaBootGate> mOtaGate;

    /// File/console logger from platform/Log.h (real path only; installed as
    /// the process-wide default by CreateFromEnvironment).  Declared before
    /// mLogUploader so the uploader is destroyed first (it holds a raw
    /// Logger pointer for warnings).
    std::shared_ptr<platform::Logger> mLogger;
    /// Background HTTP log uploader (platform/LogUploader.h); started in
    /// Start() when logHttpClientConfig is usable, stopped in Stop().
    std::unique_ptr<platform::LogUploader> mLogUploader;
    std::optional<platform::LogUploaderOptions> mLogUploaderOptions;

    /// Guards the cached admin status snapshot.  HostRuntime-derived fields
    /// are refreshed on the host worker thread and MatterRuntime-derived
    /// fields on the Matter thread; HTTP threads only take a copy.
    mutable std::mutex mAdminStatusMutex;
    LocalAdminStatus mAdminStatus;
    std::chrono::steady_clock::time_point mNextAdminHostStatusRefresh{};
};

} // namespace dxh::app
