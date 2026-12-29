/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the DUWI cloud API port (src/duwi/CloudApi.h/.cpp) and
 * its generic JSON value (src/duwi/JsonValue.h/.cpp).
 *
 * Everything runs against a tiny std::thread HTTP server bound to
 * 127.0.0.1:0 (a random free port).  No real DUWI host is contacted and all
 * app keys / secrets / tokens / codes below are FAKE test values.  The
 * server records each request (method, raw target, headers, body) and
 * replays scripted JSON responses.
 *
 * Coverage:
 *   - JsonValue: all JSON types, strict parse errors, strings/unicode,
 *     object insertion order, numeric text preservation (no double
 *     round-trip), int64 boundary values, double round trip, pretty print.
 *   - HostLogin wire bytes: URL, body field order, authCode, appkey/time/
 *     appVersion/clientVersion/clientModel/sign headers, no accessToken,
 *     Content-Type, randomCode/time injection, success and outcome mapping
 *     (11009/14000/14001/15002/unknown), transport errors.
 *   - GetDevices: URL + Go url.Values.Encode query, raw-value GET signature,
 *     accessToken header, device field parsing, arbitrary Device.value
 *     preservation (bool/number/string/array/object/null), remote learn for
 *     9-002 devices, malformed response protection.
 *   - GetDeviceGroups, GetRemoteLearnInfo.
 *   - Batch command bodies for device and deviceGroup.
 *   - 10005 -> PUT /account/token -> retry; 10006 -> HostLogin -> retry;
 *     10006 produced by /account/token; retry limit = 3; local expiry checks;
 *     a HostLogin that changes houseNo is reflected in the retried query.
 *   - Injected transport seam, default randomCode shape, trailing slash URL.
 *
 * Build (C++17; OpenSSL libssl+libcrypto, pthread):
 *
 *   macOS (Homebrew OpenSSL):
 *     c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *         tests/test_cloud_api.cpp \
 *         src/duwi/CloudApi.cpp src/duwi/JsonValue.cpp \
 *         src/duwi/Signatures.cpp src/duwi/Json.cpp src/duwi/Crypto.cpp \
 *         src/duwi/HttpClient.cpp src/duwi/Url.cpp src/duwi/NetInternal.cpp \
 *         -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *         -lssl -lcrypto -pthread -o out/tests/dxh-cloud-api-tests
 *
 *   Linux (OpenSSL in the default include/library path):
 *     c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *         tests/test_cloud_api.cpp \
 *         src/duwi/CloudApi.cpp src/duwi/JsonValue.cpp \
 *         src/duwi/Signatures.cpp src/duwi/Json.cpp src/duwi/Crypto.cpp \
 *         src/duwi/HttpClient.cpp src/duwi/Url.cpp src/duwi/NetInternal.cpp \
 *         -lssl -lcrypto -pthread -o out/tests/dxh-cloud-api-tests
 *
 * The test prints "<n> checks, <m> failure(s)" and exits non-zero on failure.
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "duwi/CloudApi.h"
#include "duwi/Crypto.h"
#include "duwi/HttpClient.h"
#include "duwi/Json.h"
#include "duwi/JsonValue.h"
#include "duwi/Signatures.h"

namespace {

using dxh::duwi::CloudApi;
using dxh::duwi::CloudApiOptions;
using dxh::duwi::CloudErrorKind;
using dxh::duwi::CloudResult;
using dxh::duwi::HostLoginOutcome;
using dxh::duwi::HostLoginResult;
using dxh::duwi::JsonValue;

// ---------------------------------------------------------------------------
// check harness
// ---------------------------------------------------------------------------

std::atomic<int> gChecks{ 0 };
std::atomic<int> gFailures{ 0 };

void Check(bool condition, const char * expression, const char * file, int line)
{
    gChecks.fetch_add(1);
    if (!condition)
    {
        gFailures.fetch_add(1);
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

void CheckEqStr(std::string_view actual, std::string_view expected, const char * expression, const char * file, int line)
{
    gChecks.fetch_add(1);
    if (actual == expected)
    {
        return;
    }
    gFailures.fetch_add(1);
    std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %s\n  expected: %s\n", file, line, expression, std::string(actual).c_str(),
                 std::string(expected).c_str());
}

void CheckEqInt(long long actual, long long expected, const char * expression, const char * file, int line)
{
    gChecks.fetch_add(1);
    if (actual == expected)
    {
        return;
    }
    gFailures.fetch_add(1);
    std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %lld\n  expected: %lld\n", file, line, expression, actual, expected);
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)
#define CHECK_EQ_STR(actual, expected) CheckEqStr((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)
#define CHECK_EQ_INT(actual, expected)                                                                                             \
    CheckEqInt(static_cast<long long>(actual), static_cast<long long>(expected), #actual " == " #expected, __FILE__, __LINE__)

// ---------------------------------------------------------------------------
// small ASCII helpers
// ---------------------------------------------------------------------------

char LowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool EqualsAsciiIgnoreCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (LowerAscii(a[i]) != LowerAscii(b[i]))
        {
            return false;
        }
    }
    return true;
}

std::string TrimOws(std::string_view text)
{
    std::size_t begin = 0;
    std::size_t end   = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t'))
    {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t'))
    {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

// ---------------------------------------------------------------------------
// loopback HTTP test server (127.0.0.1:0, one accept-loop thread)
// ---------------------------------------------------------------------------

struct CapturedRequest
{
    std::string method;
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::string Header(std::string_view name) const
    {
        for (const auto & header : headers)
        {
            if (EqualsAsciiIgnoreCase(header.first, name))
            {
                return TrimOws(header.second);
            }
        }
        return std::string();
    }

    bool HasHeader(std::string_view name) const
    {
        for (const auto & header : headers)
        {
            if (EqualsAsciiIgnoreCase(header.first, name))
            {
                return true;
            }
        }
        return false;
    }

    std::string Path() const
    {
        const std::size_t question = target.find('?');
        return question == std::string::npos ? target : target.substr(0, question);
    }

    std::string Query() const
    {
        const std::size_t question = target.find('?');
        return question == std::string::npos ? std::string() : target.substr(question + 1);
    }
};

class LoopbackServer
{
public:
    LoopbackServer() = default;
    ~LoopbackServer() { Stop(); }
    LoopbackServer(const LoopbackServer &)             = delete;
    LoopbackServer & operator=(const LoopbackServer &) = delete;

    bool Start()
    {
        if (mListenFd >= 0)
        {
            return true;
        }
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
        if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(fd, 16) != 0)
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
        mPort     = ntohs(address.sin_port);
        mListenFd = fd;
        mThread   = std::thread([this] { AcceptLoop(); });
        return true;
    }

    void Stop()
    {
        mStop.store(true);
        if (mThread.joinable())
        {
            mThread.join();
        }
        if (mListenFd >= 0)
        {
            ::close(mListenFd);
            mListenFd = -1;
        }
    }

    void Enqueue(std::string body)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mReplies.push_back(Reply{ 200, std::move(body) });
    }

    void EnqueueStatus(int status, std::string body)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mReplies.push_back(Reply{ status, std::move(body) });
    }

    std::vector<CapturedRequest> Requests() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mRequests;
    }

    std::size_t RequestCount() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mRequests.size();
    }

    std::string BaseUrl() const { return "http://127.0.0.1:" + std::to_string(static_cast<unsigned>(mPort)) + "/smarthome/v1"; }

private:
    struct Reply
    {
        int status = 200;
        std::string body;
    };

    static bool RecvChunk(int fd, std::string & buffer)
    {
        char chunk[4096];
        const ssize_t received = ::recv(fd, chunk, sizeof(chunk), 0);
        if (received <= 0)
        {
            return false;
        }
        buffer.append(chunk, static_cast<std::size_t>(received));
        return true;
    }

    static bool ReadRequest(int fd, CapturedRequest & request)
    {
        std::string buffer;
        std::size_t headEnd = std::string::npos;
        while ((headEnd = buffer.find("\r\n\r\n")) == std::string::npos)
        {
            if (!RecvChunk(fd, buffer) || buffer.size() > 256 * 1024)
            {
                return false;
            }
        }

        const std::string head         = buffer.substr(0, headEnd);
        std::string body               = buffer.substr(headEnd + 4);
        const std::size_t firstLineEnd = head.find("\r\n");
        const std::string firstLine    = head.substr(0, firstLineEnd == std::string::npos ? head.size() : firstLineEnd);
        const std::size_t firstSpace   = firstLine.find(' ');
        const std::size_t secondSpace  = firstSpace == std::string::npos ? std::string::npos : firstLine.find(' ', firstSpace + 1);
        if (firstSpace == std::string::npos || secondSpace == std::string::npos)
        {
            return false;
        }
        request.method = firstLine.substr(0, firstSpace);
        request.target = firstLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);

        std::size_t pos = firstLineEnd == std::string::npos ? head.size() : firstLineEnd + 2;
        while (pos < head.size())
        {
            const std::size_t next  = head.find("\r\n", pos);
            const std::string line  = head.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos)
            {
                request.headers.emplace_back(line.substr(0, colon), TrimOws(line.substr(colon + 1)));
            }
            if (next == std::string::npos)
            {
                break;
            }
            pos = next + 2;
        }

        std::string lengthText;
        for (const auto & header : request.headers)
        {
            if (EqualsAsciiIgnoreCase(header.first, "content-length"))
            {
                lengthText = TrimOws(header.second);
            }
        }
        std::size_t contentLength = 0;
        if (!lengthText.empty())
        {
            contentLength = static_cast<std::size_t>(std::strtoull(lengthText.c_str(), nullptr, 10));
        }
        while (body.size() < contentLength)
        {
            if (!RecvChunk(fd, body))
            {
                return false;
            }
        }
        request.body = body.substr(0, contentLength);
        return true;
    }

    void HandleConnection(int fd)
    {
        timeval timeout{};
        timeout.tv_sec  = 5;
        timeout.tv_usec = 0;
        (void) ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        (void) ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
        const int one = 1;
        (void) ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        CapturedRequest request;
        if (!ReadRequest(fd, request))
        {
            return;
        }

        Reply reply;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mRequests.push_back(request);
            if (!mReplies.empty())
            {
                reply = std::move(mReplies.front());
                mReplies.pop_front();
            }
            else
            {
                reply.status = 500;
                reply.body   = "{\"code\":\"99999\",\"message\":\"unexpected test request\"}";
            }
        }

        std::string response = "HTTP/1.1 " + std::to_string(reply.status) + " ";
        response += reply.status == 200 ? "OK" : "Error";
        response += "\r\nContent-Type: application/json; charset=UTF-8\r\n";
        response += "Content-Length: " + std::to_string(reply.body.size()) + "\r\n";
        response += "Connection: close\r\n\r\n";
        response += reply.body;

        std::size_t offset = 0;
        while (offset < response.size())
        {
            int flags = 0;
#ifdef MSG_NOSIGNAL
            flags = MSG_NOSIGNAL;
#endif
            const ssize_t sent = ::send(fd, response.data() + offset, response.size() - offset, flags);
            if (sent <= 0)
            {
                break;
            }
            offset += static_cast<std::size_t>(sent);
        }
    }

    void AcceptLoop()
    {
        while (!mStop.load())
        {
            pollfd descriptor{};
            descriptor.fd     = mListenFd;
            descriptor.events = POLLIN;
            const int rc      = ::poll(&descriptor, 1, 50);
            if (rc <= 0)
            {
                continue;
            }
            const int fd = ::accept(mListenFd, nullptr, nullptr);
            if (fd < 0)
            {
                continue;
            }
            HandleConnection(fd);
            ::close(fd);
        }
    }

    int mListenFd       = -1;
    std::uint16_t mPort = 0;
    std::atomic<bool> mStop{ false };
    std::thread mThread;
    mutable std::mutex mMutex;
    std::deque<Reply> mReplies;
    std::vector<CapturedRequest> mRequests;
};

// ---------------------------------------------------------------------------
// fixed fake credentials (NOT production values) and response helpers
// ---------------------------------------------------------------------------

constexpr const char * kAppKey          = "TEST-APPKEY-0001";
constexpr const char * kAppSecret       = "TEST-APPSECRET-0001";
constexpr const char * kAppVersion      = "9.9.9-test";
constexpr const char * kClientVersion   = "8.8.8-test";
constexpr const char * kClientModel     = "TEST-MODEL";
constexpr const char * kHostSequence    = "HOST SEQ/1+";
constexpr const char * kHostSecret      = "TEST-HOST-SECRET-0001";
constexpr const char * kHouseNo         = "HOUSE 1&x=2";
constexpr const char * kFixedRandomCode = "Ab3dE9xQ";

constexpr std::int64_t kNowMs   = 1700000000123LL;
constexpr const char * kNowText = "1700000000123";

constexpr const char * kAccess1      = "ACCESS-TOKEN-1";
constexpr const char * kRefresh1     = "REFRESH-TOKEN-1";
constexpr const char * kAccess2      = "ACCESS-TOKEN-2";
constexpr const char * kRefresh2     = "REFRESH-TOKEN-2";
constexpr const char * kAccess3      = "ACCESS-TOKEN-3";
constexpr const char * kRefresh3     = "REFRESH-TOKEN-3";
constexpr const char * kFutureExpiry = "2999-12-31 23:59:59";
constexpr const char * kPastExpiry   = "2000-01-01 00:00:00";

// Go url.Values.Encode of {houseNo: "HOUSE 1&x=2", routeNum: "1",
// terminalSequence: "HOST SEQ/1+"} (keys sorted; QueryEscape each key/value).
constexpr const char * kDeviceQuery = "houseNo=HOUSE+1%26x%3D2&routeNum=1&terminalSequence=HOST+SEQ%2F1%2B";

std::string LoginSuccessBody(std::string_view accessToken, std::string_view accessExpire, std::string_view refreshToken,
                             std::string_view refreshExpire, std::string_view houseNo, std::string_view lanSecretKey = "LAN-KEY-1")
{
    using dxh::duwi::JsonQuote;
    return "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"accessToken\":" + JsonQuote(accessToken) +
        ",\"accessTokenExpireTime\":" + JsonQuote(accessExpire) + ",\"refreshToken\":" + JsonQuote(refreshToken) +
        ",\"refreshTokenExpireTime\":" + JsonQuote(refreshExpire) + ",\"hostSequence\":" + JsonQuote(kHostSequence) +
        ",\"houseNo\":" + JsonQuote(houseNo) + ",\"lanSecretKey\":" + JsonQuote(lanSecretKey) + "}}";
}

std::string TokenSuccessBody(std::string_view accessToken, std::string_view accessExpire, std::string_view refreshToken,
                             std::string_view refreshExpire)
{
    using dxh::duwi::JsonQuote;
    return "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"accessToken\":" + JsonQuote(accessToken) +
        ",\"accessTokenExpireTime\":" + JsonQuote(accessExpire) + ",\"refreshToken\":" + JsonQuote(refreshToken) +
        ",\"refreshTokenExpireTime\":" + JsonQuote(refreshExpire) + "}}";
}

std::string EmptyDevicesBody()
{
    return "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"devices\":[]}}";
}

std::string ExpectedLoginBody(std::string_view randomCode)
{
    using dxh::duwi::JsonQuote;
    return "{\"hostSequence\":" + JsonQuote(kHostSequence) + ",\"randomCode\":" + JsonQuote(randomCode) +
        ",\"authCode\":" + JsonQuote(dxh::duwi::HostLoginAuthCode(kHostSequence, randomCode, kHostSecret)) + "}";
}

struct TestClock
{
    std::int64_t nowMs = kNowMs;
};

struct TestRandom
{
    std::vector<std::string> codes{ kFixedRandomCode };
    std::size_t index = 0;

    std::string Next()
    {
        if (codes.empty())
        {
            return kFixedRandomCode;
        }
        const std::size_t pick = index < codes.size() ? index : codes.size() - 1;
        ++index;
        return codes[pick];
    }
};

CloudApiOptions MakeOptions(const LoopbackServer & server, TestClock & clock, TestRandom & random)
{
    CloudApiOptions options;
    options.baseUrl       = server.BaseUrl();
    options.appKey        = kAppKey;
    options.appSecret     = kAppSecret;
    options.appVersion    = kAppVersion;
    options.clientVersion = kClientVersion;
    options.clientModel   = kClientModel;
    options.hostSequence  = kHostSequence;
    options.hostSecretKey = kHostSecret;
    options.nowMillis     = [&clock]() { return clock.nowMs; };
    options.randomCode    = [&random]() { return random.Next(); };
    return options;
}

void CheckCommonHeaders(const CapturedRequest & request, std::string_view expectedSign)
{
    CHECK_EQ_STR(request.Header("appkey"), kAppKey);
    CHECK_EQ_STR(request.Header("time"), kNowText);
    CHECK_EQ_STR(request.Header("appVersion"), kAppVersion);
    CHECK_EQ_STR(request.Header("clientVersion"), kClientVersion);
    CHECK_EQ_STR(request.Header("clientModel"), kClientModel);
    CHECK_EQ_STR(request.Header("sign"), expectedSign);
}

// ---------------------------------------------------------------------------
// JsonValue tests
// ---------------------------------------------------------------------------

void TestJsonParseAndTypes()
{
    const std::string text                = "{\"null\":null,\"bool\":true,\"int\":42,\"negative\":-7,\"fraction\":1.25,\"exp\":1e3,"
                                            "\"string\":\"hi\",\"array\":[false,null,2,\"x\"],\"object\":{\"a\":1}}";
    const std::optional<JsonValue> parsed = JsonValue::Parse(text);
    CHECK(parsed.has_value());
    if (!parsed.has_value())
    {
        return;
    }
    const JsonValue & doc = *parsed;
    CHECK(doc.IsObject());
    CHECK_EQ_INT(doc.Size(), 9);
    CHECK(doc["null"].IsNull());
    CHECK(doc["bool"].IsBool());
    CHECK(doc["bool"].AsBool());
    CHECK(doc["bool"].AsBool(false));
    CHECK(doc["int"].IsNumber());
    CHECK_EQ_INT(doc["int"].AsInt64(), 42);
    CHECK_EQ_INT(doc["negative"].AsInt64(), -7);
    CHECK(doc["fraction"].AsDouble() == 1.25);
    CHECK_EQ_INT(doc["exp"].AsInt64(), 1000);
    CHECK_EQ_STR(doc["string"].AsString(), "hi");
    CHECK_EQ_STR(doc["int"].AsString("fallback"), "fallback");
    CHECK_EQ_INT(doc["string"].AsInt64(-9), -9);
    CHECK(doc["string"].IsString());
    CHECK(doc["array"].IsArray());
    CHECK_EQ_INT(doc["array"].Size(), 4);
    CHECK(!doc["array"][0].AsBool(true));
    CHECK(doc["array"][1].IsNull());
    CHECK_EQ_INT(doc["array"][2].AsInt64(), 2);
    CHECK_EQ_STR(doc["array"][3].AsString(), "x");
    CHECK(doc["array"][99].IsNull());
    CHECK(doc["missing"].IsNull());
    CHECK(doc.Find("missing") == nullptr);
    CHECK(doc.Find("object") != nullptr);
    CHECK_EQ_INT(doc.Find("object")->Find("a")->AsInt64(), 1);

    const JsonValue * wrong = doc.Find("bool");
    CHECK(wrong != nullptr);
    CHECK_EQ_INT(wrong != nullptr ? wrong->AsInt64(123) : 0, 123);

    CHECK_EQ_STR(doc.Serialize(), text);
    CHECK(doc.GetType() == JsonValue::Type::Object);
}

void TestJsonNumberPrecision()
{
    const std::string text = "{\"amount\":5999.00,\"big\":9007199254740993,\"huge\":1234567890123456789012345678901234567890,"
                             "\"small\":1e-7,\"negZero\":-0.0,\"intMax\":9223372036854775807,\"intMin\":-9223372036854775808,"
                             "\"fraction\":0.123456789012345678901234567890}";
    const std::optional<JsonValue> parsed = JsonValue::Parse(text);
    CHECK(parsed.has_value());
    if (!parsed.has_value())
    {
        return;
    }
    const JsonValue & doc = *parsed;
    // Numeric tokens survive parse -> serialize byte for byte (no double trip).
    CHECK_EQ_STR(doc.Serialize(), text);
    CHECK_EQ_STR(doc["amount"].NumberText(), "5999.00");
    CHECK_EQ_STR(doc["small"].NumberText(), "1e-7");
    CHECK_EQ_STR(doc["negZero"].NumberText(), "-0.0");
    CHECK_EQ_STR(doc["fraction"].NumberText(), "0.123456789012345678901234567890");
    CHECK_EQ_INT(doc["amount"].AsInt64(), 5999);
    CHECK(doc["amount"].AsDouble() == 5999.0);
    CHECK_EQ_INT(doc["big"].AsInt64(), 9007199254740993LL);
    CHECK_EQ_INT(doc["intMax"].AsInt64(), 9223372036854775807LL);
    CHECK_EQ_INT(doc["intMin"].AsInt64(), std::numeric_limits<std::int64_t>::min());
    CHECK(!doc["huge"].TryInt64().has_value());
    CHECK(doc["small"].AsDouble() == 1e-7);
    CHECK(doc["fraction"].AsDouble() == 0.123456789012345678901234567890);
    CHECK(doc["negZero"].AsDouble() == 0.0);
    CHECK(std::signbit(doc["negZero"].AsDouble()));
    CHECK_EQ_INT(doc["fraction"].AsInt64(-1), 0);
    CHECK_EQ_INT(doc["small"].AsInt64(-1), 0);

    CHECK_EQ_STR(JsonValue(std::int64_t{ 9007199254740993LL }).Serialize(), "9007199254740993");
    CHECK_EQ_STR(JsonValue(std::numeric_limits<std::int64_t>::max()).Serialize(), "9223372036854775807");
    CHECK_EQ_STR(JsonValue(std::numeric_limits<std::int64_t>::min()).Serialize(), "-9223372036854775808");
    CHECK_EQ_STR(JsonValue(0.1).Serialize(), "0.1");
    CHECK(JsonValue(0).IsNumber());
    CHECK_EQ_STR(JsonValue(0).Serialize(), "0");
    CHECK(JsonValue(std::nullptr_t{}).IsNull());
    CHECK(JsonValue(true).IsBool());
    CHECK(JsonValue(std::numeric_limits<double>::quiet_NaN()).IsNull());
    CHECK(JsonValue(std::numeric_limits<double>::infinity()).IsNull());

    CHECK_EQ_INT(JsonValue::Parse("1.9")->AsInt64(), 1);
    CHECK_EQ_INT(JsonValue::Parse("-1.9")->AsInt64(), -1);
    CHECK_EQ_INT(JsonValue::Parse("1e3")->AsInt64(), 1000);
    CHECK(!JsonValue::Parse("1e30")->TryInt64().has_value());
    CHECK(JsonValue::Parse("1e30")->AsDouble() == 1e30);
    CHECK(!JsonValue::Parse("1e999")->TryDouble().has_value());
}

void TestJsonStringsAndUnicode()
{
    const std::string text = "\"line\\nbreak\\t\\\"quote\\\" \\\\ slash \\u0041 \\u00e9 \\ud83d\\ude00 \\u0000 end\"";
    const std::optional<JsonValue> parsed = JsonValue::Parse(text);
    CHECK(parsed.has_value());
    if (!parsed.has_value())
    {
        return;
    }
    std::string expected = "line\nbreak\t\"quote\" \\ slash A ";
    expected += "\xC3\xA9"; // U+00E9
    expected += ' ';
    expected += "\xF0\x9F\x98\x80"; // U+1F600
    expected += ' ';
    expected.push_back('\0');
    expected += " end";
    CHECK(parsed->IsString());
    CHECK(parsed->AsString() == expected);

    const std::string out = parsed->Serialize();
    CHECK(out.find("\\u0000") != std::string::npos);
    CHECK(out.find('\n') == std::string::npos);
    const std::optional<JsonValue> again = JsonValue::Parse(out);
    CHECK(again.has_value());
    CHECK(again.has_value() && again->AsString() == expected);

    CHECK(JsonValue(std::string("a\nb")).Serialize() == "\"a\\nb\"");
    CHECK(JsonValue("a\"b\\c").Serialize() == "\"a\\\"b\\\\c\"");
    CHECK_EQ_STR(JsonValue::Parse("\"\\/\"")->AsString(), "/");
    CHECK_EQ_STR(JsonValue::Parse("\"中文\"").value_or(JsonValue()).AsString(), "中文");

    const std::string quotedKey = JsonValue::Parse("{\"a\\\"b\":1}")->Serialize();
    CHECK_EQ_STR(quotedKey, "{\"a\\\"b\":1}");

    const char * invalid[] = {
        "\"\\x\"", "\"\\ud800\"", "\"\\udc00\"", "\"\\ud800x\"", "\"\\ud800\\u0041\"", "\"\\u12\"", "\"\\uZZZZ\"",
    };
    for (const char * item : invalid)
    {
        std::string error;
        CHECK(!JsonValue::Parse(item, &error).has_value());
        CHECK(!error.empty());
    }
    const std::string rawNewline("\"a\nb\"");
    CHECK(!JsonValue::Parse(rawNewline).has_value());
    const std::string rawControl("\"a\x1F"
                                 "b\"");
    CHECK(!JsonValue::Parse(rawControl).has_value());
    const std::string invalidUtf8("\"\xFF\"");
    CHECK(!JsonValue::Parse(invalidUtf8).has_value());
    const std::string overlong("\"\xC0\xAF\"");
    CHECK(!JsonValue::Parse(overlong).has_value());
}

void TestJsonStrictParseErrors()
{
    const char * invalid[] = {
        "",
        "   ",
        "{",
        "[1,",
        "[1,]",
        "{\"a\":1,}",
        "{\"a\" 1}",
        "{\"a\":}",
        "{a:1}",
        "01",
        "-",
        "1.",
        ".5",
        "+1",
        "1e",
        "1e+",
        "NaN",
        "Infinity",
        "tru",
        "true false",
        "[1] x",
        "\"unterminated",
        "{\"a\":1} x",
        "'x'",
        "1 2",
        "{\"a\":1 \"b\":2}",
    };
    for (const char * item : invalid)
    {
        std::string error;
        const std::optional<JsonValue> parsed = JsonValue::Parse(item, &error);
        CHECK(!parsed.has_value());
        CHECK(!error.empty());
    }

    CHECK(JsonValue::Parse("null").has_value() && JsonValue::Parse("null")->IsNull());
    CHECK(JsonValue::Parse(" true ").has_value() && JsonValue::Parse(" true ")->AsBool());
    CHECK_EQ_INT(JsonValue::Parse("42")->AsInt64(), 42);
    CHECK_EQ_STR(JsonValue::Parse("\"x\"")->AsString(), "x");
    const std::optional<JsonValue> spaced = JsonValue::Parse(" \t\r\n [ 1 , 2 ] \n");
    CHECK(spaced.has_value() && spaced->IsArray() && spaced->Size() == 2);

    std::string ok200;
    ok200.append(200, '[');
    ok200 += '0';
    ok200.append(200, ']');
    CHECK(JsonValue::Parse(ok200).has_value());

    std::string depth256;
    depth256.append(256, '[');
    depth256 += '0';
    depth256.append(256, ']');
    CHECK(JsonValue::Parse(depth256).has_value());

    std::string depth257;
    depth257.append(257, '[');
    depth257 += '0';
    depth257.append(257, ']');
    std::string depthError;
    CHECK(!JsonValue::Parse(depth257, &depthError).has_value());
    CHECK(depthError.find("depth") != std::string::npos);
}

void TestJsonContainers()
{
    JsonValue value;
    CHECK(value.IsNull());
    CHECK(value.Set("b", JsonValue(1)));
    CHECK(value.IsObject());
    CHECK(value.Set("a", JsonValue("two")));
    CHECK(value.Set("b", JsonValue(3)));
    CHECK_EQ_INT(value.Size(), 2);
    CHECK_EQ_STR(value.Serialize(), "{\"b\":3,\"a\":\"two\"}");
    CHECK_EQ_INT(value.Find("b")->AsInt64(), 3);
    CHECK(value.Contains("a"));
    CHECK(!value.Contains("missing"));
    CHECK(!value.Push(JsonValue(1)));
    CHECK(value.Erase("a"));
    CHECK_EQ_INT(value.Size(), 1);
    CHECK(!value.Erase("a"));

    JsonValue array = JsonValue::MakeArray();
    CHECK(array.IsArray());
    CHECK(array.Push(JsonValue(1)));
    CHECK(array.Push(JsonValue("x")));
    CHECK_EQ_INT(array.Size(), 2);
    CHECK_EQ_STR(array[1].AsString(), "x");
    CHECK(!array.Set("k", JsonValue(1)));
    CHECK(!array.Erase("x"));
    CHECK(array.Items().size() == 2);
    CHECK_EQ_STR(array.Serialize(), "[1,\"x\"]");

    CHECK_EQ_STR(JsonValue::MakeArray().Serialize(), "[]");
    CHECK_EQ_STR(JsonValue::MakeObject().Serialize(), "{}");
    CHECK_EQ_STR(JsonValue::MakeArray().SerializePretty(2), "[]");

    // A duplicate key: last value wins, first position is kept (Go map-like).
    const std::optional<JsonValue> duplicate = JsonValue::Parse("{\"a\":1,\"b\":2,\"a\":3}");
    CHECK(duplicate.has_value());
    CHECK_EQ_INT(duplicate->Size(), 2);
    CHECK_EQ_INT((*duplicate)["a"].AsInt64(), 3);
    CHECK_EQ_STR(duplicate->Serialize(), "{\"a\":3,\"b\":2}");

    JsonValue::Object members;
    members.emplace_back("k", JsonValue(1));
    JsonValue fromObject(std::move(members));
    CHECK_EQ_STR(fromObject.Serialize(), "{\"k\":1}");

    JsonValue nested = JsonValue::MakeObject();
    nested.Set("list", JsonValue(JsonValue::Array{ JsonValue(1), JsonValue(true), JsonValue() }));
    nested.Set("obj", JsonValue(JsonValue::Object{ { "x", JsonValue("y") } }));
    CHECK_EQ_STR(nested.Serialize(), "{\"list\":[1,true,null],\"obj\":{\"x\":\"y\"}}");

    const std::string pretty = nested.SerializePretty(2);
    CHECK(pretty.find('\n') != std::string::npos);
    CHECK(pretty.find("  \"list\"") != std::string::npos);
    const std::optional<JsonValue> reparsed = JsonValue::Parse(pretty);
    CHECK(reparsed.has_value());
    CHECK(reparsed.has_value() && reparsed->Serialize() == nested.Serialize());
    CHECK_EQ_STR(nested.SerializePretty(0), nested.Serialize());
}

void TestJsonDoubleRoundTrip()
{
    const double values[] = {
        0.0, -0.0, 0.1, -0.1, 1.0, 1.5, 1e-300, 1e300, 123456789.123456789, 5e-324, 1.7976931348623157e308, 0.30000000000000004
    };
    for (const double value : values)
    {
        const std::string text = JsonValue(value).Serialize();
        CHECK(!text.empty());
        const std::optional<JsonValue> parsed = JsonValue::Parse(text);
        CHECK(parsed.has_value());
        if (!parsed.has_value())
        {
            continue;
        }
        CHECK(parsed->IsNumber());
        CHECK(parsed->AsDouble() == value);
        CHECK(std::signbit(parsed->AsDouble()) == std::signbit(value));
    }
    CHECK_EQ_STR(JsonValue(1.5).Serialize(), "1.5");
    CHECK_EQ_STR(JsonValue(0.1).Serialize(), "0.1");
    CHECK_EQ_STR(JsonValue(1.0).Serialize(), "1");
}

// ---------------------------------------------------------------------------
// cloud API tests
// ---------------------------------------------------------------------------

void TestHostLoginWire()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo, "LAN-KEY-1"));
    const HostLoginResult login = api.HostLogin();
    CHECK(login.ok());
    CHECK(login.outcome == HostLoginOutcome::kSuccess);
    CHECK_EQ_STR(login.houseNo, kHouseNo);
    CHECK_EQ_STR(login.lanSecretKey, "LAN-KEY-1");
    CHECK(login.error.ok());
    CHECK_EQ_STR(api.AccessToken(), kAccess1);
    CHECK_EQ_STR(api.HouseNo(), kHouseNo);
    const dxh::duwi::CloudSessionInfo info = api.SessionInfo();
    CHECK_EQ_STR(info.accessToken, kAccess1);
    CHECK_EQ_STR(info.accessTokenExpireTime, kFutureExpiry);
    CHECK_EQ_STR(info.refreshToken, kRefresh1);
    CHECK_EQ_STR(info.refreshTokenExpireTime, kFutureExpiry);
    CHECK_EQ_STR(info.houseNo, kHouseNo);
    CHECK_EQ_STR(info.lanSecretKey, "LAN-KEY-1");
    CHECK_EQ_STR(api.Options().baseUrl, server.BaseUrl());

    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 1);
    if (requests.size() != 1)
    {
        return;
    }
    const CapturedRequest & request = requests[0];
    CHECK_EQ_STR(request.method, "POST");
    CHECK_EQ_STR(request.target, "/smarthome/v1/account/hostlogin");
    CHECK_EQ_STR(request.Path(), "/smarthome/v1/account/hostlogin");
    CHECK(request.Query().empty());
    CHECK_EQ_STR(request.Header("Content-Type"), "application/json; charset=UTF-8");
    CHECK(!request.HasHeader("accessToken"));

    const std::string expectedBody = "{\"hostSequence\":\"HOST SEQ/1+\",\"randomCode\":\"Ab3dE9xQ\","
                                     "\"authCode\":\"C7FCD476A3FDC34A0283644799A8E5F5\"}";
    CHECK_EQ_STR(request.body, expectedBody);
    CHECK_EQ_STR(request.body, ExpectedLoginBody(kFixedRandomCode));
    CheckCommonHeaders(request, "a30fb6a3f450428890058502752efac2");
    CHECK_EQ_STR(request.Header("sign"), dxh::duwi::Md5Hex(expectedBody + std::string(kAppSecret) + kNowText));
}

void TestHostLoginErrorOutcomes()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    struct Case
    {
        const char * code;
        HostLoginOutcome outcome;
    };
    const Case cases[] = {
        { "11009", HostLoginOutcome::kInvalidAuthCode }, { "14000", HostLoginOutcome::kNotBoundToAccount },
        { "14001", HostLoginOutcome::kNotRegistered },   { "15002", HostLoginOutcome::kProductNotSupported },
        { "19999", HostLoginOutcome::kCallFailed },
    };
    for (const Case & item : cases)
    {
        server.Enqueue(std::string("{\"code\":\"") + item.code + "\",\"message\":\"failure message\"}");
        const HostLoginResult result = api.HostLogin();
        CHECK(!result.ok());
        CHECK(result.outcome == item.outcome);
        CHECK(result.error.kind == CloudErrorKind::kApi);
        CHECK_EQ_STR(result.error.code, item.code);
        CHECK_EQ_STR(result.error.message, "failure message");
        CHECK(result.error.httpStatus == 200);
        CHECK(result.error.ToString().find(item.code) != std::string::npos);
        CHECK(result.error.ToString().find("failure message") != std::string::npos);
        CHECK(api.SessionInfo().accessToken.empty());
        CHECK(api.SessionInfo().houseNo.empty());
    }

    server.Enqueue("not json");
    HostLoginResult malformed = api.HostLogin();
    CHECK(malformed.outcome == HostLoginOutcome::kCallFailed);
    CHECK(malformed.error.kind == CloudErrorKind::kProtocol);
    CHECK(malformed.error.httpStatus == 200);
    CHECK(!malformed.error.message.empty());

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":[]}");
    malformed = api.HostLogin();
    CHECK(malformed.outcome == HostLoginOutcome::kCallFailed);
    CHECK(malformed.error.kind == CloudErrorKind::kProtocol);

    const std::size_t requestsBefore = server.RequestCount();
    CloudApiOptions badOptions       = MakeOptions(server, clock, random);
    badOptions.hostSequence.clear();
    CloudApi badApi(std::move(badOptions));
    const HostLoginResult bad = badApi.HostLogin();
    CHECK(bad.outcome == HostLoginOutcome::kCallFailed);
    CHECK(bad.error.kind == CloudErrorKind::kInvalidArgument);
    CHECK_EQ_INT(server.RequestCount(), requestsBefore);
}

void TestDeviceListWireAndParse()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());

    server.Enqueue(R"JSON({
      "code": "10000",
      "message": "success",
      "data": {
        "devices": [
          {
            "deviceNo": "DEV-0001",
            "deviceName": "Lamp \"One\"",
            "terminalSequence": "HOST SEQ/1+",
            "hostSequence": "HOST SEQ/1+",
            "routeNum": 1,
            "houseNo": "HOUSE 1&x=2",
            "roomNo": "ROOM-1",
            "isUse": 1,
            "isOnline": true,
            "deviceTypeNo": "1-001",
            "deviceSubTypeNo": "1-001-001",
            "value": {
              "on": "on",
              "brightness": 65,
              "temperature": 23.5,
              "amount": 19.90,
              "flag": true,
              "deviceId": 9007199254740993,
              "nested": {"levels": [1, 2, 3], "mode": "auto"},
              "nullable": null
            }
          },
          {
            "deviceNo": "DEV-9002",
            "deviceName": "Remote",
            "terminalSequence": "HOST SEQ/1+",
            "hostSequence": null,
            "routeNum": 1,
            "houseNo": "HOUSE 1&x=2",
            "roomNo": "ROOM-2",
            "isUse": 0,
            "isOnline": false,
            "deviceTypeNo": "9-002",
            "deviceSubTypeNo": "9-002-001",
            "value": {"bindType": "ir"}
          },
          {
            "deviceNo": "DEV-0003",
            "deviceName": "Sensor",
            "terminalSequence": "HOST SEQ/1+",
            "routeNum": 1,
            "houseNo": "HOUSE 1&x=2",
            "roomNo": "",
            "isUse": 1,
            "isOnline": true,
            "deviceTypeNo": "7-002",
            "deviceSubTypeNo": "7-002-001",
            "value": {"co2": 500}
          }
        ]
      }
    })JSON");
    server.Enqueue(R"JSON({
      "code": "10000",
      "message": "success",
      "data": {
        "remoteBindingItems": [
          {"remoteBindItemNo": "RB-1", "remoteBindNo": "REMOTE-1", "keyNum": 1, "keyName": "Power",
           "commandValue": "0x01", "bindType": "ir"},
          {"remoteBindItemNo": "RB-2", "remoteBindNo": "REMOTE-1", "keyNum": 2, "keyName": "Up",
           "commandValue": "0x02", "bindType": "ir"}
        ]
      }
    })JSON");

    const CloudResult<std::vector<dxh::duwi::Device>> providers = api.GetDevices("1");
    CHECK(providers.ok());
    CHECK_EQ_INT(providers.value.size(), 3);
    if (!providers.ok() || providers.value.size() != 3)
    {
        return;
    }
    const dxh::duwi::Device & first = providers.value[0];
    CHECK_EQ_STR(first.deviceNo, "DEV-0001");
    CHECK_EQ_STR(first.deviceName, "Lamp \"One\"");
    CHECK_EQ_STR(first.terminalSequence, kHostSequence);
    CHECK_EQ_STR(first.hostSequence, kHostSequence);
    CHECK_EQ_INT(first.routeNum, 1);
    CHECK_EQ_STR(first.houseNo, kHouseNo);
    CHECK_EQ_STR(first.roomNo, "ROOM-1");
    CHECK_EQ_INT(first.isUse, 1);
    CHECK(first.isOnline);
    CHECK_EQ_STR(first.deviceTypeNo, "1-001");
    CHECK_EQ_STR(first.deviceSubTypeNo, "1-001-001");
    CHECK(first.remoteInfos.empty());
    CHECK(first.value.IsObject());
    CHECK_EQ_STR(first.value["on"].AsString(), "on");
    CHECK_EQ_INT(first.value["brightness"].AsInt64(), 65);
    CHECK(first.value["temperature"].AsDouble() == 23.5);
    CHECK_EQ_STR(first.value["amount"].NumberText(), "19.90");
    CHECK(first.value["flag"].AsBool());
    CHECK_EQ_INT(first.value["deviceId"].AsInt64(), 9007199254740993LL);
    CHECK(first.value["nested"].IsObject());
    CHECK_EQ_INT(first.value["nested"]["levels"].Size(), 3);
    CHECK_EQ_INT(first.value["nested"]["levels"][1].AsInt64(), 2);
    CHECK_EQ_STR(first.value["nested"]["mode"].AsString(), "auto");
    CHECK(first.value.Find("nullable") != nullptr);
    CHECK(first.value["nullable"].IsNull());
    CHECK(first.value.Serialize().find("\"amount\":19.90") != std::string::npos);
    CHECK(first.value.Serialize().find("\"deviceId\":9007199254740993") != std::string::npos);

    const dxh::duwi::Device & second = providers.value[1];
    CHECK_EQ_STR(second.deviceNo, "DEV-9002");
    CHECK(second.hostSequence.empty());
    CHECK_EQ_STR(second.deviceTypeNo, "9-002");
    CHECK(!second.isOnline);
    CHECK_EQ_INT(second.isUse, 0);
    CHECK_EQ_INT(second.remoteInfos.size(), 2);
    if (second.remoteInfos.size() == 2)
    {
        CHECK_EQ_STR(second.remoteInfos[0].remoteBindItemNo, "RB-1");
        CHECK_EQ_STR(second.remoteInfos[0].remoteBindNo, "REMOTE-1");
        CHECK_EQ_INT(second.remoteInfos[0].keyNum, 1);
        CHECK_EQ_STR(second.remoteInfos[0].keyName, "Power");
        CHECK_EQ_STR(second.remoteInfos[0].commandValue, "0x01");
        CHECK_EQ_STR(second.remoteInfos[0].bindType, "ir");
        CHECK_EQ_INT(second.remoteInfos[1].keyNum, 2);
        CHECK_EQ_STR(second.remoteInfos[1].keyName, "Up");
    }

    const dxh::duwi::Device & third = providers.value[2];
    CHECK_EQ_STR(third.deviceNo, "DEV-0003");
    CHECK(third.hostSequence.empty());
    CHECK(third.remoteInfos.empty());
    CHECK_EQ_INT(third.value["co2"].AsInt64(), 500);

    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 3);
    if (requests.size() != 3)
    {
        return;
    }
    CHECK_EQ_STR(requests[0].method, "POST");
    CHECK_EQ_STR(requests[1].method, "GET");
    CHECK_EQ_STR(requests[1].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
    CHECK_EQ_STR(requests[1].Query(), kDeviceQuery);
    CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);
    CHECK(!requests[1].HasHeader("Content-Type"));
    CHECK(requests[1].body.empty());
    CheckCommonHeaders(requests[1], "d486e414cbc0a1eee599643f4b727820");

    CHECK_EQ_STR(requests[2].method, "GET");
    CHECK_EQ_STR(requests[2].target, "/smarthome/v1/device/getRemoteLearnItem?deviceNo=DEV-9002");
    CHECK_EQ_STR(requests[2].Header("accessToken"), kAccess1);
    CHECK_EQ_STR(requests[2].Header("sign"), dxh::duwi::Md5Hex(std::string("deviceNo=DEV-9002") + kAppSecret + kNowText));
    CheckCommonHeaders(requests[2], requests[2].Header("sign"));
}

void TestDeviceGroupsWireAndParse()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());
    server.Enqueue(R"JSON({
      "code": "10000",
      "message": "success",
      "data": {
        "deviceGroups": [
          {
            "deviceGroupNo": "GROUP-1",
            "deviceGroupName": "Living",
            "houseNo": "HOUSE 1&x=2",
            "roomNo": "ROOM-1",
            "deviceGroupType": "LightColor",
            "syncHostSequences": ["HOST-A", "HOST-B", 123, "HOST-C"],
            "value": {"on": true, "brightness": 100, "ct": 300, "ratio": 0.5}
          },
          {
            "deviceGroupNo": "GROUP-2",
            "deviceGroupName": "Empty",
            "houseNo": "HOUSE 1&x=2",
            "roomNo": "",
            "deviceGroupType": "Roller",
            "syncHostSequences": null,
            "value": {}
          },
          {
            "deviceGroupNo": "GROUP-3",
            "deviceGroupName": "Missing",
            "houseNo": "HOUSE 1&x=2",
            "roomNo": "",
            "deviceGroupType": "AC",
            "syncHostSequences": ["HOST-A"]
          }
        ]
      }
    })JSON");

    const CloudResult<std::vector<dxh::duwi::DeviceGroup>> groups = api.GetDeviceGroups("1");
    CHECK(groups.ok());
    CHECK_EQ_INT(groups.value.size(), 3);
    if (!groups.ok() || groups.value.size() != 3)
    {
        return;
    }
    const dxh::duwi::DeviceGroup & first = groups.value[0];
    CHECK_EQ_STR(first.deviceGroupNo, "GROUP-1");
    CHECK_EQ_STR(first.deviceGroupName, "Living");
    CHECK_EQ_STR(first.houseNo, kHouseNo);
    CHECK_EQ_STR(first.roomNo, "ROOM-1");
    CHECK_EQ_STR(first.deviceGroupType, "LightColor");
    CHECK_EQ_INT(first.syncHostSequences.size(), 3);
    if (first.syncHostSequences.size() == 3)
    {
        CHECK_EQ_STR(first.syncHostSequences[0], "HOST-A");
        CHECK_EQ_STR(first.syncHostSequences[1], "HOST-B");
        CHECK_EQ_STR(first.syncHostSequences[2], "HOST-C");
    }
    CHECK(first.value.IsObject());
    CHECK(first.value["on"].AsBool());
    CHECK_EQ_INT(first.value["brightness"].AsInt64(), 100);
    CHECK_EQ_INT(first.value["ct"].AsInt64(), 300);
    CHECK(first.value["ratio"].AsDouble() == 0.5);

    CHECK(groups.value[1].syncHostSequences.empty());
    CHECK(groups.value[1].value.IsObject());
    CHECK(groups.value[2].value.IsObject()); // absent value becomes the empty object

    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 2);
    if (requests.size() == 2)
    {
        CHECK_EQ_STR(requests[1].method, "GET");
        CHECK_EQ_STR(requests[1].target, std::string("/smarthome/v1/homeAssistant/deviceGroupInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);
        CheckCommonHeaders(requests[1], "d486e414cbc0a1eee599643f4b727820");
    }

    // A successful envelope with a missing/wrongly-typed collection is a
    // protocol error, never a silently empty list.
    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{}}");
    CloudResult<std::vector<dxh::duwi::DeviceGroup>> bad = api.GetDeviceGroups("1");
    CHECK(!bad.ok());
    CHECK(bad.error.kind == CloudErrorKind::kProtocol);
    CHECK(bad.error.message.find("deviceGroups") != std::string::npos);

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{\"deviceGroups\":{}}}");
    bad = api.GetDeviceGroups("1");
    CHECK(!bad.ok());
    CHECK(bad.error.kind == CloudErrorKind::kProtocol);

    // Explicit null is the "no groups" spelling (Go returns nil, nil).
    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{\"deviceGroups\":null}}");
    bad = api.GetDeviceGroups("1");
    CHECK(bad.ok());
    CHECK(bad.value.empty());

    server.Enqueue("{\"code\":\"13001\",\"message\":\"house is not authorized\"}");
    bad = api.GetDeviceGroups("1");
    CHECK(!bad.ok());
    CHECK(bad.error.kind == CloudErrorKind::kApi);
    CHECK_EQ_STR(bad.error.code, "13001");
    CHECK_EQ_STR(bad.error.message, "house is not authorized");
}

void TestRemoteLearnInfo()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());
    server.Enqueue(R"JSON({"code":"10000","message":"success","data":{"remoteBindingItems":[
      {"remoteBindItemNo":"RB-9","remoteBindNo":"R-9","keyNum":3,"keyName":"Down","commandValue":"0x09","bindType":"ir"}]}})JSON");

    const CloudResult<std::vector<dxh::duwi::RemoteInfo>> info = api.GetRemoteLearnInfo("DEV-77");
    CHECK(info.ok());
    CHECK_EQ_INT(info.value.size(), 1);
    if (info.ok() && info.value.size() == 1)
    {
        CHECK_EQ_STR(info.value[0].remoteBindItemNo, "RB-9");
        CHECK_EQ_INT(info.value[0].keyNum, 3);
        CHECK_EQ_STR(info.value[0].keyName, "Down");
        CHECK_EQ_STR(info.value[0].commandValue, "0x09");
        CHECK_EQ_STR(info.value[0].bindType, "ir");
    }
    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 2);
    if (requests.size() == 2)
    {
        CHECK_EQ_STR(requests[1].target, "/smarthome/v1/device/getRemoteLearnItem?deviceNo=DEV-77");
        CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);
        CHECK_EQ_STR(requests[1].Header("sign"), dxh::duwi::Md5Hex(std::string("deviceNo=DEV-77") + kAppSecret + kNowText));
    }

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{}}");
    CloudResult<std::vector<dxh::duwi::RemoteInfo>> empty = api.GetRemoteLearnInfo("DEV-77");
    CHECK(empty.ok());
    CHECK(empty.value.empty());

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{\"remoteBindingItems\":{}}}");
    empty = api.GetRemoteLearnInfo("DEV-77");
    CHECK(!empty.ok());
    CHECK(empty.error.kind == CloudErrorKind::kProtocol);
}

void TestBatchCommandBodies()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());

    JsonValue command1 = JsonValue::MakeObject();
    command1.Set("code", JsonValue("switch"));
    command1.Set("value", JsonValue("on"));

    JsonValue command2 = JsonValue::MakeObject();
    command2.Set("code", JsonValue("ac_set_temp"));
    command2.Set("value", JsonValue(26.5));

    JsonValue nestedArray = JsonValue::MakeArray();
    nestedArray.Push(JsonValue(1));
    nestedArray.Push(JsonValue(true));
    nestedArray.Push(JsonValue());
    JsonValue nestedObject = JsonValue::MakeObject();
    nestedObject.Set("a", std::move(nestedArray));
    nestedObject.Set("b", JsonValue("x"));
    JsonValue command3 = JsonValue::MakeObject();
    command3.Set("code", JsonValue("complex"));
    command3.Set("value", std::move(nestedObject));

    const std::vector<JsonValue> commands{ command1, command2, command3 };

    server.Enqueue("{\"code\":\"10000\",\"message\":\"success\",\"data\":null}");
    const CloudResult<bool> deviceResult = api.DeviceBatchCommandOperate("DEV-0001", commands);
    CHECK(deviceResult.ok());
    CHECK(deviceResult.value);

    const std::string expectedDeviceBody  = "{\"houseNo\":\"HOUSE 1&x=2\",\"deviceNo\":\"DEV-0001\",\"commands\":["
                                            "{\"code\":\"switch\",\"value\":\"on\"},"
                                            "{\"code\":\"ac_set_temp\",\"value\":26.5},"
                                            "{\"code\":\"complex\",\"value\":{\"a\":[1,true,null],\"b\":\"x\"}}]}";
    std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 2);
    if (requests.size() == 2)
    {
        const CapturedRequest & request = requests[1];
        CHECK_EQ_STR(request.method, "POST");
        CHECK_EQ_STR(request.target, "/smarthome/v1/device/batchCommandOperate");
        CHECK_EQ_STR(request.body, expectedDeviceBody);
        CHECK_EQ_STR(request.Header("Content-Type"), "application/json; charset=UTF-8");
        CHECK_EQ_STR(request.Header("accessToken"), kAccess1);
        CHECK_EQ_STR(request.Header("sign"), dxh::duwi::Md5Hex(expectedDeviceBody + std::string(kAppSecret) + kNowText));
    }

    const std::vector<JsonValue> groupCommands{ command1 };
    server.Enqueue("{\"code\":\"10000\",\"message\":\"success\",\"data\":null}");
    const CloudResult<bool> groupResult = api.DeviceGroupBatchCommandOperate("GROUP-1", groupCommands);
    CHECK(groupResult.ok());
    CHECK(groupResult.value);
    const std::string expectedGroupBody = "{\"houseNo\":\"HOUSE 1&x=2\",\"deviceGroupNo\":\"GROUP-1\",\"commands\":["
                                          "{\"code\":\"switch\",\"value\":\"on\"}]}";
    requests                            = server.Requests();
    CHECK_EQ_INT(requests.size(), 3);
    if (requests.size() == 3)
    {
        CHECK_EQ_STR(requests[2].target, "/smarthome/v1/deviceGroup/batchCommandOperate");
        CHECK_EQ_STR(requests[2].body, expectedGroupBody);
        CHECK_EQ_STR(requests[2].Header("accessToken"), kAccess1);
        CHECK_EQ_STR(requests[2].Header("sign"), dxh::duwi::Md5Hex(expectedGroupBody + std::string(kAppSecret) + kNowText));
    }

    // Caller error: command elements must be JSON objects and no request is sent.
    const std::vector<JsonValue> invalidCommands{ JsonValue("not-an-object") };
    const CloudResult<bool> invalid = api.DeviceBatchCommandOperate("DEV-0001", invalidCommands);
    CHECK(!invalid.ok());
    CHECK(invalid.error.kind == CloudErrorKind::kInvalidArgument);
    CHECK_EQ_INT(server.RequestCount(), 3);

    server.Enqueue("{\"code\":\"16001\",\"message\":\"device not exists\"}");
    const CloudResult<bool> rejected = api.DeviceBatchCommandOperate("DEV-0001", groupCommands);
    CHECK(!rejected.ok());
    CHECK(!rejected.value);
    CHECK(rejected.error.kind == CloudErrorKind::kApi);
    CHECK_EQ_STR(rejected.error.code, "16001");
    CHECK_EQ_STR(rejected.error.message, "device not exists");

    // A 10005 answer on a batch command refreshes the token and retries.
    server.Enqueue("{\"code\":\"10005\",\"message\":\"access token expired\"}");
    server.Enqueue(TokenSuccessBody(kAccess2, kFutureExpiry, kRefresh2, kFutureExpiry));
    server.Enqueue("{\"code\":\"10000\",\"message\":\"success\",\"data\":null}");
    const CloudResult<bool> retried = api.DeviceBatchCommandOperate("DEV-0001", groupCommands);
    CHECK(retried.ok());
    CHECK(retried.value);
    requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 7);
    if (requests.size() == 7)
    {
        CHECK_EQ_STR(requests[4].target, "/smarthome/v1/device/batchCommandOperate");
        CHECK_EQ_STR(requests[5].target, "/smarthome/v1/account/token");
        CHECK_EQ_STR(requests[5].method, "PUT");
        CHECK_EQ_STR(requests[5].body, "{\"refreshToken\":\"REFRESH-TOKEN-1\"}");
        CHECK_EQ_STR(requests[6].target, "/smarthome/v1/device/batchCommandOperate");
        CHECK_EQ_STR(requests[6].body,
                     "{\"houseNo\":\"HOUSE 1&x=2\",\"deviceNo\":\"DEV-0001\",\"commands\":["
                     "{\"code\":\"switch\",\"value\":\"on\"}]}");
        CHECK_EQ_STR(requests[6].Header("accessToken"), kAccess2);
    }
}

void TestAccessTokenExpiredRetry()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());
    server.Enqueue("{\"code\":\"10005\",\"message\":\"access token expired\"}");
    server.Enqueue(TokenSuccessBody(kAccess2, kFutureExpiry, kRefresh2, kFutureExpiry));
    server.Enqueue(EmptyDevicesBody());

    const CloudResult<std::vector<dxh::duwi::Device>> devices = api.GetDevices("1");
    CHECK(devices.ok());
    CHECK(devices.value.empty());

    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 4);
    if (requests.size() != 4)
    {
        return;
    }
    CHECK_EQ_STR(requests[1].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
    CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);

    const CapturedRequest & refresh = requests[2];
    CHECK_EQ_STR(refresh.method, "PUT");
    CHECK_EQ_STR(refresh.target, "/smarthome/v1/account/token");
    CHECK(refresh.Query().empty());
    CHECK_EQ_STR(refresh.body, "{\"refreshToken\":\"REFRESH-TOKEN-1\"}");
    CHECK_EQ_STR(refresh.Header("accessToken"), kAccess1); // Go adds the current (old) accessToken
    CHECK_EQ_STR(refresh.Header("Content-Type"), "application/json; charset=UTF-8");
    CHECK_EQ_STR(refresh.Header("sign"), dxh::duwi::Md5Hex(refresh.body + std::string(kAppSecret) + kNowText));
    CheckCommonHeaders(refresh, refresh.Header("sign"));

    const CapturedRequest & retried = requests[3];
    CHECK_EQ_STR(retried.target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
    CHECK_EQ_STR(retried.Header("accessToken"), kAccess2);
    CHECK_EQ_STR(retried.Header("sign"), "d486e414cbc0a1eee599643f4b727820");

    const dxh::duwi::CloudSessionInfo info = api.SessionInfo();
    CHECK_EQ_STR(info.accessToken, kAccess2);
    CHECK_EQ_STR(info.refreshToken, kRefresh2);
    CHECK_EQ_STR(info.houseNo, kHouseNo);
    CHECK_EQ_STR(api.AccessToken(), kAccess2);
}

void TestAuthRetryLimit()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());

    const std::string accessAfterFirst  = "ACCESS-AFTER-REFRESH-1";
    const std::string accessAfterSecond = "ACCESS-AFTER-REFRESH-2";
    server.Enqueue("{\"code\":\"10005\",\"message\":\"still expired\"}");
    server.Enqueue(TokenSuccessBody(accessAfterFirst, kFutureExpiry, "REFRESH-AFTER-REFRESH-1", kFutureExpiry));
    server.Enqueue("{\"code\":\"10005\",\"message\":\"still expired\"}");
    server.Enqueue(TokenSuccessBody(accessAfterSecond, kFutureExpiry, "REFRESH-AFTER-REFRESH-2", kFutureExpiry));
    server.Enqueue("{\"code\":\"10005\",\"message\":\"still expired\"}");

    const CloudResult<std::vector<dxh::duwi::Device>> devices = api.GetDevices("1");
    CHECK(!devices.ok());
    CHECK(devices.error.kind == CloudErrorKind::kApi);
    CHECK_EQ_STR(devices.error.code, "10005");
    CHECK_EQ_STR(devices.error.message, "still expired");

    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 6); // login + 3 attempts + 2 refreshes
    if (requests.size() == 6)
    {
        CHECK_EQ_STR(requests[1].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[2].target, "/smarthome/v1/account/token");
        CHECK_EQ_STR(requests[3].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[3].Header("accessToken"), accessAfterFirst);
        CHECK_EQ_STR(requests[4].target, "/smarthome/v1/account/token");
        CHECK_EQ_STR(requests[5].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[5].Header("accessToken"), accessAfterSecond);
    }
    CHECK_EQ_STR(api.AccessToken(), accessAfterSecond);
}

void TestRefreshReturns10006TriggersRelogin()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    random.codes = { kFixedRandomCode, "Zz9Yy8Xx" };
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo, "LAN-KEY-1"));
    CHECK(api.HostLogin().ok());

    server.Enqueue("{\"code\":\"10005\",\"message\":\"access token expired\"}");
    server.Enqueue("{\"code\":\"10006\",\"message\":\"refresh token expired\"}");
    server.Enqueue(LoginSuccessBody(kAccess3, kFutureExpiry, kRefresh3, kFutureExpiry, "HOUSE-2", "LAN-KEY-2"));
    server.Enqueue(EmptyDevicesBody());

    const CloudResult<std::vector<dxh::duwi::Device>> devices = api.GetDevices("1");
    CHECK(devices.ok());

    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 5);
    if (requests.size() != 5)
    {
        return;
    }
    CHECK_EQ_STR(requests[1].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
    CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);

    CHECK_EQ_STR(requests[2].method, "PUT");
    CHECK_EQ_STR(requests[2].target, "/smarthome/v1/account/token");
    CHECK_EQ_STR(requests[2].body, "{\"refreshToken\":\"REFRESH-TOKEN-1\"}");

    CHECK_EQ_STR(requests[3].method, "POST");
    CHECK_EQ_STR(requests[3].target, "/smarthome/v1/account/hostlogin");
    CHECK_EQ_STR(requests[3].body, ExpectedLoginBody("Zz9Yy8Xx"));
    CHECK(requests[3].body.find("Zz9Yy8Xx") != std::string::npos);
    CHECK(!requests[3].HasHeader("accessToken"));
    CHECK_EQ_STR(requests[3].Header("sign"), dxh::duwi::Md5Hex(requests[3].body + std::string(kAppSecret) + kNowText));

    // The re-login returned a new houseNo: the retried GET query must reflect it
    // (the Go baseline rebuilds its parameter map after goto LOOP).
    CHECK_EQ_STR(requests[4].target,
                 "/smarthome/v1/homeAssistant/deviceInfos?houseNo=HOUSE-2&routeNum=1&terminalSequence=HOST+SEQ%2F1%2B");
    CHECK_EQ_STR(requests[4].Header("accessToken"), kAccess3);

    const dxh::duwi::CloudSessionInfo info = api.SessionInfo();
    CHECK_EQ_STR(info.accessToken, kAccess3);
    CHECK_EQ_STR(info.refreshToken, kRefresh3);
    CHECK_EQ_STR(info.houseNo, "HOUSE-2");
    CHECK_EQ_STR(info.lanSecretKey, "LAN-KEY-2");
    CHECK_EQ_STR(api.HouseNo(), "HOUSE-2");
}

void TestDirect10006TriggersRelogin()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    random.codes = { kFixedRandomCode, "Zz9Yy8Xx" };
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());
    server.Enqueue("{\"code\":\"10006\",\"message\":\"refresh token expired\"}");
    server.Enqueue(LoginSuccessBody(kAccess2, kFutureExpiry, kRefresh2, kFutureExpiry, kHouseNo));
    server.Enqueue(EmptyDevicesBody());

    const CloudResult<std::vector<dxh::duwi::Device>> devices = api.GetDevices("1");
    CHECK(devices.ok());

    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 4);
    if (requests.size() == 4)
    {
        CHECK_EQ_STR(requests[1].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);
        CHECK_EQ_STR(requests[2].method, "POST");
        CHECK_EQ_STR(requests[2].target, "/smarthome/v1/account/hostlogin");
        CHECK_EQ_STR(requests[2].body, ExpectedLoginBody("Zz9Yy8Xx"));
        CHECK_EQ_STR(requests[3].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[3].Header("accessToken"), kAccess2);
    }
    CHECK_EQ_STR(api.AccessToken(), kAccess2);
}

void TestLocalTokenExpiry()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    // Login returns an already-expired accessToken but a valid refreshToken:
    // the next call refreshes before sending the business request.
    server.Enqueue(LoginSuccessBody(kAccess1, kPastExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());
    server.Enqueue(TokenSuccessBody(kAccess2, kFutureExpiry, kRefresh2, kFutureExpiry));
    server.Enqueue(EmptyDevicesBody());

    CloudResult<std::vector<dxh::duwi::Device>> result = api.GetDevices("1");
    CHECK(result.ok());
    std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 3);
    if (requests.size() == 3)
    {
        CHECK_EQ_STR(requests[1].method, "PUT");
        CHECK_EQ_STR(requests[1].target, "/smarthome/v1/account/token");
        CHECK_EQ_STR(requests[1].body, "{\"refreshToken\":\"REFRESH-TOKEN-1\"}");
        CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);
        CHECK_EQ_STR(requests[2].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[2].Header("accessToken"), kAccess2);
    }

    // A valid accessToken is used directly even when the refreshToken is expired.
    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kPastExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());
    server.Enqueue(EmptyDevicesBody());
    result = api.GetDevices("1");
    CHECK(result.ok());
    CHECK_EQ_INT(server.RequestCount(), 5);
    requests = server.Requests();
    CHECK_EQ_STR(requests[4].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
    CHECK_EQ_STR(requests[4].Header("accessToken"), kAccess1);

    // Both expiry strings in the past: no HTTP request, kAuth.
    server.Enqueue(LoginSuccessBody(kAccess1, kPastExpiry, kRefresh1, kPastExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());
    CHECK_EQ_INT(server.RequestCount(), 6);
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kAuth);
    CHECK(!result.error.message.empty());
    CHECK_EQ_INT(server.RequestCount(), 6);

    // No login at all: kNotReady without touching the network.
    CloudApi fresh(MakeOptions(server, clock, random));
    const std::size_t before                                   = server.RequestCount();
    const CloudResult<std::vector<dxh::duwi::Device>> notReady = fresh.GetDevices("1");
    CHECK(!notReady.ok());
    CHECK(notReady.error.kind == CloudErrorKind::kNotReady);
    CHECK_EQ_INT(server.RequestCount(), before);

    const CloudResult<bool> batch = fresh.DeviceBatchCommandOperate("DEV-1", std::vector<JsonValue>{});
    CHECK(!batch.ok());
    CHECK(batch.error.kind == CloudErrorKind::kNotReady);
    CHECK_EQ_INT(server.RequestCount(), before);
}

std::string FormatLocalCloudTime(std::int64_t unixMs)
{
    const std::time_t seconds = static_cast<std::time_t>(unixMs / 1000);
    std::tm local{};
    localtime_r(&seconds, &local);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &local);
    return std::string(buffer);
}

void TestTokenExpiryBoundary()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    // Expiry strings have one-second resolution.  Start on an exact second so
    // "now == expiry" can be tested at the millisecond comparison boundary.
    clock.nowMs                = (clock.nowMs / 1000) * 1000;
    const std::string boundary = FormatLocalCloudTime(clock.nowMs);
    server.Enqueue(LoginSuccessBody(kAccess1, boundary, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());
    server.Enqueue(EmptyDevicesBody());
    CloudResult<std::vector<dxh::duwi::Device>> result = api.GetDevices("1");
    CHECK(result.ok());

    std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 2);
    if (requests.size() == 2)
    {
        // now == accessTokenExpireTime is still valid (Go: current <= access time).
        CHECK_EQ_STR(requests[1].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);
    }

    clock.nowMs += 1000;
    server.Enqueue(TokenSuccessBody(kAccess2, kFutureExpiry, kRefresh2, kFutureExpiry));
    server.Enqueue(EmptyDevicesBody());
    result = api.GetDevices("1");
    CHECK(result.ok());

    requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 4);
    if (requests.size() == 4)
    {
        CHECK_EQ_STR(requests[2].target, "/smarthome/v1/account/token");
        CHECK_EQ_STR(requests[2].body, "{\"refreshToken\":\"REFRESH-TOKEN-1\"}");
        CHECK_EQ_STR(requests[3].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[3].Header("accessToken"), kAccess2);
    }
}

void TestMalformedResponsesAndTransportErrors()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());

    server.EnqueueStatus(500, "oops");
    CloudResult<std::vector<dxh::duwi::Device>> result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kProtocol);
    CHECK(result.error.httpStatus == 500);
    CHECK(!result.error.message.empty());
    CHECK(result.error.ToString().find("500") != std::string::npos);

    server.Enqueue("not json");
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kProtocol);

    server.Enqueue("{\"code\":\"13001\",\"message\":\"house is not authorized\"}");
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kApi);
    CHECK_EQ_STR(result.error.code, "13001");
    CHECK_EQ_STR(result.error.message, "house is not authorized");
    CHECK(result.error.httpStatus == 200);
    CHECK(result.error.ToString().find("house is not authorized") != std::string::npos);

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{}}");
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kProtocol);
    CHECK(result.error.message.find("devices") != std::string::npos);

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{\"devices\":{}}}");
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kProtocol);

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{\"devices\":[42]}}");
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kProtocol);

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{\"devices\":[{\"deviceNo\":5}]}}");
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kProtocol);

    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{\"devices\":[{\"value\":\"x\"}]}}");
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kProtocol);

    server.Enqueue("{\"message\":\"no code\"}");
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kProtocol);

    // null collection == explicit empty success (Go nil); wrong type is an error.
    server.Enqueue("{\"code\":\"10000\",\"message\":\"ok\",\"data\":{\"devices\":null}}");
    result = api.GetDevices("1");
    CHECK(result.ok());
    CHECK(result.value.empty());

    // Numeric code is tolerated and parsed as its decimal text.
    server.Enqueue("{\"code\":10000,\"message\":\"ok\",\"data\":{\"devices\":[]}}");
    result = api.GetDevices("1");
    CHECK(result.ok());

    // HttpClient (like Go) reports any HTTP status as a transport success; the
    // body's code decides. A 404 carrying a valid success envelope is accepted.
    server.EnqueueStatus(404, EmptyDevicesBody());
    result = api.GetDevices("1");
    CHECK(result.ok());

    server.Stop();
    result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kTransport);
    CHECK(result.error.httpStatus == 0);
    CHECK(!result.error.message.empty());
}

void TestTransportInjectionAndDefaults()
{
    std::vector<dxh::duwi::HttpRequest> seen;
    CloudApiOptions options;
    options.baseUrl       = "http://fake.invalid/smarthome/v1/"; // trailing slash is trimmed
    options.appKey        = kAppKey;
    options.appSecret     = kAppSecret;
    options.appVersion    = kAppVersion;
    options.clientVersion = kClientVersion;
    options.clientModel   = kClientModel;
    options.hostSequence  = kHostSequence;
    options.hostSecretKey = kHostSecret;
    options.nowMillis     = []() { return kNowMs; };
    options.transport     = [&seen](const dxh::duwi::HttpRequest & request) {
        seen.push_back(request);
        dxh::duwi::HttpResult result;
        result.response.statusCode = 200;
        result.response.body       = request.url.find("/account/hostlogin") != std::string::npos
                      ? LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo)
                      : EmptyDevicesBody();
        return result;
    };

    CloudApi api(std::move(options));
    const HostLoginResult login = api.HostLogin();
    CHECK(login.ok());
    CHECK_EQ_INT(seen.size(), 1);
    if (seen.size() != 1)
    {
        return;
    }
    CHECK_EQ_STR(seen[0].method, "POST");
    CHECK_EQ_STR(seen[0].url, "http://fake.invalid/smarthome/v1/account/hostlogin");
    CHECK_EQ_STR(api.Options().baseUrl, "http://fake.invalid/smarthome/v1");

    auto headerValue = [&seen](std::string_view name) {
        for (const auto & header : seen[0].headers)
        {
            if (EqualsAsciiIgnoreCase(header.name, name))
            {
                return header.value;
            }
        }
        return std::string();
    };
    CHECK_EQ_STR(headerValue("appkey"), kAppKey);
    CHECK_EQ_STR(headerValue("time"), kNowText);
    CHECK(headerValue("accessToken").empty());
    CHECK(!headerValue("sign").empty());

    const std::optional<JsonValue> loginJson = JsonValue::Parse(seen[0].body);
    CHECK(loginJson.has_value());
    if (loginJson.has_value())
    {
        CHECK(loginJson->IsObject());
        const std::string randomCode = (*loginJson)["randomCode"].AsString();
        CHECK_EQ_INT(randomCode.size(), 8);
        bool alphanumeric = true;
        for (const char c : randomCode)
        {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
            alphanumeric  = alphanumeric && ok;
        }
        CHECK(alphanumeric);
        CHECK_EQ_STR((*loginJson)["hostSequence"].AsString(), kHostSequence);
        CHECK_EQ_STR((*loginJson)["authCode"].AsString(),
                     dxh::duwi::Md5HexUpper(std::string(kHostSequence) + randomCode + kHostSecret));
    }

    const CloudResult<std::vector<dxh::duwi::Device>> devices = api.GetDevices("1");
    CHECK(devices.ok());
    CHECK_EQ_INT(seen.size(), 2);
    if (seen.size() == 2)
    {
        CHECK(seen[1].url.find("http://fake.invalid/smarthome/v1/homeAssistant/deviceInfos?") == 0);
        CHECK(seen[1].url.find("houseNo=HOUSE+1%26x%3D2") != std::string::npos);
    }
}


// F-16: a 9-002 device's remoteLearn secondary call failing must fail the whole
// GetDevices call and never be reported as an empty/partial result.
void TestGetDevicesRemoteLearnFailureF16()
{
    LoopbackServer server;
    CHECK(server.Start());
    TestClock clock;
    TestRandom random;
    CloudApi api(MakeOptions(server, clock, random));

    server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
    CHECK(api.HostLogin().ok());

    server.Enqueue(R"JSON({
      "code":"10000","message":"success","data":{"devices":[{
        "deviceNo":"DEV-9002","deviceName":"Remote",
        "terminalSequence":"HOST SEQ/1+","hostSequence":null,"routeNum":1,
        "houseNo":"HOUSE 1&x=2","roomNo":"ROOM-2","isUse":0,"isOnline":false,
        "deviceTypeNo":"9-002","deviceSubTypeNo":"9-002-001","value":{"bindType":"ir"}
      }]}
    })JSON");
    server.Enqueue(R"JSON({"code":"16001","message":"remote info missing"})JSON");

    const CloudResult<std::vector<dxh::duwi::Device>> result = api.GetDevices("1");
    CHECK(!result.ok());
    CHECK(result.error.kind == CloudErrorKind::kApi);
    CHECK(result.error.code == "16001");
    CHECK(result.error.message == "remote info missing");
    CHECK(result.value.empty());

    const std::vector<CapturedRequest> requests = server.Requests();
    CHECK_EQ_INT(requests.size(), 3);
    if (requests.size() == 3)
    {
        CHECK_EQ_STR(requests[1].target, std::string("/smarthome/v1/homeAssistant/deviceInfos?") + kDeviceQuery);
        CHECK_EQ_STR(requests[2].target, "/smarthome/v1/device/getRemoteLearnItem?deviceNo=DEV-9002");
        CHECK_EQ_STR(requests[2].Header("accessToken"), kAccess1);
    }
}

// F-17: a business 10006 must trigger HostLogin and then retry successfully for
// every public business method, not just GetDevices.
void TestDirect10006ForAllBusinessMethodsF17()
{
    for (int method = 0; method < 5; ++method)
    {
        LoopbackServer server;
        CHECK(server.Start());
        TestClock clock;
        TestRandom random;
        random.codes = { kFixedRandomCode, "Zz9Yy8Xx" };
        CloudApi api(MakeOptions(server, clock, random));

        server.Enqueue(LoginSuccessBody(kAccess1, kFutureExpiry, kRefresh1, kFutureExpiry, kHouseNo));
        CHECK(api.HostLogin().ok());

        server.Enqueue("{\"code\":\"10006\",\"message\":\"refresh token expired\"}");
        server.Enqueue(LoginSuccessBody(kAccess2, kFutureExpiry, kRefresh2, kFutureExpiry, kHouseNo));

        bool success = false;
        if (method == 0)
        {
            server.Enqueue(EmptyDevicesBody());
            success = api.GetDevices("1").ok();
        }
        else if (method == 1)
        {
            server.Enqueue("{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"deviceGroups\":[]}}");
            success = api.GetDeviceGroups("1").ok();
        }
        else if (method == 2)
        {
            server.Enqueue("{\"code\":\"10000\",\"message\":\"success\",\"data\":{}}");
            success = api.GetRemoteLearnInfo("DEV-77").ok();
        }
        else
        {
            JsonValue command = JsonValue::MakeObject();
            command.Set("code", JsonValue("switch"));
            command.Set("value", JsonValue("on"));
            server.Enqueue("{\"code\":\"10000\",\"message\":\"success\",\"data\":null}");
            if (method == 3)
            {
                success = api.DeviceBatchCommandOperate("DEV-0001", { command }).ok();
            }
            else
            {
                success = api.DeviceGroupBatchCommandOperate("GROUP-1", { command }).ok();
            }
        }

        CHECK(success);
        CHECK_EQ_STR(api.AccessToken(), kAccess2);
        const std::vector<CapturedRequest> requests = server.Requests();
        CHECK_EQ_INT(requests.size(), 4);
        if (requests.size() == 4)
        {
            CHECK_EQ_STR(requests[1].Header("accessToken"), kAccess1);
            CHECK_EQ_STR(requests[2].target, "/smarthome/v1/account/hostlogin");
            CHECK_EQ_STR(requests[2].body, ExpectedLoginBody("Zz9Yy8Xx"));
            CHECK_EQ_STR(requests[3].Header("accessToken"), kAccess2);
        }
    }
}

} // namespace

int main()
{
    TestJsonParseAndTypes();
    TestJsonNumberPrecision();
    TestJsonStringsAndUnicode();
    TestJsonStrictParseErrors();
    TestJsonContainers();
    TestJsonDoubleRoundTrip();

    TestHostLoginWire();
    TestHostLoginErrorOutcomes();
    TestDeviceListWireAndParse();
    TestDeviceGroupsWireAndParse();
    TestRemoteLearnInfo();
    TestGetDevicesRemoteLearnFailureF16();
    TestBatchCommandBodies();
    TestAccessTokenExpiredRetry();
    TestAuthRetryLimit();
    TestRefreshReturns10006TriggersRelogin();
    TestDirect10006TriggersRelogin();
    TestDirect10006ForAllBusinessMethodsF17();
    TestLocalTokenExpiry();
    TestTokenExpiryBoundary();
    TestMalformedResponsesAndTransportErrors();
    TestTransportInjectionAndDefaults();

    std::printf("%d checks, %d failure(s)\n", gChecks.load(), gFailures.load());
    return gFailures.load() == 0 ? 0 : 1;
}
