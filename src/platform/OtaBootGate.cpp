/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "platform/OtaBootGate.h"

#include "platform/Log.h"

#include <cstdlib>
#include <utility>

namespace dxh::platform {
namespace {

constexpr long kMaxTrialConfirmDelaySeconds = 24 * 60 * 60;

bool ParseDelaySeconds(const char * text, std::chrono::milliseconds * out)
{
    if (text == nullptr || text[0] == '\0')
    {
        return false;
    }
    long long value = 0;
    for (const char * p = text; *p != '\0'; ++p)
    {
        if (*p < '0' || *p > '9')
        {
            return false;
        }
        value = value * 10 + (*p - '0');
        if (value > kMaxTrialConfirmDelaySeconds)
        {
            return false;
        }
    }
    *out = std::chrono::seconds(value);
    return true;
}

} // namespace

OtaBootGateOptions OtaBootGateOptionsFromEnvironment()
{
    OtaBootGateOptions options;
    const char * root = std::getenv("DXH_OTA_ROOT");
    if (root != nullptr && root[0] != '\0')
    {
        options.rootDirectory = root;
    }
    const char * delayText = std::getenv("DXH_OTA_CONFIRM_DELAY_SECONDS");
    std::chrono::milliseconds delay{ 0 };
    if (delayText != nullptr && ParseDelaySeconds(delayText, &delay))
    {
        options.trialConfirmDelay = delay;
    }
    return options;
}

OtaBootGate::OtaBootGate(OtaBootGateOptions options) :
    mOptions(std::move(options)), mInstaller(mOptions.rootDirectory, mOptions.installer)
{}

const OtaBootGateResult & OtaBootGate::Start()
{
    if (mStarted)
    {
        return mResult;
    }
    mStarted = true;
    if (mOptions.rootDirectory.empty())
    {
        // Disabled: no OtaInstaller method (and no filesystem call) happens.
        mResult = OtaBootGateResult{};
        return mResult;
    }

    mResult.enabled          = true;
    const OtaBootResult boot = mInstaller.RecoverAtBoot();
    mResult.action           = boot.action;
    mResult.releaseId        = boot.releaseId;
    mResult.trialBootCount   = boot.trialBootCount;
    mResult.status           = boot.status;
    DXH_LOG_INFO("ota: boot gate decision release=%s status=%s", mResult.releaseId.c_str(),
                 mResult.status.detail.empty() ? "ok" : mResult.status.detail.c_str());
    return mResult;
}

bool OtaBootGate::ReportHostHealthy(std::chrono::steady_clock::time_point now)
{
    if (!mStarted || mResult.action != OtaBootAction::kBootTrial || mHealthyReported)
    {
        return false;
    }
    mHealthyReported = true;
    mConfirmationDue = now + mOptions.trialConfirmDelay;
    return true;
}

OtaBootGate::PollOutcome OtaBootGate::PollConfirmation(std::chrono::steady_clock::time_point now, OtaStatus * status)
{
    if (!mStarted || mResult.action != OtaBootAction::kBootTrial || !mHealthyReported || mConfirmationAttempted)
    {
        return PollOutcome::kNotDue;
    }
    if (now < mConfirmationDue)
    {
        return PollOutcome::kNotDue;
    }
    mConfirmationAttempted = true;

    OtaStatus confirmStatus;
    if (!mInstaller.ConfirmHealthy(&confirmStatus))
    {
        mResult.action = OtaBootAction::kError;
        mResult.status = confirmStatus;
        if (status != nullptr)
        {
            *status = confirmStatus;
        }
        DXH_LOG_ERROR("ota: trial confirmation failed (code=%u): %s", static_cast<unsigned>(confirmStatus.code),
                      confirmStatus.detail.c_str());
        return PollOutcome::kConfirmationFailed;
    }

    mResult.action         = OtaBootAction::kBootConfirmed;
    mResult.trialBootCount = 0;
    mResult.status         = OtaOk();
    if (status != nullptr)
    {
        *status = OtaOk();
    }
    return PollOutcome::kConfirmed;
}

const char * OtaBootActionName(OtaBootAction action)
{
    switch (action)
    {
    case OtaBootAction::kNoRelease:
        return "no_release";
    case OtaBootAction::kBootConfirmed:
        return "boot_confirmed";
    case OtaBootAction::kBootTrial:
        return "boot_trial";
    case OtaBootAction::kRolledBack:
        return "rolled_back";
    case OtaBootAction::kRestored:
        return "restored";
    case OtaBootAction::kError:
        return "error";
    }
    return "unknown";
}

const char * OtaErrorName(OtaError code)
{
    switch (code)
    {
    case OtaError::kNone:
        return "none";
    case OtaError::kInvalidArgument:
        return "invalid_argument";
    case OtaError::kInvalidManifest:
        return "invalid_manifest";
    case OtaError::kImageTooLarge:
        return "image_too_large";
    case OtaError::kSourceReadFailed:
        return "source_read_failed";
    case OtaError::kImageTruncated:
        return "image_truncated";
    case OtaError::kImageTrailingData:
        return "image_trailing_data";
    case OtaError::kDigestMismatch:
        return "digest_mismatch";
    case OtaError::kMissingPublicKey:
        return "missing_public_key";
    case OtaError::kSignatureMissing:
        return "signature_missing";
    case OtaError::kSignatureInvalid:
        return "signature_invalid";
    case OtaError::kCryptoError:
        return "crypto_error";
    case OtaError::kIoError:
        return "io_error";
    case OtaError::kInvalidLayout:
        return "invalid_layout";
    case OtaError::kReleaseNotFound:
        return "release_not_found";
    case OtaError::kReleaseIncomplete:
        return "release_incomplete";
    case OtaError::kReleaseIsBad:
        return "release_is_bad";
    case OtaError::kReleaseAlreadyActive:
        return "release_already_active";
    case OtaError::kNoRollbackTarget:
        return "no_rollback_target";
    }
    return "unknown";
}

} // namespace dxh::platform
