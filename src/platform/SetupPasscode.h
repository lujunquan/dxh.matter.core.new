/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Matter setup passcode rules and generation.  SDK-free (restates the
 * SetupPayload rules from the Matter specification) so the bootstrap in
 * src/app/SetupPasscodeArgs.cpp can run before the Matter SDK is started.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace dxh::platform {

/// Valid setup passcode range (Matter spec 5.1.4.2; SDK SetupPayload.h).
inline constexpr std::uint32_t kSetupPasscodeMinValue = 1;
inline constexpr std::uint32_t kSetupPasscodeMaxValue = 99999998;

/// True when `passcode` is within range and not one of the values the spec
/// forbids (repeated digits 00000000..99999999, 12345678, 87654321).
bool IsValidSetupPasscode(std::uint32_t passcode);

/// Draws a spec-valid setup passcode from the OS CSPRNG (FillRandomBytes()).
/// Returns nullopt and fills *error on CSPRNG failure.
std::optional<std::uint32_t> GenerateSetupPasscode(std::string * error = nullptr);

} // namespace dxh::platform
