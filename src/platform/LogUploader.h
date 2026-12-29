/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * C++ port of the dxh.homekit.core log uploader
 * (dxh.homekit.core/src/pkg/logs/upload_client.go):
 *
 *   - every minute scans <logDirectory> for rotated log files named
 *     (log|running)-YYYY-MM-DDTHH-MM-SS.mmm.log (never the active log.log);
 *   - POSTs each file as multipart/form-data to
 *     http://<serverIp>:<port>/logfileUpload?type=hostRunningLog with the
 *     form part name "userfile" and filename "duwihost_<file>", plus the
 *     "secretKey" header from logHttpClientConfig;
 *   - retries a failed file up to 3 times with a 5 second delay and deletes
 *     the file after an HTTP 200 (or when the rotated file is empty).
 *
 * Deliberate differences from the Go baseline's wire bytes: the multipart
 * body uses CRLF line endings and a proper closing boundary
 * ("--<boundary>--"), and the filename part is the base name on every
 * platform (the Go baseline split on '\' only).
 *
 * SDK-free: no connectedhomeip header may be included here.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace dxh::platform {

class Logger;
struct AppConfig;

/// Multipart boundary used by the Go baseline upload_client.go.
constexpr char kLogUploadBoundary[]  = "ASSDFWDFBFWEFWWDF";
constexpr char kLogUploadTypeQuery[] = "hostRunningLog";

struct LogUploadRequest
{
    std::string url;         ///< http://<serverIp>:<port>/logfileUpload?type=hostRunningLog
    std::string secretKey;   ///< value of the "secretKey" request header (never logged)
    std::string fileName;    ///< multipart filename, "duwihost_<rotated file name>"
    std::string contentType; ///< "multipart/form-data; boundary=ASSDFWDFBFWEFWWDF"
    std::string body;        ///< multipart/form-data payload
};

/// Test seam: returns true only on HTTP 200; on failure `error` receives a
/// log-safe detail (never the secretKey).  Empty means the real transport
/// built on duwi::HttpClient.
using LogUploadTransport = std::function<bool(const LogUploadRequest & request, std::string & error)>;

struct LogUploaderOptions
{
    std::string logDirectory = "./logs";
    std::string serverIp;
    int port = 0;
    std::string secretKey;
    std::chrono::milliseconds interval{ 60 * 1000 };
    std::chrono::milliseconds retryDelay{ 5000 };
    int maxTryCount = 3;
    std::chrono::milliseconds requestTimeout{ 15000 };

    /// Optional logger for warning records; non-owning.
    Logger * logger = nullptr;
    /// Empty -> default duwi::HttpClient transport.
    LogUploadTransport transport;
};

/// True for the rotated names the uploader accepts:
/// (log|running)-YYYY-MM-DDTHH-MM-SS.mmm.log.
bool IsUploadableLogFileName(std::string_view name);

/// Builds the multipart/form-data body for one rotated file.
std::string BuildLogUploadBody(std::string_view fileName, std::string_view content);

/// Builds http://<serverIp>:<port>/logfileUpload?type=hostRunningLog.  A
/// serverIp that already contains a scheme is used verbatim.
std::string BuildLogUploadUrl(const LogUploaderOptions & options);

/// Fills uploader options from AppConfig::logHttpClientConfig; nullopt when
/// the section is missing or serverIp/port are unusable.
std::optional<LogUploaderOptions> MakeLogUploaderOptions(const AppConfig & appConfig);

class LogUploader
{
public:
    struct PassSummary
    {
        std::size_t uploaded     = 0; ///< files sent and deleted
        std::size_t failed       = 0; ///< files left on disk after maxTryCount attempts
        std::size_t removedEmpty = 0; ///< empty rotated files deleted without a request
    };

    explicit LogUploader(LogUploaderOptions options);
    ~LogUploader();

    LogUploader(const LogUploader &)             = delete;
    LogUploader & operator=(const LogUploader &) = delete;

    /// Starts the background thread (first pass immediately, then every
    /// `interval`).  Returns false when the thread cannot be created.
    bool Start();
    /// Requests the thread to stop and joins it.  Idempotent.
    void Stop();
    bool IsRunning() const noexcept { return mRunning.load(); }

    /// Runs one scan/upload pass synchronously on the calling thread.
    PassSummary UploadOnce();

private:
    void ThreadMain();
    bool WaitInterruptible(std::chrono::milliseconds duration);
    bool SendRequest(const LogUploadRequest & request, std::string & error);
    bool SendWithRetries(const LogUploadRequest & request, std::string & error);
    void Warn(const std::string & message);

    LogUploaderOptions mOptions;
    std::atomic<bool> mRunning{ false };
    std::atomic<bool> mStopRequested{ false };
    std::mutex mStateMutex;
    std::condition_variable mStopCv;
    std::thread mThread;
};

} // namespace dxh::platform
