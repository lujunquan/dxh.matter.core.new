/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * MatterAdmin: Matter-thread commissioning-window, onboarding and fabric
 * administration for the local admin HTTP endpoint.  See MatterAdmin.h.
 */

#include "MatterAdmin.h"

#include <app/server/CommissioningWindowManager.h>
#include <app/server/Server.h>
#include <credentials/FabricTable.h>
#include <lib/core/CHIPError.h>
#include <platform/CHIPDeviceConfig.h>
#include <platform/PlatformManager.h>
#include <setup_payload/ManualSetupPayloadGenerator.h>
#include <setup_payload/QRCodeSetupPayloadGenerator.h>
#include <setup_payload/SetupPayload.h>
#include <system/SystemClock.h>
#include <transport/SessionManager.h>

#include "Options.h" // LinuxDeviceOptions: the payload the app printed at startup

#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace dxh::app {

namespace {

using WindowStatusEnum = chip::app::Clusters::AdministratorCommissioning::CommissioningWindowStatusEnum;

/// Maps the SDK's cluster-visible window status to the admin API's state.
/// CommissioningWindowStatusForCluster() only reports windows whose opener
/// vendor id is non-null (i.e. windows opened through the cluster).  The
/// admin path uses OpenBasicCommissioningWindow(), for which the cluster view
/// is kWindowNotOpen even while IsCommissioningWindowOpen() is true.  In that
/// case the open window came from this admin path and is a basic window.
CommissioningWindowState ToCommissioningWindowState(WindowStatusEnum windowStatus, bool open)
{
    switch (windowStatus)
    {
    case WindowStatusEnum::kEnhancedWindowOpen:
        return CommissioningWindowState::kEnhancedWindowOpen;
    case WindowStatusEnum::kBasicWindowOpen:
        return CommissioningWindowState::kBasicWindowOpen;
    case WindowStatusEnum::kWindowNotOpen:
        return open ? CommissioningWindowState::kBasicWindowOpen : CommissioningWindowState::kWindowNotOpen;
    default:
        return CommissioningWindowState::kUnknown;
    }
}

LocalAdminCommissioningStatus ReadCommissioningStatus(chip::CommissioningWindowManager & manager)
{
    LocalAdminCommissioningStatus status;
    status.available         = true;
    status.open              = manager.IsCommissioningWindowOpen();
    status.state             = ToCommissioningWindowState(manager.CommissioningWindowStatusForCluster(), status.open);
    status.minTimeoutSeconds = manager.MinCommissioningTimeout().count();
    status.maxTimeoutSeconds = manager.MaxCommissioningTimeout().count();
    return status;
}

const char * CommissioningFlowName(chip::CommissioningFlow flow)
{
    switch (flow)
    {
    case chip::CommissioningFlow::kStandard:
        return "standard";
    case chip::CommissioningFlow::kUserActionRequired:
        return "user-action-required";
    case chip::CommissioningFlow::kCustom:
        return "custom";
    default:
        return "unknown";
    }
}

std::string CharSpanToString(const chip::CharSpan & span)
{
    return std::string(span.data(), span.size());
}

/// Fills LocalAdminOnboardingStatus from the SDK.  The setup payload (QR
/// base38) and manual pairing code come from the SDK's SetupPayload encoders
/// and the same LinuxDeviceOptions payload the app printed at startup; they
/// are never assembled by hand.  Returns a safe detail string when one of
/// the generators fails (payloadAvailable is then false).
std::string BuildOnboardingStatus(chip::CommissioningWindowManager & manager, chip::FabricTable & fabrics,
                                  LocalAdminOnboardingStatus & info)
{
    info.windowOpen  = manager.IsCommissioningWindowOpen();
    info.windowState = ToCommissioningWindowState(manager.CommissioningWindowStatusForCluster(), info.windowOpen);
    info.fabricCount = fabrics.FabricCount();
    info.commissioned = info.fabricCount > 0;

    const chip::PayloadContents & payload = LinuxDeviceOptions::GetInstance().payload;

    std::string detail;
    bool qrOk     = false;
    bool manualOk = false;

    char qrBuffer[chip::QRCodeBasicSetupPayloadGenerator::kMaxQRCodeBase38RepresentationLength + 1];
    chip::MutableCharSpan qrSpan(qrBuffer);
    const CHIP_ERROR qrError = chip::QRCodeBasicSetupPayloadGenerator(payload).payloadBase38Representation(qrSpan);
    if (qrError == CHIP_NO_ERROR)
    {
        info.setupPayload.assign(qrSpan.data(), qrSpan.size());
        qrOk = !info.setupPayload.empty();
    }
    else
    {
        detail = std::string("setup payload QR: ") + qrError.AsString();
    }

    std::string manualCode;
    const CHIP_ERROR manualError = chip::ManualSetupPayloadGenerator(payload).payloadDecimalStringRepresentation(manualCode);
    manualOk                     = manualError == CHIP_NO_ERROR && !manualCode.empty();
    if (manualOk)
    {
        info.manualPairingCode = std::move(manualCode);
    }
    else if (detail.empty())
    {
        detail = std::string("manual pairing code: ") + manualError.AsString();
    }

    info.payloadAvailable  = qrOk && manualOk;
    if (payload.setUpPINCode > 0)
    {
        info.setupPin = std::to_string(payload.setUpPINCode);
    }
    info.discriminator     = payload.discriminator.GetLongValue();
    info.vendorId          = payload.vendorID;
    info.productId         = payload.productID;
    info.commissioningFlow = CommissioningFlowName(payload.commissioningFlow);
    info.usable            = info.payloadAvailable && info.windowOpen;
    if (!info.payloadAvailable)
    {
        info.reason = "payload_unavailable";
    }
    else if (!info.windowOpen)
    {
        info.reason = "commissioning_window_not_open";
    }
    return detail;
}

} // namespace

struct MatterAdmin::Work
{
    Operation operation = Operation::kQuery;
    std::uint32_t timeoutSeconds = 0;
    std::uint8_t fabricIndex = 0;
    std::uint64_t generation = 0;

    /// Set by the waiting caller when its bounded wait elapsed before the
    /// Matter thread started this item: the SDK call must then be skipped.
    std::atomic<bool> abandoned{ false };

    /// Written by the Matter thread and read by the waiter under mWaitMutex.
    bool done = false;
    MatterAdminResult result;
};

struct MatterAdmin::WorkContext
{
    std::shared_ptr<Work> work;
};

const char * MatterAdminErrorName(MatterAdminError error)
{
    switch (error)
    {
    case MatterAdminError::kNone:
        return "none";
    case MatterAdminError::kUnavailable:
        return "unavailable";
    case MatterAdminError::kInvalidTimeout:
        return "invalid_timeout";
    case MatterAdminError::kAlreadyOpen:
        return "window_already_open";
    case MatterAdminError::kSdkError:
        return "sdk_error";
    case MatterAdminError::kSchedulerRejected:
        return "scheduler_rejected";
    case MatterAdminError::kCancelled:
        return "cancelled";
    case MatterAdminError::kTimeout:
        return "timeout";
    case MatterAdminError::kFabricNotFound:
        return "fabric_not_found";
    }
    return "unknown";
}

MatterAdmin & MatterAdmin::Instance()
{
    static MatterAdmin instance;
    return instance;
}

void MatterAdmin::Initialize()
{
    std::lock_guard<std::mutex> lock(mWaitMutex);
    mInitialized.store(true, std::memory_order_release);
}

void MatterAdmin::Shutdown()
{
    std::lock_guard<std::mutex> lock(mWaitMutex);
    mInitialized.store(false, std::memory_order_release);
    mCancelGeneration.fetch_add(1, std::memory_order_acq_rel);
    mWaitCv.notify_all();
}

void MatterAdmin::CancelPending()
{
    std::lock_guard<std::mutex> lock(mWaitMutex);
    mCancelGeneration.fetch_add(1, std::memory_order_acq_rel);
    mWaitCv.notify_all();
}

MatterAdminResult MatterAdmin::QueryStatus(std::chrono::milliseconds wait)
{
    return Submit(Operation::kQuery, 0, 0, wait);
}

MatterAdminResult MatterAdmin::OpenWindow(std::uint32_t timeoutSeconds, std::chrono::milliseconds wait)
{
    return Submit(Operation::kOpen, timeoutSeconds, 0, wait);
}

MatterAdminResult MatterAdmin::CloseWindow(std::chrono::milliseconds wait)
{
    return Submit(Operation::kClose, 0, 0, wait);
}

MatterAdminResult MatterAdmin::ReadOnboarding(std::chrono::milliseconds wait)
{
    return Submit(Operation::kOnboarding, 0, 0, wait);
}

MatterAdminResult MatterAdmin::ListFabrics(std::chrono::milliseconds wait)
{
    return Submit(Operation::kListFabrics, 0, 0, wait);
}

MatterAdminResult MatterAdmin::RemoveFabric(std::uint8_t fabricIndex, std::chrono::milliseconds wait)
{
    return Submit(Operation::kRemoveFabric, 0, fabricIndex, wait);
}

MatterAdminResult MatterAdmin::FactoryReset(std::chrono::milliseconds wait)
{
    return Submit(Operation::kFactoryReset, 0, 0, wait);
}

MatterAdminResult MatterAdmin::Submit(Operation operation, std::uint32_t timeoutSeconds, std::uint8_t fabricIndex,
                                      std::chrono::milliseconds wait)
{
    MatterAdminResult outcome;

    std::shared_ptr<Work> work;
    try
    {
        work = std::make_shared<Work>();
    } catch (const std::bad_alloc &)
    {
        outcome.error  = MatterAdminError::kUnavailable;
        outcome.detail = "out of memory for a Matter admin work item";
        return outcome;
    }

    std::unique_lock<std::mutex> lock(mWaitMutex);
    if (!mInitialized.load(std::memory_order_acquire))
    {
        outcome.error  = MatterAdminError::kUnavailable;
        outcome.detail = "Matter admin service is not initialized";
        return outcome;
    }

    work->operation      = operation;
    work->timeoutSeconds = timeoutSeconds;
    work->fabricIndex    = fabricIndex;
    work->generation     = mCancelGeneration.load(std::memory_order_acquire);

    auto * context = new (std::nothrow) WorkContext{ work };
    if (context == nullptr)
    {
        outcome.error  = MatterAdminError::kUnavailable;
        outcome.detail = "out of memory for a Matter admin work item";
        return outcome;
    }

    const CHIP_ERROR scheduleError =
        chip::DeviceLayer::PlatformMgr().ScheduleWork(&MatterAdmin::OnWork, reinterpret_cast<intptr_t>(context));
    if (scheduleError != CHIP_NO_ERROR)
    {
        delete context;
        outcome.error  = MatterAdminError::kSchedulerRejected;
        outcome.detail = std::string("ScheduleWork failed: ") + scheduleError.AsString();
        return outcome;
    }

    const bool completed = mWaitCv.wait_for(lock, wait, [this, &work]() {
        return work->done || mCancelGeneration.load(std::memory_order_acquire) != work->generation;
    });
    if (work->done)
    {
        outcome = work->result;
    }
    else if (mCancelGeneration.load(std::memory_order_acquire) != work->generation)
    {
        outcome.error  = MatterAdminError::kCancelled;
        outcome.detail = "Matter admin request was cancelled";
    }
    else if (!completed)
    {
        // The request is still queued: make it a no-op if it has not started.
        work->abandoned.store(true, std::memory_order_release);
        outcome.error  = MatterAdminError::kTimeout;
        outcome.detail = "timed out waiting for the Matter thread";
    }
    return outcome;
}

void MatterAdmin::CompleteWork(const std::shared_ptr<Work> & work, MatterAdminResult result)
{
    MatterAdmin & self = Instance();
    {
        std::lock_guard<std::mutex> lock(self.mWaitMutex);
        work->result = std::move(result);
        work->done   = true;
    }
    self.mWaitCv.notify_all();
}

void MatterAdmin::OnWork(intptr_t context)
{
    auto * workContext = reinterpret_cast<WorkContext *>(context);
    std::shared_ptr<Work> work = workContext->work;
    delete workContext;

    MatterAdmin & self = Instance();
    MatterAdminResult result;

    const bool cancelled = work->abandoned.load(std::memory_order_acquire) ||
                           !self.mInitialized.load(std::memory_order_acquire) ||
                           self.mCancelGeneration.load(std::memory_order_acquire) != work->generation;
    if (cancelled)
    {
        result.error  = MatterAdminError::kCancelled;
        result.detail = "Matter admin request was cancelled before it ran";
        CompleteWork(work, std::move(result));
        return;
    }

    result = self.RunOnMatterThread(*work);

    if (work->operation == Operation::kFactoryReset && result.error == MatterAdminError::kNone)
    {
        // The SDK's ScheduleFactoryReset() only queues the actual reset work.
        // Queue a verification item behind it: it runs after DeleteAllFabrics()
        // and reports whether the fabric table is really empty.  The waiter
        // stays blocked until that verification completes (bounded by its
        // usual timeout).
        auto * verifyContext = new (std::nothrow) WorkContext{ work };
        const CHIP_ERROR verifySchedule =
            verifyContext == nullptr
                ? CHIP_ERROR_NO_MEMORY
                : chip::DeviceLayer::PlatformMgr().ScheduleWork(&MatterAdmin::OnFactoryResetVerify,
                                                                reinterpret_cast<intptr_t>(verifyContext));
        if (verifySchedule != CHIP_NO_ERROR)
        {
            delete verifyContext;
            result.error  = MatterAdminError::kSchedulerRejected;
            result.detail = std::string("factory reset was scheduled but the verification work could not be queued: ") +
                verifySchedule.AsString();
            CompleteWork(work, std::move(result));
        }
        return;
    }

    CompleteWork(work, std::move(result));
}

void MatterAdmin::OnFactoryResetVerify(intptr_t context)
{
    auto * workContext = reinterpret_cast<WorkContext *>(context);
    std::shared_ptr<Work> work = workContext->work;
    delete workContext;

    MatterAdminResult result;
    result.factoryResetScheduled = true;
    chip::Server & server         = chip::Server::GetInstance();
    const chip::FabricTable & fabrics = server.GetFabricTable();
    result.fabricCount                = fabrics.FabricCount();
    result.fabricTableCleared         = result.fabricCount == 0;
    if (!result.fabricTableCleared)
    {
        result.error  = MatterAdminError::kSdkError;
        result.detail = "factory reset was scheduled but the fabric table still has " + std::to_string(result.fabricCount) +
            " fabric(s)";
        CompleteWork(work, std::move(result));
        return;
    }

    // Removing every fabric returns the device to the uncommissioned state,
    // but CommissioningWindowManager does not open a commissioning window by
    // itself.  Reopen the standard basic window so a controller can scan the
    // setup QR/manual code again without restarting the process.  This covers
    // cloud device_clear / terminal_unbind / terminal_clear and the local
    // admin factory-reset endpoint.
    chip::CommissioningWindowManager & manager = server.GetCommissioningWindowManager();
    if (!manager.IsCommissioningWindowOpen())
    {
        const CHIP_ERROR openError =
            manager.OpenBasicCommissioningWindow(chip::System::Clock::Seconds32(CHIP_DEVICE_CONFIG_DISCOVERY_TIMEOUT_SECS));
        if (openError != CHIP_NO_ERROR)
        {
            result.detail = "factory reset cleared the fabric table but the commissioning window could not be reopened: " +
                std::string(openError.AsString());
        }
    }
    result.status = ReadCommissioningStatus(manager);
    CompleteWork(work, std::move(result));
}

MatterAdminResult MatterAdmin::RunOnMatterThread(const Work & work)
{
    MatterAdminResult result;
    chip::Server & server                      = chip::Server::GetInstance();
    chip::CommissioningWindowManager & manager = server.GetCommissioningWindowManager();

    switch (work.operation)
    {
    case Operation::kQuery:
        result.status = ReadCommissioningStatus(manager);
        return result;

    case Operation::kOpen: {
        result.status = ReadCommissioningStatus(manager);
        if (manager.IsCommissioningWindowOpen())
        {
            result.error  = MatterAdminError::kAlreadyOpen;
            result.detail = "a commissioning window is already open";
            return result;
        }
        const std::uint32_t minimum = manager.MinCommissioningTimeout().count();
        const std::uint32_t maximum = manager.MaxCommissioningTimeout().count();
        if (work.timeoutSeconds < minimum || work.timeoutSeconds > maximum)
        {
            result.error  = MatterAdminError::kInvalidTimeout;
            result.detail = "timeoutSeconds must be between " + std::to_string(minimum) + " and " + std::to_string(maximum);
            return result;
        }
        const CHIP_ERROR error =
            manager.OpenBasicCommissioningWindow(chip::System::Clock::Seconds32(work.timeoutSeconds));
        result.status = ReadCommissioningStatus(manager);
        if (error != CHIP_NO_ERROR)
        {
            result.error  = MatterAdminError::kSdkError;
            result.detail = error.AsString();
        }
        return result;
    }

    case Operation::kClose:
        manager.CloseCommissioningWindow();
        result.status = ReadCommissioningStatus(manager);
        return result;

    case Operation::kOnboarding:
        result.detail     = BuildOnboardingStatus(manager, server.GetFabricTable(), result.onboarding);
        result.status     = ReadCommissioningStatus(manager);
        return result;

    case Operation::kListFabrics: {
        chip::FabricTable & fabrics = server.GetFabricTable();
        result.fabricCount          = fabrics.FabricCount();
        for (const chip::FabricInfo & fabric : fabrics)
        {
            if (!fabric.IsInitialized())
            {
                continue;
            }
            LocalAdminFabricInfo entry;
            entry.fabricIndex        = fabric.GetFabricIndex();
            entry.fabricId           = std::to_string(fabric.GetFabricId());
            entry.nodeId             = std::to_string(fabric.GetNodeId());
            entry.compressedFabricId = std::to_string(fabric.GetCompressedFabricId());
            entry.vendorId           = static_cast<std::uint16_t>(fabric.GetVendorId());
            entry.label              = CharSpanToString(fabric.GetFabricLabel());
            result.fabrics.push_back(std::move(entry));
        }
        return result;
    }

    case Operation::kRemoveFabric: {
        chip::FabricTable & fabrics = server.GetFabricTable();
        const chip::FabricIndex index = static_cast<chip::FabricIndex>(work.fabricIndex);
        if (fabrics.FindFabricWithIndex(index) == nullptr)
        {
            result.error                = MatterAdminError::kFabricNotFound;
            result.detail               = "fabric index not found";
            result.remainingFabricCount = fabrics.FabricCount();
            return result;
        }
        const CHIP_ERROR error = fabrics.Delete(index);
        if (error != CHIP_NO_ERROR)
        {
            result.error                = error == CHIP_ERROR_NOT_FOUND ? MatterAdminError::kFabricNotFound : MatterAdminError::kSdkError;
            result.detail               = error.AsString();
            result.remainingFabricCount = fabrics.FabricCount();
            return result;
        }
        // Mirror the OperationalCredentials RemoveFabric path: FabricTable
        // delegates already cleared ACL / group state; active CASE sessions
        // for the removed fabric must not survive.
        server.GetSecureSessionManager().ExpireAllSessionsForFabric(index);
        result.removed              = true;
        result.removedFabricIndex   = work.fabricIndex;
        result.remainingFabricCount = fabrics.FabricCount();
        if (result.remainingFabricCount == 0)
        {
            chip::CommissioningWindowManager & manager = server.GetCommissioningWindowManager();
            if (!manager.IsCommissioningWindowOpen())
            {
                const CHIP_ERROR openError = manager.OpenBasicCommissioningWindow(
                    chip::System::Clock::Seconds32(CHIP_DEVICE_CONFIG_DISCOVERY_TIMEOUT_SECS));
                if (openError != CHIP_NO_ERROR)
                {
                    result.detail = "last fabric removed but the commissioning window could not be reopened: " +
                        std::string(openError.AsString());
                }
            }
            result.status = ReadCommissioningStatus(manager);
        }
        return result;
    }

    case Operation::kFactoryReset:
        // Official SDK sequence: post kFactoryReset, then (queued) delete all
        // fabrics, HandleServerShuttingDown and ConfigurationMgr().
        // InitiateFactoryReset().  Completion is verified by the follow-up
        // OnFactoryResetVerify work item queued by OnWork().
        server.ScheduleFactoryReset();
        result.factoryResetScheduled = true;
        return result;
    }

    result.error  = MatterAdminError::kUnavailable;
    result.detail = "unknown Matter admin operation";
    return result;
}

} // namespace dxh::app