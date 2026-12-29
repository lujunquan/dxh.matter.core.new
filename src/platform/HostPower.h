/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host power actions invoked from cloud system commands (terminal_reboot).
 * The baseline (dxh.homekit.core) publishes hardwareEventBus.OSEvent
 * "reboot"; here the platform helper performs the OS call directly on Linux
 * and reports a failure elsewhere (macOS development hosts).
 *
 * SDK-free: no connectedhomeip header may be included here.
 */

#pragma once

#include <functional>
#include <string>

namespace dxh::platform {

struct HostPowerStatus
{
    bool ok = false;
    std::string detail; ///< diagnostic text; never contains credentials
};

/// Requests an immediate OS reboot.  Linux: sync() + reboot(RB_AUTOBOOT)
/// (requires CAP_SYS_BOOT/root).  Other platforms return ok=false with a
/// descriptive detail.  The process does not return after a successful
/// reboot call.
HostPowerStatus RequestSystemReboot();

/// Test seam: replaces the OS call in RequestSystemReboot().  Empty restores
/// the real implementation.
using SystemRebootHook = std::function<HostPowerStatus()>;
void SetSystemRebootHookForTest(SystemRebootHook hook);

} // namespace dxh::platform
