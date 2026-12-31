/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "SetupPasscodeArgs.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>

#include "host/StateStore.h"
#include "platform/AppConfig.h"
#include "platform/Log.h"
#include "platform/SetupPasscode.h"

namespace dxh::app {

namespace {

/// True when `arg` is "--name" or "--name=...".  The SDK argument parser uses
/// the "--name value" form; the inline form still signals explicit operator
/// provisioning intent.
bool IsOption(const char * arg, const char * name)
{
    const size_t nameLength = std::strlen(name);
    if (std::strncmp(arg, name, nameLength) != 0)
    {
        return false;
    }
    return arg[nameLength] == '\0' || arg[nameLength] == '=';
}

bool HasExplicitProvisioning(int argc, char * const argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] == nullptr)
        {
            continue;
        }
        if (IsOption(argv[i], "--passcode") || IsOption(argv[i], "--spake2p-verifier-base64"))
        {
            return true;
        }
    }
    return false;
}

} // namespace

std::optional<std::uint32_t> LoadOrCreateSetupPin(const std::string & stateStorePath, bool * created)
{
    if (created != nullptr)
    {
        *created = false;
    }
    if (stateStorePath.empty())
    {
        return std::nullopt;
    }

    // The Go baseline / HostRuntime::Initialize() create the configured
    // SQLite directory before opening the database.
    {
        std::error_code ec;
        const std::filesystem::path parent = std::filesystem::path(stateStorePath).parent_path();
        if (!parent.empty() && !std::filesystem::is_directory(parent, ec))
        {
            ec.clear();
            std::filesystem::create_directories(parent, ec);
            if (ec || !std::filesystem::is_directory(parent))
            {
                platform::LogBootstrap("setup-pin: cannot create stateStore directory '%s'", parent.string().c_str());
                return std::nullopt;
            }
        }
    }

    host::StateStore store;
    host::StateStoreStatus status = store.Open(stateStorePath);
    if (!status.ok())
    {
        platform::LogBootstrap("setup-pin: cannot open stateStore %s (%s: %s)", stateStorePath.c_str(),
                     host::StateStoreErrorName(status.code), status.detail.c_str());
        return std::nullopt;
    }

    std::optional<std::uint32_t> pin;
    status = store.LoadSetupPin(pin);
    if (status.code == host::StateStoreErrorCode::kNotFound)
    {
        std::string error;
        const std::optional<std::uint32_t> generated = platform::GenerateSetupPasscode(&error);
        if (!generated.has_value())
        {
            (void) store.Close();
            platform::LogBootstrap("setup-pin: cannot generate a setup passcode: %s", error.c_str());
            return std::nullopt;
        }
        status = store.SaveSetupPin(*generated);
        if (!status.ok())
        {
            (void) store.Close();
            platform::LogBootstrap("setup-pin: cannot persist the setup passcode (%s: %s)",
                         host::StateStoreErrorName(status.code), status.detail.c_str());
            return std::nullopt;
        }
        pin = generated;
        if (created != nullptr)
        {
            *created = true;
        }
    }
    else if (!status.ok())
    {
        (void) store.Close();
        platform::LogBootstrap("setup-pin: cannot read the setup passcode (%s: %s)", host::StateStoreErrorName(status.code),
                     status.detail.c_str());
        return std::nullopt;
    }

    (void) store.Close();
    return pin;
}

SetupPasscodeArguments::SetupPasscodeArguments(int argc, char * const argv[], const std::string & appConfigPath)
{
    const int safeArgc = argc > 0 ? argc : 0;
    mArgv.reserve(static_cast<size_t>(safeArgc) + 3);
    for (int i = 0; i < safeArgc; ++i)
    {
        mArgv.push_back(argv[i]);
    }
    mArgv.push_back(nullptr);

    if (HasExplicitProvisioning(safeArgc, argv))
    {
        platform::LogBootstrap("setup-pin: --passcode/--spake2p-verifier-base64 given on the command line; "
                               "keeping the persisted SQLite t_setup_pin untouched");
        return;
    }

    platform::AppConfigError configError;
    const std::optional<platform::AppConfig> appConfig = platform::LoadAppConfigFile(appConfigPath, &configError);
    if (!appConfig.has_value() || !appConfig->duwiSqliteConfig.has_value())
    {
        // No usable app config: leave argv untouched so the SDK's own
        // fallback rules apply.
        return;
    }

    const std::string storePath = platform::ResolveSqliteDatabasePath(*appConfig->duwiSqliteConfig);
    bool created                = false;
    const std::optional<std::uint32_t> pin = LoadOrCreateSetupPin(storePath, &created);
    if (!pin.has_value())
    {
        return;
    }

    mPin         = pin;
    mExtra[0]    = "--passcode";
    mExtra[1]    = std::to_string(*pin);
    mArgv.back() = mExtra[0].data();
    mArgv.push_back(mExtra[1].data());
    mArgv.push_back(nullptr);

    platform::LogBootstrap("setup-pin: Matter setup passcode %s (stateStore=%s)",
                           created ? "created and persisted in SQLite" : "loaded from SQLite", storePath.c_str());
}

} // namespace dxh::app
