/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the C++ application config loader. Every key, URL,
 * host and ciphertext below is synthetic test data, not a production value.
 *
 * Manual build (repository root; OpenSSL libcrypto is required):
 *   mkdir -p out/tests
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_app_config.cpp src/platform/AppConfig.cpp \
 *       src/platform/HostConfig.cpp src/duwi/Crypto.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib -lcrypto \
 *       -o out/tests/dxh-app-config-tests
 *   out/tests/dxh-app-config-tests
 *
 * If OpenSSL is on the default include/library path (typical Linux), omit
 * the -I/-L flags. AppConfig.cpp reuses dxh::platform::Base64Decode from
 * src/platform/HostConfig.cpp and duwi::AesCbcPkcs7{Encrypt,Decrypt} from
 * src/duwi/Crypto.cpp (which is why libcrypto is needed); no other source
 * file is required. This suite is wired into tests/run_host_tests.sh.
 */

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "duwi/CloudApi.h"
#include "duwi/Crypto.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"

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

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)

using dxh::platform::AppConfig;
using dxh::platform::AppConfigError;
using dxh::platform::AppConfigLoadError;
using dxh::platform::DuwiApiConfig;
using dxh::platform::HostConfig;
using dxh::platform::HostEnvironment;

constexpr char kFakeApiAppKey[]      = "fake-api-app-key-v1";
constexpr char kFakeApiSecretKey[]   = "fake-api-secret-key-v1";
constexpr char kFakeRpsAppKey[]      = "fake-rps-app-key-v1";
constexpr char kFakeRpsSecretKey[]   = "fake-rps-secret-key-v1";
constexpr char kFakeLogSecretKey[]   = "fake-log-upload-key-v1";
constexpr char kTestCryptoKey[]      = "DUWI2020DUWI2020";
constexpr char kFakeApiUrl[]         = "https://api.fake.invalid/v1";
constexpr char kFakeHealthCheckUrl[] = "https://health.fake.invalid/ping#fragment";
constexpr char kFakeAppVersion[]     = "9.9.9-fake # not-a-comment";
constexpr char kFakeClientVersion[]  = "8.8.8-fake";
constexpr char kFakeClientModel[]    = "fake-client-model";
constexpr char kFakeClientId[]       = "00000000-0000-4000-8000-000000000000";
constexpr char kFakeRpsScheme[]      = "https";
constexpr char kFakeRpsHost[]        = "rps.fake.invalid";
constexpr char kFakeSqliteSchema[]   = "fake_schema";
constexpr char kFakeSqlitePath[]     = "/tmp/dxh-app-config-fake.db";
constexpr char kFakeMqttHost[]       = "mqtt.fake.invalid";
constexpr char kFakeLogServerIp[]    = "192.0.2.10";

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

std::string SystemSection()
{
    std::string yaml;
    yaml += "systemConfig: # synthetic section\n";
    yaml += "  # log levels 1..5\n";
    yaml += "  logReportLevels: [ 1,2,3,4,5 ]  # inline comment\n";
    yaml += "  httpServiceListenPort: 18080\n";
    return yaml;
}

std::string ApiSection()
{
    std::string yaml;
    yaml += "duwiApiConfig:\n";
    yaml += "  appKey: ";
    yaml += EncryptSecret(kFakeApiAppKey);
    yaml += "\n";
    yaml += "  secretKey: ";
    yaml += EncryptSecret(kFakeApiSecretKey);
    yaml += "\n";
    yaml += "  appVersion: \"9.9.9-fake # not-a-comment\"\n";
    yaml += "  clientVersion: '8.8.8-fake'\n";
    yaml += "  clientModel: fake-client-model\n";
    yaml += "  clientId : 00000000-0000-4000-8000-000000000000\n";
    yaml += "  apiUrl: https://api.fake.invalid/v1\n";
    yaml += "  healthCheckUrl: https://health.fake.invalid/ping#fragment\n";
    return yaml;
}

std::string RpsSection()
{
    std::string yaml;
    yaml += "duwiRpsconfig:\n";
    yaml += "  appKey: ";
    yaml += EncryptSecret(kFakeRpsAppKey);
    yaml += "\n";
    yaml += "  secretKey: ";
    yaml += EncryptSecret(kFakeRpsSecretKey);
    yaml += "\n";
    yaml += "  rpsScheme: https\n";
    yaml += "  rpsHost: rps.fake.invalid\n";
    return yaml;
}

std::string SqliteSection()
{
    std::string yaml;
    yaml += "duwiSqliteConfig:\n";
    yaml += "  schema: fake_schema\n";
    yaml += "  path: /tmp/dxh-app-config-fake.db\n";
    yaml += "  maxIdleConns: 3\n";
    yaml += "  connMaxLifetime: 30\n";
    yaml += "  maxOpenConns: 7\n";
    return yaml;
}

std::string MqttSection()
{
    std::string yaml;
    yaml += "duwiMqttBrokerConfig:\n";
    yaml += "  host: mqtt.fake.invalid\n";
    yaml += "  port: 18883\n";
    return yaml;
}

std::string LogSection()
{
    std::string yaml;
    yaml += "logHttpClientConfig:\n";
    yaml += "  serverIp: 192.0.2.10\n";
    yaml += "  port: 18082\n";
    yaml += "  secretKey: ";
    yaml += EncryptSecret(kFakeLogSecretKey);
    yaml += "\n";
    return yaml;
}

std::string RequiredSectionsYaml()
{
    std::string yaml;
    yaml += ApiSection();
    yaml += "\n";
    yaml += RpsSection();
    yaml += "\n";
    yaml += LogSection();
    return yaml;
}

std::string FullYaml()
{
    std::string yaml;
    yaml += "# synthetic application config for unit tests\n";
    yaml += "\n";
    yaml += "---\n";
    yaml += SystemSection();
    yaml += "\n";
    yaml += ApiSection();
    yaml += "\n";
    yaml += RpsSection();
    yaml += "\n";
    yaml += SqliteSection();
    yaml += "\n";
    yaml += MqttSection();
    yaml += "\n";
    yaml += "# not part of gConfig (the reference files still contain it): must be ignored\n";
    yaml += "duwiUDPConfig:\n";
    yaml += "  ip: 192.0.2.20\n";
    yaml += "  port: 18090\n";
    yaml += "\n";
    yaml += LogSection();
    return yaml;
}

bool ReplaceOnce(std::string & text, std::string_view from, std::string_view to)
{
    const std::size_t position = text.find(from);
    if (position == std::string::npos)
    {
        return false;
    }
    text.replace(position, from.size(), to.data(), to.size());
    return true;
}

bool MentionsAnyFakeSecret(const std::string & text)
{
    return text.find(kFakeApiAppKey) != std::string::npos || text.find(kFakeApiSecretKey) != std::string::npos ||
        text.find(kFakeRpsAppKey) != std::string::npos || text.find(kFakeRpsSecretKey) != std::string::npos ||
        text.find(kFakeLogSecretKey) != std::string::npos;
}

const char * ErrorCodeName(AppConfigLoadError code)
{
    switch (code)
    {
    case AppConfigLoadError::kNone:
        return "kNone";
    case AppConfigLoadError::kCannotRead:
        return "kCannotRead";
    case AppConfigLoadError::kSyntax:
        return "kSyntax";
    case AppConfigLoadError::kMissingSection:
        return "kMissingSection";
    case AppConfigLoadError::kMissingField:
        return "kMissingField";
    case AppConfigLoadError::kTypeMismatch:
        return "kTypeMismatch";
    case AppConfigLoadError::kInvalidBase64:
        return "kInvalidBase64";
    case AppConfigLoadError::kDecryptFailed:
        return "kDecryptFailed";
    case AppConfigLoadError::kEmptySecret:
        return "kEmptySecret";
    }
    return "unknown";
}

void CheckErrorAt(const AppConfigError & error, AppConfigLoadError expectedCode, const char * expectedSection,
                  const char * expectedField, const char * file, int line)
{
    ++gChecks;
    if (error.code != expectedCode || error.section != expectedSection || error.field != expectedField)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: error {code=%s section='%s' field='%s'} expected {code=%s section='%s' field='%s'}\n",
                     file, line, ErrorCodeName(error.code), error.section.c_str(), error.field.c_str(), ErrorCodeName(expectedCode),
                     expectedSection, expectedField);
    }
}

#define CHECK_ERROR(error, expectedCode, expectedSection, expectedField)                                                           \
    CheckErrorAt((error), (expectedCode), (expectedSection), (expectedField), __FILE__, __LINE__)

void TestBase64Helper()
{
    CHECK(Base64Encode("") == "");
    CHECK(Base64Encode("f") == "Zg==");
    CHECK(Base64Encode("fo") == "Zm8=");
    CHECK(Base64Encode("foo") == "Zm9v");
    CHECK(Base64Encode("foob") == "Zm9vYg==");
    CHECK(Base64Encode("fooba") == "Zm9vYmE=");
    CHECK(Base64Encode("foobar") == "Zm9vYmFy");

    std::vector<std::uint8_t> decoded;
    CHECK(dxh::platform::Base64Decode(Base64Encode("fake-payload"), decoded));
    CHECK(std::string(decoded.begin(), decoded.end()) == "fake-payload");
}

void TestFullConfig()
{
    AppConfigError error;
    error.code        = AppConfigLoadError::kDecryptFailed; // a previous error must be cleared by a successful parse
    error.section     = "stale";
    const auto config = dxh::platform::ParseAppConfigYaml(FullYaml(), &error);
    CHECK(config.has_value());
    if (!config)
    {
        return;
    }
    CHECK(error.code == AppConfigLoadError::kNone);
    CHECK(error.section.empty());
    CHECK(error.field.empty());

    CHECK(config->systemConfig.has_value());
    if (config->systemConfig)
    {
        const std::vector<int> expected{ 1, 2, 3, 4, 5 };
        CHECK(config->systemConfig->logReportLevels == expected);
        CHECK(config->systemConfig->httpServiceListenPort == 18080);
    }

    CHECK(config->duwiApiConfig.has_value());
    if (config->duwiApiConfig)
    {
        const DuwiApiConfig & api = *config->duwiApiConfig;
        CHECK(api.appKey == kFakeApiAppKey);
        CHECK(api.secretKey == kFakeApiSecretKey);
        CHECK(api.appVersion == kFakeAppVersion);
        CHECK(api.clientVersion == kFakeClientVersion);
        CHECK(api.clientModel == kFakeClientModel);
        CHECK(api.clientId == kFakeClientId);
        CHECK(api.apiUrl == kFakeApiUrl);
        CHECK(api.healthCheckUrl == kFakeHealthCheckUrl);
    }

    CHECK(config->duwiRpsConfig.has_value());
    if (config->duwiRpsConfig)
    {
        CHECK(config->duwiRpsConfig->appKey == kFakeRpsAppKey);
        CHECK(config->duwiRpsConfig->secretKey == kFakeRpsSecretKey);
        CHECK(config->duwiRpsConfig->rpsScheme == kFakeRpsScheme);
        CHECK(config->duwiRpsConfig->rpsHost == kFakeRpsHost);
    }

    CHECK(config->duwiSqliteConfig.has_value());
    if (config->duwiSqliteConfig)
    {
        CHECK(config->duwiSqliteConfig->schema == kFakeSqliteSchema);
        CHECK(config->duwiSqliteConfig->path == kFakeSqlitePath);
        CHECK(config->duwiSqliteConfig->maxIdleConns == 3);
        CHECK(config->duwiSqliteConfig->connMaxLifetime == 30);
        CHECK(config->duwiSqliteConfig->maxOpenConns == 7);
    }

    CHECK(config->duwiMqttBrokerConfig.has_value());
    if (config->duwiMqttBrokerConfig)
    {
        CHECK(config->duwiMqttBrokerConfig->host == kFakeMqttHost);
        CHECK(config->duwiMqttBrokerConfig->port == 18883);
    }

    CHECK(config->logHttpClientConfig.has_value());
    if (config->logHttpClientConfig)
    {
        CHECK(config->logHttpClientConfig->serverIp == kFakeLogServerIp);
        CHECK(config->logHttpClientConfig->port == 18082);
        CHECK(config->logHttpClientConfig->secretKey == kFakeLogSecretKey);
    }
}

void TestOptionalSectionsAbsent()
{
    AppConfigError error;
    const auto config = dxh::platform::ParseAppConfigYaml(RequiredSectionsYaml(), &error);
    CHECK(config.has_value());
    CHECK(error.code == AppConfigLoadError::kNone);
    if (config)
    {
        CHECK(!config->systemConfig.has_value());
        CHECK(!config->duwiSqliteConfig.has_value());
        CHECK(!config->duwiMqttBrokerConfig.has_value());
        CHECK(config->duwiApiConfig.has_value());
        CHECK(config->duwiRpsConfig.has_value());
        CHECK(config->logHttpClientConfig.has_value());
    }

    // A null optional section is treated like an omitted one, matching Go's
    // pointer sections. (Only the optional sections are exercised here.)
    std::string withNullSection = RequiredSectionsYaml();
    withNullSection += "\nsystemConfig:\n";
    const auto nullConfig = dxh::platform::ParseAppConfigYaml(withNullSection, &error);
    CHECK(nullConfig.has_value());
    if (nullConfig)
    {
        CHECK(!nullConfig->systemConfig.has_value());
    }
}

void TestInlineArrayVariants()
{
    AppConfigError error;

    std::string yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  logReportLevels: [ 1,2,3,4,5 ]  # inline comment\n", "  logReportLevels: [ 5, 4,3 ]\n"));
    auto config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(config.has_value());
    if (config && config->systemConfig)
    {
        const std::vector<int> expected{ 5, 4, 3 };
        CHECK(config->systemConfig->logReportLevels == expected);
    }

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  logReportLevels: [ 1,2,3,4,5 ]  # inline comment\n", "  logReportLevels: []\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(config.has_value());
    if (config && config->systemConfig)
    {
        CHECK(config->systemConfig->logReportLevels.empty());
    }

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  logReportLevels: [ 1,2,3,4,5 ]  # inline comment\n", "  logReportLevels: [1,]\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(config.has_value());
    if (config && config->systemConfig)
    {
        const std::vector<int> expected{ 1 };
        CHECK(config->systemConfig->logReportLevels == expected);
    }
}

void TestQuotedScalarsAndComments()
{
    std::string yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  appVersion: \"9.9.9-fake # not-a-comment\"\n",
                      "  appVersion: \"fake \\\"quoted\\\"\\t# still a value\"\n"));
    CHECK(ReplaceOnce(yaml, "  clientVersion: '8.8.8-fake'\n", "  clientVersion: 'it''s fake'\n"));
    CHECK(ReplaceOnce(yaml, "  clientModel: fake-client-model\n", "  clientModel: fake-client-model  # trailing comment\n"));

    AppConfigError error;
    const auto config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(config.has_value());
    CHECK(error.code == AppConfigLoadError::kNone);
    if (config && config->duwiApiConfig)
    {
        CHECK(config->duwiApiConfig->appVersion == "fake \"quoted\"\t# still a value");
        CHECK(config->duwiApiConfig->clientVersion == "it's fake");
        CHECK(config->duwiApiConfig->clientModel == "fake-client-model");
        // A '#' without preceding whitespace stays part of a plain scalar.
        CHECK(config->duwiApiConfig->healthCheckUrl == kFakeHealthCheckUrl);
    }
}

void TestCrlfAndMissingTrailingNewline()
{
    std::string crlf;
    const std::string full = FullYaml();
    for (const char c : full)
    {
        if (c == '\n')
        {
            crlf += "\r\n";
        }
        else
        {
            crlf.push_back(c);
        }
    }
    AppConfigError error;
    auto config = dxh::platform::ParseAppConfigYaml(crlf, &error);
    CHECK(config.has_value());
    CHECK(error.code == AppConfigLoadError::kNone);
    if (config && config->duwiApiConfig)
    {
        CHECK(config->duwiApiConfig->appKey == kFakeApiAppKey);
    }

    std::string noFinalNewline = full;
    while (!noFinalNewline.empty() && noFinalNewline.back() == '\n')
    {
        noFinalNewline.pop_back();
    }
    config = dxh::platform::ParseAppConfigYaml(noFinalNewline, &error);
    CHECK(config.has_value());
    if (config && config->logHttpClientConfig)
    {
        CHECK(config->logHttpClientConfig->secretKey == kFakeLogSecretKey);
    }
}

void TestMissingSectionsAndFields()
{
    AppConfigError error;

    auto config = dxh::platform::ParseAppConfigYaml(RpsSection() + LogSection(), &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kMissingSection, "duwiApiConfig", "duwiApiConfig");

    config = dxh::platform::ParseAppConfigYaml(ApiSection() + LogSection(), &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kMissingSection, "duwiRpsconfig", "duwiRpsconfig");

    config = dxh::platform::ParseAppConfigYaml(ApiSection() + RpsSection(), &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kMissingSection, "logHttpClientConfig", "logHttpClientConfig");

    std::string yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  clientModel: fake-client-model\n", ""));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kMissingField, "duwiApiConfig", "duwiApiConfig.clientModel");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  maxOpenConns: 7\n", ""));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kMissingField, "duwiSqliteConfig", "duwiSqliteConfig.maxOpenConns");

    yaml                         = FullYaml();
    const std::string appKeyLine = "  appKey: " + EncryptSecret(kFakeApiAppKey) + "\n";
    CHECK(ReplaceOnce(yaml, appKeyLine, ""));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kMissingField, "duwiApiConfig", "duwiApiConfig.appKey");

    // Go leaves clientId as "" when the key is omitted, and the production
    // reference YAML really does omit it: absence here is not an error.
    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  clientId : 00000000-0000-4000-8000-000000000000\n", ""));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(config.has_value());
    CHECK(error.code == AppConfigLoadError::kNone);
    if (config && config->duwiApiConfig)
    {
        CHECK(config->duwiApiConfig->clientId.empty());
    }
}

void TestWrongTypes()
{
    AppConfigError error;

    std::string yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  httpServiceListenPort: 18080\n", "  httpServiceListenPort: \"18080\"\n"));
    auto config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "systemConfig", "systemConfig.httpServiceListenPort");
    CHECK(!error.detail.empty());

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  logReportLevels: [ 1,2,3,4,5 ]  # inline comment\n", "  logReportLevels: 4\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "systemConfig", "systemConfig.logReportLevels");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  logReportLevels: [ 1,2,3,4,5 ]  # inline comment\n", "  logReportLevels: [ 1, two, 3 ]\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "systemConfig", "systemConfig.logReportLevels[1]");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  logReportLevels: [ 1,2,3,4,5 ]  # inline comment\n", "  logReportLevels: [ 1, \"2\", 3 ]\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "systemConfig", "systemConfig.logReportLevels[1]");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  appVersion: \"9.9.9-fake # not-a-comment\"\n", "  appVersion: [1, 2]\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "duwiApiConfig", "duwiApiConfig.appVersion");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  clientId : 00000000-0000-4000-8000-000000000000\n", "  clientId: [1]\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "duwiApiConfig", "duwiApiConfig.clientId");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  port: 18883\n", "  port: not-a-number\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "duwiMqttBrokerConfig", "duwiMqttBrokerConfig.port");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  httpServiceListenPort: 18080\n", "  httpServiceListenPort: 2147483648\n"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "systemConfig", "systemConfig.httpServiceListenPort");
    CHECK(error.detail.find("range") != std::string::npos);

    yaml = RequiredSectionsYaml();
    yaml += "\nduwiSqliteConfig: 7\n";
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kTypeMismatch, "duwiSqliteConfig", "duwiSqliteConfig");
}

void TestInvalidBase64()
{
    AppConfigError error;

    std::string yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeApiAppKey), "not-base64!!!"));
    auto config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kInvalidBase64, "duwiApiConfig", "duwiApiConfig.appKey");
    CHECK(!MentionsAnyFakeSecret(error.detail));
    CHECK(error.detail.find("not-base64") == std::string::npos);

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeApiSecretKey), "abc$def"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kInvalidBase64, "duwiApiConfig", "duwiApiConfig.secretKey");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeRpsSecretKey), "not base64"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kInvalidBase64, "duwiRpsconfig", "duwiRpsconfig.secretKey");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeLogSecretKey), "bad!"));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kInvalidBase64, "logHttpClientConfig", "logHttpClientConfig.secretKey");
}

void TestBadCiphertext()
{
    AppConfigError error;

    const std::string invalidPadding = Base64Encode(std::string(16, '\0'));
    CHECK(invalidPadding == "AAAAAAAAAAAAAAAAAAAAAA==");

    std::string yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeApiSecretKey), invalidPadding));
    auto config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kDecryptFailed, "duwiApiConfig", "duwiApiConfig.secretKey");
    CHECK(!MentionsAnyFakeSecret(error.detail));

    const std::string notABlockMultiple = Base64Encode(std::string(17, 'x'));
    yaml                                = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeRpsAppKey), notABlockMultiple));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kDecryptFailed, "duwiRpsconfig", "duwiRpsconfig.appKey");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeLogSecretKey), invalidPadding));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kDecryptFailed, "logHttpClientConfig", "logHttpClientConfig.secretKey");
}

void TestEmptySecrets()
{
    AppConfigError error;
    const std::string emptyQuoted = "\"\"";

    std::string yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeApiAppKey), emptyQuoted));
    auto config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kEmptySecret, "duwiApiConfig", "duwiApiConfig.appKey");

    // Go checks that both duwiApiConfig fields are non-empty before it tries
    // any base64 decode: an empty secret must win over invalid appKey base64.
    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeApiAppKey), "abc$def"));
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeApiSecretKey), emptyQuoted));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kEmptySecret, "duwiApiConfig", "duwiApiConfig.secretKey");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeRpsAppKey), emptyQuoted));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kEmptySecret, "duwiRpsconfig", "duwiRpsconfig.appKey");

    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeLogSecretKey), emptyQuoted));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kEmptySecret, "logHttpClientConfig", "logHttpClientConfig.secretKey");

    // Go checks the ciphertext strings before decryption; a valid ciphertext
    // whose plaintext is "" is accepted and leaves the field empty.
    yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, EncryptSecret(kFakeApiAppKey), EncryptSecret("")));
    config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(config.has_value());
    if (config && config->duwiApiConfig)
    {
        CHECK(config->duwiApiConfig->appKey.empty());
    }
}

void TestSyntaxErrors()
{
    const char * badDocuments[] = {
        "this is not a mapping entry\n",
        "duwiApiConfig:\n  appKey: a\n  appKey: b\n",
        "duwiApiConfig:\n\tappKey: abc\n",
        "systemConfig:\n  logReportLevels:\n    - 1\n",
        "systemConfig: {logReportLevels: [1]}\n",
        "systemConfig:\n  logReportLevels: [1, 2\n",
        "systemConfig: &anchor\n",
        "systemConfig: *alias\n",
        "systemConfig:\n  logReportLevels: [1]\n  httpServiceListenPort: 1\n    nested: 2\n",
        "systemConfig:\n  logReportLevels: [1]\n  httpServiceListenPort: \"unterminated\n",
        "systemConfig:\n  logReportLevels: [1]\n  - nested\n",
        "systemConfig:\n  logReportLevels: [1, {a: 2}]\n",
        "systemConfig:\n  logReportLevels: [1] extra\n",
        "systemConfig:\n  bad line\n",
        "systemConfig:\n  logReportLevels: [1]\n  logReportLevels: [2]\n",
        "systemConfig:\n  logReportLevels: [[1]]\n",
        "systemConfig:\n  logReportLevels: \"[1]\"\n  bad\n",
        "systemConfig: {}\n",
    };
    for (const char * document : badDocuments)
    {
        AppConfigError error;
        const auto config = dxh::platform::ParseAppConfigYaml(document, &error);
        CHECK(!config.has_value());
        CHECK(error.code == AppConfigLoadError::kSyntax);
        CHECK(!error.detail.empty());
    }
}

void TestEmptyAndCommentOnlyDocument()
{
    AppConfigError error;
    auto config = dxh::platform::ParseAppConfigYaml("", &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kMissingSection, "duwiApiConfig", "duwiApiConfig");

    config = dxh::platform::ParseAppConfigYaml("# only a comment\n\n   # indented comment\n", &error);
    CHECK(!config.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kMissingSection, "duwiApiConfig", "duwiApiConfig");
}

void TestUnknownKeysIgnored()
{
    std::string yaml = FullYaml();
    CHECK(ReplaceOnce(yaml, "  clientModel: fake-client-model\n",
                      "  clientModel: fake-client-model\n  futureField: synthetic # ignored\n"));
    AppConfigError error;
    const auto config = dxh::platform::ParseAppConfigYaml(yaml, &error);
    CHECK(config.has_value());
    CHECK(error.code == AppConfigLoadError::kNone);
    if (config && config->duwiApiConfig)
    {
        CHECK(config->duwiApiConfig->clientModel == kFakeClientModel);
    }
}

void TestLoadAppConfigFile()
{
    const std::filesystem::path directory = std::filesystem::temp_directory_path();
    const std::filesystem::path path =
        directory / ("dxh-app-config-test-" + std::to_string(static_cast<long long>(::getpid())) + ".yaml");
    const std::string fileName = path.string();

    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        CHECK(output.good());
        output << FullYaml();
        output.close();
        CHECK(!output.fail());
    }

    AppConfigError error;
    const auto config = dxh::platform::LoadAppConfigFile(fileName, &error);
    CHECK(config.has_value());
    CHECK(error.code == AppConfigLoadError::kNone);
    if (config && config->duwiApiConfig)
    {
        CHECK(config->duwiApiConfig->appKey == kFakeApiAppKey);
    }

    const std::string missing = fileName + ".missing";
    const auto missingConfig  = dxh::platform::LoadAppConfigFile(missing, &error);
    CHECK(!missingConfig.has_value());
    CHECK_ERROR(error, AppConfigLoadError::kCannotRead, "", missing.c_str());
    CHECK(!error.detail.empty());

    // A later successful parse must not retain the previous error.
    const auto recovered = dxh::platform::ParseAppConfigYaml(RequiredSectionsYaml(), &error);
    CHECK(recovered.has_value());
    CHECK(error.code == AppConfigLoadError::kNone);
    CHECK(error.section.empty());
    CHECK(error.field.empty());

    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

void TestMakeCloudApiOptions()
{
    AppConfigError error;
    const auto config = dxh::platform::ParseAppConfigYaml(FullYaml(), &error);
    CHECK(config.has_value());
    if (!config)
    {
        return;
    }

    HostConfig host;
    host.shortCode             = "TESTCODE";
    host.hostSequence          = "fake-host-sequence-001";
    host.secretKey             = "fake-host-secret-key-001";
    host.productModel          = "FAKE-MODEL";
    host.environment           = HostEnvironment::kDebug;
    host.rootPasswordEncrypted = "fake-root-password-ciphertext";

    const dxh::duwi::CloudApiOptions options = dxh::platform::MakeCloudApiOptions(*config, host);
    CHECK(options.baseUrl == kFakeApiUrl);
    CHECK(options.appKey == kFakeApiAppKey);
    CHECK(options.appSecret == kFakeApiSecretKey);
    CHECK(options.appVersion == kFakeAppVersion);
    CHECK(options.clientVersion == kFakeClientVersion);
    CHECK(options.clientModel == kFakeClientModel);
    CHECK(options.hostSequence == host.hostSequence);
    CHECK(options.hostSecretKey == host.secretKey);
    CHECK(!options.transport);
    CHECK(!options.nowMillis);
    CHECK(!options.randomCode);
}

struct TestCase
{
    const char * name;
    void (*run)();
};

} // namespace

int main()
{
    const TestCase cases[] = {
        { "base64 helper", TestBase64Helper },
        { "full config", TestFullConfig },
        { "optional sections absent", TestOptionalSectionsAbsent },
        { "inline array variants", TestInlineArrayVariants },
        { "quoted scalars and comments", TestQuotedScalarsAndComments },
        { "CRLF and missing trailing newline", TestCrlfAndMissingTrailingNewline },
        { "missing sections and fields", TestMissingSectionsAndFields },
        { "wrong types", TestWrongTypes },
        { "invalid base64", TestInvalidBase64 },
        { "bad ciphertext", TestBadCiphertext },
        { "empty secrets", TestEmptySecrets },
        { "syntax errors", TestSyntaxErrors },
        { "empty and comment-only document", TestEmptyAndCommentOnlyDocument },
        { "unknown keys ignored", TestUnknownKeysIgnored },
        { "file loading", TestLoadAppConfigFile },
        { "CloudApiOptions helper", TestMakeCloudApiOptions },
    };

    int testCases = 0;
    for (const TestCase & test : cases)
    {
        ++testCases;
        const int failuresBefore = gFailures;
        test.run();
        if (gFailures != failuresBefore)
        {
            std::fprintf(stderr, "FAIL test case: %s\n", test.name);
        }
    }

    std::printf("%d test cases, %d checks, %d failure(s)\n", testCases, gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
