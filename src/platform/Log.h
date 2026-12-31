/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * C++ port of the dxh.homekit.core logging scheme
 * (dxh.homekit.core/src/pkg/logs/log.go, upload_client.go):
 *
 *   - five levels, filtered by systemConfig.logReportLevels
 *     (1=Debug 2=Info 3=Warn 4=Error 5=Fatal); a level not present in the
 *     list is dropped before the message is formatted;
 *   - JSON-line file sink at <logDirectory>/log.log with the baseline's
 *     fields: level, logTime, caller, content, hostSequence, serviceId,
 *     traceId (lowercase level, ISO8601 local time with milliseconds and
 *     numeric offset);
 *   - human-readable console sink only in the Debug/Develop environments
 *     (never in Production);
 *   - lumberjack-style rotation: 10-minute periodic rotation to
 *     log-YYYY-MM-DDTHH-MM-SS.mmm.log (with the baseline's file-count
 *     guard maxBackups/2+1), 10 MB size rotation, 30 backups, 7 day max age;
 *   - HTTP log upload is a separate component: see LogUploader.h.
 *
 * Usage from any SDK-free source file:
 *
 *   DXH_LOG_INFO("endpoint %u restored for %s", endpoint, uid.c_str());
 *
 * The composition root (HostBridge::CreateFromEnvironment) installs the
 * process-wide default Logger and redirects Matter SDK ChipLog records into
 * it.  Until a Logger is installed (unit tests, or before the composition
 * root installs it) the macros expand to a no-op.  All Logger methods are
 * thread-safe.
 *
 * SDK-free: no connectedhomeip header may be included here.
 */

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "platform/HostConfig.h"

#if defined(__GNUC__) || defined(__clang__)
#define DXH_LOG_PRINTF_FORMAT(formatIndex, firstArgumentIndex) __attribute__((format(printf, formatIndex, firstArgumentIndex)))
#else
#define DXH_LOG_PRINTF_FORMAT(formatIndex, firstArgumentIndex)
#endif

namespace dxh::platform {

struct HostConfig;
struct AppConfig;

/// Level numbers match dxh.homekit.core's logReportLevels values
/// (1=Debug, 2=Info, 3=Warn, 4=Error, 5=Fatal).
enum class LogLevel : std::uint8_t
{
    kDebug = 1,
    kInfo  = 2,
    kWarn  = 3,
    kError = 4,
    kFatal = 5,
};

/// Lowercase JSON level name: "debug", "info", "warn", "error", "fatal".
const char * LogLevelName(LogLevel level) noexcept;

/// Defaults mirror dxh.homekit.core src/pkg/logs/log.go.
struct LogOptions
{
    /// Active file is <logDirectory>/log.log.  The repository .gitignore
    /// already ignores /logs/.
    std::string logDirectory = "./logs";

    /// serviceId JSON field.  The Go baseline used "dxh.homekit.core"; the
    /// matching value for this project is "dxh.matter.core".
    std::string serviceId = "dxh.matter.core";

    /// hostSequence JSON field (HostConfig k2 after decryption).
    std::string hostSequence;

    /// Console output is enabled only in Debug/Develop, like the Go baseline.
    HostEnvironment environment = HostEnvironment::kDebug;

    /// Enabled level numbers (systemConfig.logReportLevels).  Out-of-range
    /// values are ignored; an empty list drops every record.
    std::vector<int> reportLevels;

    /// Lumberjack rotation parameters from the Go baseline.
    std::size_t maxFileBytes = static_cast<std::size_t>(10) * 1024u * 1024u; ///< MaxSize 10 MB
    int maxBackups           = 30;                  ///< MaxBackups (<= 0: unlimited)
    std::chrono::hours maxAge{ 24 * 7 };            ///< MaxAge 7 days (0: never prune by age)
    std::chrono::seconds rotateInterval{ 600 };     ///< periodic rotation; 0 disables the rotation thread

    /// Test seam: when false the constructor neither creates directories and
    /// files nor starts the rotation thread.
    bool fileOutput = true;
};

/// Formats a printf-style log message.  The DXH_LOG_* macros call this only
/// after the level filter has accepted the record.
std::string FormatLogMessage(const char * format, ...) DXH_LOG_PRINTF_FORMAT(1, 2);

/// Writes a bootstrap line to stderr for the period before the process-wide
/// Logger is installed (configuration load, setup-passcode prep).  The JSON
/// log file cannot exist yet, so this is the only durable channel there.
/// Format: "[bootstrap] <timestamp> <message>\n".  Thread-safe.
void LogBootstrap(const char * format, ...) DXH_LOG_PRINTF_FORMAT(1, 2);

class Logger
{
public:
    explicit Logger(LogOptions options);
    ~Logger();

    Logger(const Logger &)             = delete;
    Logger & operator=(const Logger &) = delete;

    /// True when the level number is listed in LogOptions::reportLevels.
    bool IsLevelEnabled(LogLevel level) const noexcept;

    /// Writes one record, taking caller from sourceFile/sourceLine (trimmed
    /// to the last two path components, e.g. "platform/Log.cpp:42").
    void Write(LogLevel level, const char * sourceFile, int sourceLine, std::string_view message);

    /// Writes one record with an explicit caller label (used by the ChipLog
    /// redirect and by components that have no source location).
    void WriteWithCaller(LogLevel level, std::string_view caller, std::string_view message);

    /// Rotates the active file now (periodic-rotation rules: empty file and
    /// the maxBackups/2+1 file-count guard skip the rotation).  Thread-safe.
    void RotateNow();

    /// Flushes the active file and stdout.
    void Flush();

    const LogOptions & Options() const noexcept { return mOptions; }

private:
    void OpenActiveFileLocked();
    void RotateLocked(bool fromPeriodic);
    void PruneBackupsLocked();
    void RotateThreadMain();
    bool ConsoleEnabled() const noexcept;

    LogOptions mOptions;
    std::uint8_t mEnabledMask = 0;

    std::mutex mMutex;
    std::FILE * mFile = nullptr;
    std::size_t mFileBytes = 0;
    std::condition_variable mRotateCv;
    bool mStopRotate = false;
    std::thread mRotateThread;
};

/// Process-wide default logger installed by the composition root.  Thread-safe.
Logger * DefaultLogger() noexcept;
void SetDefaultLogger(Logger * logger) noexcept;
/// DefaultLogger() when `level` is enabled by it, otherwise nullptr.  The
/// DXH_LOG_* macros check this before formatting the message.
Logger * LoggerForLevel(LogLevel level) noexcept;

/// Installs a default logger for the scope and restores the previous one.
class ScopedDefaultLogger
{
public:
    explicit ScopedDefaultLogger(Logger * logger) noexcept : mPrevious(DefaultLogger()) { SetDefaultLogger(logger); }
    ~ScopedDefaultLogger() { SetDefaultLogger(mPrevious); }

    ScopedDefaultLogger(const ScopedDefaultLogger &)             = delete;
    ScopedDefaultLogger & operator=(const ScopedDefaultLogger &) = delete;

private:
    Logger * mPrevious;
};

/// Per-thread traceId copied into every JSON record written on this thread
/// (the Go baseline carries the same field in context.Context).  Empty by
/// default.
void SetThreadTraceId(std::string traceId);
std::string_view ThreadTraceId() noexcept;

/// Sets a thread traceId for the scope and restores the previous one.
class ScopedTraceId
{
public:
    explicit ScopedTraceId(std::string traceId);
    ~ScopedTraceId();

    ScopedTraceId(const ScopedTraceId &)             = delete;
    ScopedTraceId & operator=(const ScopedTraceId &) = delete;

private:
    std::string mPrevious;
};

/// Builds Logger options from the decrypted host config (hostSequence,
/// environment) and the application config (systemConfig.logReportLevels).
/// When AppConfig has no systemConfig section the baseline's per-environment
/// levels are used: Debug/Develop {1,2,3,4,5}, Production {2,3,4,5}.
LogOptions MakeLogOptions(const HostConfig & hostConfig, const AppConfig & appConfig);

#define DXH_LOG(level, ...)                                                                                            \
    do                                                                                                                 \
    {                                                                                                                  \
        ::dxh::platform::Logger * dxhLogLogger_ = ::dxh::platform::LoggerForLevel(::dxh::platform::LogLevel::level);   \
        if (dxhLogLogger_ != nullptr)                                                                                  \
        {                                                                                                              \
            dxhLogLogger_->Write(::dxh::platform::LogLevel::level, __FILE__, __LINE__,                                 \
                                 ::dxh::platform::FormatLogMessage(__VA_ARGS__));                                      \
        }                                                                                                              \
    } while (false)

#define DXH_LOG_DEBUG(...) DXH_LOG(kDebug, __VA_ARGS__)
#define DXH_LOG_INFO(...) DXH_LOG(kInfo, __VA_ARGS__)
#define DXH_LOG_WARN(...) DXH_LOG(kWarn, __VA_ARGS__)
#define DXH_LOG_ERROR(...) DXH_LOG(kError, __VA_ARGS__)
#define DXH_LOG_FATAL(...) DXH_LOG(kFatal, __VA_ARGS__)

} // namespace dxh::platform
