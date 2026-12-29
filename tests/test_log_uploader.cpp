/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for src/platform/LogUploader.h/.cpp (ported from
 * dxh.homekit.core src/pkg/logs/upload_client.go):
 *   - rotated file name matching and multipart body construction
 *   - config mapping from AppConfig::logHttpClientConfig
 *   - one upload pass: selection, delete-after-200, retry/failure behaviour
 *   - background Start()/Stop()
 *   - one end-to-end pass through the real duwi::HttpClient against a
 *     loopback HTTP server (127.0.0.1, port 0)
 *
 * All keys below are fake test values; no real DUWI host or credential is
 * used.  Needs OpenSSL libssl+libcrypto and pthread (duwi::HttpClient).
 *
 * Build (repository root):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_log_uploader.cpp src/platform/LogUploader.cpp \
 *       src/platform/Log.cpp src/duwi/HttpClient.cpp src/duwi/Url.cpp \
 *       src/duwi/NetInternal.cpp -lssl -lcrypto -pthread \
 *       -o out/tests/dxh-log-uploader-tests
 *   out/tests/dxh-log-uploader-tests
 *
 * This suite is wired into tests/run_host_tests.sh.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "platform/AppConfig.h"
#include "platform/Log.h"
#include "platform/LogUploader.h"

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
using dxh::platform::LogHttpClientConfig;
using dxh::platform::LogUploadRequest;
using dxh::platform::LogUploader;
using dxh::platform::LogUploaderOptions;

std::atomic<int> gTempCounter{ 0 };

class TempDir
{
public:
    TempDir()
    {
        const int id = gTempCounter.fetch_add(1);
        mPath        = fs::temp_directory_path() /
                ("dxh-logup-test-" + std::to_string(static_cast<long>(::getpid())) + "-" + std::to_string(id));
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

void WriteFile(const fs::path & path, const std::string & content)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string Lower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

/// Accepts exactly one HTTP request on 127.0.0.1:0, captures its raw bytes
/// and answers with the given status code and an empty body.
class OneShotHttpServer
{
public:
    explicit OneShotHttpServer(int status) : mStatus(status) {}
    ~OneShotHttpServer() { Stop(); }
    OneShotHttpServer(const OneShotHttpServer &)             = delete;
    OneShotHttpServer & operator=(const OneShotHttpServer &) = delete;

    bool Start()
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
        {
            return false;
        }
        const int one = 1;
        (void) ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in address{};
        address.sin_family      = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port        = 0;
        if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(fd, 1) != 0)
        {
            ::close(fd);
            return false;
        }
        socklen_t length = sizeof(address);
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) != 0)
        {
            ::close(fd);
            return false;
        }
        mListenFd = fd;
        mPort     = ntohs(address.sin_port);
        mThread   = std::thread([this] { Serve(); });
        return true;
    }

    void Stop()
    {
        if (mListenFd >= 0)
        {
            (void) ::shutdown(mListenFd, SHUT_RDWR);
            ::close(mListenFd);
            mListenFd = -1;
        }
        if (mThread.joinable())
        {
            mThread.join();
        }
    }

    int Port() const { return static_cast<int>(mPort); }

    std::string Request()
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mRequest;
    }

private:
    void Serve()
    {
        const int client = ::accept(mListenFd, nullptr, nullptr);
        if (client < 0)
        {
            return;
        }
        std::string data;
        char buffer[4096];
        std::size_t headerEnd = std::string::npos;
        std::size_t contentLength = 0;
        bool contentLengthKnown   = false;
        while (true)
        {
            const ssize_t received = ::recv(client, buffer, sizeof(buffer), 0);
            if (received <= 0)
            {
                break;
            }
            data.append(buffer, static_cast<std::size_t>(received));
            if (headerEnd == std::string::npos)
            {
                headerEnd = data.find("\r\n\r\n");
                if (headerEnd != std::string::npos)
                {
                    const std::string head = Lower(data.substr(0, headerEnd));
                    const std::size_t pos  = head.find("content-length:");
                    if (pos != std::string::npos)
                    {
                        contentLength      = static_cast<std::size_t>(std::strtoul(head.c_str() + pos + 15, nullptr, 10));
                        contentLengthKnown = true;
                    }
                }
            }
            if (headerEnd != std::string::npos && (!contentLengthKnown || data.size() >= headerEnd + 4 + contentLength))
            {
                break;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mRequest = data;
        }
        std::string response = "HTTP/1.1 " + std::to_string(mStatus) + " Status\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        const ssize_t ignored = ::send(client, response.data(), response.size(), 0);
        (void) ignored;
        ::close(client);
    }

    int mStatus = 200;
    int mListenFd = -1;
    std::uint16_t mPort = 0;
    std::thread mThread;
    std::mutex mMutex;
    std::string mRequest;
};

LogUploaderOptions TestOptions(const TempDir & dir)
{
    LogUploaderOptions options;
    options.logDirectory = dir.Path().string();
    options.serverIp     = "127.0.0.1";
    options.port         = 6170;
    options.secretKey    = "fake-log-upload-key";
    options.interval     = std::chrono::milliseconds(60 * 1000);
    options.retryDelay   = std::chrono::milliseconds(5);
    options.maxTryCount  = 3;
    return options;
}

void TestFileNameMatcher()
{
    CHECK(dxh::platform::IsUploadableLogFileName("log-2024-07-19T09-31-35.600.log"));
    CHECK(dxh::platform::IsUploadableLogFileName("running-2024-07-19T09-31-35.600.log"));
    CHECK(!dxh::platform::IsUploadableLogFileName("log.log"));
    CHECK(!dxh::platform::IsUploadableLogFileName(""));
    CHECK(!dxh::platform::IsUploadableLogFileName("log-2024-07-19T09-31-35.60.log"));
    CHECK(!dxh::platform::IsUploadableLogFileName("log-2024-07-19T09-31-35.600.txt"));
    CHECK(!dxh::platform::IsUploadableLogFileName("beta-2024-07-19T09-31-35.600.log"));
    CHECK(!dxh::platform::IsUploadableLogFileName("log-abcd-07-19T09-31-35.600.log"));
    CHECK(!dxh::platform::IsUploadableLogFileName("log-2024-07-19T09-31-35.600.log.bak"));
    CHECK(!dxh::platform::IsUploadableLogFileName("running-2024-07-19T09-31-35.600"));
}

void TestBodyAndUrl()
{
    const std::string body = dxh::platform::BuildLogUploadBody("log-2024-07-19T09-31-35.600.log", "{\"content\":\"hi\"}\n");
    const std::string boundary = dxh::platform::kLogUploadBoundary;
    CHECK(body.rfind("--" + boundary + "\r\n", 0) == 0);
    CHECK(body.find("Content-Disposition: form-data; name=\"userfile\"; filename=\"duwihost_log-2024-07-19T09-31-35.600.log\"\r\n") !=
          std::string::npos);
    CHECK(body.find("Content-Type: application/octet-stream\r\n\r\n") != std::string::npos);
    CHECK(body.find("{\"content\":\"hi\"}\n") != std::string::npos);
    const std::string closing = "\r\n--" + boundary + "--\r\n";
    CHECK(body.size() >= closing.size() && body.compare(body.size() - closing.size(), closing.size(), closing) == 0);

    LogUploaderOptions options = TestOptions(TempDir());
    CHECK(dxh::platform::BuildLogUploadUrl(options) == "http://127.0.0.1:6170/logfileUpload?type=hostRunningLog");
    options.serverIp = "https://log.fake.invalid:8443";
    CHECK(dxh::platform::BuildLogUploadUrl(options) == "https://log.fake.invalid:8443/logfileUpload?type=hostRunningLog");
}

void TestMakeOptions()
{
    AppConfig appConfig;
    LogHttpClientConfig config;
    config.serverIp  = "10.0.0.5";
    config.port      = 6170;
    config.secretKey = "fake-secret";
    appConfig.logHttpClientConfig = config;

    const std::optional<LogUploaderOptions> options = dxh::platform::MakeLogUploaderOptions(appConfig);
    CHECK(options.has_value());
    if (options.has_value())
    {
        CHECK(options->serverIp == "10.0.0.5");
        CHECK(options->port == 6170);
        CHECK(options->secretKey == "fake-secret");
        CHECK(options->interval == std::chrono::seconds(60));
        CHECK(options->maxTryCount == 3);
        CHECK(options->retryDelay == std::chrono::milliseconds(5000));
        CHECK(options->requestTimeout == std::chrono::milliseconds(15000));
        CHECK(options->logDirectory == "./logs");
    }

    AppConfig missing;
    CHECK(!dxh::platform::MakeLogUploaderOptions(missing).has_value());

    AppConfig badPort = appConfig;
    badPort.logHttpClientConfig->port = 0;
    CHECK(!dxh::platform::MakeLogUploaderOptions(badPort).has_value());

    AppConfig emptyIp = appConfig;
    emptyIp.logHttpClientConfig->serverIp.clear();
    CHECK(!dxh::platform::MakeLogUploaderOptions(emptyIp).has_value());
}

void TestUploadOnceSelectionAndDelete()
{
    TempDir dir;
    const std::string rotatedName = "log-2024-07-19T09-31-35.600.log";
    WriteFile(dir.Path() / rotatedName, "rotated-content\n");
    WriteFile(dir.Path() / "log.log", "active-content\n");
    WriteFile(dir.Path() / "notes.txt", "not-a-log\n");

    LogUploaderOptions options = TestOptions(dir);
    std::vector<LogUploadRequest> requests;
    options.transport = [&requests](const LogUploadRequest & request, std::string & error) {
        requests.push_back(request);
        error.clear();
        return true;
    };
    LogUploader uploader(options);
    const LogUploader::PassSummary summary = uploader.UploadOnce();

    CHECK(summary.uploaded == 1);
    CHECK(summary.failed == 0);
    CHECK(!fs::exists(dir.Path() / rotatedName));
    CHECK(fs::exists(dir.Path() / "log.log"));
    CHECK(fs::exists(dir.Path() / "notes.txt"));
    CHECK(requests.size() == 1);
    if (requests.size() == 1)
    {
        CHECK(requests[0].url == "http://127.0.0.1:6170/logfileUpload?type=hostRunningLog");
        CHECK(requests[0].secretKey == "fake-log-upload-key");
        CHECK(requests[0].fileName == "duwihost_" + rotatedName);
        CHECK(requests[0].contentType == "multipart/form-data; boundary=ASSDFWDFBFWEFWWDF");
        CHECK(requests[0].body.find("filename=\"duwihost_" + rotatedName + "\"") != std::string::npos);
        CHECK(requests[0].body.find("rotated-content\n") != std::string::npos);
    }
}

void TestRetryAndFailure()
{
    TempDir dir;
    const std::string rotatedName = "running-2024-07-19T09-31-35.600.log";
    WriteFile(dir.Path() / rotatedName, "payload\n");

    LogUploaderOptions options = TestOptions(dir);
    int calls                  = 0;
    options.transport          = [&calls](const LogUploadRequest & request, std::string & error) {
        (void) request;
        ++calls;
        if (calls < 3)
        {
            error = "temporary failure";
            return false;
        }
        error.clear();
        return true;
    };
    LogUploader uploader(options);
    const LogUploader::PassSummary summary = uploader.UploadOnce();
    CHECK(summary.uploaded == 1);
    CHECK(calls == 3);
    CHECK(!fs::exists(dir.Path() / rotatedName));

    WriteFile(dir.Path() / rotatedName, "payload\n");
    LogUploaderOptions failing = TestOptions(dir);
    failing.maxTryCount        = 2;
    int failCalls              = 0;
    failing.transport          = [&failCalls](const LogUploadRequest & request, std::string & error) {
        (void) request;
        ++failCalls;
        error = "boom";
        return false;
    };
    LogUploader failUploader(failing);
    const LogUploader::PassSummary failed = failUploader.UploadOnce();
    CHECK(failed.uploaded == 0);
    CHECK(failed.failed == 1);
    CHECK(failCalls == 2);
    CHECK(fs::exists(dir.Path() / rotatedName));

    // An empty rotated file is removed without any HTTP request.
    WriteFile(dir.Path() / rotatedName, "");
    int emptyCalls = 0;
    LogUploaderOptions emptyOptions = TestOptions(dir);
    emptyOptions.transport          = [&emptyCalls](const LogUploadRequest & request, std::string & error) {
        (void) request;
        (void) error;
        ++emptyCalls;
        return true;
    };
    LogUploader emptyUploader(emptyOptions);
    const LogUploader::PassSummary emptySummary = emptyUploader.UploadOnce();
    CHECK(emptySummary.removedEmpty == 1);
    CHECK(emptySummary.uploaded == 0);
    CHECK(emptyCalls == 0);
    CHECK(!fs::exists(dir.Path() / rotatedName));
}

void TestBackgroundThread()
{
    TempDir dir;
    const std::string rotatedName = "log-2024-07-19T09-31-35.601.log";
    WriteFile(dir.Path() / rotatedName, "background\n");

    LogUploaderOptions options = TestOptions(dir);
    options.interval           = std::chrono::milliseconds(30);
    std::atomic<int> calls{ 0 };
    options.transport = [&calls](const LogUploadRequest & request, std::string & error) {
        (void) request;
        error.clear();
        ++calls;
        return true;
    };
    LogUploader uploader(options);
    CHECK(!uploader.IsRunning());
    CHECK(uploader.Start());
    CHECK(uploader.IsRunning());
    CHECK(uploader.Start()); // idempotent

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (fs::exists(dir.Path() / rotatedName) && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(!fs::exists(dir.Path() / rotatedName));
    CHECK(calls.load() >= 1);

    uploader.Stop();
    CHECK(!uploader.IsRunning());
    uploader.Stop(); // idempotent
}

void TestHttpClientEndToEnd()
{
    OneShotHttpServer server(200);
    CHECK(server.Start());
    if (server.Port() <= 0)
    {
        return;
    }

    TempDir dir;
    const std::string rotatedName = "log-2024-07-19T09-31-35.602.log";
    WriteFile(dir.Path() / rotatedName, "e2e-content\n");

    LogUploaderOptions options = TestOptions(dir);
    options.port               = server.Port();
    options.secretKey          = "fake-e2e-secret";
    options.requestTimeout     = std::chrono::seconds(2);
    LogUploader uploader(options);
    const LogUploader::PassSummary summary = uploader.UploadOnce();
    CHECK(summary.uploaded == 1);
    CHECK(summary.failed == 0);
    CHECK(!fs::exists(dir.Path() / rotatedName));

    server.Stop();
    const std::string request = server.Request();
    const std::string lowered = Lower(request);
    CHECK(request.rfind("POST /logfileUpload?type=hostRunningLog HTTP/1.1\r\n", 0) == 0);
    CHECK(lowered.find("\r\nsecretkey: fake-e2e-secret\r\n") != std::string::npos);
    CHECK(lowered.find("\r\ncontent-type: multipart/form-data; boundary=assdfwdfbfwefwwdf\r\n") != std::string::npos);
    CHECK(request.find("filename=\"duwihost_" + rotatedName + "\"") != std::string::npos);
    CHECK(request.find("e2e-content\n") != std::string::npos);

    // Non-200 answers count as failures and leave the file on disk.
    OneShotHttpServer failingServer(500);
    CHECK(failingServer.Start());
    if (failingServer.Port() <= 0)
    {
        return;
    }
    WriteFile(dir.Path() / rotatedName, "e2e-content\n");
    LogUploaderOptions failOptions = TestOptions(dir);
    failOptions.port               = failingServer.Port();
    failOptions.requestTimeout     = std::chrono::seconds(2);
    failOptions.maxTryCount        = 1;
    LogUploader failUploader(failOptions);
    const LogUploader::PassSummary failed = failUploader.UploadOnce();
    CHECK(failed.uploaded == 0);
    CHECK(failed.failed == 1);
    CHECK(fs::exists(dir.Path() / rotatedName));
    failingServer.Stop();
    const std::string failRequest = Lower(failingServer.Request());
    CHECK(failRequest.rfind("post /logfileupload?type=hostrunninglog", 0) == 0);
}

} // namespace

int main()
{
    TestFileNameMatcher();
    TestBodyAndUrl();
    TestMakeOptions();
    TestUploadOnceSelectionAndDelete();
    TestRetryAndFailure();
    TestBackgroundThread();
    TestHttpClientEndToEnd();

    std::printf("log uploader tests: %d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
