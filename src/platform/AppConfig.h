/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * C++17 loader for the application configuration from the Go baseline
 * dxh.homekit.core/src/config/config.go (gConfig / ResolveConfig). This is a
 * different layer from HostConfig (hostconfig.yaml k1..k6): nothing here reads
 * host identity, and HostConfig never reads these application sections.
 *
 * Supported YAML subset: indentation based block mappings, plain or quoted
 * scalars, single-line inline arrays ([1, 2, 3]), '#' comments and blank
 * lines. Block sequences, anchors/tags and inline mappings are rejected with
 * kSyntax instead of being guessed. Unknown keys are ignored, matching Go's
 * default yaml.Unmarshal; the reference files also contain a duwiUDPConfig
 * section that is not part of gConfig.
 *
 * Section presence follows Go ResolveConfig:
 *   required: duwiApiConfig, duwiRpsconfig, logHttpClientConfig
 *   optional: systemConfig, duwiSqliteConfig, duwiMqttBrokerConfig
 * A present section must contain every declared field; a missing field or a
 * wrong scalar/array type is an error. The one exception is
 * duwiApiConfig.clientId: config_production.yaml omits it and Go leaves the
 * Go string zero value ("") behind, so it is optional here as well. Unknown
 * keys inside a section are ignored.
 *
 * Encrypted fields use standard base64 and AES-CBC/PKCS#7 with the Go
 * baseline key == IV == "DUWI2020DUWI2020" (16 bytes):
 *   duwiApiConfig.appKey / secretKey
 *   duwiRpsconfig.appKey / secretKey
 *   logHttpClientConfig.secretKey
 * Empty strings fail with kEmptySecret before any base64 decode or
 * decryption is attempted, mirroring Go's "is empty" branches. Decrypted
 * strings replace the fields of the returned AppConfig and are never logged
 * or placed in an error message.
 *
 * No connectedhomeip header may be included here.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "duwi/CloudApi.h"
#include "platform/HostConfig.h"

namespace dxh::platform {

/// systemConfig (optional section).
struct SystemConfig
{
    std::vector<int> logReportLevels;
    int httpServiceListenPort = 0;
};

/// duwiApiConfig (required section; appKey/secretKey arrive decrypted).
/// clientId is optional: the production reference omits it and Go leaves it
/// an empty string.
struct DuwiApiConfig
{
    std::string appKey;
    std::string secretKey;
    std::string appVersion;
    std::string clientVersion;
    std::string clientModel;
    std::string clientId;
    std::string apiUrl;
    std::string healthCheckUrl;
};

/// duwiRpsconfig (required section; the YAML key is spelled exactly
/// "duwiRpsconfig" in the Go baseline). appKey/secretKey arrive decrypted.
struct DuwiRpsConfig
{
    std::string appKey;
    std::string secretKey;
    std::string rpsScheme;
    std::string rpsHost;
};

/// duwiSqliteConfig (optional section).
struct DuwiSqliteConfig
{
    std::string schema;
    std::string path;
    int maxIdleConns    = 0;
    int connMaxLifetime = 0;
    int maxOpenConns    = 0;
};

/// duwiMqttBrokerConfig (optional section).
struct DuwiMqttBrokerConfig
{
    std::string host;
    int port = 0;
};

/// logHttpClientConfig (required section; secretKey arrives decrypted).
struct LogHttpClientConfig
{
    std::string serverIp;
    int port = 0;
    std::string secretKey;
};

struct AppConfig
{
    std::optional<SystemConfig> systemConfig;
    std::optional<DuwiApiConfig> duwiApiConfig;
    std::optional<DuwiRpsConfig> duwiRpsConfig;
    std::optional<DuwiSqliteConfig> duwiSqliteConfig;
    std::optional<DuwiMqttBrokerConfig> duwiMqttBrokerConfig;
    std::optional<LogHttpClientConfig> logHttpClientConfig;
};

/// Go baseline (database.go): the SQLite database file is
/// <duwiSqliteConfig.path>/<duwiSqliteConfig.schema> inside a directory that
/// is created at startup.  Keep the legacy behavior when `schema` is empty:
/// `path` is then used verbatim as the database file path.
std::string ResolveSqliteDatabasePath(const DuwiSqliteConfig & sqliteConfig);

enum class AppConfigLoadError : std::uint8_t
{
    kNone = 0,
    kCannotRead,
    kSyntax,
    kMissingSection,
    kMissingField,
    kTypeMismatch,
    kInvalidBase64,
    kDecryptFailed,
    kEmptySecret,
};

struct AppConfigError
{
    AppConfigLoadError code = AppConfigLoadError::kNone;
    std::string section; ///< top-level section, e.g. "duwiApiConfig"; empty for document-level syntax errors
    std::string field;   ///< dotted field path, e.g. "duwiApiConfig.appKey"; a section path for section errors
    std::string detail;  ///< never contains raw or decrypted field values
};

/// Parses and decrypts an application configuration document. On failure
/// returns nullopt and fills *error (when non-null). Does not read files or log.
std::optional<AppConfig> ParseAppConfigYaml(std::string_view yaml, AppConfigError * error = nullptr);

/// Reads, parses and decrypts an application configuration file.
std::optional<AppConfig> LoadAppConfigFile(const std::string & path, AppConfigError * error = nullptr);

/// Builds the cloud API options from the decrypted application config plus
/// the decrypted host identity. Only fields owned by these configs are set;
/// transports, clocks and HTTP options keep their defaults for the caller.
duwi::CloudApiOptions MakeCloudApiOptions(const AppConfig & config, const HostConfig & hostConfig);

} // namespace dxh::platform
