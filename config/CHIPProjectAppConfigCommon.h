/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#pragma once

// Lets the environment headers verify that this file was actually included
// (and keeps clangd from flagging the include as unused).
#define CHIP_PROJECT_APP_CONFIG_COMMON_INCLUDED 1

// Compile-time parameters shared by every environment. Anything that differs
// between test and production belongs in config/env/<env>/CHIPProjectAppConfig.h.

// Number of dynamic bridged endpoints that can exist at the same time.
// Keep in sync with DYNAMIC_ENDPOINT_COUNT in zap/BUILD.gn.
// 255 is the maximum for the current uint8_t kMaxDevices in
// BridgeEndpointManager; widen that type (and its slot loops) to go higher.
#define CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT 255