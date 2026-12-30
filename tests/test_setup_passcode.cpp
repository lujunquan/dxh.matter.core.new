/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the Matter setup passcode bootstrap:
 *   - platform::IsValidSetupPasscode / GenerateSetupPasscode rules
 *   - platform::ResolveSqliteDatabasePath edge cases
 *   - app::LoadOrCreateSetupPin: created once in SQLite, then reused
 *   - app::SetupPasscodeArguments: argv provisioning and pass-through rules
 *
 * Every key, URL and ciphertext below is synthetic test data.
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "app/SetupPasscodeArgs.h"
#include "duwi/Crypto.h"
#include "host/StateStore.h"
#include "platform/AppConfig.h"
#include "platform/SetupPasscode.h"

namespace {

int gChecks   = 0;
int gFailures = 0;

void Check(bool condition, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!condition)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

void CheckStatus(const dxh::host::StateStoreStatus & status, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!status.ok())
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s (code=%s, sqlite=%d, detail=%s)\n", file, line, expression,
                     dxh::host::StateStoreErrorName(status.code), status.sqliteCode, status.detail.c_str());
    }
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)
#define CHECK_OK(expr) CheckStatus((expr), #expr, __FILE__, __LINE__)

using dxh::platform::DuwiSqliteConfig;

constexpr char kTestCryptoKey[] = "DUWI2020DUWI2020";

std::string Base64Encode(std::string_view input)
{
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto * bytes            = reinterpret_cast<const unsigned char *>(input.data());
    std::string output;
    output.reserve((input.size() + 2) / 3 * 4);
    std::size_t index = 0;
    while (index + 3 <= input.size())
    {
        const std::uint32_t block = (static_cast<std::uint32_t>(bytes[index]) << 16) |
            (static_cast<std::uint32_t>(bytes[index + 1]) << 8) | static_cast<std::uint32_t>(bytes[index + 2]);
        output.push_back(kAlphabet[(block >> 18) & 0x3F]);
        output.push_back(kAlphabet[(block >> 12) & 0x3F]);
        output.push_back(kAlphabet[(block >> 6) & 0x3F]);
        output.push_back(kAlphabet[block & 0x3F]);
        index += 3;
    }
    if (index < input.size())
    {
        const bool hasSecond = index + 1 < input.size();
        std::uint32_t block  = static_cast<std::uint32_t>(bytes[index]) << 16;
        if (hasSecond)
        {
            block |= static_cast<std::uint32_t>(bytes[index + 1]) << 8;
        }
        output.push_back(kAlphabet[(block >> 18) & 0x3F]);
        output.push_back(kAlphabet[(block >> 12) & 0x3F]);
        output.push_back(hasSecond ? kAlphabet[(block >> 6) & 0x3F] : '=');
        output.push_back('=');
    }
    return output;
}

// Encrypts a synthetic plaintext with the Go ResolveConfig key/IV convention
// and returns standard base64. Used only to build fake fixture values.
std::string EncryptSecret(std::string_view plaintext)
{
    const dxh::duwi::Bytes key(kTestCryptoKey, kTestCryptoKey + sizeof(kTestCryptoKey) - 1);
    const dxh::duwi::Bytes plain(plaintext.begin(), plaintext.end());
    dxh::duwi::Bytes cipher;
    std::string error;
    const bool ok = dxh::duwi::AesCbcPkcs7Encrypt(plain, key, key, cipher, &error);
    CHECK(ok);
    if (!ok)
    {
        return std::string();
    }
    return Base64Encode(std::string_view(reinterpret_cast<const char *>(cipher.data()), cipher.size()));
}

struct TempDir
{
    std::string path;

    TempDir()
    {
        std::string pattern = "/tmp/dxh-setup-passcode-XXXXXX";
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        if (mkdtemp(buffer.data()) == nullptr)
        {
            std::perror("mkdtemp");
            std::abort();
        }
        path.assign(buffer.data());
    }

    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir &)             = delete;
    TempDir & operator=(const TempDir &) = delete;
};

void WriteTextFile(const std::string & path, const std::string & content)
{
    std::ofstream out(path, std::ios::binary);
    out << content;
    CHECK(out.good());
}

/// Minimal valid application config (the three required sections) whose
/// duwiSqliteConfig points into `sqliteDir`.
std::string MinimalConfigYaml(const std::string & sqliteDir)
{
    std::string yaml;
    yaml += "duwiApiConfig:\n";
    yaml += "  appKey: " + EncryptSecret("fake-api-app-key") + "\n";
    yaml += "  secretKey: " + EncryptSecret("fake-api-secret-key") + "\n";
    yaml += "  appVersion: 1.0.0\n";
    yaml += "  clientVersion: 1.0.0\n";
    yaml += "  clientModel: fake-model\n";
    yaml += "  apiUrl: https://api.fake.invalid/v1\n";
    yaml += "  healthCheckUrl: https://health.fake.invalid/ping\n";
    yaml += "duwiRpsconfig:\n";
    yaml += "  appKey: " + EncryptSecret("fake-rps-app-key") + "\n";
    yaml += "  secretKey: " + EncryptSecret("fake-rps-secret-key") + "\n";
    yaml += "  rpsScheme: https\n";
    yaml += "  rpsHost: rps.fake.invalid\n";
    yaml += "logHttpClientConfig:\n";
    yaml += "  serverIp: 192.0.2.10\n";
    yaml += "  port: 18082\n";
    yaml += "  secretKey: " + EncryptSecret("fake-log-key") + "\n";
    yaml += "duwiSqliteConfig:\n";
    yaml += "  schema: test.db\n";
    yaml += "  path: " + sqliteDir + "\n";
    yaml += "  maxIdleConns: 1\n";
    yaml += "  connMaxLifetime: 30\n";
    yaml += "  maxOpenConns: 1\n";
    return yaml;
}

std::vector<char *> MutableArgv(std::vector<std::string> & storage)
{
    std::vector<char *> argv;
    argv.reserve(storage.size());
    for (std::string & arg : storage)
    {
        argv.push_back(arg.data());
    }
    return argv;
}

void TestPasscodeRules()
{
    // Range boundaries and ordinary values.
    CHECK(dxh::platform::IsValidSetupPasscode(1));
    CHECK(dxh::platform::IsValidSetupPasscode(99999998));
    CHECK(dxh::platform::IsValidSetupPasscode(20202021));
    CHECK(dxh::platform::IsValidSetupPasscode(42042042));

    // Out of range.
    CHECK(!dxh::platform::IsValidSetupPasscode(0));
    CHECK(!dxh::platform::IsValidSetupPasscode(99999999));
    CHECK(!dxh::platform::IsValidSetupPasscode(100000000));

    // Spec-forbidden values.
    const std::uint32_t forbidden[] = {
        11111111, 22222222, 33333333, 44444444, 55555555, 66666666, 77777777, 88888888, 12345678, 87654321,
    };
    for (const std::uint32_t value : forbidden)
    {
        CHECK(!dxh::platform::IsValidSetupPasscode(value));
    }
}

void TestGenerateSetupPasscode()
{
    std::set<std::uint32_t> seen;
    for (int i = 0; i < 100; ++i)
    {
        std::string error;
        const std::optional<std::uint32_t> pin = dxh::platform::GenerateSetupPasscode(&error);
        CHECK(pin.has_value());
        if (pin.has_value())
        {
            CHECK(dxh::platform::IsValidSetupPasscode(*pin));
            seen.insert(*pin);
        }
        else
        {
            CHECK(!error.empty());
        }
    }
    // 100 draws from ~1e8 valid values: collisions are practically impossible.
    CHECK(seen.size() >= 99);
}

void TestResolveSqliteDatabasePath()
{
    DuwiSqliteConfig config;
    config.path   = "db/";
    config.schema = "duwi.db";
    CHECK(dxh::platform::ResolveSqliteDatabasePath(config) == "db/duwi.db");

    config.path = "db";
    CHECK(dxh::platform::ResolveSqliteDatabasePath(config) == "db/duwi.db");

    config.path = "db///";
    CHECK(dxh::platform::ResolveSqliteDatabasePath(config) == "db/duwi.db");

    // Legacy behavior: one field empty -> the other is used verbatim.
    config.path   = "";
    config.schema = "db/duwi.db";
    CHECK(dxh::platform::ResolveSqliteDatabasePath(config) == "db/duwi.db");

    config.path   = "/tmp/state.db";
    config.schema = "";
    CHECK(dxh::platform::ResolveSqliteDatabasePath(config) == "/tmp/state.db");

    config.path   = "";
    config.schema = "";
    CHECK(dxh::platform::ResolveSqliteDatabasePath(config).empty());
}

void TestLoadOrCreateSetupPin()
{
    TempDir dir;
    // The parent directories do not exist yet; the bootstrap creates them.
    const std::string dbPath = dir.path + "/nested/dir/state.db";

    bool created = false;
    const std::optional<std::uint32_t> first = dxh::app::LoadOrCreateSetupPin(dbPath, &created);
    CHECK(first.has_value());
    CHECK(created);
    if (first.has_value())
    {
        CHECK(dxh::platform::IsValidSetupPasscode(*first));
    }

    // Second boot: same PIN, not re-created.
    bool createdAgain = true;
    const std::optional<std::uint32_t> second = dxh::app::LoadOrCreateSetupPin(dbPath, &createdAgain);
    CHECK(second == first);
    CHECK(!createdAgain);

    // The value really lives in the SQLite file.
    dxh::host::StateStore store;
    CHECK_OK(store.Open(dbPath));
    std::optional<std::uint32_t> stored;
    CHECK_OK(store.LoadSetupPin(stored));
    CHECK(stored == first);
    CHECK_OK(store.Close());

    // Empty path: nothing is created and nullopt is returned.
    bool untouched = true;
    CHECK(!dxh::app::LoadOrCreateSetupPin("", &untouched).has_value());
    CHECK(!untouched);
}

void TestArgumentsProvisioning()
{
    TempDir dir;
    const std::string configPath = dir.path + "/appconfig.yaml";
    const std::string sqliteDir  = dir.path + "/nested/db";
    WriteTextFile(configPath, MinimalConfigYaml(sqliteDir));

    std::vector<std::string> storage = { "dxh-matter-bridge", "--verbose" };
    std::vector<char *> argv         = MutableArgv(storage);
    const int originalArgc           = static_cast<int>(storage.size());

    dxh::app::SetupPasscodeArguments first(originalArgc, argv.data(), configPath);
    CHECK(first.ProvisionedPin().has_value());
    CHECK(first.Argc() == originalArgc + 2);
    CHECK(first.Argv()[static_cast<std::size_t>(first.Argc())] == nullptr);
    // Original arguments are preserved in place.
    CHECK(std::strcmp(first.Argv()[0], "dxh-matter-bridge") == 0);
    CHECK(std::strcmp(first.Argv()[1], "--verbose") == 0);
    if (first.ProvisionedPin().has_value())
    {
        CHECK(dxh::platform::IsValidSetupPasscode(*first.ProvisionedPin()));
        CHECK(std::strcmp(first.Argv()[2], "--passcode") == 0);
        const std::string pinText = std::to_string(*first.ProvisionedPin());
        CHECK(std::strcmp(first.Argv()[3], pinText.c_str()) == 0);
    }

    // Second start reuses the persisted PIN.
    dxh::app::SetupPasscodeArguments second(originalArgc, argv.data(), configPath);
    CHECK(second.ProvisionedPin().has_value());
    CHECK(second.ProvisionedPin() == first.ProvisionedPin());

    // The persisted row really is the PIN passed on the command line.
    dxh::host::StateStore store;
    CHECK_OK(store.Open(sqliteDir + "/test.db"));
    std::optional<std::uint32_t> stored;
    CHECK_OK(store.LoadSetupPin(stored));
    CHECK(stored == first.ProvisionedPin());
    CHECK_OK(store.Close());

    // Explicit --passcode wins; nothing is appended or overwritten.
    {
        std::vector<std::string> explicitArgs = { "dxh-matter-bridge", "--passcode", "20202021" };
        std::vector<char *> explicitArgv      = MutableArgv(explicitArgs);
        dxh::app::SetupPasscodeArguments args(3, explicitArgv.data(), configPath);
        CHECK(!args.ProvisionedPin().has_value());
        CHECK(args.Argc() == 3);
        CHECK(std::strcmp(args.Argv()[1], "--passcode") == 0);
        CHECK(std::strcmp(args.Argv()[2], "20202021") == 0);
        CHECK(args.Argv()[3] == nullptr);
    }

    // The inline form and a SPAKE2+ verifier also count as explicit provisioning.
    {
        std::vector<std::string> inlineArgs = { "dxh-matter-bridge", "--passcode=20202021" };
        std::vector<char *> inlineArgv      = MutableArgv(inlineArgs);
        dxh::app::SetupPasscodeArguments args(2, inlineArgv.data(), configPath);
        CHECK(!args.ProvisionedPin().has_value());
        CHECK(args.Argc() == 2);
    }
    {
        std::vector<std::string> verifierArgs = { "dxh-matter-bridge", "--spake2p-verifier-base64", "AAAA" };
        std::vector<char *> verifierArgv      = MutableArgv(verifierArgs);
        dxh::app::SetupPasscodeArguments args(3, verifierArgv.data(), configPath);
        CHECK(!args.ProvisionedPin().has_value());
        CHECK(args.Argc() == 3);
    }

    // Missing app config: arguments are passed through unchanged.
    {
        std::vector<std::string> plainArgs = { "dxh-matter-bridge" };
        std::vector<char *> plainArgv      = MutableArgv(plainArgs);
        dxh::app::SetupPasscodeArguments args(1, plainArgv.data(), dir.path + "/missing.yaml");
        CHECK(!args.ProvisionedPin().has_value());
        CHECK(args.Argc() == 1);
        CHECK(args.Argv()[1] == nullptr);
    }

    // Config without a duwiSqliteConfig section: arguments are unchanged.
    {
        TempDir noSqliteDir;
        const std::string noSqliteConfig = noSqliteDir.path + "/appconfig.yaml";
        std::string yaml                 = MinimalConfigYaml(noSqliteDir.path);
        const std::size_t sectionPos     = yaml.find("duwiSqliteConfig:");
        CHECK(sectionPos != std::string::npos);
        if (sectionPos != std::string::npos)
        {
            yaml.resize(sectionPos);
        }
        WriteTextFile(noSqliteConfig, yaml);

        std::vector<std::string> plainArgs = { "dxh-matter-bridge" };
        std::vector<char *> plainArgv      = MutableArgv(plainArgs);
        dxh::app::SetupPasscodeArguments args(1, plainArgv.data(), noSqliteConfig);
        CHECK(!args.ProvisionedPin().has_value());
        CHECK(args.Argc() == 1);
    }
}

} // namespace

int main()
{
    TestPasscodeRules();
    TestGenerateSetupPasscode();
    TestResolveSqliteDatabasePath();
    TestLoadOrCreateSetupPin();
    TestArgumentsProvisioning();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
