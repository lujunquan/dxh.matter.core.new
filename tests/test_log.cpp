/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the C++ logging scheme in src/platform/Log.h/.cpp
 * (ported from dxh.homekit.core src/pkg/logs/log.go).  No SDK / OpenSSL
 * dependency and no network access: every log directory is a temporary
 * directory removed at the end of each case.
 *
 * Build (repository root):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_log.cpp src/platform/Log.cpp -pthread \
 *       -o out/tests/dxh-log-tests
 *   out/tests/dxh-log-tests
 *
 * This suite is wired into tests/run_host_tests.sh.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "platform/AppConfig.h"
#include "platform/HostConfig.h"
#include "platform/Log.h"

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

namespace fs = std::filesystem;

using dxh::platform::AppConfig;
using dxh::platform::HostConfig;
using dxh::platform::HostEnvironment;
using dxh::platform::Logger;
using dxh::platform::LogLevel;
using dxh::platform::LogOptions;

std::atomic<int> gTempCounter{ 0 };

class TempDir
{
public:
    TempDir()
    {
        const int id = gTempCounter.fetch_add(1);
        mPath        = fs::temp_directory_path() /
                ("dxh-log-test-" + std::to_string(static_cast<long>(::getpid())) + "-" + std::to_string(id));
        std::error_code ec;
        fs::remove_all(mPath, ec);
        fs::create_directories(mPath, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(mPath, ec);
    }
    TempDir(const TempDir &)             = delete;
    TempDir & operator=(const TempDir &) = delete;

    const fs::path & Path() const { return mPath; }

private:
    fs::path mPath;
};

std::string ReadAll(const fs::path & path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        return std::string();
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

std::vector<std::string> ListBackups(const fs::path & dir)
{
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto & entry : fs::directory_iterator(dir, ec))
    {
        if (!entry.is_regular_file(ec))
        {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (name.rfind("log-", 0) == 0 && name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0)
        {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

LogOptions TestOptions(const TempDir & dir)
{
    LogOptions options;
    options.logDirectory   = dir.Path().string();
    options.serviceId      = "dxh.matter.core";
    options.hostSequence   = "TESTSEQ0001";
    options.environment    = HostEnvironment::kProduction; // console stays silent
    options.reportLevels   = { 1, 2, 3, 4, 5 };
    options.rotateInterval = std::chrono::seconds(0); // no background thread
    return options;
}

void TestLevelNamesAndFiltering()
{
    CHECK(std::string(dxh::platform::LogLevelName(LogLevel::kDebug)) == "debug");
    CHECK(std::string(dxh::platform::LogLevelName(LogLevel::kInfo)) == "info");
    CHECK(std::string(dxh::platform::LogLevelName(LogLevel::kWarn)) == "warn");
    CHECK(std::string(dxh::platform::LogLevelName(LogLevel::kError)) == "error");
    CHECK(std::string(dxh::platform::LogLevelName(LogLevel::kFatal)) == "fatal");

    TempDir dir;
    LogOptions options = TestOptions(dir);
    options.reportLevels = { 3, 4 };
    Logger logger(options);

    CHECK(!logger.IsLevelEnabled(LogLevel::kDebug));
    CHECK(!logger.IsLevelEnabled(LogLevel::kInfo));
    CHECK(logger.IsLevelEnabled(LogLevel::kWarn));
    CHECK(logger.IsLevelEnabled(LogLevel::kError));
    CHECK(!logger.IsLevelEnabled(LogLevel::kFatal));

    logger.Write(LogLevel::kDebug, "src/platform/Log.cpp", 1, "dropped debug");
    logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 2, "dropped info");
    logger.Write(LogLevel::kWarn, "src/platform/Log.cpp", 3, "kept warn");
    logger.Write(LogLevel::kError, "src/platform/Log.cpp", 4, "kept error");
    logger.Flush();

    const std::string content = ReadAll(dir.Path() / "log.log");
    CHECK(content.find("dropped debug") == std::string::npos);
    CHECK(content.find("dropped info") == std::string::npos);
    CHECK(content.find("kept warn") != std::string::npos);
    CHECK(content.find("kept error") != std::string::npos);

    // Out-of-range level numbers are ignored; an empty list disables all output.
    LogOptions emptyLevels = TestOptions(dir);
    emptyLevels.reportLevels = { 0, 6, -1 };
    Logger quiet(emptyLevels);
    for (const LogLevel level : { LogLevel::kDebug, LogLevel::kInfo, LogLevel::kWarn, LogLevel::kError, LogLevel::kFatal })
    {
        CHECK(!quiet.IsLevelEnabled(level));
    }
}

void TestJsonRecordFormat()
{
    TempDir dir;
    LogOptions options = TestOptions(dir);
    Logger logger(options);

    logger.Write(LogLevel::kInfo, "/abs/repo/src/platform/Log.cpp", 42, "hello \"world\"\nline2\t\\end");
    logger.Flush();

    const std::string content = ReadAll(dir.Path() / "log.log");
    const std::size_t newline = content.find('\n');
    CHECK(newline != std::string::npos);
    const std::string line = content.substr(0, newline);

    // Field order and names match the dxh.homekit.core zap JSON encoder.
    CHECK(line.rfind("{\"level\":\"info\",\"logTime\":\"", 0) == 0);
    const std::string expectedTail =
        "\",\"caller\":\"platform/Log.cpp:42\",\"content\":\"hello \\\"world\\\"\\nline2\\t\\\\end\","
        "\"hostSequence\":\"TESTSEQ0001\",\"serviceId\":\"dxh.matter.core\",\"traceId\":\"\"}";
    CHECK(line.size() > expectedTail.size() && line.compare(line.size() - expectedTail.size(), expectedTail.size(), expectedTail) == 0);

    // logTime: YYYY-MM-DDTHH:MM:SS.mmm+ZZZZ (zap ISO8601TimeEncoder layout).
    const std::string timePrefix = "{\"level\":\"info\",\"logTime\":\"";
    const std::size_t timeStart  = timePrefix.size();
    const std::size_t timeEnd    = line.find('"', timeStart);
    CHECK(timeEnd != std::string::npos);
    const std::string timestamp = line.substr(timeStart, timeEnd - timeStart);
    CHECK(timestamp.size() == 28);
    if (timestamp.size() == 28)
    {
        const auto digit = [&](std::size_t index) { return timestamp[index] >= '0' && timestamp[index] <= '9'; };
        bool ok          = digit(0) && digit(1) && digit(2) && digit(3) && timestamp[4] == '-' && digit(5) && digit(6) &&
                timestamp[7] == '-' && digit(8) && digit(9) && timestamp[10] == 'T' && digit(11) && digit(12) &&
                timestamp[13] == ':' && digit(14) && digit(15) && timestamp[16] == ':' && digit(17) && digit(18) &&
                timestamp[19] == '.' && digit(20) && digit(21) && digit(22);
        ok = ok && (timestamp[23] == '+' || timestamp[23] == '-');
        ok = ok && digit(24) && digit(25) && digit(26) && digit(27);
        CHECK(ok);
    }
}

void TestDefaultLoggerAndMacros()
{
    TempDir dir;
    LogOptions options = TestOptions(dir);
    options.reportLevels = { 2 };
    Logger logger(options);

    CHECK(dxh::platform::DefaultLogger() == nullptr);
    CHECK(dxh::platform::LoggerForLevel(LogLevel::kInfo) == nullptr);
    {
        dxh::platform::ScopedDefaultLogger scope(&logger);
        CHECK(dxh::platform::DefaultLogger() == &logger);
        CHECK(dxh::platform::LoggerForLevel(LogLevel::kInfo) == &logger);
        CHECK(dxh::platform::LoggerForLevel(LogLevel::kError) == nullptr);

        DXH_LOG_INFO("answer=%d name=%s", 42, "duwi");
        DXH_LOG_ERROR("error level is filtered out");
        DXH_LOG_DEBUG("debug level is filtered out");
    }
    CHECK(dxh::platform::DefaultLogger() == nullptr);

    const std::string content = ReadAll(dir.Path() / "log.log");
    CHECK(content.find("\"content\":\"answer=42 name=duwi\"") != std::string::npos);
    CHECK(content.find("test_log.cpp:") != std::string::npos);
    CHECK(content.find("filtered out") == std::string::npos);
}

void TestTraceId()
{
    TempDir dir;
    Logger logger(TestOptions(dir));

    CHECK(dxh::platform::ThreadTraceId().empty());
    {
        dxh::platform::ScopedTraceId outer("service:outer");
        CHECK(dxh::platform::ThreadTraceId() == "service:outer");
        logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 1, "outer record");
        {
            dxh::platform::ScopedTraceId inner("service:inner");
            CHECK(dxh::platform::ThreadTraceId() == "service:inner");
            logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 2, "inner record");
        }
        CHECK(dxh::platform::ThreadTraceId() == "service:outer");
    }
    CHECK(dxh::platform::ThreadTraceId().empty());

    const std::string content = ReadAll(dir.Path() / "log.log");
    // Records are written in order; isolate each line.
    const std::size_t firstEnd = content.find('\n');
    CHECK(firstEnd != std::string::npos);
    const std::string firstLine  = content.substr(0, firstEnd);
    const std::string secondLine = content.substr(firstEnd + 1, content.find('\n', firstEnd + 1) - firstEnd - 1);
    CHECK(firstLine.find("\"content\":\"outer record\"") != std::string::npos);
    CHECK(firstLine.find("\"traceId\":\"service:outer\"") != std::string::npos);
    CHECK(secondLine.find("\"content\":\"inner record\"") != std::string::npos);
    CHECK(secondLine.find("\"traceId\":\"service:inner\"") != std::string::npos);
}

void TestPeriodicRotation()
{
    TempDir dir;
    Logger logger(TestOptions(dir));

    logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 1, "first line");
    logger.RotateNow();
    logger.Flush();

    std::vector<std::string> backups = ListBackups(dir.Path());
    CHECK(backups.size() == 1);
    CHECK(backups.size() == 1 && backups[0].rfind("log-", 0) == 0);
    CHECK(backups.size() == 1 && ReadAll(dir.Path() / backups[0]).find("first line") != std::string::npos);
    CHECK(fs::exists(dir.Path() / "log.log"));
    CHECK(fs::file_size(dir.Path() / "log.log") == 0);

    // Rotating an empty active file is a no-op (lumberjack Rotate semantics).
    logger.RotateNow();
    CHECK(ListBackups(dir.Path()).size() == 1);

    logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 2, "second line");
    logger.RotateNow();
    backups = ListBackups(dir.Path());
    CHECK(backups.size() == 2);
    bool secondFound = false;
    for (const std::string & name : backups)
    {
        if (ReadAll(dir.Path() / name).find("second line") != std::string::npos)
        {
            secondFound = true;
        }
    }
    CHECK(secondFound);
}

void TestRotationFileCountGuard()
{
    TempDir dir;
    LogOptions options = TestOptions(dir);
    options.maxBackups = 4; // maxFileCount = maxBackups/2 + 1 = 3
    Logger logger(options);

    logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 1, "one");
    logger.RotateNow();
    CHECK(ListBackups(dir.Path()).size() == 1);
    logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 1, "two");
    logger.RotateNow();
    CHECK(ListBackups(dir.Path()).size() == 2);

    // Three regular files are present (log.log + 2 backups): periodic
    // rotation must skip so unsent logs are not overwritten.
    logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 1, "three");
    logger.RotateNow();
    CHECK(ListBackups(dir.Path()).size() == 2);
    CHECK(ReadAll(dir.Path() / "log.log").find("three") != std::string::npos);
}

void TestSizeRotationAndPrune()
{
    TempDir dir;
    LogOptions options = TestOptions(dir);
    options.maxFileBytes = 300;
    options.maxBackups   = 2;
    options.maxAge       = std::chrono::hours(0); // age pruning disabled
    Logger logger(options);

    const std::string payload(120, 'x');
    for (int index = 0; index < 8; ++index)
    {
        logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", index, payload);
    }
    logger.Flush();

    const std::vector<std::string> backups = ListBackups(dir.Path());
    CHECK(!backups.empty());
    CHECK(backups.size() <= 2);
    CHECK(fs::exists(dir.Path() / "log.log"));
    CHECK(fs::file_size(dir.Path() / "log.log") <= 300);
}

void TestMaxAgePrune()
{
    TempDir dir;
    LogOptions options = TestOptions(dir);
    options.maxAge      = std::chrono::hours(24 * 7);
    Logger logger(options);

    logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 1, "old line");
    logger.RotateNow();
    std::vector<std::string> backups = ListBackups(dir.Path());
    CHECK(backups.size() == 1);
    if (backups.empty())
    {
        return;
    }
    const fs::path oldBackup = dir.Path() / backups[0];
    std::error_code timeEc;
    const auto oldTime = fs::file_time_type::clock::now() - std::chrono::hours(24 * 10);
    fs::last_write_time(oldBackup, oldTime, timeEc);
    CHECK(!timeEc);

    logger.Write(LogLevel::kInfo, "src/platform/Log.cpp", 1, "new line");
    logger.RotateNow();
    backups = ListBackups(dir.Path());
    CHECK(backups.size() == 1);
    bool oldStillPresent = false;
    for (const std::string & name : backups)
    {
        if (name == oldBackup.filename().string())
        {
            oldStillPresent = true;
        }
    }
    CHECK(!oldStillPresent);
    CHECK(backups.size() == 1 && ReadAll(dir.Path() / backups[0]).find("new line") != std::string::npos);
}

void TestFormatLogMessageAndMakeLogOptions()
{
    CHECK(dxh::platform::FormatLogMessage("a=%d b=%s", 7, "x") == "a=7 b=x");
    const std::string longText(1200, 'y');
    const std::string formatted = dxh::platform::FormatLogMessage("%s", longText.c_str());
    CHECK(formatted == longText);

    HostConfig hostConfig;
    hostConfig.hostSequence = "SEQ123";
    hostConfig.environment  = HostEnvironment::kDevelop;

    AppConfig appConfig;
    dxh::platform::SystemConfig systemConfig;
    systemConfig.logReportLevels = { 2, 3, 4 };
    appConfig.systemConfig       = systemConfig;

    const LogOptions options = dxh::platform::MakeLogOptions(hostConfig, appConfig);
    CHECK(options.hostSequence == "SEQ123");
    CHECK(options.environment == HostEnvironment::kDevelop);
    CHECK(options.reportLevels == (std::vector<int>{ 2, 3, 4 }));
    CHECK(options.serviceId == "dxh.matter.core");
    CHECK(options.logDirectory == "./logs");

    // Missing systemConfig falls back to the baseline's per-environment levels.
    AppConfig withoutSystem;
    const LogOptions developDefault = dxh::platform::MakeLogOptions(hostConfig, withoutSystem);
    CHECK(developDefault.reportLevels == (std::vector<int>{ 1, 2, 3, 4, 5 }));

    HostConfig productionConfig = hostConfig;
    productionConfig.environment = HostEnvironment::kProduction;
    const LogOptions productionDefault = dxh::platform::MakeLogOptions(productionConfig, withoutSystem);
    CHECK(productionDefault.reportLevels == (std::vector<int>{ 2, 3, 4, 5 }));

    // An explicit systemConfig with an empty list means "no output".
    AppConfig emptySystem;
    dxh::platform::SystemConfig emptyConfig;
    emptyConfig.logReportLevels.clear();
    emptySystem.systemConfig = emptyConfig;
    const LogOptions silent = dxh::platform::MakeLogOptions(hostConfig, emptySystem);
    CHECK(silent.reportLevels.empty());
}

} // namespace

int main()
{
    TestLevelNamesAndFiltering();
    TestJsonRecordFormat();
    TestDefaultLoggerAndMacros();
    TestTraceId();
    TestPeriodicRotation();
    TestRotationFileCountGuard();
    TestSizeRotationAndPrune();
    TestMaxAgePrune();
    TestFormatLogMessageAndMakeLogOptions();

    std::printf("log tests: %d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}