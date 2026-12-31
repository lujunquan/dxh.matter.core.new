/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include <AppMain.h>

#include "BridgeApplication.h"
#include "HostBridge.h"
#include "SetupPasscodeArgs.h"

int main(int argc, char * argv[])
{
    // The Matter setup passcode must be on argv before the SDK initializes
    // its CommissionableDataProvider inside ChipLinuxAppInit().
    dxh::app::SetupPasscodeArguments args(argc, argv, dxh::app::HostBridge::AppConfigPath());

    if (ChipLinuxAppInit(args.Argc(), args.Argv()) != 0)
    {
        return -1;
    }

    ChipLinuxAppMainLoop();
    return dxh::app::BridgeApplication::Instance().InitFailed() ? 1 : 0;
}
