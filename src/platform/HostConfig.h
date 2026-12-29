/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * C++ port of the production hostconfig loader. Only the k1..k6 fields are
 * read here; application/cloud endpoint configuration is a separate concern.
 * No connectedhomeip header may be included here.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dxh::platform {

enum class HostEnvironment : uint8_t
{
    kDebug = 0,
    kDevelop,
    kProduction,
};

const char * HostEnvironmentName(HostEnvironment environment);

struct HostConfig
{
    std::string shortCode;       // k1
    std::string hostSequence;    // k2, after decryption
    std::string secretKey;       // k3, after decryption
    std::string productModel;    // k4
    HostEnvironment environment = HostEnvironment::kDebug; // k5
    std::string rootPasswordEncrypted; // k6 is not decrypted by the baseline resolver
};

struct HostConfigError
{
    enum class Code : uint8_t
    {
        kNone = 0,
        kCannotRead,
        kSyntax,
        kMissingField,
        kInvalidEnvironment,
        kInvalidBase64,
        kInvalidKey,
        kDecryptFailed,
    };

    Code code = Code::kNone;
    std::string field;
    std::string detail;
};

/// Decodes standard base64. Whitespace is ignored; all other non-alphabet
/// characters, incorrect padding and invalid lengths are rejected.
bool Base64Decode(std::string_view input, std::vector<uint8_t> & output);

std::optional<HostConfig> ParseHostConfigYaml(std::string_view yaml, HostConfigError * error = nullptr);

/// Reads a hostconfig.yaml and resolves/decrypts k2/k3.
std::optional<HostConfig> LoadHostConfigFile(const std::string & path, HostConfigError * error = nullptr);

/// Local-development search order: ./config/hostconfig.yaml (relative to the
/// working directory) when it exists, otherwise
/// /etc/hostconfig/hostconfig.yaml (deployment location).
std::optional<HostConfig> LoadDefaultHostConfig(HostConfigError * error = nullptr);

} // namespace dxh::platform
