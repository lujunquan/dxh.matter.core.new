/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-free log uploader implementation; see LogUploader.h for the contract
 * and the dxh.homekit.core baseline mapping.
 */

#include "platform/LogUploader.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>
#include <vector>

#include "duwi/HttpClient.h"
#include "platform/AppConfig.h"
#include "platform/Log.h"

namespace dxh::platform {

namespace {

namespace fs = std::filesystem;

bool ReadFileContents(const fs::path & path, std::string & out)
{
    out.clear();
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        return false;
    }
    std::error_code sizeEc;
    const std::uintmax_t size = fs::file_size(path, sizeEc);
    if (!sizeEc && size > 0)
    {
        out.reserve(static_cast<std::size_t>(size));
    }
    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return !file.bad();
}

bool SendWithHttpClient(const LogUploaderOptions & options, const LogUploadRequest & request, std::string & error)
{
    duwi::HttpOptions http;
    http.connectTimeout = options.requestTimeout;
    http.writeTimeout   = options.requestTimeout;
    http.readTimeout    = options.requestTimeout;
    http.totalTimeout   = options.requestTimeout;

    duwi::HttpRequest message;
    message.method = "POST";
    message.url    = request.url;
    message.headers.push_back(duwi::HttpHeader{ "Content-Type", request.contentType });
    message.headers.push_back(duwi::HttpHeader{ "secretKey", request.secretKey });
    message.body = request.body;

    duwi::HttpClient client(http);
    const duwi::HttpResult result = client.Send(message);
    if (!result.ok())
    {
        error = result.error.ToString();
        return false;
    }
    if (result.response.statusCode != 200)
    {
        error = "HTTP " + std::to_string(result.response.statusCode);
        return false;
    }
    return true;
}

} // namespace

bool IsUploadableLogFileName(std::string_view name)
{
    std::string_view rest;
    if (name.rfind("log-", 0) == 0)
    {
        rest = name.substr(4);
    }
    else if (name.rfind("running-", 0) == 0)
    {
        rest = name.substr(8);
    }
    else
    {
        return false;
    }
    // YYYY-MM-DDTHH-MM-SS.mmm.log
    constexpr char kTemplate[] = "dddd-dd-ddTdd-dd-dd.ddd.log";
    if (rest.size() != sizeof(kTemplate) - 1)
    {
        return false;
    }
    for (std::size_t index = 0; index < rest.size(); ++index)
    {
        const char expected = kTemplate[index];
        const char actual   = rest[index];
        if (expected == 'd')
        {
            if (actual < '0' || actual > '9')
            {
                return false;
            }
        }
        else if (actual != expected)
        {
            return false;
        }
    }
    return true;
}

std::string BuildLogUploadBody(std::string_view fileName, std::string_view content)
{
    const std::string boundary(kLogUploadBoundary);
    std::string body;
    body.reserve(content.size() + 256);
    body += "--";
    body += boundary;
    body += "\r\n";
    body += "Content-Disposition: form-data; name=\"userfile\"; filename=\"duwihost_";
    body.append(fileName.data(), fileName.size());
    body += "\"\r\n";
    body += "Content-Type: application/octet-stream\r\n\r\n";
    body.append(content.data(), content.size());
    body += "\r\n--";
    body += boundary;
    body += "--\r\n";
    return body;
}

std::string BuildLogUploadUrl(const LogUploaderOptions & options)
{
    std::string base;
    if (options.serverIp.find("://") != std::string::npos)
    {
        base = options.serverIp;
    }
    else
    {
        base = "http://" + options.serverIp + ":" + std::to_string(options.port);
    }
    return base + "/logfileUpload?type=" + kLogUploadTypeQuery;
}

std::optional<LogUploaderOptions> MakeLogUploaderOptions(const AppConfig & appConfig)
{
    if (!appConfig.logHttpClientConfig.has_value())
    {
        return std::nullopt;
    }
    const LogHttpClientConfig & config = *appConfig.logHttpClientConfig;
    if (config.serverIp.empty() || config.port <= 0 || config.port > 65535)
    {
        return std::nullopt;
    }
    LogUploaderOptions options;
    options.serverIp  = config.serverIp;
    options.port      = config.port;
    options.secretKey = config.secretKey;
    return options;
}

LogUploader::LogUploader(LogUploaderOptions options) : mOptions(std::move(options)) {}

LogUploader::~LogUploader()
{
    Stop();
}

bool LogUploader::Start()
{
    bool expected = false;
    if (!mRunning.compare_exchange_strong(expected, true))
    {
        return true;
    }
    mStopRequested.store(false);
    try
    {
        mThread = std::thread(&LogUploader::ThreadMain, this);
    }
    catch (...)
    {
        mRunning.store(false);
        return false;
    }
    return true;
}

void LogUploader::Stop()
{
    mStopRequested.store(true);
    mStopCv.notify_all();
    if (mThread.joinable())
    {
        mThread.join();
    }
    mRunning.store(false);
}

void LogUploader::ThreadMain()
{
    const auto interval = mOptions.interval.count() > 0 ? mOptions.interval : std::chrono::milliseconds(60 * 1000);
    while (!mStopRequested.load())
    {
        (void) UploadOnce();
        if (WaitInterruptible(interval))
        {
            break;
        }
    }
}

bool LogUploader::WaitInterruptible(std::chrono::milliseconds duration)
{
    if (duration.count() <= 0)
    {
        return mStopRequested.load();
    }
    std::unique_lock<std::mutex> lock(mStateMutex);
    return mStopCv.wait_for(lock, duration, [this] { return mStopRequested.load(); });
}

void LogUploader::Warn(const std::string & message)
{
    if (mOptions.logger != nullptr)
    {
        mOptions.logger->WriteWithCaller(LogLevel::kWarn, "platform/LogUploader.cpp", message);
    }
}

bool LogUploader::SendRequest(const LogUploadRequest & request, std::string & error)
{
    if (mOptions.transport)
    {
        return mOptions.transport(request, error);
    }
    return SendWithHttpClient(mOptions, request, error);
}

bool LogUploader::SendWithRetries(const LogUploadRequest & request, std::string & error)
{
    const int maxTryCount = mOptions.maxTryCount > 0 ? mOptions.maxTryCount : 1;
    for (int attempt = 0; attempt < maxTryCount; ++attempt)
    {
        if (mStopRequested.load())
        {
            error = "stopped";
            return false;
        }
        std::string attemptError;
        if (SendRequest(request, attemptError))
        {
            error.clear();
            return true;
        }
        error = attemptError;
        Warn("log upload failed for " + request.fileName + ": " + attemptError);
        if (attempt + 1 < maxTryCount && WaitInterruptible(mOptions.retryDelay))
        {
            error = "stopped";
            return false;
        }
    }
    return false;
}

LogUploader::PassSummary LogUploader::UploadOnce()
{
    PassSummary summary;
    if (mOptions.serverIp.empty() || mOptions.logDirectory.empty())
    {
        return summary;
    }
    if (mOptions.serverIp.find("://") == std::string::npos && mOptions.port <= 0)
    {
        return summary;
    }

    std::vector<fs::path> candidates;
    std::error_code iterateEc;
    for (const auto & entry : fs::directory_iterator(mOptions.logDirectory, iterateEc))
    {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc))
        {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (IsUploadableLogFileName(name))
        {
            candidates.push_back(entry.path());
        }
    }
    if (iterateEc)
    {
        return summary;
    }
    // Oldest rotated file first; backup names sort chronologically.
    std::sort(candidates.begin(), candidates.end());

    for (const fs::path & path : candidates)
    {
        if (mStopRequested.load())
        {
            break;
        }
        const std::string fileName = path.filename().string();
        std::string content;
        if (!ReadFileContents(path, content))
        {
            // The file vanished (pruned or removed by another pass); skip it.
            std::error_code existsEc;
            if (!fs::exists(path, existsEc))
            {
                continue;
            }
            ++summary.failed;
            Warn("log upload skipped unreadable file " + fileName);
            continue;
        }
        if (content.empty())
        {
            std::error_code removeEc;
            if (fs::remove(path, removeEc) && !removeEc)
            {
                ++summary.removedEmpty;
            }
            continue;
        }

        LogUploadRequest request;
        request.url         = BuildLogUploadUrl(mOptions);
        request.secretKey   = mOptions.secretKey;
        request.fileName    = "duwihost_" + fileName;
        request.contentType = std::string("multipart/form-data; boundary=") + kLogUploadBoundary;
        request.body        = BuildLogUploadBody(fileName, content);

        std::string error;
        if (!SendWithRetries(request, error))
        {
            ++summary.failed;
            continue;
        }
        std::error_code removeEc;
        if (fs::remove(path, removeEc) && !removeEc)
        {
            ++summary.uploaded;
        }
        else
        {
            ++summary.failed;
            Warn("log upload succeeded but could not delete " + fileName);
        }
    }
    return summary;
}

} // namespace dxh::platform
