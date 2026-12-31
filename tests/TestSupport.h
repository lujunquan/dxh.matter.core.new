/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Minimal shared assertion harness for the standalone host test binaries.
 */

#pragma once

#include <atomic>
#include <cstdio>
#include <string_view>

inline std::atomic<int> gChecks{ 0 };
inline std::atomic<int> gFailures{ 0 };

inline void Check(bool condition, const char * expression, const char * file, int line)
{
    gChecks.fetch_add(1);
    if (!condition)
    {
        gFailures.fetch_add(1);
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

inline void CheckEqStr(std::string_view actual, std::string_view expected, const char * expression, const char * file,
                       int line)
{
    gChecks.fetch_add(1);
    if (actual != expected)
    {
        gFailures.fetch_add(1);
        std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %.*s\n  expected: %.*s\n", file, line, expression,
                     static_cast<int>(actual.size()), actual.data(), static_cast<int>(expected.size()),
                     expected.data());
    }
}

inline void CheckEqInt(long long actual, long long expected, const char * expression, const char * file, int line)
{
    gChecks.fetch_add(1);
    if (actual != expected)
    {
        gFailures.fetch_add(1);
        std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %lld\n  expected: %lld\n", file, line, expression, actual,
                     expected);
    }
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)
#define CHECK_EQ_STR(actual, expected) CheckEqStr((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)
#define CHECK_EQ_INT(actual, expected) CheckEqInt((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)
