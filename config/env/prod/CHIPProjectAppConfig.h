/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Production build configuration. Selected with:
 *   DXH_ENV=prod ./scripts/build.sh
 *
 * The vendor/product IDs below must match the Device Attestation Certificate
 * (DAC) provisioned on the device. Do not ship until they are filled in.
 *
 * NOTE: a production build also needs production attestation credentials
 * (PAI/DAC). The Linux example app currently links the development DAC
 * provider, which only defines certs for the CSA test VID/PID
 * (0xFFF1/0x8000 and 0xFFF1/0x8001). After filling in real IDs the link step
 * will fail until a factory-data/DAC provider is wired in.
 */

#pragma once

#include "../../CHIPProjectAppConfigCommon.h"

#ifndef CHIP_PROJECT_APP_CONFIG_COMMON_INCLUDED
#error "CHIPProjectAppConfigCommon.h was not included"
#endif

#define DXH_ENV_IS_TEST 0
#define DXH_ENV_NAME "prod"

// TODO(DUWI): replace with the IDs assigned to DUWI for this product.
#define CHIP_DEVICE_CONFIG_DEVICE_VENDOR_ID 0x0000
#define CHIP_DEVICE_CONFIG_DEVICE_VENDOR_NAME "DUWI"
#define CHIP_DEVICE_CONFIG_DEVICE_PRODUCT_ID 0x0000
#define CHIP_DEVICE_CONFIG_DEVICE_PRODUCT_NAME "DUWI Matter Bridge"

// Production must not fall back to the test setup passcode/discriminator.
// Provision onboarding credentials through factory data/KVS or command line.
#define CHIP_DEVICE_CONFIG_ENABLE_TEST_SETUP_PARAMS 0

// Pull in the standalone defaults (test setup parameters, etc.).
#include <CHIPProjectConfig.h>

// Guard rails: fail the build loudly if a test-only value slips into prod.
#if CHIP_DEVICE_CONFIG_ENABLE_TEST_SETUP_PARAMS
#error "production build must not enable test setup parameters"
#endif
#if CHIP_DEVICE_CONFIG_DEVICE_VENDOR_ID == 0xFFF1 || CHIP_DEVICE_CONFIG_DEVICE_VENDOR_ID == 0x0000
#error "production build needs a real DUWI vendor id"
#endif
#if CHIP_DEVICE_CONFIG_DEVICE_PRODUCT_ID == 0x8001 || CHIP_DEVICE_CONFIG_DEVICE_PRODUCT_ID == 0x0000
#error "production build needs a real DUWI product id"
#endif