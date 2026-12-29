/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host tests for stableUid/hostEpoch CSPRNG helpers.
 *
 * Build (macOS; Linux uses default OpenSSL paths):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_secure_random.cpp src/platform/SecureRandom.cpp \
 *       src/duwi/Crypto.cpp src/model/EntityTypes.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib -lcrypto \
 *       -o out/tests/dxh-secure-random-tests
 *   out/tests/dxh-secure-random-tests
 */

#include <algorithm>
#include <cstdio>
#include <set>
#include <string>

#include "platform/SecureRandom.h"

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

void TestStableUids()
{
    std::set<dxh::model::StableUid> unique;
    for (int i = 0; i < 1000; ++i)
    {
        std::string error;
        const auto uid = dxh::platform::GenerateStableUid(&error);
        CHECK(uid.has_value());
        if (!uid)
        {
            break;
        }
        CHECK(std::any_of(uid->begin(), uid->end(), [](const uint8_t byte) { return byte != 0; }));
        unique.insert(*uid);
    }
    CHECK(unique.size() == 1000);

    unsigned char bytes[16] = {};
    CHECK(dxh::platform::FillRandomBytes(bytes, sizeof(bytes)));
    CHECK(std::any_of(std::begin(bytes), std::end(bytes), [](const unsigned char value) { return value != 0; }));
    CHECK(dxh::platform::FillRandomBytes(nullptr, 0));
    CHECK(!dxh::platform::FillRandomBytes(nullptr, 1));
}

void TestHostEpoch()
{
    std::set<std::string> epochs;
    for (int i = 0; i < 100; ++i)
    {
        const auto epoch = dxh::platform::GenerateHostEpoch();
        CHECK(epoch.has_value());
        if (!epoch)
        {
            break;
        }
        CHECK(epoch->size() == 32);
        CHECK(std::all_of(epoch->begin(), epoch->end(), [](const char c) {
            return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
        }));
        epochs.insert(*epoch);
    }
    CHECK(epochs.size() == 100);
}

} // namespace

int main()
{
    TestStableUids();
    TestHostEpoch();
    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
