/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Additional HostConfig error-path coverage (v2 audit, 2026-12-23).
 *
 * tests/test_host_config.cpp covers the happy path plus a subset of errors.
 * This suite fills the uncovered error codes / attribution:
 *   - kCannotRead via LoadHostConfigFile (missing path)
 *   - kInvalidBase64 / kDecryptFailed attributed to k2 AND k3 separately
 *   - kDecryptFailed for a valid-length ciphertext with invalid PKCS#7 padding
 *   - kInvalidEnvironment / kInvalidKey / kMissingField fields
 *   - error object reset after success; LoadHostConfigFile round trip
 *   - Debug/Develop environment parsing + HostEnvironmentName
 *   - extra malformed base64 shapes
 *
 * Every k2/k3 value is a synthetic fake ciphertext (same fixture as
 * test_host_config.cpp); no production credential is present.
 */

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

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

using dxh::platform::HostConfigError;
using dxh::platform::HostEnvironment;

// k1 = "TESTCODE" -> AES key/IV "DUWI2020TESTCODE".
constexpr char kFakeK2[] = "Rndz7NRj73mqcwug3Ral9TdGxE0y8lwT8+AU8w8VcEI=";
constexpr char kFakeK3[] = "44rGSevuLNstkKqMosAKN36rPRRkOYbbY2ik+ilWtI/PeKPEc6GsDdVPwXEC+XD0";
// Same k2 ciphertext with the last byte flipped -> valid block length, invalid padding.
constexpr char kBadPaddingK2[] = "Rndz7NRj73mqcwug3Ral9TdGxE0y8lwT8+AU8w8VcL0=";

std::string MakeYaml(std::string_view k1, std::string_view k2, std::string_view k3, std::string_view k4,
                     std::string_view k5)
{
    std::string yaml = "k1: ";
    yaml.append(k1);
    yaml.append("\nk2: ");
    yaml.append(k2);
    yaml.append("\nk3: ");
    yaml.append(k3);
    yaml.append("\nk4: ");
    yaml.append(k4);
    yaml.append("\nk5: ");
    yaml.append(k5);
    yaml.append("\n");
    return yaml;
}

std::string DefaultYaml()
{
    return MakeYaml("TESTCODE", kFakeK2, kFakeK3, "DXH-Home", "Production");
}

void TestErrorAttribution()
{
    HostConfigError error;

    // Invalid base64, separately for k2 and k3.
    auto result = dxh::platform::ParseHostConfigYaml(DefaultYaml(), &error);
    CHECK(result.has_value());
    CHECK(error.code == HostConfigError::Code::kNone);
    CHECK(error.field.empty());
    CHECK(error.detail.empty());

    {
        const std::string yaml = MakeYaml("TESTCODE", "!!!!", kFakeK3, "m", "Debug");
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kInvalidBase64);
        CHECK(error.field == "k2");
        CHECK(!error.detail.empty());
    }
    {
        const std::string yaml = MakeYaml("TESTCODE", kFakeK2, "!!!!", "m", "Debug");
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kInvalidBase64);
        CHECK(error.field == "k3");
    }

    // k3 has a valid base64 length but is not AES block-aligned -> decrypt fail on k3.
    {
        const std::string yaml = MakeYaml("TESTCODE", kFakeK2, "AAAA", "m", "Debug");
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kDecryptFailed);
        CHECK(error.field == "k3");
    }

    // k2 has a valid block length but corrupt PKCS#7 padding -> decrypt fail on k2.
    {
        const std::string yaml = MakeYaml("TESTCODE", kBadPaddingK2, kFakeK3, "m", "Debug");
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kDecryptFailed);
        CHECK(error.field == "k2");
        CHECK(error.detail.find("padding") != std::string::npos);
    }

    // Error attribution for field errors.
    {
        const std::string yaml = MakeYaml("TESTCODE", kFakeK2, kFakeK3, "m", "Unknown");
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kInvalidEnvironment);
        CHECK(error.field == "k5");
    }
    {
        const std::string yaml = MakeYaml("FOO", kFakeK2, kFakeK3, "m", "Debug");
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kInvalidKey);
        CHECK(error.field == "k1");
    }
    {
        const std::string yaml = MakeYaml("TESTCODE", "", kFakeK3, "m", "Debug");
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kMissingField);
        CHECK(error.field == "k2");
    }
    {
        const std::string yaml = MakeYaml("TESTCODE", kFakeK2, "", "m", "Debug");
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kMissingField);
        CHECK(error.field == "k3");
    }

    // kSyntax with an empty key (the no-colon malformed line is covered by the
    // 32-check suite); both branches must produce kSyntax, not kMissingField.
    {
        const std::string yaml = "   : value\n" + DefaultYaml();
        CHECK(!dxh::platform::ParseHostConfigYaml(yaml, &error).has_value());
        CHECK(error.code == HostConfigError::Code::kSyntax);
        CHECK(error.field == "hostconfig");
        CHECK(!error.detail.empty());
    }

    // Missing k6 is allowed (the baseline resolver only requires k1..k5).
    const auto withoutK6 = dxh::platform::ParseHostConfigYaml(DefaultYaml(), &error);
    CHECK(withoutK6.has_value());
    CHECK(withoutK6 && withoutK6->rootPasswordEncrypted.empty());
}

void TestEnvironmentMapping()
{
    CHECK(std::string(dxh::platform::HostEnvironmentName(HostEnvironment::kDebug)) == "Debug");
    CHECK(std::string(dxh::platform::HostEnvironmentName(HostEnvironment::kDevelop)) == "Develop");
    CHECK(std::string(dxh::platform::HostEnvironmentName(HostEnvironment::kProduction)) == "Production");
    CHECK(std::string(dxh::platform::HostEnvironmentName(static_cast<HostEnvironment>(99))).empty());

    HostConfigError error;
    const auto debug = dxh::platform::ParseHostConfigYaml(MakeYaml("TESTCODE", kFakeK2, kFakeK3, "m", "Debug"), &error);
    CHECK(debug.has_value());
    CHECK(debug && debug->environment == HostEnvironment::kDebug);
    const auto develop =
        dxh::platform::ParseHostConfigYaml(MakeYaml("TESTCODE", kFakeK2, kFakeK3, "m", "Develop"), &error);
    CHECK(develop.has_value());
    CHECK(develop && develop->environment == HostEnvironment::kDevelop);
}

void TestLoadHostConfigFile()
{
    HostConfigError error;

    const std::string missingPath = "/tmp/dxh-hostconfig-missing-" + std::to_string(static_cast<long>(getpid())) + ".yaml";
    CHECK(!dxh::platform::LoadHostConfigFile(missingPath, &error).has_value());
    CHECK(error.code == HostConfigError::Code::kCannotRead);
    CHECK(error.field == missingPath);
    CHECK(!error.detail.empty());

    const std::string path = "/tmp/dxh-hostconfig-sec-" + std::to_string(static_cast<long>(getpid())) + ".yaml";
    {
        std::ofstream out(path, std::ios::binary);
        out << DefaultYaml();
    }
    const auto loaded = dxh::platform::LoadHostConfigFile(path, &error);
    CHECK(loaded.has_value());
    CHECK(error.code == HostConfigError::Code::kNone);
    CHECK(loaded && loaded->shortCode == "TESTCODE");
    CHECK(loaded && loaded->hostSequence == "TEST-HOST-SEQ-001");
    CHECK(loaded && loaded->secretKey == "00112233445566778899aabbccddeeff");

    {
        std::ofstream out(path, std::ios::binary);
        out << "k1: TESTCODE\n";
    }
    CHECK(!dxh::platform::LoadHostConfigFile(path, &error).has_value());
    CHECK(error.code == HostConfigError::Code::kMissingField);
    CHECK(error.field == "k2");

    std::remove(path.c_str());
}

void TestMalformedBase64Shapes()
{
    std::vector<uint8_t> out;
    CHECK(!dxh::platform::Base64Decode("A===", out));
    CHECK(!dxh::platform::Base64Decode("====", out));
    CHECK(!dxh::platform::Base64Decode("AA=A", out));
    CHECK(!dxh::platform::Base64Decode("AAAAA", out));
    CHECK(!dxh::platform::Base64Decode("AA*A", out));
    CHECK(!dxh::platform::Base64Decode("AA-A", out));
    CHECK(!dxh::platform::Base64Decode("AA==AA==", out));

    CHECK(dxh::platform::Base64Decode("AA==", out));
    CHECK(out.size() == 1);
    CHECK(dxh::platform::Base64Decode("AAA=", out));
    CHECK(out.size() == 2);
    CHECK(dxh::platform::Base64Decode("AAAA", out));
    CHECK(out.size() == 3);
}

} // namespace

int main()
{
    TestErrorAttribution();
    TestEnvironmentMapping();
    TestLoadHostConfigFile();
    TestMalformedBase64Shapes();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}