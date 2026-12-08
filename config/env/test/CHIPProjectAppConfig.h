/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Test/development build configuration. Selected with:
 *   DXH_ENV=test ./scripts/build.sh    (default)
 */

#pragma once

#include "../../CHIPProjectAppConfigCommon.h"

#ifndef CHIP_PROJECT_APP_CONFIG_COMMON_INCLUDED
#error "CHIPProjectAppConfigCommon.h was not included"
#endif

#define DXH_ENV_IS_TEST 1
#define DXH_ENV_NAME "test"

// Current values are the CSA test vendor/product IDs. They are fine for
// development and certification dry-runs only. Production uses
// config/env/prod/CHIPProjectAppConfig.h.
#define CHIP_DEVICE_CONFIG_DEVICE_VENDOR_ID 0xFFF1
#define CHIP_DEVICE_CONFIG_DEVICE_VENDOR_NAME "DUWI"
#define CHIP_DEVICE_CONFIG_DEVICE_PRODUCT_ID 0x8001
#define CHIP_DEVICE_CONFIG_DEVICE_PRODUCT_NAME "DUWI Matter Bridge (Test)"

// Allow the test setup passcode/discriminator fallback. This is a test-only
// convenience and MUST stay disabled in production.
#define CHIP_DEVICE_CONFIG_ENABLE_TEST_SETUP_PARAMS 1

// Pull in the standalone defaults (test setup parameters, etc.).
#include <CHIPProjectConfig.h>
