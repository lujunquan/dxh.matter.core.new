/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * MatterAdmin: the commissioning-window management seam used by the local
 * admin HTTP endpoint (DESIGN.md section 2.6, Gate 4).
 *
 * This is deliberately an app-layer file separate from MatterRuntime: the
 * commissioning window belongs to the SDK's CommissioningWindowManager (the
 * Server singleton), not to the dynamic-endpoint mapping runtime.
 *
 * THREADING
 * =========
 * CommissioningWindowManager is owned by the Matter thread.  A caller on any
 * other thread (the HTTP connection thread) only builds a small work item and
 * hands it to DeviceLayer::PlatformMgr().ScheduleWork(); the work item runs
 * on the Matter thread and executes exactly one of
 *
 *   QueryStatus() -> IsCommissioningWindowOpen(),
 *                    CommissioningWindowStatusForCluster(),
 *                    Min/MaxCommissioningTimeout()
 *   OpenWindow()  -> OpenBasicCommissioningWindow(Seconds32(timeout))
 *   CloseWindow() -> CloseCommissioningWindow()
 *   ReadOnboarding() -> SDK setup payload/QR/manual-code generation from
 *                    the provisioned CommissionableData + fabric/window state
 *   ListFabrics() -> FabricTable iteration (index/node/fabric ids/label)
 *   RemoveFabric() -> FabricTable::Delete(index) + session expiry
 *   FactoryReset() -> Server::ScheduleFactoryReset() + post-reset fabric
 *                    table verification
 *
 * The work item never blocks the Matter thread on I/O, locks or callbacks.
 * The HTTP thread waits (with a bounded timeout) on a condition variable the
 * Matter thread notifies; a timed-out or cancelled request is marked
 * abandoned so a queued work item that has not started yet becomes a no-op.
 *
 * FAILURE SEMANTICS
 * =================
 * Nothing returns success unless the SDK call actually returned CHIP_NO_ERROR
 * (or, for a void CloseCommissioningWindow(), the post-call state has been
 * re-read).  A timeout, a rejected ScheduleWork, an uninitialized seam, an
 * out-of-range timeout and an SDK error all carry a distinct error value;
 * they are never mapped to success.  QueryStatus() succeeds with
 * status.available==true only while the seam is initialized and the SDK call
 * on the Matter thread completed.
 *
 * INITIALIZE / SHUTDOWN
 * =====================
 * Initialize()/Shutdown() are Matter-thread calls (ApplicationInit runs
 * after Server::Init()).  Shutdown() also wakes every waiter and prevents any
 * queued admin work from touching the SDK afterwards; HostBridge::Stop()
 * calls it before stopping the HTTP server so an HTTP request cannot keep
 * the Matter thread busy during teardown.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "LocalAdminHttp.h"

namespace dxh::app {

enum class MatterAdminError : std::uint8_t
{
    kNone = 0,
    kUnavailable,      ///< Initialize() has not run / service is shut down
    kInvalidTimeout,   ///< timeoutSeconds is outside [Min,Max]CommissioningTimeout()
    kAlreadyOpen,      ///< a commissioning window is already open
    kSdkError,         ///< the SDK returned a non-success CHIP_ERROR
    kSchedulerRejected,///< PlatformMgr().ScheduleWork() rejected the work
    kCancelled,        ///< cancelled / abandoned before the Matter thread ran it
    kTimeout,          ///< the caller's bounded wait elapsed
    kFabricNotFound,   ///< no fabric with that index (already removed / never existed)
};

const char * MatterAdminErrorName(MatterAdminError error);

/// Result of one MatterAdmin operation.  Only the fields relevant to the
/// operation are meaningful; every operation sets `error` and `detail`.
struct MatterAdminResult
{
    MatterAdminError error = MatterAdminError::kNone;
    std::string detail; ///< safe, token-free explanation (empty on success)

    // QueryStatus / OpenWindow / CloseWindow / ReadOnboarding
    LocalAdminCommissioningStatus status;

    // ReadOnboarding
    LocalAdminOnboardingStatus onboarding;

    // ListFabrics / RemoveFabric / FactoryReset
    std::vector<LocalAdminFabricInfo> fabrics;
    std::uint32_t fabricCount = 0;

    // RemoveFabric
    bool removed = false;
    std::uint32_t removedFabricIndex = 0;
    std::uint32_t remainingFabricCount = 0;

    // FactoryReset
    bool factoryResetScheduled = false;
    bool fabricTableCleared = false;
};

class MatterAdmin
{
public:
    static constexpr std::chrono::milliseconds kDefaultWait{ 5000 };

    static MatterAdmin & Instance();

    MatterAdmin(const MatterAdmin &)             = delete;
    MatterAdmin & operator=(const MatterAdmin &) = delete;

    /// Matter thread only.  Makes the seam usable; the SDK Server (and its
    /// CommissioningWindowManager) must already be initialized.  Idempotent.
    void Initialize();

    /// Matter thread only (HostBridge::Stop() calls it from there).  Marks the
    /// seam unavailable, wakes every in-flight waiter and prevents queued
    /// admin work from touching the SDK afterwards.  Idempotent.
    void Shutdown();

    bool IsInitialized() const { return mInitialized.load(std::memory_order_acquire); }

    /// Any thread except the Matter thread.  Never call these on the Matter
    /// thread: the posted work cannot run while the caller waits.
    MatterAdminResult QueryStatus(std::chrono::milliseconds wait = kDefaultWait);
    MatterAdminResult OpenWindow(std::uint32_t timeoutSeconds, std::chrono::milliseconds wait = kDefaultWait);
    MatterAdminResult CloseWindow(std::chrono::milliseconds wait = kDefaultWait);

    /// GET /matter/onboarding: the SDK-generated setup payload (QR base38),
    /// manual pairing code, commissioned/fabric and window state.  Read-only:
    /// it never opens a commissioning window.
    MatterAdminResult ReadOnboarding(std::chrono::milliseconds wait = kDefaultWait);

    /// GET /matter/fabrics: one entry per initialized FabricTable fabric.
    MatterAdminResult ListFabrics(std::chrono::milliseconds wait = kDefaultWait);

    /// POST /matter/fabrics/remove.  The caller (LocalAdminHttp) has already
    /// validated the target-bound confirmation phrase.  On the Matter thread
    /// this calls FabricTable::Delete(index) and expires the removed fabric's
    /// sessions; the Server fabric delegate clears ACL/group state.  Removing
    /// the last fabric also reopens a basic commissioning window.  There is
    /// no "force" flag and no implicit retry: a not-found index is an error.
    MatterAdminResult RemoveFabric(std::uint8_t fabricIndex, std::chrono::milliseconds wait = kDefaultWait);

    /// POST /matter/factory-reset.  Calls the SDK's Server::ScheduleFactoryReset()
    /// (delete all fabrics + HandleServerShuttingDown +
    /// ConfigurationMgr().InitiateFactoryReset()) and reports whether the
    /// fabric table was verified empty afterwards.  When the fabric table is
    /// empty, a basic commissioning window is reopened automatically so the
    /// device can be commissioned again without restarting.  The SDK
    /// config/KVS reset is platform-specific (on Darwin
    /// ConfigurationManagerImpl logs "not implemented" and is a no-op; the
    /// Linux implementation clears the KVS config).  Host entities, endpoint
    /// publication rows, the endpoint-id history and the cloud binding are NOT
    /// cleared by this endpoint.
    MatterAdminResult FactoryReset(std::chrono::milliseconds wait = kDefaultWait);

    /// Any thread except the Matter thread.  Wakes all in-flight waiters and
    /// makes the work they already posted a no-op; the seam stays
    /// initialized (unlike Shutdown()).
    void CancelPending();

private:
    struct Work;
    struct WorkContext;

    enum class Operation : std::uint8_t
    {
        kQuery = 0,
        kOpen,
        kClose,
        kOnboarding,
        kListFabrics,
        kRemoveFabric,
        kFactoryReset,
    };

    MatterAdmin() = default;
    ~MatterAdmin() = default;

    static void OnWork(intptr_t context);

    MatterAdminResult Submit(Operation operation, std::uint32_t timeoutSeconds, std::uint8_t fabricIndex,
                             std::chrono::milliseconds wait);
    MatterAdminResult RunOnMatterThread(const Work & work);

    /// Completion helper: stores result, marks work done and wakes the waiter.
    static void CompleteWork(const std::shared_ptr<Work> & work, MatterAdminResult result);

    /// Posted after ScheduleFactoryReset(): runs after the SDK's own queued
    /// reset work and verifies the fabric table is empty.  Completes the work.
    static void OnFactoryResetVerify(intptr_t context);

    std::atomic<bool> mInitialized{ false };
    std::atomic<std::uint64_t> mCancelGeneration{ 0 };

    /// Serializes request admission with Initialize()/Shutdown() and owns the
    /// wait condition variable.  The Matter thread only takes this lock for
    /// the short bookkeeping before/after the SDK call, never across it.
    std::mutex mWaitMutex;
    std::condition_variable mWaitCv;
};

} // namespace dxh::app