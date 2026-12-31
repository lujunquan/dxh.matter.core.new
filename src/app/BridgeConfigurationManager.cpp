/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "BridgeConfigurationManager.h"

#include <lib/support/CodeUtils.h>
#include <platform/CHIPDeviceLayer.h>

#include <cstring>

namespace dxh::platform {

namespace {

// DNS-SD TXT "DN" payload limit (chip::Dnssd::kKeyDeviceNameMaxLength).
constexpr size_t kDeviceNameMaxLength = 32;

} // namespace

BridgeConfigurationManager & BridgeConfigurationManager::Instance()
{
    static BridgeConfigurationManager instance;
    return instance;
}

void InstallCommissionableDeviceName(std::string_view deviceName)
{
    BridgeConfigurationManager & manager = BridgeConfigurationManager::Instance();
    manager.SetDeviceName(deviceName);
    chip::DeviceLayer::SetConfigurationMgr(&manager);
}

void BridgeConfigurationManager::SetDeviceName(std::string_view deviceName)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mDeviceName.assign(deviceName.substr(0, kDeviceNameMaxLength));
}

bool BridgeConfigurationManager::IsCommissionableDeviceNameEnabled()
{
    std::lock_guard<std::mutex> lock(mMutex);
    return !mDeviceName.empty();
}

CHIP_ERROR BridgeConfigurationManager::GetCommissionableDeviceName(char * buf, size_t bufSize)
{
    std::lock_guard<std::mutex> lock(mMutex);
    VerifyOrReturnError(!mDeviceName.empty(), CHIP_ERROR_NOT_IMPLEMENTED);
    VerifyOrReturnError(bufSize > mDeviceName.size(), CHIP_ERROR_BUFFER_TOO_SMALL);
    std::memcpy(buf, mDeviceName.c_str(), mDeviceName.size() + 1);
    return CHIP_NO_ERROR;
}

} // namespace dxh::platform
