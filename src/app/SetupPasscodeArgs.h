/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SetupPasscodeArguments: feeds the device's persisted Matter setup passcode
 * to the SDK on the command line.
 *
 * Matter commissioning with a PIN requires the SPAKE2+ verifier the SDK
 * derives at start-up from the setup passcode.  On the Linux platform the
 * passcode comes from the command line (LinuxDeviceOptions payload), the
 * KVS, or the test fallback.  This class creates the passcode once, on the
 * first start: a random spec-valid PIN is drawn and stored in the StateStore
 * ("t_setup_pin" table, schema v4).  Every later start loads the stored value
 * and passes "--passcode <PIN>", so the pairing PIN never changes.  The same
 * payload drives the QR code / manual pairing code the local admin HTTP API
 * reports, so onboarding stays consistent with the verifier.
 *
 * Must be constructed in main() BEFORE ChipLinuxAppInit(): the SDK
 * initializes its CommissionableDataProvider from the parsed arguments.
 *
 * The original arguments are passed through unchanged when:
 *   - the operator already passed "--passcode" or "--spake2p-verifier-base64"
 *     on the command line (explicit provisioning wins), or
 *   - no usable AppConfig / duwiSqliteConfig database exists (the SDK's
 *     normal fallback rules apply: test passcode in test builds, start-up
 *     failure in production builds).
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dxh::app {

/// Loads the persisted setup passcode from the StateStore at `stateStorePath`,
/// creating and storing a random spec-valid one when none exists yet.  Creates
/// the database parent directory like HostRuntime::Initialize().  Returns
/// nullopt when the database cannot be opened or the PIN cannot be drawn or
/// stored; `*created` is set to true only when this call inserted the PIN.
std::optional<std::uint32_t> LoadOrCreateSetupPin(const std::string & stateStorePath, bool * created = nullptr);

class SetupPasscodeArguments
{
public:
    /// `appConfigPath` is the application configuration file
    /// (HostBridge::AppConfigPath()); its duwiSqliteConfig names the database.
    SetupPasscodeArguments(int argc, char * const argv[], const std::string & appConfigPath);

    SetupPasscodeArguments(const SetupPasscodeArguments &)             = delete;
    SetupPasscodeArguments & operator=(const SetupPasscodeArguments &) = delete;

    /// Null-terminated copy of the original argv, plus "--passcode <PIN>"
    /// when one was provisioned.
    int Argc() const { return static_cast<int>(mArgv.size()) - 1; }
    char * const * Argv() const { return mArgv.data(); }

    /// Passcode appended to argv; nullopt when the arguments are unchanged.
    std::optional<std::uint32_t> ProvisionedPin() const { return mPin; }

private:
    /// Owns the two appended strings; mArgv holds pointers into them.
    std::array<std::string, 2> mExtra;
    std::vector<char *> mArgv;
    std::optional<std::uint32_t> mPin;
};

} // namespace dxh::app
