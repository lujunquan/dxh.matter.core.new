/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "platform/HostPower.h"

#include <cerrno>
#include <cstring>
#include <mutex>
#include <utility>

#if defined(__linux__)
#include <sys/reboot.h>
#include <unistd.h>
#endif

namespace dxh::platform {

namespace {

std::mutex gHookMutex;
SystemRebootHook gHook;

} // namespace

void SetSystemRebootHookForTest(SystemRebootHook hook)
{
    std::lock_guard<std::mutex> lock(gHookMutex);
    gHook = std::move(hook);
}

HostPowerStatus RequestSystemReboot()
{
    {
        std::lock_guard<std::mutex> lock(gHookMutex);
        if (gHook)
        {
            return gHook();
        }
    }

#if defined(__linux__)
    ::sync();
    if (::reboot(RB_AUTOBOOT) != 0)
    {
        HostPowerStatus status;
        status.ok     = false;
        status.detail = std::string("reboot(RB_AUTOBOOT) failed: ") + std::strerror(errno);
        return status;
    }
    HostPowerStatus status;
    status.ok = true;
    return status;
#else
    HostPowerStatus status;
    status.ok     = false;
    status.detail = "system reboot is only implemented on Linux";
    return status;
#endif
}

} // namespace dxh::platform
