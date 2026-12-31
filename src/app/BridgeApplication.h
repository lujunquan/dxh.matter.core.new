/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Composition root: owns the application lifecycle and wires the HostBridge
 * (HostRuntime + MatterRuntime) into the SDK's ApplicationInit /
 * ApplicationShutdown hooks.
 */

#pragma once

#include <memory>

namespace dxh::app {

class HostBridge;

class BridgeApplication
{
public:
    static BridgeApplication & Instance();

    /// Called from ApplicationInit() after the Matter stack is initialized.
    void Init();

    /// Called from ApplicationShutdown() before core Matter objects are torn
    /// down.
    void Shutdown();

    /// True when Init() could not start the bridge because HostConfig or
    /// AppConfig was missing/unreadable; main() uses it as the exit status.
    bool InitFailed() const { return mInitFailed; }

private:
    BridgeApplication() = default;

    std::shared_ptr<HostBridge> mHostBridge;
    bool mInitFailed = false;
};

} // namespace dxh::app
