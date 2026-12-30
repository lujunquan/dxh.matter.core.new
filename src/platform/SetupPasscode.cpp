/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "platform/SetupPasscode.h"

#include <cstddef>

#include "platform/SecureRandom.h"

namespace dxh::platform {

namespace {

bool HasRepeatedDigits(std::uint32_t value)
{
    // 00000000 .. 99999999 are 8 decimal digits that are all equal.
    const std::uint32_t last = value % 10;
    std::uint32_t remaining  = value;
    for (int digit = 0; digit < 8; ++digit)
    {
        if (remaining % 10 != last)
        {
            return false;
        }
        remaining /= 10;
    }
    return remaining == 0;
}

} // namespace

bool IsValidSetupPasscode(std::uint32_t passcode)
{
    if (passcode < kSetupPasscodeMinValue || passcode > kSetupPasscodeMaxValue)
    {
        return false;
    }
    if (passcode == 12345678 || passcode == 87654321)
    {
        return false;
    }
    return !HasRepeatedDigits(passcode);
}

std::optional<std::uint32_t> GenerateSetupPasscode(std::string * error)
{
    // The forbidden values are ~12 in 1e8, so the retry loop practically
    // always ends on the first draw.  The bound only guards the loop.
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        std::uint8_t bytes[4] = { 0, 0, 0, 0 };
        if (!FillRandomBytes(bytes, sizeof(bytes), error))
        {
            return std::nullopt;
        }
        const std::uint32_t raw = (static_cast<std::uint32_t>(bytes[0]) << 24) |
            (static_cast<std::uint32_t>(bytes[1]) << 16) | (static_cast<std::uint32_t>(bytes[2]) << 8) |
            static_cast<std::uint32_t>(bytes[3]);
        const std::uint32_t passcode = kSetupPasscodeMinValue + (raw % kSetupPasscodeMaxValue);
        if (IsValidSetupPasscode(passcode))
        {
            return passcode;
        }
    }
    if (error != nullptr)
    {
        *error = "could not draw a valid setup passcode from the CSPRNG";
    }
    return std::nullopt;
}

} // namespace dxh::platform
