/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-free Logger implementation; see Log.h for the contract and the
 * dxh.homekit.core baseline mapping.
 */

#include "platform/Log.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <system_error>
#include <utility>

#include "platform/AppConfig.h"
#include "platform/HostConfig.h"

namespace dxh::platform {

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kStackBufferSize = 512;
constexpr char kActiveLogFileName[]    = "log.log";
constexpr char kBackupLogPrefix[]      = "log-";
constexpr char kBackupLogSuffix[]      = ".log";
constexpr std::size_t kBackupLogSuffixSize = 4;

std::atomic<Logger *> gDefaultLogger{ nullptr };
thread_local std::string gThreadTraceId;

void AppendJsonEscaped(std::string & out, std::string_view value)
{
    for (char raw : value)
    {
        const unsigned char ch = static_cast<unsigned char>(raw);
        switch (ch)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (ch < 0x20u)
            {
                char escaped[8];
                std::snprintf(escaped, sizeof(escaped), "\\u%04X", static_cast<unsigned>(ch));
                out += escaped;
            }
            else
            {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
}

/// ISO8601 local time with milliseconds and numeric offset, matching zap's
/// ISO8601TimeEncoder output: 2025-11-05T21:34:21.465+0800.
std::string FormatLogTimestamp(std::chrono::system_clock::time_point now)
{
    const auto totalMs    = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const std::time_t seconds = static_cast<std::time_t>(totalMs / 1000);
    const int millis      = static_cast<int>(totalMs % 1000);
    struct tm local{};
    if (localtime_r(&seconds, &local) == nullptr)
    {
        return "1970-01-01T00:00:00.000+0000";
    }
    char date[32];
    if (std::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &local) == 0)
    {
        date[0] = '\0';
    }
    char zone[16];
    zone[0] = '\0';
    (void) std::strftime(zone, sizeof(zone), "%z", &local);
    char out[64];
    std::snprintf(out, sizeof(out), "%s.%03d%s", date, millis, zone);
    return out;
}

/// Backup file stem used by lumberjack's Rotate(): 2025-11-05T21-34-21.465.
std::string FormatBackupTimestamp(std::chrono::system_clock::time_point now)
{
    const auto totalMs       = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const std::time_t seconds = static_cast<std::time_t>(totalMs / 1000);
    const int millis         = static_cast<int>(totalMs % 1000);
    struct tm local{};
    if (localtime_r(&seconds, &local) == nullptr)
    {
        return "1970-01-01T00-00-00.000";
    }
    char date[32];
    if (std::strftime(date, sizeof(date), "%Y-%m-%dT%H-%M-%S", &local) == 0)
    {
        date[0] = '\0';
    }
    char out[48];
    std::snprintf(out, sizeof(out), "%s.%03d", date, millis);
    return out;
}

/// zap ShortCallerEncoder equivalent: keep the last two path components and
/// append ":line" (e.g. "platform/Log.cpp:42").
std::string ShortCaller(const char * sourceFile, int sourceLine)
{
    std::string_view path = (sourceFile != nullptr && sourceFile[0] != '\0') ? std::string_view(sourceFile) : std::string_view("?");
    std::string_view base = path;
    const std::size_t lastSlash = path.find_last_of('/');
    if (lastSlash != std::string_view::npos)
    {
        base = path.substr(lastSlash + 1);
        if (lastSlash > 0)
        {
            const std::size_t previousSlash = path.find_last_of('/', lastSlash - 1);
            if (previousSlash != std::string_view::npos)
            {
                base = path.substr(previousSlash + 1);
            }
        }
    }
    std::string caller(base);
    caller.push_back(':');
    caller += std::to_string(sourceLine);
    return caller;
}

bool IsBackupLogName(const std::string & name)
{
    return name.size() > (sizeof(kBackupLogPrefix) - 1) + kBackupLogSuffixSize &&
           name.compare(0, sizeof(kBackupLogPrefix) - 1, kBackupLogPrefix) == 0 &&
           name.compare(name.size() - kBackupLogSuffixSize, kBackupLogSuffixSize, kBackupLogSuffix) == 0;
}

std::uint8_t LevelBit(LogLevel level) noexcept
{
    const unsigned index = static_cast<unsigned>(level);
    if (index < 1u || index > 5u)
    {
        return 0;
    }
    return static_cast<std::uint8_t>(1u << (index - 1u));
}

} // namespace

const char * LogLevelName(LogLevel level) noexcept
{
    switch (level)
    {
    case LogLevel::kDebug:
        return "debug";
    case LogLevel::kInfo:
        return "info";
    case LogLevel::kWarn:
        return "warn";
    case LogLevel::kError:
        return "error";
    case LogLevel::kFatal:
        return "fatal";
    }
    return "unknown";
}

std::string FormatLogMessage(const char * format, ...)
{
    if (format == nullptr)
    {
        return std::string();
    }
    va_list args;
    va_start(args, format);
    char stackBuffer[kStackBufferSize];
    va_list copy;
    va_copy(copy, args);
    const int needed = std::vsnprintf(stackBuffer, sizeof(stackBuffer), format, copy);
    va_end(copy);
    std::string result;
    if (needed < 0)
    {
        result = format;
    }
    else if (static_cast<std::size_t>(needed) < sizeof(stackBuffer))
    {
        result.assign(stackBuffer, static_cast<std::size_t>(needed));
    }
    else
    {
        result.resize(static_cast<std::size_t>(needed) + 1);
        va_list full;
        va_copy(full, args);
        (void) std::vsnprintf(&result[0], result.size(), format, full);
        va_end(full);
        result.resize(static_cast<std::size_t>(needed));
    }
    va_end(args);
    return result;
}

void LogBootstrap(const char * format, ...)
{
    if (format == nullptr)
    {
        return;
    }
    va_list args;
    va_start(args, format);
    char stackBuffer[kStackBufferSize];
    va_list copy;
    va_copy(copy, args);
    const int needed = std::vsnprintf(stackBuffer, sizeof(stackBuffer), format, copy);
    va_end(copy);
    std::string message;
    if (needed < 0)
    {
        message = format;
    }
    else if (static_cast<std::size_t>(needed) < sizeof(stackBuffer))
    {
        message.assign(stackBuffer, static_cast<std::size_t>(needed));
    }
    else
    {
        message.resize(static_cast<std::size_t>(needed) + 1);
        va_list full;
        va_copy(full, args);
        (void) std::vsnprintf(&message[0], message.size(), format, full);
        va_end(full);
        message.resize(static_cast<std::size_t>(needed));
    }
    va_end(args);

    const std::string timestamp = FormatLogTimestamp(std::chrono::system_clock::now());
    static std::mutex bootstrapMutex;
    std::lock_guard<std::mutex> lock(bootstrapMutex);
    (void) std::fprintf(stderr, "[bootstrap] %s %s\n", timestamp.c_str(), message.c_str());
    (void) std::fflush(stderr);
}

Logger::Logger(LogOptions options) : mOptions(std::move(options))
{
    for (const int level : mOptions.reportLevels)
    {
        if (level >= static_cast<int>(LogLevel::kDebug) && level <= static_cast<int>(LogLevel::kFatal))
        {
            mEnabledMask = static_cast<std::uint8_t>(mEnabledMask | LevelBit(static_cast<LogLevel>(level)));
        }
    }
    if (mOptions.fileOutput)
    {
        OpenActiveFileLocked();
        if (mOptions.rotateInterval.count() > 0)
        {
            mRotateThread = std::thread(&Logger::RotateThreadMain, this);
        }
    }
}

Logger::~Logger()
{
    if (mRotateThread.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mStopRotate = true;
        }
        mRotateCv.notify_all();
        mRotateThread.join();
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (mFile != nullptr)
    {
        (void) std::fflush(mFile);
        (void) std::fclose(mFile);
        mFile = nullptr;
    }
}

bool Logger::IsLevelEnabled(LogLevel level) const noexcept
{
    return (mEnabledMask & LevelBit(level)) != 0;
}

bool Logger::ConsoleEnabled() const noexcept
{
    return mOptions.environment == HostEnvironment::kDebug || mOptions.environment == HostEnvironment::kDevelop;
}

void Logger::OpenActiveFileLocked()
{
    if (!mOptions.logDirectory.empty())
    {
        std::error_code dirEc;
        (void) fs::create_directories(mOptions.logDirectory, dirEc);
    }
    const fs::path active = fs::path(mOptions.logDirectory) / kActiveLogFileName;
    mFile = std::fopen(active.c_str(), "ab");
    if (mFile == nullptr)
    {
        mFileBytes = 0;
        std::fprintf(stderr, "[dxh-log] cannot open %s: %s\n", active.c_str(), std::strerror(errno));
        return;
    }
    std::error_code sizeEc;
    const std::uintmax_t size = fs::file_size(active, sizeEc);
    mFileBytes                = sizeEc ? 0 : static_cast<std::size_t>(size);
}

void Logger::RotateThreadMain()
{
    std::unique_lock<std::mutex> lock(mMutex);
    while (!mStopRotate)
    {
        if (mRotateCv.wait_for(lock, mOptions.rotateInterval, [this] { return mStopRotate; }))
        {
            break;
        }
        RotateLocked(true);
    }
}

void Logger::RotateNow()
{
    std::lock_guard<std::mutex> lock(mMutex);
    RotateLocked(true);
}

void Logger::Flush()
{
    std::lock_guard<std::mutex> lock(mMutex);
    if (mFile != nullptr)
    {
        (void) std::fflush(mFile);
    }
    (void) std::fflush(stdout);
}

void Logger::RotateLocked(bool fromPeriodic)
{
    if (!mOptions.fileOutput || mOptions.logDirectory.empty())
    {
        return;
    }
    const fs::path dir(mOptions.logDirectory);
    const fs::path active = dir / kActiveLogFileName;

    std::error_code existsEc;
    const bool activeExists = fs::exists(active, existsEc);
    std::error_code sizeEc;
    const std::uintmax_t activeSize = activeExists ? fs::file_size(active, sizeEc) : 0;
    if (!activeExists || sizeEc || activeSize == 0)
    {
        // lumberjack Rotate() is a no-op when the current file is empty.
        return;
    }

    if (fromPeriodic && mOptions.maxBackups > 0)
    {
        // Go baseline rotateLog(): skip while the directory already holds
        // maxBackups/2+1 files so unsent logs are never overwritten.
        const std::size_t maxFileCount = static_cast<std::size_t>(mOptions.maxBackups / 2 + 1);
        std::size_t fileCount          = 0;
        std::error_code iterateEc;
        for (const auto & entry : fs::directory_iterator(dir, iterateEc))
        {
            std::error_code entryEc;
            if (entry.is_regular_file(entryEc))
            {
                ++fileCount;
            }
        }
        if (iterateEc || fileCount >= maxFileCount)
        {
            return;
        }
    }

    if (mFile != nullptr)
    {
        (void) std::fflush(mFile);
        (void) std::fclose(mFile);
        mFile      = nullptr;
        mFileBytes = 0;
    }

    fs::path backup;
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        backup = dir / (std::string(kBackupLogPrefix) + FormatBackupTimestamp(std::chrono::system_clock::now()) + kBackupLogSuffix);
        std::error_code backupEc;
        if (!fs::exists(backup, backupEc))
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::error_code renameEc;
    fs::rename(active, backup, renameEc);
    OpenActiveFileLocked();
    if (renameEc)
    {
        return;
    }
    PruneBackupsLocked();
}

void Logger::PruneBackupsLocked()
{
    const fs::path dir(mOptions.logDirectory);
    std::vector<std::pair<std::string, fs::path>> backups;
    std::error_code iterateEc;
    for (const auto & entry : fs::directory_iterator(dir, iterateEc))
    {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc))
        {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (IsBackupLogName(name))
        {
            backups.emplace_back(name, entry.path());
        }
    }
    if (iterateEc)
    {
        return;
    }
    // Backup names embed a fixed-width timestamp, so lexicographic order is
    // chronological order.
    std::sort(backups.begin(), backups.end(),
              [](const std::pair<std::string, fs::path> & left, const std::pair<std::string, fs::path> & right) {
                  return left.first < right.first;
              });

    if (mOptions.maxBackups > 0 && backups.size() > static_cast<std::size_t>(mOptions.maxBackups))
    {
        const std::size_t removeCount = backups.size() - static_cast<std::size_t>(mOptions.maxBackups);
        for (std::size_t index = 0; index < removeCount; ++index)
        {
            std::error_code removeEc;
            (void) fs::remove(backups[index].second, removeEc);
        }
        backups.erase(backups.begin(), backups.begin() + static_cast<std::ptrdiff_t>(removeCount));
    }

    if (mOptions.maxAge.count() > 0)
    {
        const auto now     = fs::file_time_type::clock::now();
        const auto maxAge  = std::chrono::duration_cast<fs::file_time_type::duration>(mOptions.maxAge);
        for (const auto & backup : backups)
        {
            std::error_code timeEc;
            const auto modified = fs::last_write_time(backup.second, timeEc);
            if (timeEc)
            {
                continue;
            }
            if (now - modified > maxAge)
            {
                std::error_code removeEc;
                (void) fs::remove(backup.second, removeEc);
            }
        }
    }
}

void Logger::Write(LogLevel level, const char * sourceFile, int sourceLine, std::string_view message)
{
    if (!IsLevelEnabled(level))
    {
        return;
    }
    const std::string caller = ShortCaller(sourceFile, sourceLine);
    WriteWithCaller(level, caller, message);
}

void Logger::WriteWithCaller(LogLevel level, std::string_view caller, std::string_view message)
{
    if (!IsLevelEnabled(level))
    {
        return;
    }
    const char * levelName = LogLevelName(level);
    const std::string timestamp = FormatLogTimestamp(std::chrono::system_clock::now());
    const std::string traceId(ThreadTraceId());

    std::lock_guard<std::mutex> lock(mMutex);

    if (mFile != nullptr)
    {
        std::string line;
        line.reserve(256 + message.size());
        line += "{\"level\":\"";
        line += levelName;
        line += "\",\"logTime\":\"";
        AppendJsonEscaped(line, timestamp);
        line += "\",\"caller\":\"";
        AppendJsonEscaped(line, caller);
        line += "\",\"content\":\"";
        AppendJsonEscaped(line, message);
        line += "\",\"hostSequence\":\"";
        AppendJsonEscaped(line, mOptions.hostSequence);
        line += "\",\"serviceId\":\"";
        AppendJsonEscaped(line, mOptions.serviceId);
        line += "\",\"traceId\":\"";
        AppendJsonEscaped(line, traceId);
        line += "\"}\n";

        if (mOptions.maxFileBytes > 0 && mFileBytes > 0 && mFileBytes + line.size() > mOptions.maxFileBytes)
        {
            RotateLocked(false);
        }
        if (mFile != nullptr)
        {
            const std::size_t written = std::fwrite(line.data(), 1, line.size(), mFile);
            mFileBytes += written;
            (void) std::fflush(mFile);
        }
    }

    if (ConsoleEnabled())
    {
        std::string line;
        line.reserve(128 + caller.size() + message.size());
        line += timestamp;
        line.push_back('\t');
        line += levelName;
        line.push_back('\t');
        line.append(caller.data(), caller.size());
        line.push_back('\t');
        line.append(message.data(), message.size());
        line.push_back('\n');
        (void) std::fwrite(line.data(), 1, line.size(), stdout);
        (void) std::fflush(stdout);
    }
}

Logger * DefaultLogger() noexcept
{
    return gDefaultLogger.load(std::memory_order_acquire);
}

void SetDefaultLogger(Logger * logger) noexcept
{
    gDefaultLogger.store(logger, std::memory_order_release);
}

Logger * LoggerForLevel(LogLevel level) noexcept
{
    Logger * logger = DefaultLogger();
    if (logger == nullptr || !logger->IsLevelEnabled(level))
    {
        return nullptr;
    }
    return logger;
}

void SetThreadTraceId(std::string traceId)
{
    gThreadTraceId = std::move(traceId);
}

std::string_view ThreadTraceId() noexcept
{
    return gThreadTraceId;
}

ScopedTraceId::ScopedTraceId(std::string traceId) : mPrevious(gThreadTraceId)
{
    gThreadTraceId = std::move(traceId);
}

ScopedTraceId::~ScopedTraceId()
{
    gThreadTraceId = std::move(mPrevious);
}

LogOptions MakeLogOptions(const HostConfig & hostConfig, const AppConfig & appConfig)
{
    LogOptions options;
    options.hostSequence = hostConfig.hostSequence;
    options.environment  = hostConfig.environment;
    if (appConfig.systemConfig.has_value())
    {
        options.reportLevels = appConfig.systemConfig->logReportLevels;
    }
    else
    {
        // No systemConfig section: fall back to the baseline's per-environment
        // embedded logReportLevels (Debug/Develop all five levels, Production
        // 2..5) instead of silently dropping every record.  An explicit
        // systemConfig with an empty list still means "no output", matching
        // slices.Contains on the Go side.
        if (hostConfig.environment == HostEnvironment::kProduction)
        {
            options.reportLevels = { 2, 3, 4, 5 };
        }
        else
        {
            options.reportLevels = { 1, 2, 3, 4, 5 };
        }
    }
    return options;
}

} // namespace dxh::platform
