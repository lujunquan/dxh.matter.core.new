/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Cloud OTA download + install worker for the MQTT `ota_upgrade` system
 * command (Go baseline dxh.homekit.core/src/internal/ota/upgrade/upgrade.go).
 *
 * Flow (SDK-free):
 *   HTTP GET url -> package bytes -> (ZIP: extract <imageName> [+ manifest.txt]
 *   | raw image fallback) -> build/parse OtaManifest -> OtaInstaller::Stage ->
 *   OtaInstaller::Activate (trial release; the boot gate confirms health on
 *   the next start).  The process restart is the caller's responsibility.
 *
 * Package formats:
 *   - ZIP (deflate or stored) containing a file whose basename equals
 *     `imageName` (default dxh-matter-bridge) at any directory level; an
 *     optional manifest.txt (dxh-ota-v1 format) is honoured when present and
 *     its version must equal `version`.  ZIP64 / encrypted / multi-disk
 *     archives are rejected.
 *   - Anything that is not a ZIP local header is treated as a raw image;
 *     the manifest is synthesized from `version` + SHA-256 of the bytes.
 *
 * Trust: the default OtaTrustPolicy is hash-only (requireSignature=false)
 * because the command arrives over the authenticated MQTT channel; a pinned
 * Ed25519 key can be supplied through `trust`.
 *
 * zlib is required for deflated ZIP entries.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "duwi/HttpClient.h"
#include "platform/OtaInstaller.h"
#include "platform/OtaManifest.h"

namespace dxh::platform {

inline constexpr std::size_t kOtaCloudDefaultMaxPackageBytes = 256ull * 1024 * 1024;

/// Generous timeouts for an OTA download (connect 10 s, write 30 s, read
/// 60 s, total 180 s); the response body limit is replaced by maxPackageBytes
/// inside DownloadAndInstallOtaPackage().
duwi::HttpOptions OtaCloudDefaultHttpOptions();

inline OtaTrustPolicy OtaCloudHashOnlyTrustPolicy()
{
    OtaTrustPolicy policy;
    policy.requireSignature = false;
    return policy;
}

struct OtaCloudUpgradeOptions
{
    /// Installer root directory (same value as DXH_OTA_ROOT).
    std::string otaRoot;
    /// Package URL from the ota_upgrade system command.
    std::string url;
    /// Version from the ota_upgrade system command.
    std::string version;
    /// Image basename inside a ZIP package / installer imageName.
    std::string imageName = "dxh-matter-bridge";
    /// Hash-only by default; set requireSignature + pinned key for Ed25519.
    OtaTrustPolicy trust = OtaCloudHashOnlyTrustPolicy();
    std::size_t maxPackageBytes = kOtaCloudDefaultMaxPackageBytes;
    duwi::HttpOptions http      = OtaCloudDefaultHttpOptions();

    /// Progress callback: 0..100 milestones, -1 on failure.  Called on the
    /// worker thread.
    std::function<void(int)> onProgress;

    /// Test seam: empty means duwi::HttpClient with `http`.
    std::function<duwi::HttpResult(const duwi::HttpRequest &)> transport;
};

struct OtaCloudUpgradeResult
{
    bool ok          = false;
    bool activated   = false;
    std::string releaseId;
    int progress     = -1;
    std::string error;
};

OtaCloudUpgradeResult DownloadAndInstallOtaPackage(const OtaCloudUpgradeOptions & options);

} // namespace dxh::platform
