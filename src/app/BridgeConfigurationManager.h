/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Runtime ConfigurationManager override for the commissionable-node device
 * name (DNS-SD TXT "DN").
 *
 * Before commissioning, controllers cannot read the bridge's EP0
 * BasicInformation NodeLabel: their "add accessory" search list shows the
 * commissionable advertisement's DN record instead, or a generic placeholder
 * (e.g. "Matter Accessory") when DN is absent.  The SDK's Linux
 * ConfigurationManager only serves the compile-time
 * CHIP_DEVICE_CONFIG_DEVICE_NAME (and disables DN by default), so this
 * subclass delegates everything to the Linux implementation and replaces just
 * those two methods with the runtime "DUWI Bridge <short code>" name.
 */

#pragma once

#include <platform/Linux/ConfigurationManagerImpl.h>

#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>

namespace dxh::platform {

class BridgeConfigurationManager : public chip::DeviceLayer::ConfigurationManagerImpl
{
public:
    static BridgeConfigurationManager & Instance();

    // ConfigurationManager overrides: the commissionable device name is the
    // bridge display name set by InstallCommissionableDeviceName().
    bool IsCommissionableDeviceNameEnabled() override;
    CHIP_ERROR GetCommissionableDeviceName(char * buf, size_t bufSize) override;

private:
    BridgeConfigurationManager() = default;

    void SetDeviceName(std::string_view deviceName);

    std::mutex mMutex;
    std::string mDeviceName;

    friend void InstallCommissionableDeviceName(std::string_view deviceName);
};

/// Installs BridgeConfigurationManager as the process-wide ConfigurationManager
/// (chip::DeviceLayer::SetConfigurationMgr) with the given commissionable
/// device name.  Call once on the Matter thread before the DNS-SD advertiser
/// starts (ApplicationInit runs before the consumer event loop that
/// advertises).  An empty name leaves DN disabled.
void InstallCommissionableDeviceName(std::string_view deviceName);

} // namespace dxh::platform
