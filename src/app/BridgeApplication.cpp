/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "BridgeApplication.h"

#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/PlatformManager.h>

#include "BridgeConfigurationManager.h"
#include "HostBridge.h"
#include "bridge/BridgeEndpointManager.h"
#include "bridge/BridgeNodeName.h"
#include "bridge/MatterRuntime.h"

using namespace chip;

namespace dxh::app {

BridgeApplication & BridgeApplication::Instance()
{
    static BridgeApplication instance;
    return instance;
}

void BridgeApplication::Init()
{
    ChipLogProgress(AppServer, "DUWI Matter bridge initializing");

    bridge::BridgeEndpointManager::Instance().Initialize();

    // The v2 single-process bridge has exactly one device source: the host
    // runtime (DUWI cloud / LAN / MQTT).  Without a loadable HostConfig and
    // AppConfig there is nothing to expose, so fail fast (DESIGN.md 2.5).
    mHostBridge = HostBridge::CreateFromEnvironment();
    if (mHostBridge == nullptr)
    {
        mInitFailed = true;
        ChipLogError(AppServer, "HostConfig/AppConfig not loadable; the bridge cannot start");
        // StopEventLoopTask from a scheduled work item makes RunEventLoop()
        // return once the event loop starts; ChipLinuxAppMainLoop then runs
        // ApplicationShutdown() and main() exits with InitFailed().
        (void) DeviceLayer::PlatformMgr().ScheduleWork(
            [](intptr_t) { (void) DeviceLayer::PlatformMgr().StopEventLoopTask(); }, 0);
        return;
    }

    // Before commissioning, controllers cannot read the EP0 NodeLabel: their
    // accessory search list shows the commissionable node's DNS-SD "DN"
    // record instead.  Install the same "DUWI Bridge <short code>" name there
    // before the advertiser starts (the event loop that advertises only runs
    // after ApplicationInit returns).
    platform::InstallCommissionableDeviceName(bridge::BuildBridgeDisplayName(mHostBridge->ShortCode()));

    // Runs after Server::Init() (ApplicationInit does), so the BasicInformation
    // cluster is started and its persistence provider is installed: seed the
    // factory-default bridge name here.
    (void) bridge::SeedBridgeNodeLabel(mHostBridge->ShortCode());

    bridge::MatterRuntime::Instance().Initialize();
    if (mHostBridge->Start())
    {
        ChipLogProgress(AppServer,
                        "DUWI Matter bridge ready (HostRuntime path): the host worker applies the persisted "
                        "endpoint publications and the host snapshot on the Matter thread");
    }
    else
    {
        ChipLogError(AppServer, "HostRuntime path could not start; no device endpoints will be served");
    }
}

void BridgeApplication::Shutdown()
{
    ChipLogProgress(AppServer, "DUWI Matter bridge shutting down");

    if (mHostBridge == nullptr)
    {
        return;
    }

    // Stop order: HostBridge::Stop() stops the publication timer, joins the
    // host worker (HostRuntime::Stop) and clears the command sink;
    // MatterRuntime::Shutdown() removes the endpoints and clears its Matter
    // write handlers.
    mHostBridge->Stop();
    bridge::MatterRuntime::Instance().Shutdown();

    // Endpoint retirements recorded while MatterRuntime tears its endpoints
    // down are not device retirements: HostRuntime is already stopped, so
    // drop them instead of replaying them at the next start.
    (void) bridge::BridgeEndpointManager::Instance().TakePendingEndpointPublicationChanges();
    mHostBridge.reset();
    ChipLogProgress(AppServer, "DUWI Matter bridge stopped (HostRuntime path)");
}

} // namespace dxh::app

// ---------------------------------------------------------------------------
// Hooks required by examples/platform/linux:app-main.

void ApplicationInit()
{
    dxh::app::BridgeApplication::Instance().Init();
}

void ApplicationShutdown()
{
    dxh::app::BridgeApplication::Instance().Shutdown();
}
