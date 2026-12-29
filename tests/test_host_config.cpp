/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the C++ hostconfig loader. All keys/values below are
 * synthetic test data, not production credentials.
 *
 * Build (macOS; Linux uses the default OpenSSL include/library paths):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_host_config.cpp src/platform/HostConfig.cpp src/duwi/Crypto.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib -lcrypto \
 *       -o out/tests/dxh-host-config-tests
 *   out/tests/dxh-host-config-tests
 */

#include <cstdio>
#include <string>
#include <vector>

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

using dxh::platform::Base64Decode;
using dxh::platform::HostConfigError;
using dxh::platform::HostEnvironment;

const char * kFakeYaml = R"yaml(
# synthetic fake hostconfig for unit tests
k1: TESTCODE
k2: Rndz7NRj73mqcwug3Ral9TdGxE0y8lwT8+AU8w8VcEI=
k3: 44rGSevuLNstkKqMosAKN36rPRRkOYbbY2ik+ilWtI/PeKPEc6GsDdVPwXEC+XD0
k4: DXH-Home
k5: Production
k6: synthetic-encrypted-root-password
)yaml";

void TestBase64()
{
    std::vector<uint8_t> out;
    CHECK(Base64Decode("SGVsbG8=", out));
    CHECK(std::string(out.begin(), out.end()) == "Hello");

    CHECK(!Base64Decode(" SGVs\nbG8= ", out));
    CHECK(!Base64Decode("SGVsbG8", out));
    CHECK(Base64Decode("SGVs\nbG8=", out));
    CHECK(std::string(out.begin(), out.end()) == "Hello");

    CHECK(!Base64Decode("A", out));
    CHECK(!Base64Decode("!!!!", out));
    CHECK(!Base64Decode("SGV!bG8=", out));
    CHECK(Base64Decode("", out) && out.empty());
}

void TestParseAndDecrypt()
{
    HostConfigError error;
    const auto config = dxh::platform::ParseHostConfigYaml(kFakeYaml, &error);
    CHECK(config.has_value());
    CHECK(error.code == HostConfigError::Code::kNone);
    if (config)
    {
        CHECK(config->shortCode == "TESTCODE");
        CHECK(config->hostSequence == "TEST-HOST-SEQ-001");
        CHECK(config->secretKey == "00112233445566778899aabbccddeeff");
        CHECK(config->productModel == "DXH-Home");
        CHECK(config->environment == HostEnvironment::kProduction);
        CHECK(std::string(dxh::platform::HostEnvironmentName(config->environment)) == "Production");
        CHECK(config->rootPasswordEncrypted == "synthetic-encrypted-root-password");
    }

    const auto withoutK3 = dxh::platform::ParseHostConfigYaml("k1: TESTCODE\nk2: Rndz7NRj73mqcwug3Ral9TdGxE0y8lwT8+AU8w8VcEI=\n"
                                                               "k4: DXH-Home\nk5: Production\n",
                                                               &error);
    CHECK(!withoutK3.has_value());
    CHECK(error.code == HostConfigError::Code::kMissingField);
    CHECK(error.field == "k3");

    const auto badEnvironment = dxh::platform::ParseHostConfigYaml("k1: TESTCODE\nk2: AAAA\nk3: AAAA\nk4: m\nk5: Unknown\n",
                                                                   &error);
    CHECK(!badEnvironment.has_value());
    CHECK(error.code == HostConfigError::Code::kInvalidEnvironment);

    const auto badBase64 = dxh::platform::ParseHostConfigYaml("k1: TESTCODE\nk2: !!!!\nk3: AAAA\nk4: m\nk5: Debug\n", &error);
    CHECK(!badBase64.has_value());
    CHECK(error.code == HostConfigError::Code::kInvalidBase64);

    const auto badCipher = dxh::platform::ParseHostConfigYaml("k1: TESTCODE\nk2: AAAA\nk3: AAAA\nk4: m\nk5: Debug\n",
                                                              &error);
    CHECK(!badCipher.has_value());
    CHECK(error.code == HostConfigError::Code::kDecryptFailed);

    const auto badKey = dxh::platform::ParseHostConfigYaml("k1: FOO\nk2: AAAA\nk3: AAAA\nk4: m\nk5: Debug\n", &error);
    CHECK(!badKey.has_value());
    CHECK(error.code == HostConfigError::Code::kInvalidKey);

    const auto malformed = dxh::platform::ParseHostConfigYaml("k1: TESTCODE\nthis-line-has-no-colon\n", &error);
    CHECK(!malformed.has_value());
    CHECK(error.code == HostConfigError::Code::kSyntax);
}

} // namespace

int main()
{
    TestBase64();
    TestParseAndDecrypt();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
