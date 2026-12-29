/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "platform/HostConfig.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <map>
#include <utility>

#include "duwi/Crypto.h"

namespace dxh::platform {

namespace {

std::string Trim(std::string_view text)
{
    size_t first = 0;
    while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first])) != 0)
    {
        ++first;
    }
    size_t last = text.size();
    while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1])) != 0)
    {
        --last;
    }
    return std::string(text.substr(first, last - first));
}

int Base64Value(char c)
{
    if (c >= 'A' && c <= 'Z')
    {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z')
    {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9')
    {
        return c - '0' + 52;
    }
    if (c == '+')
    {
        return 62;
    }
    if (c == '/')
    {
        return 63;
    }
    return -1;
}

void SetError(HostConfigError * error, HostConfigError::Code code, std::string field, std::string detail)
{
    if (error != nullptr)
    {
        error->code   = code;
        error->field  = std::move(field);
        error->detail = std::move(detail);
    }
}

bool DecodeEncryptedField(const std::map<std::string, std::string> & fields, const char * name, const std::string & keyMaterial,
                          std::string & result, HostConfigError * error)
{
    const auto it = fields.find(name);
    if (it == fields.end() || it->second.empty())
    {
        SetError(error, HostConfigError::Code::kMissingField, name, "required hostconfig field is missing");
        return false;
    }

    std::vector<uint8_t> ciphertext;
    if (!Base64Decode(it->second, ciphertext))
    {
        SetError(error, HostConfigError::Code::kInvalidBase64, name, "invalid base64 value");
        return false;
    }

    std::vector<uint8_t> key(keyMaterial.begin(), keyMaterial.end());
    std::vector<uint8_t> plaintext;
    std::string cryptoError;
    // The Go baseline uses the same key bytes as the AES-CBC IV: the
    // "DUWI2020" + short-code prefix is 16 bytes for a normal 8-char code.
    if (!duwi::AesCbcPkcs7Decrypt(ciphertext, key, key, plaintext, &cryptoError))
    {
        SetError(error, HostConfigError::Code::kDecryptFailed, name, cryptoError);
        return false;
    }
    result.assign(plaintext.begin(), plaintext.end());
    if (result.empty())
    {
        SetError(error, HostConfigError::Code::kDecryptFailed, name, "decrypted value is empty");
        return false;
    }
    return true;
}

} // namespace

const char * HostEnvironmentName(HostEnvironment environment)
{
    switch (environment)
    {
    case HostEnvironment::kDebug:
        return "Debug";
    case HostEnvironment::kDevelop:
        return "Develop";
    case HostEnvironment::kProduction:
        return "Production";
    }
    return "";
}

bool Base64Decode(std::string_view input, std::vector<uint8_t> & output)
{
    std::string clean;
    clean.reserve(input.size());
    for (const char c : input)
    {
        if (c != '\r' && c != '\n')
        {
            clean.push_back(c);
        }
    }
    if (clean.empty())
    {
        output.clear();
        return true;
    }
    if (clean.size() % 4 != 0)
    {
        return false;
    }

    output.clear();
    output.reserve(clean.size() / 4 * 3);
    for (size_t i = 0; i < clean.size(); i += 4)
    {
        const bool lastGroup = i + 4 == clean.size();
        const char c2        = clean[i + 2];
        const char c3        = clean[i + 3];
        if (clean[i] == '=' || clean[i + 1] == '=' || (c2 == '=' && c3 != '='))
        {
            return false;
        }
        if ((c2 == '=' || c3 == '=') && !lastGroup)
        {
            return false;
        }

        const int v0 = Base64Value(clean[i]);
        const int v1 = Base64Value(clean[i + 1]);
        const int v2 = c2 == '=' ? 0 : Base64Value(c2);
        const int v3 = c3 == '=' ? 0 : Base64Value(c3);
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0)
        {
            return false;
        }
        if ((c2 == '=' && (v1 & 0x0F) != 0) || (c3 == '=' && c2 != '=' && (v2 & 0x03) != 0))
        {
            return false;
        }

        const uint32_t bits = (static_cast<uint32_t>(v0) << 18) | (static_cast<uint32_t>(v1) << 12) |
            (static_cast<uint32_t>(v2) << 6) | static_cast<uint32_t>(v3);
        output.push_back(static_cast<uint8_t>((bits >> 16) & 0xFF));
        if (c2 != '=')
        {
            output.push_back(static_cast<uint8_t>((bits >> 8) & 0xFF));
        }
        if (c3 != '=')
        {
            output.push_back(static_cast<uint8_t>(bits & 0xFF));
        }
    }
    return true;
}

std::optional<HostConfig> ParseHostConfigYaml(std::string_view yaml, HostConfigError * error)
{
    if (error != nullptr)
    {
        *error = HostConfigError{};
    }

    std::map<std::string, std::string> fields;
    const std::string text(yaml);
    size_t position = 0;
    while (position <= text.size())
    {
        const size_t newline = text.find('\n', position);
        const size_t end     = newline == std::string::npos ? text.size() : newline;
        std::string line     = Trim(std::string_view(text).substr(position, end - position));
        if (line == "---" || line == "...")
        {
            // YAML document markers are harmless, though the baseline file
            // format normally consists of only top-level key/value lines.
        }
        else if (!line.empty() && line[0] != '#')
        {
            const size_t colon = line.find(':');
            if (colon == std::string::npos)
            {
                SetError(error, HostConfigError::Code::kSyntax, "hostconfig", "malformed hostconfig line");
                return std::nullopt;
            }
            const std::string key = Trim(std::string_view(line).substr(0, colon));
            if (key.empty())
            {
                SetError(error, HostConfigError::Code::kSyntax, "hostconfig", "empty hostconfig key");
                return std::nullopt;
            }
            std::string value = Trim(std::string_view(line).substr(colon + 1));
            if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                                      (value.front() == '\'' && value.back() == '\'')))
            {
                value = value.substr(1, value.size() - 2);
            }
            fields[key] = value;
        }
        if (newline == std::string::npos)
        {
            break;
        }
        position = newline + 1;
    }

    const char * required[] = { "k1", "k2", "k3", "k4", "k5" };
    for (const char * name : required)
    {
        if (fields[name].empty())
        {
            SetError(error, HostConfigError::Code::kMissingField, name, "required hostconfig field is missing");
            return std::nullopt;
        }
    }

    HostConfig config;
    config.shortCode       = fields["k1"];
    config.productModel    = fields["k4"];
    config.rootPasswordEncrypted = fields["k6"];

    if (fields["k5"] == "Debug")
    {
        config.environment = HostEnvironment::kDebug;
    }
    else if (fields["k5"] == "Develop")
    {
        config.environment = HostEnvironment::kDevelop;
    }
    else if (fields["k5"] == "Production")
    {
        config.environment = HostEnvironment::kProduction;
    }
    else
    {
        SetError(error, HostConfigError::Code::kInvalidEnvironment, "k5", "unsupported environment value");
        return std::nullopt;
    }

    const std::string keyMaterial = "DUWI2020" + config.shortCode;
    if (keyMaterial.size() != 16)
    {
        SetError(error, HostConfigError::Code::kInvalidKey, "k1",
                 "DUWI2020 + shortCode must be 16 bytes for the baseline AES-CBC key/IV convention");
        return std::nullopt;
    }
    if (!DecodeEncryptedField(fields, "k2", keyMaterial, config.hostSequence, error) ||
        !DecodeEncryptedField(fields, "k3", keyMaterial, config.secretKey, error))
    {
        return std::nullopt;
    }

    return config;
}

std::optional<HostConfig> LoadHostConfigFile(const std::string & path, HostConfigError * error)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        SetError(error, HostConfigError::Code::kCannotRead, path, "cannot read hostconfig file");
        return std::nullopt;
    }
    const std::string yaml((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (input.bad())
    {
        SetError(error, HostConfigError::Code::kCannotRead, path, "failed while reading hostconfig file");
        return std::nullopt;
    }
    return ParseHostConfigYaml(yaml, error);
}

std::optional<HostConfig> LoadDefaultHostConfig(HostConfigError * error)
{
    {
        std::ifstream probe("config/hostconfig.yaml", std::ios::binary);
        if (probe.good())
        {
            return LoadHostConfigFile("config/hostconfig.yaml", error);
        }
    }
    return LoadHostConfigFile("/etc/hostconfig/hostconfig.yaml", error);
}

} // namespace dxh::platform
