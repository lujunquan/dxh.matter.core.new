/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Startup gate between HostBridge's real path and OtaInstaller.
 *
 * HostBridge constructs a gate when DXH_OTA_ROOT is set and calls Start() at
 * the top of the host worker thread (before HostRuntime::Initialize()).  The
 * gate owns the OtaInstaller and implements the boot protocol from
 * OtaInstaller.h:
 *
 *   kBootTrial      -> wait for the host worker to report healthy, then after
 *                      trialConfirmDelay call ConfirmHealthy() (PollConfirmation)
 *   kBootConfirmed  -> normal boot
 *   kRolledBack /
 *   kRestored       -> RestartRequired() == true: the caller must exit so the
 *                      service manager re-execs <root>/current/<imageName>
 *   kError          -> log and continue without OTA confirmation
 *   kNoRelease      -> no OTA release yet; keep using the bundled binary
 *
 * With an empty rootDirectory the gate is disabled: Start() returns
 * {enabled=false} and never touches the filesystem (no RecoverAtBoot call).
 * All methods are single-threaded host-worker calls; the time is passed in so
 * the confirmation delay is testable without sleeping.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

#include "platform/OtaInstaller.h"

namespace dxh::platform {

/// Environment options for the optional OTA startup wiring:
///   DXH_OTA_ROOT                 root directory; unset/empty disables OTA.
///   DXH_OTA_CONFIRM_DELAY_SECONDS optional 0..86400, default 30.
/// Never touches the filesystem.
struct OtaBootGateOptions
{
    std::string rootDirectory;
    std::chrono::milliseconds trialConfirmDelay{ std::chrono::seconds(30) };
    OtaInstallerOptions installer;
};

OtaBootGateOptions OtaBootGateOptionsFromEnvironment();

struct OtaBootGateResult
{
    /// False when DXH_OTA_ROOT was not configured: Start() was a no-op and no
    /// filesystem operation happened.
    bool enabled         = false;
    OtaBootAction action = OtaBootAction::kNoRelease;
    std::string releaseId;
    int trialBootCount = 0;
    OtaStatus status;
};

class OtaBootGate
{
public:
    explicit OtaBootGate(OtaBootGateOptions options);

    OtaBootGate(const OtaBootGate &)             = delete;
    OtaBootGate & operator=(const OtaBootGate &) = delete;

    /// Calls OtaInstaller::RecoverAtBoot() exactly once.  A gate with an empty
    /// rootDirectory returns an `enabled == false` result without any
    /// filesystem access.  Idempotent: later calls return the stored state.
    const OtaBootGateResult & Start();

    /// Current state (after Start()); this is also the copy HostBridge can
    /// publish in /api/status.  A successful confirmation moves action from
    /// kBootTrial to kBootConfirmed; a failed confirmation moves it to kError.
    const OtaBootGateResult & Result() const { return mResult; }

    /// The host worker is healthy (HostRuntime initialized successfully).
    /// Only meaningful while action == kBootTrial and before any confirmation
    /// attempt: schedules ConfirmHealthy() at `now + trialConfirmDelay`.
    /// Returns true when this call recorded the health report.
    bool ReportHostHealthy(std::chrono::steady_clock::time_point now);

    enum class PollOutcome : std::uint8_t
    {
        kNotDue = 0,
        /// ConfirmHealthy() succeeded; action is now kBootConfirmed.
        kConfirmed,
        /// ConfirmHealthy() failed; action is now kError and the gate stops
        /// retrying.  The boot count keeps the normal rollback pressure
        /// (restart -> RecoverAtBoot) in place.
        kConfirmationFailed,
    };

    /// Host-worker tick: once the candidate reported healthy and the delay
    /// elapsed, calls ConfirmHealthy() at most once.  Never blocks.
    PollOutcome PollConfirmation(std::chrono::steady_clock::time_point now, OtaStatus * status = nullptr);

    /// True while this process is an unconfirmed trial candidate.
    bool ConfirmationPending() const { return mResult.enabled && mResult.action == OtaBootAction::kBootTrial; }

    /// True when the caller must exit so the service manager restarts the
    /// binary from the switched-back `current` symlink.
    bool RestartRequired() const
    {
        return mResult.enabled && (mResult.action == OtaBootAction::kRolledBack || mResult.action == OtaBootAction::kRestored);
    }

private:
    OtaBootGateOptions mOptions;
    OtaInstaller mInstaller;
    OtaBootGateResult mResult;
    bool mStarted               = false;
    bool mHealthyReported       = false;
    bool mConfirmationAttempted = false;
    std::chrono::steady_clock::time_point mConfirmationDue{};
};

/// Names for logs (stable snake_case; also usable by a status endpoint).
const char * OtaBootActionName(OtaBootAction action);
const char * OtaErrorName(OtaError code);

} // namespace dxh::platform
