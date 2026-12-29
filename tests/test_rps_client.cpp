/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-free RPS WebSocket client state machine
 * (src/host/RpsClient.h/.cpp), the C++ port of the Go baseline
 * dxh.homekit.core/src/internal/smarthome/rpsservice/module.go.
 *
 * Everything here is loopback only (127.0.0.1, port 0): a small RFC 6455
 * test server is implemented in this file with POSIX sockets + std::thread.
 * No real DUWI host, TLS certificate or production credential is used; all
 * app keys / secrets / tokens / house numbers below are FAKE test values.
 *
 * Build (C++17, clean under -Wall -Wextra -Werror -pedantic; needs OpenSSL
 * libssl + libcrypto and pthread).  Source list verified as the minimum link
 * set: HttpClient.cpp is NOT needed (WebSocketClient only needs Url.cpp and
 * NetInternal.cpp); JsonValue.cpp, Signatures.cpp, Crypto.cpp, Json.cpp and
 * platform/SecureRandom.cpp are needed by RpsClient.cpp's use of
 * duwi::RpsLinkMessage / duwi::JsonValue / the default CSPRNG.
 *
 *   macOS / Homebrew OpenSSL:
 *     c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *         tests/test_rps_client.cpp src/host/RpsClient.cpp \
 *         src/duwi/WebSocketClient.cpp src/duwi/Url.cpp \
 *         src/duwi/NetInternal.cpp src/duwi/JsonValue.cpp \
 *         src/duwi/Signatures.cpp src/duwi/Crypto.cpp src/duwi/Json.cpp \
 *         src/platform/SecureRandom.cpp \
 *         -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *         -lssl -lcrypto -pthread -o out/tests/dxh-rps-client-tests
 *     out/tests/dxh-rps-client-tests
 *
 *   Linux (OpenSSL in the default include/library path):
 *     c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *         tests/test_rps_client.cpp src/host/RpsClient.cpp \
 *         src/duwi/WebSocketClient.cpp src/duwi/Url.cpp \
 *         src/duwi/NetInternal.cpp src/duwi/JsonValue.cpp \
 *         src/duwi/Signatures.cpp src/duwi/Crypto.cpp src/duwi/Json.cpp \
 *         src/platform/SecureRandom.cpp \
 *         -lssl -lcrypto -pthread -o out/tests/dxh-rps-client-tests
 *     out/tests/dxh-rps-client-tests
 *
 *   If OpenSSL lives elsewhere add -I<prefix>/include -L<prefix>/lib (and
 *   optionally -Wl,-rpath,<prefix>/lib).
 *
 * Coverage:
 *   - full success flow LINK -> BIND -> bound -> DeviceValue /
 *     DeviceGroupValue, including exact wire bytes, UUID v4 clientID from
 *     injected random bytes, injected time, lower-case md5 sign and BIND JSON;
 *   - BIND credentials unavailable (no provider / nullopt / empty accessToken /
 *     empty houseNo / provider throws): kFailure + kDisconnected, no BIND;
 *   - LINK and BIND failure codes (including a non-string code and an
 *     arbitrary JSON msg), wrong-state replies, unknown namespace, invalid
 *     JSON, empty message, non-success business code, business messages before
 *     bound, absent and explicit-null msg -> non-fatal kProtocolWarning only;
 *   - &excision& stripping everywhere before JSON parsing (Link, Bind, value);
 *   - KEEPALIVE text sent on the injected interval, incoming KEEPALIVE ignored,
 *     read timeout after the injected deadline -> kFailure + kDisconnected;
 *   - Stop() wakes a blocked ReceiveMessage during handshake wait and after
 *     bound; Stop() from the event sink; no callbacks after Stop() returns;
 *   - peer Close and connect failure -> kFailure + kDisconnected, never bound;
 *   - Start() twice returns false; Start() again after Stop() works.
 *
 * The test prints "<n> checks, <m> failure(s)" and exits non-zero on failure.
 */

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/evp.h>

#include "duwi/Crypto.h"
#include "duwi/JsonValue.h"
#include "duwi/Signatures.h"
#include "host/RpsClient.h"

namespace {

using dxh::duwi::JsonValue;
using dxh::host::RpsBindCredentials;
using dxh::host::RpsBindCredentialsProvider;
using dxh::host::RpsClient;
using dxh::host::RpsClientOptions;
using dxh::host::RpsEvent;
using dxh::host::RpsEventType;
using dxh::host::RpsState;

static_assert(std::is_copy_constructible<RpsEvent>::value, "RpsEvent must be copyable");
static_assert(std::is_copy_assignable<RpsEvent>::value, "RpsEvent must be copyable");
static_assert(std::is_default_constructible<RpsEvent>::value, "RpsEvent must be default constructible");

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

#define CHECK(expression) Check((expression), #expression, __FILE__, __LINE__)

bool Contains(std::string_view haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string_view::npos;
}

bool WaitUntil(const std::function<bool()> & predicate, std::chrono::milliseconds timeout = std::chrono::seconds(5))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;)
    {
        if (predicate())
        {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

bool LooksLikeUuidV4(const std::string & id)
{
    if (id.size() != 36)
    {
        return false;
    }
    for (std::size_t i = 0; i < id.size(); ++i)
    {
        const char c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23)
        {
            if (c != '-')
            {
                return false;
            }
            continue;
        }
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
        {
            return false;
        }
    }
    if (id[14] != '4')
    {
        return false;
    }
    return id[19] == '8' || id[19] == '9' || id[19] == 'a' || id[19] == 'b';
}

const char kTestAppKey[] = "test-rps-app-key";
const char kTestSecretKey[] = "test-rps-secret-key";
const char kTestToken[] = "test-access-token";
const char kTestHouseNo[] = "house-42";
const char kTestTimeMs[] = "1700000000123";
const char kTestUuid[] = "00010203-0405-4607-8809-0a0b0c0d0e0f";
// md5("00010203-0405-4607-8809-0a0b0c0d0e0f" + "test-rps-secret-key" + "1700000000123")
const char kTestSign[] = "db98ec112be1aff1e206717346bbc59e";

std::string TestUuid()
{
    return std::string(kTestUuid);
}

std::string TestSign()
{
    return std::string(kTestSign);
}

std::string TestTimeMs()
{
    return std::string(kTestTimeMs);
}

std::string TestAppKey()
{
    return std::string(kTestAppKey);
}

const std::string kLinkOk = R"({"namespace":"Duwi.RPS.Link","result":{"code":"success","msg":"linked"}})";
const std::string kBindOk = R"({"namespace":"Duwi.RPS.Bind","result":{"code":"success","msg":"bound"}})";

// ---------------------------------------------------------------------------
// event recorder
// ---------------------------------------------------------------------------

class EventRecorder
{
public:
    void OnEvent(const RpsEvent & event)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mEvents.push_back(event);
        mCv.notify_all();
    }

    std::vector<RpsEvent> Snapshot() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mEvents;
    }

    std::size_t Count() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mEvents.size();
    }

    std::size_t CountType(RpsEventType type) const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return static_cast<std::size_t>(
            std::count_if(mEvents.begin(), mEvents.end(), [type](const RpsEvent & event) { return event.type == type; }));
    }

    bool WaitForCount(std::size_t count, std::chrono::milliseconds timeout = std::chrono::seconds(5)) const
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [this, count] { return mEvents.size() >= count; });
    }

    bool WaitForType(RpsEventType type, std::size_t minimum = 1,
                     std::chrono::milliseconds timeout = std::chrono::seconds(5)) const
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [this, type, minimum] {
            const auto count = std::count_if(mEvents.begin(), mEvents.end(),
                                             [type](const RpsEvent & event) { return event.type == type; });
            return static_cast<std::size_t>(count) >= minimum;
        });
    }

    bool WaitFor(const std::function<bool(const std::vector<RpsEvent> &)> & predicate,
                 std::chrono::milliseconds timeout = std::chrono::seconds(5)) const
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [this, &predicate] { return predicate(mEvents); });
    }

private:
    mutable std::mutex mMutex;
    mutable std::condition_variable mCv;
    std::vector<RpsEvent> mEvents;
};

const RpsEvent * FirstOfType(const std::vector<RpsEvent> & events, RpsEventType type)
{
    for (const RpsEvent & event : events)
    {
        if (event.type == type)
        {
            return &event;
        }
    }
    return nullptr;
}

std::size_t IndexOfType(const std::vector<RpsEvent> & events, RpsEventType type)
{
    for (std::size_t i = 0; i < events.size(); ++i)
    {
        if (events[i].type == type)
        {
            return i;
        }
    }
    return events.size();
}

// ---------------------------------------------------------------------------
// loopback WebSocket test server (minimal RFC 6455, POSIX sockets)
// ---------------------------------------------------------------------------

enum class IoStatus
{
    kOk,
    kTimeout,
    kClosed,
    kError,
};

IoStatus ReadExact(int fd, std::string & out, std::size_t count, std::chrono::steady_clock::time_point deadline)
{
    out.clear();
    out.reserve(count);
    while (out.size() < count)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
        {
            return IoStatus::kTimeout;
        }
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (remaining < 1)
        {
            remaining = 1;
        }
        if (remaining > 1000)
        {
            remaining = 1000;
        }
        pollfd p{};
        p.fd = fd;
        p.events = POLLIN;
        const int ready = ::poll(&p, 1, static_cast<int>(remaining));
        if (ready < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return IoStatus::kError;
        }
        if (ready == 0)
        {
            continue;
        }
        if ((p.revents & POLLIN) == 0)
        {
            if ((p.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0)
            {
                return IoStatus::kClosed;
            }
            return IoStatus::kError;
        }
        char buffer[4096];
        const std::size_t want = std::min(count - out.size(), sizeof(buffer));
        const ssize_t n = ::recv(fd, buffer, want, 0);
        if (n == 0)
        {
            return IoStatus::kClosed;
        }
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return IoStatus::kError;
        }
        out.append(buffer, static_cast<std::size_t>(n));
    }
    return IoStatus::kOk;
}

bool SendAll(int fd, std::string_view data)
{
    std::size_t offset = 0;
    while (offset < data.size())
    {
        const ssize_t n = ::send(fd, data.data() + offset, data.size() - offset, 0);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            return false;
        }
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

std::string ReadHttpRequestHead(int fd)
{
    std::string head;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (head.size() < 64 * 1024)
    {
        std::string ch;
        if (ReadExact(fd, ch, 1, deadline) != IoStatus::kOk)
        {
            return std::string();
        }
        head.push_back(ch[0]);
        if (head.size() >= 4 && head.compare(head.size() - 4, 4, "\r\n\r\n") == 0)
        {
            return head;
        }
    }
    return std::string();
}

bool LowerEquals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z')
        {
            ca = static_cast<char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z')
        {
            cb = static_cast<char>(cb - 'A' + 'a');
        }
        if (ca != cb)
        {
            return false;
        }
    }
    return true;
}

std::string HeaderValue(std::string_view head, std::string_view name)
{
    std::size_t lineStart = 0;
    while (lineStart < head.size())
    {
        const std::size_t lineEnd = head.find("\r\n", lineStart);
        if (lineEnd == std::string_view::npos)
        {
            break;
        }
        const std::string_view line = head.substr(lineStart, lineEnd - lineStart);
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos && LowerEquals(line.substr(0, colon), name))
        {
            std::size_t valueStart = colon + 1;
            while (valueStart < line.size() && (line[valueStart] == ' ' || line[valueStart] == '\t'))
            {
                ++valueStart;
            }
            return std::string(line.substr(valueStart));
        }
        lineStart = lineEnd + 2;
    }
    return std::string();
}

std::string Base64Sha1(std::string_view input)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_Digest(input.data(), input.size(), digest, &length, EVP_sha1(), nullptr) != 1 || length != 20)
    {
        return std::string();
    }
    std::string encoded(4 * ((length + 2) / 3) + 1, '\0');
    const int written = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&encoded[0]), digest, static_cast<int>(length));
    if (written < 0)
    {
        return std::string();
    }
    encoded.resize(static_cast<std::size_t>(written));
    return encoded;
}

std::string WebSocketAcceptFor(std::string_view key)
{
    return Base64Sha1(std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
}

int ListenLoopback(std::uint16_t & port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return -1;
    }
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(fd, 16) != 0)
    {
        ::close(fd);
        return -1;
    }
    sockaddr_in bound{};
    socklen_t length = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&bound), &length) != 0)
    {
        ::close(fd);
        return -1;
    }
    port = ntohs(bound.sin_port);
    return fd;
}

std::uint16_t FindUnusedLoopbackPort()
{
    std::uint16_t port = 0;
    const int fd = ListenLoopback(port);
    if (fd >= 0)
    {
        ::close(fd);
    }
    return port;
}

struct WsFrame
{
    bool fin = false;
    bool masked = false;
    int opcode = -1;
    std::string payload;
};

class WsConnection
{
public:
    enum class Status
    {
        kFrame,
        kTimeout,
        kClosed,
        kError,
    };

    explicit WsConnection(int fd) : mFd(fd) {}

    Status ReadFrame(WsFrame & frame, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::string header;
        IoStatus io = ReadExact(mFd, header, 2, deadline);
        if (io != IoStatus::kOk)
        {
            return FromIo(io);
        }
        const unsigned char first = static_cast<unsigned char>(header[0]);
        const unsigned char second = static_cast<unsigned char>(header[1]);
        frame.fin = (first & 0x80) != 0;
        frame.opcode = first & 0x0F;
        frame.masked = (second & 0x80) != 0;
        std::uint64_t length = second & 0x7F;
        if (length == 126 || length == 127)
        {
            const std::size_t bytes = length == 126 ? 2 : 8;
            std::string extended;
            io = ReadExact(mFd, extended, bytes, deadline);
            if (io != IoStatus::kOk)
            {
                return FromIo(io);
            }
            length = 0;
            for (const char c : extended)
            {
                length = (length << 8) | static_cast<unsigned char>(c);
            }
        }
        if (length > (static_cast<std::uint64_t>(1) << 26))
        {
            return Status::kError;
        }
        std::string mask;
        if (frame.masked)
        {
            io = ReadExact(mFd, mask, 4, deadline);
            if (io != IoStatus::kOk)
            {
                return FromIo(io);
            }
        }
        std::string payload;
        if (length > 0)
        {
            io = ReadExact(mFd, payload, static_cast<std::size_t>(length), deadline);
            if (io != IoStatus::kOk)
            {
                return FromIo(io);
            }
        }
        if (frame.masked)
        {
            for (std::size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<char>(static_cast<unsigned char>(payload[i]) ^
                                               static_cast<unsigned char>(mask[i % 4]));
            }
        }
        frame.payload = std::move(payload);
        return Status::kFrame;
    }

    bool SendFrame(int opcode, std::string_view payload)
    {
        std::string out;
        out.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));
        const std::size_t length = payload.size();
        if (length <= 125)
        {
            out.push_back(static_cast<char>(length));
        }
        else if (length <= 0xFFFF)
        {
            out.push_back(static_cast<char>(126));
            out.push_back(static_cast<char>((length >> 8) & 0xFF));
            out.push_back(static_cast<char>(length & 0xFF));
        }
        else
        {
            out.push_back(static_cast<char>(127));
            const std::uint64_t wide = static_cast<std::uint64_t>(length);
            for (int shift = 56; shift >= 0; shift -= 8)
            {
                out.push_back(static_cast<char>((wide >> shift) & 0xFF));
            }
        }
        out.append(payload.data(), payload.size());
        return SendAll(mFd, out);
    }

    bool SendText(std::string_view text)
    {
        return SendFrame(1, text);
    }

    bool SendClose(std::uint16_t code, std::string_view reason)
    {
        std::string payload(2, '\0');
        payload[0] = static_cast<char>((code >> 8) & 0xFF);
        payload[1] = static_cast<char>(code & 0xFF);
        payload.append(reason.data(), reason.size());
        return SendFrame(8, payload);
    }

private:
    static Status FromIo(IoStatus status)
    {
        switch (status)
        {
        case IoStatus::kTimeout:
            return Status::kTimeout;
        case IoStatus::kClosed:
            return Status::kClosed;
        case IoStatus::kOk:
            return Status::kFrame;
        case IoStatus::kError:
            return Status::kError;
        }
        return Status::kError;
    }

    int mFd;
};

class WsTestServer
{
public:
    using Handler = std::function<void(WsConnection &)>;

    explicit WsTestServer(Handler handler) : mHandler(std::move(handler))
    {
        mListenFd = ListenLoopback(mPort);
        if (mListenFd >= 0)
        {
            mAcceptThread = std::thread(&WsTestServer::AcceptLoop, this);
        }
    }

    ~WsTestServer()
    {
        mStop.store(true);
        if (mAcceptThread.joinable())
        {
            mAcceptThread.join();
        }
        std::lock_guard<std::mutex> lock(mMutex);
        for (const int fd : mFds)
        {
            ::shutdown(fd, SHUT_RDWR);
        }
        for (std::thread & worker : mWorkers)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
        for (const int fd : mFds)
        {
            ::close(fd);
        }
        mFds.clear();
    }

    WsTestServer(const WsTestServer &) = delete;
    WsTestServer & operator=(const WsTestServer &) = delete;

    std::string Url() const
    {
        if (mListenFd < 0)
        {
            return std::string();
        }
        return "ws://127.0.0.1:" + std::to_string(mPort) + "/";
    }

    int HandlerCount() const
    {
        return mHandlerCount.load();
    }

private:
    void AcceptLoop()
    {
        while (!mStop.load())
        {
            pollfd p{};
            p.fd = mListenFd;
            p.events = POLLIN;
            const int ready = ::poll(&p, 1, 25);
            if (ready <= 0)
            {
                continue;
            }
            const int fd = ::accept(mListenFd, nullptr, nullptr);
            if (fd < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                if (mStop.load())
                {
                    break;
                }
                continue;
            }
#ifdef SO_NOSIGPIPE
            int one = 1;
            (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            if (mStop.load())
            {
                ::close(fd);
                break;
            }
            std::lock_guard<std::mutex> lock(mMutex);
            mFds.push_back(fd);
            mWorkers.emplace_back(&WsTestServer::Worker, this, fd);
        }
    }

    void Worker(int fd)
    {
        const std::string head = ReadHttpRequestHead(fd);
        if (head.empty())
        {
            return;
        }
        const std::string key = HeaderValue(head, "sec-websocket-key");
        if (key.empty())
        {
            return;
        }
        const std::string accept = WebSocketAcceptFor(key);
        if (accept.empty())
        {
            return;
        }
        const std::string response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                     "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
        if (!SendAll(fd, response))
        {
            return;
        }
        mHandlerCount.fetch_add(1);
        WsConnection connection(fd);
        if (mHandler)
        {
            try
            {
                mHandler(connection);
            }
            catch (...)
            {
                // A test handler exception is reported by a failed CHECK elsewhere.
            }
        }
    }

    Handler mHandler;
    int mListenFd = -1;
    std::uint16_t mPort = 0;
    std::atomic<bool> mStop{ false };
    std::atomic<int> mHandlerCount{ 0 };
    std::thread mAcceptThread;
    std::mutex mMutex;
    std::vector<std::thread> mWorkers;
    std::vector<int> mFds;
};

// ---------------------------------------------------------------------------
// RpsClient options used by the tests (fake credentials only)
// ---------------------------------------------------------------------------

RpsClientOptions MakeOptions(const std::string & url, EventRecorder & recorder)
{
    RpsClientOptions options;
    options.url = url;
    options.appKey = kTestAppKey;
    options.secretKey = kTestSecretKey;
    options.keepAliveInterval = std::chrono::seconds(60);
    options.nowMs = [] { return std::int64_t{ 1700000000123 }; };
    options.randomBytes = [](void * data, std::size_t size, std::string * error) {
        if (size != 16)
        {
            if (error != nullptr)
            {
                *error = "test random source only provides 16 bytes";
            }
            return false;
        }
        auto * bytes = static_cast<unsigned char *>(data);
        for (std::size_t i = 0; i < size; ++i)
        {
            bytes[i] = static_cast<unsigned char>(i);
        }
        return true;
    };
    options.bindCredentials = []() -> std::optional<RpsBindCredentials> {
        return RpsBindCredentials{ kTestToken, kTestHouseNo };
    };
    options.onEvent = [&recorder](const RpsEvent & event) { recorder.OnEvent(event); };
    return options;
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

void TestFullSuccessFlow()
{
    const std::string deviceValue =
        R"({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":)"
        R"({"deviceNo":"d1","value":{"on":true,"temp":-1.5}}}})";
    const std::string groupValue =
        R"({"namespace":"Duwi.RPS.DeviceGroupValue","result":{"code":"success","msg":[1,true,null,"x"]}})";

    std::mutex observedMutex;
    std::string linkFrame;
    std::string bindFrame;
    std::atomic<int> keepAliveCount{ 0 };

    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(observedMutex);
            linkFrame = frame.payload;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(observedMutex);
            bindFrame = frame.payload;
        }
        if (!connection.SendText(kBindOk) || !connection.SendText(deviceValue) || !connection.SendText(groupValue))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
            if (frame.opcode == 1 && frame.payload == "KEEPALIVE")
            {
                keepAliveCount.fetch_add(1);
            }
        }
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(!client.IsRunning());
    CHECK(!client.IsBound());

    CHECK(client.Start());
    CHECK(!client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kBound));
    CHECK(recorder.WaitForType(RpsEventType::kDeviceValue));
    CHECK(recorder.WaitForType(RpsEventType::kDeviceGroupValue));
    CHECK(client.IsBound());
    CHECK(client.IsRunning());
    CHECK(client.State() == RpsState::kBound);

    const std::vector<RpsEvent> events = recorder.Snapshot();
    CHECK(events.size() == 5);
    if (events.size() >= 5)
    {
        CHECK(events[0].type == RpsEventType::kConnected);
        CHECK(events[1].type == RpsEventType::kLinkAccepted);
        CHECK(events[2].type == RpsEventType::kBound);
        CHECK(events[3].type == RpsEventType::kDeviceValue);
        CHECK(events[4].type == RpsEventType::kDeviceGroupValue);
        CHECK(events[0].detail.has_value());
        CHECK(events[1].nameSpace.has_value() && *events[1].nameSpace == "Duwi.RPS.Link");
        CHECK(events[1].code.has_value() && *events[1].code == "success");
        CHECK(events[1].msg.has_value() && events[1].msg->IsString() && events[1].msg->AsString() == "linked");
        CHECK(events[2].nameSpace.has_value() && *events[2].nameSpace == "Duwi.RPS.Bind");
        CHECK(events[2].code.has_value() && *events[2].code == "success");
        CHECK(events[2].msg.has_value() && events[2].msg->AsString() == "bound");
        CHECK(!events[1].raw.has_value());
        CHECK(!events[2].raw.has_value());
    }

    const RpsEvent * device = FirstOfType(events, RpsEventType::kDeviceValue);
    CHECK(device != nullptr);
    if (device != nullptr)
    {
        CHECK(device->nameSpace.has_value() && *device->nameSpace == "Duwi.RPS.DeviceValue");
        CHECK(device->code.has_value() && *device->code == "success");
        CHECK(device->msg.has_value() && device->msg->IsObject());
        if (device->msg.has_value())
        {
            const JsonValue * number = device->msg->Find("deviceNo");
            CHECK(number != nullptr && number->IsString() && number->AsString() == "d1");
            const JsonValue * value = device->msg->Find("value");
            CHECK(value != nullptr && value->IsObject());
            if (value != nullptr && value->IsObject())
            {
                CHECK(value->Find("on") != nullptr && value->Find("on")->IsBool());
                CHECK(value->Find("on") != nullptr && value->Find("on")->AsBool(false));
                CHECK(value->Find("temp") != nullptr && value->Find("temp")->AsDouble(0.0) == -1.5);
            }
        }
        CHECK(!device->raw.has_value());
    }

    const RpsEvent * group = FirstOfType(events, RpsEventType::kDeviceGroupValue);
    CHECK(group != nullptr);
    if (group != nullptr)
    {
        CHECK(group->nameSpace.has_value() && *group->nameSpace == "Duwi.RPS.DeviceGroupValue");
        CHECK(group->code.has_value() && *group->code == "success");
        CHECK(group->msg.has_value() && group->msg->IsArray());
        if (group->msg.has_value() && group->msg->IsArray())
        {
            const JsonValue::Array & items = group->msg->Items();
            CHECK(items.size() == 4);
            if (items.size() == 4)
            {
                CHECK(items[0].AsInt64(-1) == 1);
                CHECK(items[1].IsBool() && items[1].AsBool(false));
                CHECK(items[2].IsNull());
                CHECK(items[3].IsString() && items[3].AsString() == "x");
            }
        }
    }

    std::string linkText;
    std::string bindText;
    {
        std::lock_guard<std::mutex> lock(observedMutex);
        linkText = linkFrame;
        bindText = bindFrame;
    }

    CHECK(linkText.rfind("LINK ", 0) == 0);
    if (linkText.rfind("LINK ", 0) == 0)
    {
        const std::optional<JsonValue> link = JsonValue::Parse(std::string_view(linkText).substr(5));
        CHECK(link.has_value() && link->IsObject());
        if (link.has_value() && link->IsObject())
        {
            CHECK(link->Size() == 4);
            const JsonValue * clientIdValue = link->Find("clientID");
            std::string clientId;
            if (clientIdValue != nullptr && clientIdValue->IsString())
            {
                clientId = clientIdValue->AsString();
            }
            CHECK(clientId == TestUuid());
            CHECK(LooksLikeUuidV4(clientId));
            CHECK(link->Find("appKey") != nullptr && link->Find("appKey")->AsString() == TestAppKey());
            CHECK(link->Find("time") != nullptr && link->Find("time")->AsString() == TestTimeMs());
            const JsonValue * signValue = link->Find("sign");
            std::string sign;
            if (signValue != nullptr && signValue->IsString())
            {
                sign = signValue->AsString();
            }
            CHECK(sign == TestSign());
            CHECK(sign == dxh::duwi::RpsLinkSign(clientId, kTestSecretKey, TestTimeMs()));
            CHECK(sign == dxh::duwi::Md5Hex(clientId + kTestSecretKey + TestTimeMs()));
            CHECK(sign.size() == 32 && LooksLikeUuidV4(clientId));
            bool lowerHex = true;
            for (const char c : sign)
            {
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                {
                    lowerHex = false;
                }
            }
            CHECK(lowerHex);
        }
    }

    CHECK(bindText.rfind("BIND ", 0) == 0);
    if (bindText.rfind("BIND ", 0) == 0)
    {
        const std::optional<JsonValue> bind = JsonValue::Parse(std::string_view(bindText).substr(5));
        CHECK(bind.has_value() && bind->IsObject());
        if (bind.has_value() && bind->IsObject())
        {
            CHECK(bind->Size() == 2);
            CHECK(bind->Find("accessToken") != nullptr && bind->Find("accessToken")->AsString() == kTestToken);
            CHECK(bind->Find("houseNo") != nullptr && bind->Find("houseNo")->AsString() == kTestHouseNo);
            CHECK(bind->Serialize() == std::string_view(bindText).substr(5));
        }
    }

    const std::size_t countBeforeStop = recorder.Count();
    client.Stop();
    CHECK(!client.IsRunning());
    CHECK(!client.IsBound());
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(recorder.Count() == countBeforeStop);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(recorder.Count() == countBeforeStop);
    CHECK(keepAliveCount.load() == 0);
    CHECK(recorder.CountType(RpsEventType::kFailure) == 0);
    CHECK(recorder.CountType(RpsEventType::kDisconnected) == 0);
}

void TestArbitraryJsonValueMessages()
{
    struct ValueCase
    {
        RpsEventType type;
        const char * text;
        const char * serialized;
    };
    const ValueCase cases[] = {
        { RpsEventType::kDeviceValue,
          R"json({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":"text"}})json", R"json("text")json" },
        { RpsEventType::kDeviceValue,
          R"json({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":42}})json", "42" },
        { RpsEventType::kDeviceValue,
          R"json({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":false}})json", "false" },
        { RpsEventType::kDeviceValue,
          R"json({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":[1,"two",null,{"k":3}]}})json",
          R"json([1,"two",null,{"k":3}])json" },
        { RpsEventType::kDeviceValue,
          R"json({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":{"nested":{"a":[1,2,3]}}}})json",
          R"json({"nested":{"a":[1,2,3]}})json" },
        { RpsEventType::kDeviceValue,
          R"json({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":1.50}})json", "1.50" },
        { RpsEventType::kDeviceGroupValue,
          R"json({"namespace":"Duwi.RPS.DeviceGroupValue","result":{"code":"success","msg":{"groupNo":"g1","count":2}}})json",
          R"json({"groupNo":"g1","count":2})json" },
    };
    constexpr std::size_t kCaseCount = sizeof(cases) / sizeof(cases[0]);

    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kBindOk))
        {
            return;
        }
        for (const ValueCase & valueCase : cases)
        {
            if (!connection.SendText(valueCase.text))
            {
                return;
            }
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
        }
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));
    CHECK(client.Start());
    CHECK(recorder.WaitFor([&](const std::vector<RpsEvent> & events) {
        const auto count = std::count_if(events.begin(), events.end(), [](const RpsEvent & event) {
            return event.type == RpsEventType::kDeviceValue || event.type == RpsEventType::kDeviceGroupValue;
        });
        return static_cast<std::size_t>(count) >= kCaseCount;
    }));

    const std::vector<RpsEvent> events = recorder.Snapshot();
    std::size_t index = 0;
    for (const RpsEvent & event : events)
    {
        if (event.type != RpsEventType::kDeviceValue && event.type != RpsEventType::kDeviceGroupValue)
        {
            continue;
        }
        CHECK(index < kCaseCount);
        if (index < kCaseCount)
        {
            CHECK(event.type == cases[index].type);
            CHECK(event.msg.has_value());
            if (event.msg.has_value())
            {
                CHECK(event.msg->Serialize() == cases[index].serialized);
            }
        }
        ++index;
    }
    CHECK(index == kCaseCount);
    CHECK(recorder.CountType(RpsEventType::kProtocolWarning) == 0);
    client.Stop();
}

void TestDefaultsAndDefaultInjection()
{
    const RpsClientOptions defaults;
    CHECK(defaults.keepAliveInterval == std::chrono::seconds(20));
    CHECK(defaults.webSocketOptions.readTimeout == std::chrono::seconds(120));
    CHECK(defaults.url.empty());
    CHECK(!defaults.randomBytes);
    CHECK(!defaults.nowMs);
    CHECK(!defaults.bindCredentials);
    CHECK(!defaults.onEvent);

    std::mutex observedMutex;
    std::string linkText;

    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(observedMutex);
            linkText = frame.payload;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kBindOk))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
        }
    });

    // Use the real CSPRNG (platform::FillRandomBytes) and the system clock.
    EventRecorder recorder;
    RpsClientOptions options = MakeOptions(server.Url(), recorder);
    options.randomBytes = RpsClientOptions{}.randomBytes;
    options.nowMs = RpsClientOptions{}.nowMs;
    const std::int64_t timeBefore = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now().time_since_epoch()).count();
    RpsClient client(std::move(options));
    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kBound));
    const std::int64_t timeAfter = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch()).count();
    CHECK(client.IsBound());

    std::string text;
    {
        std::lock_guard<std::mutex> lock(observedMutex);
        text = linkText;
    }
    CHECK(text.rfind("LINK ", 0) == 0);
    if (text.rfind("LINK ", 0) == 0)
    {
        const std::optional<JsonValue> link = JsonValue::Parse(std::string_view(text).substr(5));
        CHECK(link.has_value() && link->IsObject());
        if (link.has_value() && link->IsObject())
        {
            const JsonValue * clientIdValue = link->Find("clientID");
            CHECK(clientIdValue != nullptr && clientIdValue->IsString());
            if (clientIdValue != nullptr && clientIdValue->IsString())
            {
                const std::string clientId = clientIdValue->AsString();
                CHECK(LooksLikeUuidV4(clientId));
                const JsonValue * timeValue = link->Find("time");
                CHECK(timeValue != nullptr && timeValue->IsString());
                if (timeValue != nullptr && timeValue->IsString())
                {
                    const std::string time = timeValue->AsString();
                    bool digits = !time.empty();
                    for (const char c : time)
                    {
                        if (c < '0' || c > '9')
                        {
                            digits = false;
                        }
                    }
                    CHECK(digits);
                    if (digits)
                    {
                        const std::int64_t parsed = std::stoll(time);
                        CHECK(parsed >= timeBefore - 1000);
                        CHECK(parsed <= timeAfter + 1000);
                        const JsonValue * signValue = link->Find("sign");
                        CHECK(signValue != nullptr && signValue->IsString());
                        if (signValue != nullptr && signValue->IsString())
                        {
                            CHECK(signValue->AsString() == dxh::duwi::RpsLinkSign(clientId, kTestSecretKey, time));
                        }
                    }
                }
            }
        }
    }
    client.Stop();
}

void TestRestartAfterStop()
{
    WsTestServer server([](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kBindOk))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
        }
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));

    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kBound));
    client.Stop();
    CHECK(!client.IsRunning());
    CHECK(client.State() == RpsState::kDisconnected);

    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kBound, 2));
    CHECK(client.IsBound());
    client.Stop();
    CHECK(!client.IsRunning());
    CHECK(recorder.CountType(RpsEventType::kBound) == 2);
    CHECK(recorder.CountType(RpsEventType::kConnected) == 2);
    CHECK(WaitUntil([&] { return server.HandlerCount() == 2; }, std::chrono::seconds(2)));
}

void TestExcisionAndDiagnostics()
{
    const std::string unknownNamespace = R"({"namespace":"Duwi.RPS.Other","result":{"code":"success","msg":{}}})";
    const std::string preBoundValue =
        R"({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":{"x":1}}})";
    const std::string wrongStateBind = R"({"namespace":"Duwi.RPS.Bind","result":{"code":"success","msg":"early"}})";
    const std::string malformedCodeLink = R"({"namespace":"Duwi.RPS.Link","result":{"code":123,"msg":"bad"}})";
    const std::string malformedResultLink = R"({"namespace":"Duwi.RPS.Link","result":[1,2]})";
    const std::string linkOkExcised =
        R"(&excision&{"name&excision&space":"Duwi.RPS.Link","result":{"code":"success","msg":"linked"}}&excision&)";
    const std::string preBoundGroup =
        R"({"namespace":"Duwi.RPS.DeviceGroupValue","result":{"code":"success","msg":[1]}})";
    const std::string bindOkExcised =
        R"(&excision&{"namespace":"Duwi.RPS.Bind","result":{"code":"success","msg":"bound"}})";
    const std::string failedValue =
        R"({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"failed","msg":{"x":2}}})";
    const std::string missingMsg = R"({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success"}})";
    const std::string nullMsg =
        R"({"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":null}})";
    const std::string acceptedValue =
        R"(&excision&{"namespace":"Duwi.RPS.DeviceValue","result":{"code":"success","msg":{"v":2,"ok":true}}}&excision&)";

    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText("{broken") || !connection.SendText("") || !connection.SendText("KEEPALIVE") ||
            !connection.SendText(unknownNamespace) || !connection.SendText(preBoundValue) ||
            !connection.SendText(wrongStateBind) || !connection.SendText(malformedCodeLink) ||
            !connection.SendText(malformedResultLink) || !connection.SendText(linkOkExcised))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(preBoundGroup) || !connection.SendText(bindOkExcised) ||
            !connection.SendText(failedValue) || !connection.SendText("KEEPALIVE") ||
            !connection.SendText(missingMsg) || !connection.SendText(nullMsg) ||
            !connection.SendText(acceptedValue))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
        }
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));
    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kDeviceValue));
    CHECK(recorder.WaitForType(RpsEventType::kBound));

    const std::vector<RpsEvent> events = recorder.Snapshot();
    CHECK(recorder.CountType(RpsEventType::kDeviceValue) == 1);
    CHECK(recorder.CountType(RpsEventType::kDeviceGroupValue) == 0);
    CHECK(recorder.CountType(RpsEventType::kProtocolWarning) == 11);
    CHECK(recorder.CountType(RpsEventType::kBound) == 1);
    CHECK(recorder.CountType(RpsEventType::kLinkAccepted) == 1);
    CHECK(recorder.CountType(RpsEventType::kFailure) == 0);
    CHECK(recorder.CountType(RpsEventType::kDisconnected) == 0);
    CHECK(client.IsBound());
    CHECK(client.IsRunning());

    std::size_t invalidJsonWarnings = 0;
    std::size_t notBoundWarnings = 0;
    std::size_t failedCodeWarnings = 0;
    std::size_t missingOrNullMsgWarnings = 0;
    std::size_t unknownNamespaceWarnings = 0;
    std::size_t wrongStateWarnings = 0;
    std::size_t malformedCodeWarnings = 0;
    std::size_t malformedResultWarnings = 0;
    std::size_t warningsWithRaw = 0;
    for (const RpsEvent & event : events)
    {
        if (event.type != RpsEventType::kProtocolWarning)
        {
            continue;
        }
        if (event.detail.has_value())
        {
            if (Contains(*event.detail, "invalid JSON"))
            {
                ++invalidJsonWarnings;
            }
            if (Contains(*event.detail, "not bound"))
            {
                ++notBoundWarnings;
            }
            if (Contains(*event.detail, "non-success code"))
            {
                ++failedCodeWarnings;
            }
            if (Contains(*event.detail, "non-null msg"))
            {
                ++missingOrNullMsgWarnings;
            }
            if (Contains(*event.detail, "response in state"))
            {
                ++wrongStateWarnings;
            }
            if (Contains(*event.detail, "result.code is not a JSON string"))
            {
                ++malformedCodeWarnings;
            }
            if (Contains(*event.detail, "result is not a JSON object"))
            {
                ++malformedResultWarnings;
            }
        }
        if (event.nameSpace.has_value() && *event.nameSpace == "Duwi.RPS.Other")
        {
            ++unknownNamespaceWarnings;
        }
        if (event.raw.has_value())
        {
            ++warningsWithRaw;
        }
    }
    CHECK(invalidJsonWarnings == 2); // "{broken" and ""
    CHECK(notBoundWarnings == 2);    // DeviceValue + DeviceGroupValue before bound
    CHECK(failedCodeWarnings == 1);
    CHECK(missingOrNullMsgWarnings == 2);
    CHECK(unknownNamespaceWarnings == 1);
    CHECK(wrongStateWarnings == 1); // Bind success while state is kLinking
    CHECK(malformedCodeWarnings == 1);
    CHECK(malformedResultWarnings == 1);
    CHECK(warningsWithRaw == 11);

    const std::size_t boundIndex = IndexOfType(events, RpsEventType::kBound);
    const std::size_t valueIndex = IndexOfType(events, RpsEventType::kDeviceValue);
    CHECK(boundIndex < valueIndex);

    const RpsEvent * accepted = FirstOfType(events, RpsEventType::kDeviceValue);
    CHECK(accepted != nullptr);
    if (accepted != nullptr)
    {
        CHECK(accepted->nameSpace.has_value() && *accepted->nameSpace == "Duwi.RPS.DeviceValue");
        CHECK(accepted->code.has_value() && *accepted->code == "success");
        CHECK(accepted->msg.has_value() && accepted->msg->IsObject());
        if (accepted->msg.has_value())
        {
            CHECK(accepted->msg->Serialize() == R"({"v":2,"ok":true})");
        }
    }

    client.Stop();
    CHECK(client.State() == RpsState::kDisconnected);
}

void RunBindCredentialFailureCase(const char * label, RpsBindCredentialsProvider provider, const char * expectedDetail)
{
    std::mutex observedMutex;
    std::string unexpectedText;
    std::atomic<int> textFrames{ 0 };

    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
            if (frame.opcode == 1)
            {
                textFrames.fetch_add(1);
                std::lock_guard<std::mutex> lock(observedMutex);
                unexpectedText = frame.payload;
            }
        }
    });

    EventRecorder recorder;
    RpsClientOptions options = MakeOptions(server.Url(), recorder);
    options.bindCredentials = std::move(provider);
    RpsClient client(std::move(options));

    CHECK(client.Start());
    const bool failed = recorder.WaitForType(RpsEventType::kFailure);
    CHECK(failed);
    CHECK(recorder.WaitForType(RpsEventType::kDisconnected));
    CHECK(WaitUntil([&] { return !client.IsRunning(); }, std::chrono::seconds(2)));
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(!client.IsBound());

    std::fprintf(stderr, "  [credential case] %s\n", label);
    if (failed)
    {
        const std::vector<RpsEvent> events = recorder.Snapshot();
        const RpsEvent * failure = FirstOfType(events, RpsEventType::kFailure);
        CHECK(failure != nullptr);
        if (failure != nullptr)
        {
            CHECK(failure->detail.has_value() && Contains(*failure->detail, expectedDetail));
            CHECK(failure->nameSpace.has_value() && *failure->nameSpace == "Duwi.RPS.Link");
            CHECK(failure->code.has_value() && *failure->code == "success");
            CHECK(failure->raw.has_value());
        }
        CHECK(recorder.CountType(RpsEventType::kLinkAccepted) == 1);
        CHECK(recorder.CountType(RpsEventType::kBound) == 0);
        CHECK(recorder.CountType(RpsEventType::kDeviceValue) == 0);
        CHECK(recorder.CountType(RpsEventType::kDeviceGroupValue) == 0);
    }
    CHECK(textFrames.load() == 0);
    {
        std::lock_guard<std::mutex> lock(observedMutex);
        CHECK(unexpectedText.empty());
    }
    client.Stop();
}

void TestBindCredentialFailures()
{
    RunBindCredentialFailureCase("no provider", RpsBindCredentialsProvider{}, "no bind credentials provider");
    RunBindCredentialFailureCase(
        "nullopt",
        []() -> std::optional<RpsBindCredentials> { return std::nullopt; },
        "returned no value");
    RunBindCredentialFailureCase(
        "empty accessToken",
        []() -> std::optional<RpsBindCredentials> { return RpsBindCredentials{ "", kTestHouseNo }; },
        "accessToken or houseNo is empty");
    RunBindCredentialFailureCase(
        "empty houseNo",
        []() -> std::optional<RpsBindCredentials> { return RpsBindCredentials{ kTestToken, "" }; },
        "accessToken or houseNo is empty");
    RunBindCredentialFailureCase(
        "provider throws",
        []() -> std::optional<RpsBindCredentials> { throw std::runtime_error("boom"); },
        "threw");
}

void TestLinkFailure()
{
    const std::string linkFailure =
        R"({"namespace":"Duwi.RPS.Link","result":{"code":"failed","msg":{"reason":"denied"}}})";

    std::atomic<int> textFramesAfterLink{ 0 };
    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(linkFailure))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
            if (frame.opcode == 1)
            {
                textFramesAfterLink.fetch_add(1);
            }
        }
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));
    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kFailure));
    CHECK(recorder.WaitForType(RpsEventType::kDisconnected));
    CHECK(WaitUntil([&] { return !client.IsRunning(); }, std::chrono::seconds(2)));
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(!client.IsBound());

    const std::vector<RpsEvent> events = recorder.Snapshot();
    const RpsEvent * failure = FirstOfType(events, RpsEventType::kFailure);
    CHECK(failure != nullptr);
    if (failure != nullptr)
    {
        CHECK(failure->detail.has_value() && Contains(*failure->detail, "Duwi.RPS.Link failed"));
        CHECK(failure->nameSpace.has_value() && *failure->nameSpace == "Duwi.RPS.Link");
        CHECK(failure->code.has_value() && *failure->code == "failed");
        CHECK(failure->msg.has_value() && failure->msg->IsObject());
        if (failure->msg.has_value())
        {
            CHECK(failure->msg->Find("reason") != nullptr && failure->msg->Find("reason")->AsString() == "denied");
        }
        CHECK(failure->raw.has_value());
        CHECK(failure->raw.has_value() && *failure->raw == linkFailure);
    }
    CHECK(recorder.CountType(RpsEventType::kLinkAccepted) == 0);
    CHECK(recorder.CountType(RpsEventType::kBound) == 0);
    CHECK(recorder.CountType(RpsEventType::kDeviceValue) == 0);
    CHECK(recorder.CountType(RpsEventType::kDeviceGroupValue) == 0);
    CHECK(textFramesAfterLink.load() == 0); // no BIND was sent
    CHECK(WaitUntil([&] { return server.HandlerCount() == 1; }, std::chrono::seconds(2)));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(server.HandlerCount() == 1); // no automatic reconnect
    client.Stop();
}

void TestBindFailure()
{
    const std::string bindFailure =
        R"({"namespace":"Duwi.RPS.Bind","result":{"code":"error","msg":"bind denied"}})";
    std::atomic<int> textFramesAfterBind{ 0 };
    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame ||
            frame.payload.rfind("BIND ", 0) != 0)
        {
            return;
        }
        if (!connection.SendText(bindFailure))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
            if (frame.opcode == 1)
            {
                textFramesAfterBind.fetch_add(1);
            }
        }
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));
    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kFailure));
    CHECK(recorder.WaitForType(RpsEventType::kDisconnected));
    CHECK(WaitUntil([&] { return !client.IsRunning(); }, std::chrono::seconds(2)));
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(!client.IsBound());

    const std::vector<RpsEvent> events = recorder.Snapshot();
    const RpsEvent * failure = FirstOfType(events, RpsEventType::kFailure);
    CHECK(failure != nullptr);
    if (failure != nullptr)
    {
        CHECK(failure->detail.has_value() && Contains(*failure->detail, "Duwi.RPS.Bind failed"));
        CHECK(failure->nameSpace.has_value() && *failure->nameSpace == "Duwi.RPS.Bind");
        CHECK(failure->code.has_value() && *failure->code == "error");
        CHECK(failure->msg.has_value() && failure->msg->IsString());
        if (failure->msg.has_value())
        {
            CHECK(failure->msg->AsString() == "bind denied");
        }
        CHECK(failure->raw.has_value() && *failure->raw == bindFailure);
    }
    CHECK(recorder.CountType(RpsEventType::kLinkAccepted) == 1);
    CHECK(recorder.CountType(RpsEventType::kBound) == 0);
    CHECK(recorder.CountType(RpsEventType::kDeviceValue) == 0);
    CHECK(textFramesAfterBind.load() == 0);
    client.Stop();
}

void TestKeepAliveAndReadTimeout()
{
    std::atomic<int> keepAliveFrames{ 0 };
    std::atomic<int> otherTextFrames{ 0 };

    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kBindOk))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::milliseconds(200));
            if (status == WsConnection::Status::kTimeout)
            {
                continue;
            }
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
            if (frame.opcode == 1)
            {
                if (frame.payload == "KEEPALIVE")
                {
                    keepAliveFrames.fetch_add(1);
                }
                else
                {
                    otherTextFrames.fetch_add(1);
                }
            }
        }
    });

    EventRecorder recorder;
    RpsClientOptions options = MakeOptions(server.Url(), recorder);
    options.keepAliveInterval = std::chrono::milliseconds(40);
    options.webSocketOptions.readTimeout = std::chrono::milliseconds(600);
    RpsClient client(std::move(options));

    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kBound));
    CHECK(recorder.WaitForType(RpsEventType::kFailure, 1, std::chrono::seconds(5)));
    CHECK(recorder.WaitForType(RpsEventType::kDisconnected));
    CHECK(WaitUntil([&] { return !client.IsRunning(); }, std::chrono::seconds(2)));
    CHECK(WaitUntil([&] { return keepAliveFrames.load() >= 2; }, std::chrono::seconds(2)));

    const std::vector<RpsEvent> events = recorder.Snapshot();
    const RpsEvent * failure = FirstOfType(events, RpsEventType::kFailure);
    CHECK(failure != nullptr);
    if (failure != nullptr)
    {
        // The injected read deadline is the only thing that can end this
        // connection: the server never replies after BIND.  Normally the
        // detail is the canonical "websocket read timeout ...".  If the
        // deadline races a periodic KEEPALIVE send, the send can observe the
        // socket already closed; the production client defers to the reader
        // result when it is already queued, but accept that terminal spelling
        // too so this assertion is not a scheduler race.
        const bool terminalTimeoutDetail =
            failure->detail.has_value() &&
            (Contains(*failure->detail, "read timeout") ||
             Contains(*failure->detail, "send KEEPALIVE failed: connection-closed: connection is closed"));
        CHECK(terminalTimeoutDetail);
        CHECK(!failure->nameSpace.has_value());
    }
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(!client.IsBound());
    CHECK(keepAliveFrames.load() >= 2);
    CHECK(otherTextFrames.load() == 0);
    CHECK(recorder.CountType(RpsEventType::kBound) == 1);
    client.Stop();
}

void TestStopWakesBlockedReceive()
{
    WsTestServer server([](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kBindOk))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
        }
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));
    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kBound));
    CHECK(client.IsBound());
    const std::size_t eventsBeforeStop = recorder.Count();

    const auto started = std::chrono::steady_clock::now();
    client.Stop();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    CHECK(elapsed < 1500);
    CHECK(!client.IsRunning());
    CHECK(!client.IsBound());
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(recorder.Count() == eventsBeforeStop);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(recorder.Count() == eventsBeforeStop);
    CHECK(recorder.CountType(RpsEventType::kFailure) == 0);
    CHECK(recorder.CountType(RpsEventType::kDisconnected) == 0);
}

void TestStopDuringHandshakeWait()
{
    std::atomic<bool> linkReceived{ false };

    WsTestServer server([&](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        linkReceived.store(true);
        // Never answer LINK: the client is blocked in ReceiveMessage().
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::seconds(5));
            if (status != WsConnection::Status::kFrame || frame.opcode == 8)
            {
                break;
            }
        }
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));
    CHECK(client.Start());
    CHECK(WaitUntil([&] { return linkReceived.load(); }, std::chrono::seconds(5)));
    CHECK(client.State() == RpsState::kLinking);

    const std::size_t eventsBeforeStop = recorder.Count();
    const auto started = std::chrono::steady_clock::now();
    client.Stop();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    CHECK(elapsed < 1500);
    CHECK(!client.IsRunning());
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(recorder.Count() == eventsBeforeStop);
}

void TestStopFromEventSink()
{
    WsTestServer server([](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kBindOk))
        {
            return;
        }
        for (;;)
        {
            const auto status = connection.ReadFrame(frame, std::chrono::minutes(1));
            if (status != WsConnection::Status::kFrame)
            {
                break;
            }
            if (frame.opcode == 8)
            {
                break;
            }
        }
    });

    EventRecorder recorder;
    RpsClientOptions options = MakeOptions(server.Url(), recorder);
    RpsClient * clientPointer = nullptr;
    std::atomic<bool> stopCalled{ false };
    options.onEvent = [&](const RpsEvent & event) {
        recorder.OnEvent(event);
        if (event.type == RpsEventType::kBound && clientPointer != nullptr)
        {
            stopCalled.store(true);
            clientPointer->Stop();
        }
    };
    RpsClient client(std::move(options));
    clientPointer = &client;

    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kBound));
    CHECK(WaitUntil([&] { return !client.IsRunning(); }, std::chrono::seconds(5)));
    CHECK(stopCalled.load());
    CHECK(client.State() == RpsState::kDisconnected);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const std::vector<RpsEvent> events = recorder.Snapshot();
    CHECK(events.size() == 3);
    CHECK(recorder.CountType(RpsEventType::kFailure) == 0);
    CHECK(recorder.CountType(RpsEventType::kDisconnected) == 0);
    client.Stop();
}

void TestPeerClose()
{
    WsTestServer server([](WsConnection & connection) {
        WsFrame frame;
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kLinkOk))
        {
            return;
        }
        if (connection.ReadFrame(frame, std::chrono::seconds(5)) != WsConnection::Status::kFrame)
        {
            return;
        }
        if (!connection.SendText(kBindOk))
        {
            return;
        }
        (void)connection.SendClose(1001, "going away");
    });

    EventRecorder recorder;
    RpsClient client(MakeOptions(server.Url(), recorder));
    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kBound));
    CHECK(recorder.WaitForType(RpsEventType::kFailure));
    CHECK(recorder.WaitForType(RpsEventType::kDisconnected));
    CHECK(WaitUntil([&] { return !client.IsRunning(); }, std::chrono::seconds(2)));
    CHECK(client.State() == RpsState::kDisconnected);
    CHECK(!client.IsBound());

    const std::vector<RpsEvent> events = recorder.Snapshot();
    const RpsEvent * failure = FirstOfType(events, RpsEventType::kFailure);
    CHECK(failure != nullptr);
    if (failure != nullptr)
    {
        CHECK(failure->detail.has_value() && Contains(*failure->detail, "closed by peer"));
        CHECK(failure->detail.has_value() && Contains(*failure->detail, "1001"));
        CHECK(failure->detail.has_value() && Contains(*failure->detail, "going away"));
    }
    CHECK(IndexOfType(events, RpsEventType::kFailure) < IndexOfType(events, RpsEventType::kDisconnected));
    client.Stop();
}

void TestConnectFailure()
{
    const std::uint16_t port = FindUnusedLoopbackPort();
    CHECK(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/";

    EventRecorder recorder;
    RpsClientOptions options = MakeOptions(url, recorder);
    options.webSocketOptions.connectTimeout = std::chrono::milliseconds(1000);
    RpsClient client(std::move(options));
    CHECK(client.Start());
    CHECK(recorder.WaitForType(RpsEventType::kFailure));
    CHECK(recorder.WaitForType(RpsEventType::kDisconnected));
    CHECK(WaitUntil([&] { return !client.IsRunning(); }, std::chrono::seconds(2)));
    CHECK(client.State() == RpsState::kDisconnected);
    const std::vector<RpsEvent> events = recorder.Snapshot();
    const RpsEvent * failure = FirstOfType(events, RpsEventType::kFailure);
    CHECK(failure != nullptr);
    if (failure != nullptr)
    {
        CHECK(failure->detail.has_value() && Contains(*failure->detail, "connect failed"));
    }
    CHECK(recorder.CountType(RpsEventType::kBound) == 0);
    CHECK(recorder.CountType(RpsEventType::kLinkAccepted) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(recorder.CountType(RpsEventType::kFailure) == 1); // no automatic reconnect
    client.Stop();

    EventRecorder emptyRecorder;
    RpsClient emptyClient(MakeOptions("", emptyRecorder));
    CHECK(!emptyClient.Start());
    CHECK(emptyClient.State() == RpsState::kDisconnected);
    CHECK(!emptyClient.IsRunning());
    CHECK(emptyRecorder.Count() == 0);
}

} // namespace

int gTestCases = 0;
int gTestFailures = 0;

void RunCase(const char * name, void (*body)())
{
    ++gTestCases;
    const int before = gFailures.load();
    std::printf("[ RUN ] %s\n", name);
    body();
    if (gFailures.load() == before)
    {
        std::printf("[ OK  ] %s\n", name);
    }
    else
    {
        ++gTestFailures;
        std::printf("[FAIL ] %s\n", name);
    }
}

int main()
{
    std::signal(SIGPIPE, SIG_IGN);

    RunCase("full success flow: LINK -> BIND -> values", &TestFullSuccessFlow);
    RunCase("arbitrary non-null JSON msg values", &TestArbitraryJsonValueMessages);
    RunCase("documented defaults + default CSPRNG/clock", &TestDefaultsAndDefaultInjection);
    RunCase("restart after Stop", &TestRestartAfterStop);
    RunCase("excision + diagnostics + invalid frames", &TestExcisionAndDiagnostics);
    RunCase("missing BIND credentials", &TestBindCredentialFailures);
    RunCase("LINK failure", &TestLinkFailure);
    RunCase("BIND failure", &TestBindFailure);
    RunCase("KEEPALIVE + read timeout", &TestKeepAliveAndReadTimeout);
    RunCase("Stop wakes blocked ReceiveMessage", &TestStopWakesBlockedReceive);
    RunCase("Stop during handshake wait", &TestStopDuringHandshakeWait);
    RunCase("Stop from the event sink", &TestStopFromEventSink);
    RunCase("peer Close", &TestPeerClose);
    RunCase("connect failure + invalid options", &TestConnectFailure);

    std::printf("%d checks, %d failure(s)\n", gChecks.load(), gFailures.load());
    std::printf("%d test case(s), %d failed\n", gTestCases, gTestFailures);
    return gFailures.load() == 0 ? 0 : 1;
}
