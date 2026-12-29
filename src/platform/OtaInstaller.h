/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Single-binary OTA staging, atomic activation, rollback and boot recovery.
 *
 * This module only manipulates files; downloading, HTTP/admin routes,
 * process restart and the service manager launcher are deliberately outside
 * its scope.  It is SDK independent (POSIX filesystem + OpenSSL libcrypto),
 * never includes connectedhomeip and never writes into the executable that
 * is currently running.
 *
 * On-disk layout under one root directory (must be one filesystem):
 *
 *   <root>/current -> releases/<id>     symlink, replaced atomically by rename()
 *   <root>/previous -> releases/<id>    fallback for the last activation
 *   <root>/releases/<id>/<imageName>    executable image, mode 0755
 *   <root>/releases/<id>/manifest.txt   canonical manifest that was staged
 *   <root>/releases/<id>/.complete      staging finished; written last
 *   <root>/releases/<id>/.healthy       candidate passed its startup checks
 *   <root>/releases/<id>/.trial         activated, not confirmed yet
 *   <root>/releases/<id>/.boots         trial boot counter (decimal text)
 *   <root>/releases/<id>/.bad           rejected; never auto-selected again
 *   <root>/staging/...                  in-progress files, cleared at boot
 *
 * `<id>` is `<version>-<first 16 hex digits of sha256>` (MakeOtaReleaseId).
 * A complete release directory is never modified again except for the small
 * state markers above.  The running image's inode and bytes are untouched by
 * Stage()/Activate()/Rollback().
 *
 * Lifecycle:
 *   Stage()      copy+hash an image into releases/<id>; current is unchanged.
 *   Activate()   record previous, mark the release trial, atomically swap
 *                `current`; the caller then restarts the process.
 *   RecoverAtBoot() at every process start: removes staging garbage, counts
 *                trial boots, restores a damaged `current` and rolls back a
 *                candidate whose boot budget is exhausted.
 *   ConfirmHealthy() from the new process after its health checks pass.
 *   Rollback()   explicit switch back to `previous`; marks current `.bad`.
 *
 * Boot protocol for the integrating application:
 *   auto boot = installer.RecoverAtBoot();
 *   switch (boot.action) {
 *     kBootConfirmed: continue booting the confirmed release;
 *     kBootTrial:     this process is the candidate: run health checks and
 *                     call ConfirmHealthy() on success or Rollback() on
 *                     failure;
 *     kRolledBack / kRestored: `current` was switched: EXIT so the service
 *                     manager execs <root>/current/<imageName> again;
 *     kNoRelease:     nothing installed yet (boot the bundled binary);
 *     kError:         I/O or layout error; see boot.status.
 *   }
 *
 * No method is thread safe.  Use one OTA worker and call RecoverAtBoot()
 * before any other method; do not call the module from the Matter thread
 * (filesystem I/O belongs on the host/worker domain).
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "platform/OtaManifest.h"

namespace dxh::platform {

/// What RecoverAtBoot() did (or found) for the `current` release.
enum class OtaBootAction : std::uint8_t
{
    /// Nothing installed yet; boot the packaged/bundled binary.
    kNoRelease = 0,
    /// `current` is confirmed healthy; normal boot.
    kBootConfirmed,
    /// `current` was activated and has not been confirmed yet.  This process
    /// is the candidate: run health checks, then ConfirmHealthy()/Rollback().
    kBootTrial,
    /// Trial boot budget exhausted: `current` was switched to `previous`.
    /// The caller must exit so the service manager starts the restored image.
    kRolledBack,
    /// `current` was missing, damaged or marked bad: switched to `previous`.
    /// The caller must exit so the service manager starts the restored image.
    kRestored,
    /// I/O or layout error; this must not be treated as a successful boot.
    kError,
};

struct OtaBootResult
{
    OtaBootAction action = OtaBootAction::kNoRelease;
    /// Release `current` points to after recovery; empty when there is none.
    std::string releaseId;
    /// Trial boot counter value for this boot (0 unless action == kBootTrial).
    int trialBootCount = 0;
    OtaStatus status;
};

/// Fault-injection seam at every durable step.  Production code never sets a
/// hook; the tests install one in a forked child and _exit() to simulate a
/// power loss exactly between two durable states.
enum class OtaFaultPoint : std::uint8_t
{
    /// Staging file written, fsynced and closed (digest not checked yet).
    kStageFileSynced = 0,
    /// Staged image moved into releases/<id>.
    kStageReleaseImagePlaced,
    /// manifest.txt written to the release directory.
    kStageReleaseManifestWritten,
    /// `.complete` written; the release is now usable.
    kStageReleaseCompleted,
    /// `previous` symlink updated during Activate().
    kActivatePreviousLinked,
    /// `.trial` marker written (current not swapped yet).
    kActivateTrialMarked,
    /// `current` symlink now points at the new release.
    kActivateCurrentSwapped,
    /// `.healthy` written during ConfirmHealthy() (trial marker still there).
    kConfirmHealthyMarked,
    /// `.trial` and `.boots` removed during ConfirmHealthy().
    kConfirmTrialCleared,
    /// Trial boot counter made durable by RecoverAtBoot().
    kBootCountPersisted,
    /// `current` release marked `.bad` (during Rollback() or auto-rollback).
    kRollbackBadMarked,
    /// `current` switched back to the fallback release.
    kRollbackCurrentSwapped,
    /// `previous` pointer removed after a rollback.
    kRollbackPreviousRemoved,
    /// `current` switched to a fallback after it was found damaged/missing.
    kBootRestoreSwapped,
    /// Staging/leftover cleanup at the start of RecoverAtBoot() finished.
    kBootCleanupDone,
    /// Number of enumerators; not a real fault point.
    kCount,
};

struct OtaInstallerOptions
{
    /// File name of the executable inside a release directory.  Must be a
    /// simple name (no slash).
    std::string imageName = "dxh-matter-bridge";
    /// Upper bound for a staged image; larger manifests are rejected before
    /// any read.
    std::uint64_t maxImageBytes = 256ull * 1024 * 1024;
    /// Trial boots allowed before RecoverAtBoot() rolls the candidate back.
    /// Counted every time RecoverAtBoot() sees an unconfirmed `current`.
    int maxTrialBoots = 3;
    /// Fail closed by default when no pinned key is configured.
    OtaTrustPolicy trust;
};

struct OtaStagedRelease
{
    std::string releaseId;
    /// True when an identical complete release already existed; it was not
    /// modified.
    bool reused = false;
    /// True only when the Ed25519 signature verified against the pinned key.
    bool signatureVerified = false;
};

/// Streaming image source for Stage(): fill up to `capacity` bytes and set
/// `*bytesRead`.  Return true with `*bytesRead == 0` for EOF; return false on
/// a read error.  It must not return more than `capacity`.
using OtaImageReader = std::function<bool(std::uint8_t * buffer, std::size_t capacity, std::size_t * bytesRead)>;

/// `<version>-<first 16 hex chars of sha256>`; a valid release directory name.
std::string MakeOtaReleaseId(const OtaManifest & manifest);

/// Release ids are restricted to [A-Za-z0-9._+-], length 1..96, and never
/// '.' or '..'.  Anything else is rejected before building a filesystem path.
bool IsValidOtaReleaseId(std::string_view releaseId);

class OtaInstaller
{
public:
    explicit OtaInstaller(std::string rootDirectory, OtaInstallerOptions options = {});

    /// Copies and verifies one image into an unreferenced release directory.
    /// On success `<root>/releases/<id>` is complete (with manifest.txt) but
    /// `current` is unchanged.  `reader` is called until it reports EOF; a
    /// declared size larger than the stream is kImageTruncated, any byte
    /// beyond it is kImageTrailingData, and a wrong digest is kDigestMismatch
    /// (nothing is left active in every failure case).
    bool Stage(const OtaManifest & manifest, const OtaImageReader & reader, OtaStagedRelease * stagedOut,
               OtaStatus * statusOut = nullptr);

    /// Same as Stage() with the image read from a regular file.
    bool StageFile(const std::string & imagePath, const OtaManifest & manifest, OtaStagedRelease * stagedOut,
                   OtaStatus * statusOut = nullptr);

    /// Atomically switches `current` to a complete release.  The old current
    /// becomes `previous`; the new release is marked trial with its healthy
    /// flag and boot counter cleared.  Re-verifies manifest.txt under the
    /// current trust policy.  Callers should restart the process afterwards.
    bool Activate(const std::string & releaseId, OtaStatus * statusOut = nullptr);

    /// Called by the newly activated candidate after its startup health checks
    /// pass: writes `.healthy` and clears `.trial`/`.boots`.  Idempotent.
    bool ConfirmHealthy(OtaStatus * statusOut = nullptr);

    /// Switches `current` back to `previous` and marks the rejected release
    /// `.bad` (removes `.healthy`/`.trial`).  Fails with kNoRollbackTarget when
    /// there is no distinct, complete, non-bad `previous`.
    bool Rollback(OtaStatus * statusOut = nullptr);

    /// Startup recovery.  Creates the root/layout when absent, removes all
    /// staging leftovers and incomplete unreferenced releases, normalises
    /// `previous`, restores `previous` when `current` is missing/damaged/bad,
    /// and increments the trial boot counter of an unconfirmed `current` (it
    /// rolls back once the counter exceeds maxTrialBoots).  Safe to call on
    /// every boot; never modifies a confirmed release's image.
    OtaBootResult RecoverAtBoot();

    /// Raw `current`/`previous` symlink targets (validated release id shape),
    /// or nullopt when the link is missing or has an invalid shape.  These do
    /// not check whether the release directory itself is intact.
    std::optional<std::string> CurrentRelease() const;
    std::optional<std::string> PreviousRelease() const;

    const std::string & Root() const { return mRootDirectory; }
    std::string ReleaseDirectory(const std::string & releaseId) const;
    std::string ImagePath(const std::string & releaseId) const;

    /// Test seam; an empty function disables it.  Production code never sets
    /// this.  The hook is called after the corresponding state is durable and
    /// must not call back into the installer.
    void SetFaultHookForTest(std::function<void(OtaFaultPoint)> hook);

private:
    void Fault(OtaFaultPoint point) const;

    std::string mRootDirectory;
    OtaInstallerOptions mOptions;
    std::function<void(OtaFaultPoint)> mFaultHook;
};

} // namespace dxh::platform
