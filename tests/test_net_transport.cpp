/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the DUWI network transport layer in src/duwi:
 *   Url.h/.cpp              URL parsing + Go net/url-compatible escaping
 *   HttpClient.h/.cpp       blocking HTTP/1.1 client (http/https)
 *   WebSocketClient.h/.cpp  blocking RFC 6455 client (ws/wss)
 *   NetInternal.h/.cpp      internal socket/TLS helpers (tested through the two clients)
 *
 * Everything here is loopback only (127.0.0.1, port 0): a tiny HTTP/WS test
 * server is implemented with POSIX sockets + std::thread inside this file.
 * The TLS tests generate a throw-away self-signed certificate (SAN
 * IP:127.0.0.1) in the system temp directory at run time; NO certificate,
 * private key or real credential is committed and no real DUWI host is
 * contacted.  All keys/secrets below are fake test values.
 *
 * Build (needs OpenSSL libssl+libcrypto + headers; C++17; pthread):
 *
 *   macOS / Homebrew OpenSSL:
 *     c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *         tests/test_net_transport.cpp \
 *         src/duwi/Url.cpp src/duwi/NetInternal.cpp \
 *         src/duwi/HttpClient.cpp src/duwi/WebSocketClient.cpp \
 *         -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *         -lssl -lcrypto -pthread -o out/tests/dxh-net-transport-tests
 *     out/tests/dxh-net-transport-tests
 *
 *   Linux (OpenSSL in the default include/library path):
 *     c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *         tests/test_net_transport.cpp \
 *         src/duwi/Url.cpp src/duwi/NetInternal.cpp \
 *         src/duwi/HttpClient.cpp src/duwi/WebSocketClient.cpp \
 *         -lssl -lcrypto -pthread -o out/tests/dxh-net-transport-tests
 *     out/tests/dxh-net-transport-tests
 *
 *   If OpenSSL lives elsewhere point -I/-L at its include and lib dirs.  The
 *   test binary creates and removes its temporary cert/key under /tmp.
 *
 * The test prints "<n> checks, <m> failure(s)" and exits non-zero on failure.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "duwi/HttpClient.h"
#include "duwi/Url.h"
#include "duwi/WebSocketClient.h"

namespace {

// ---------------------------------------------------------------------------
// check harness (thread-safe: test servers run handler code on worker threads)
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
    std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %s\n  expected: %s\n", file, line, expression,
                 std::string(actual).c_str(), std::string(expected).c_str());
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
#define CHECK_EQ_INT(actual, expected)                                                                                 \
    CheckEqInt(static_cast<long long>(actual), static_cast<long long>(expected), #actual " == " #expected, __FILE__,    \
               __LINE__)

// ---------------------------------------------------------------------------
// small string helpers (tests are standalone: they do not use internal headers)
// ---------------------------------------------------------------------------

char LowerChar(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool IEquals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (LowerChar(a[i]) != LowerChar(b[i]))
        {
            return false;
        }
    }
    return true;
}

std::string Trim(std::string_view text)
{
    std::size_t begin = 0;
    std::size_t end = text.size();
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

bool Contains(std::string_view haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string_view::npos;
}

std::string FindHeader(const std::vector<std::pair<std::string, std::string>> & headers, std::string_view name)
{
    for (const auto & header : headers)
    {
        if (IEquals(header.first, name))
        {
            return Trim(header.second);
        }
    }
    return std::string();
}

bool HasHeader(const std::vector<std::pair<std::string, std::string>> & headers, std::string_view name)
{
    for (const auto & header : headers)
    {
        if (IEquals(header.first, name))
        {
            return true;
        }
    }
    return false;
}

std::uint16_t GetU16BE(const std::string & bytes, std::size_t offset = 0)
{
    return static_cast<std::uint16_t>((static_cast<unsigned char>(bytes[offset]) << 8) |
                                      static_cast<unsigned char>(bytes[offset + 1]));
}

// ---------------------------------------------------------------------------
// temporary TLS certificate (generated at run time, deleted afterwards)
// ---------------------------------------------------------------------------

struct TestCertificate
{
    std::string certPath;
    std::string keyPath;

    TestCertificate() = default;
    TestCertificate(const TestCertificate &) = delete;
    TestCertificate & operator=(const TestCertificate &) = delete;

    ~TestCertificate()
    {
        if (!certPath.empty())
        {
            ::unlink(certPath.c_str());
        }
        if (!keyPath.empty())
        {
            ::unlink(keyPath.c_str());
        }
    }
};

std::string MakeTempPath(const char * prefix)
{
    std::string pattern = std::string("/tmp/") + prefix + "-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    const int fd = ::mkstemp(buffer.data());
    if (fd < 0)
    {
        return std::string();
    }
    ::close(fd);
    return std::string(buffer.data());
}

bool CreateSelfSignedCertificate(TestCertificate & out)
{
    out.certPath = MakeTempPath("dxh-net-cert");
    out.keyPath = MakeTempPath("dxh-net-key");
    if (out.certPath.empty() || out.keyPath.empty())
    {
        return false;
    }

    EVP_PKEY_CTX * keyContext = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (keyContext == nullptr)
    {
        return false;
    }
    EVP_PKEY * key = nullptr;
    bool ok = EVP_PKEY_keygen_init(keyContext) == 1 && EVP_PKEY_CTX_set_rsa_keygen_bits(keyContext, 2048) == 1 &&
              EVP_PKEY_keygen(keyContext, &key) == 1;
    EVP_PKEY_CTX_free(keyContext);
    if (!ok || key == nullptr)
    {
        return false;
    }

    X509 * cert = X509_new();
    ok = cert != nullptr;
    if (ok)
    {
        ok = X509_set_version(cert, 2) == 1; // X.509 v3
    }
    if (ok)
    {
        ok = ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) == 1;
    }
    if (ok)
    {
        ok = X509_gmtime_adj(X509_getm_notBefore(cert), -3600) != nullptr;
    }
    if (ok)
    {
        ok = X509_gmtime_adj(X509_getm_notAfter(cert), 24 * 3600) != nullptr;
    }
    if (ok)
    {
        ok = X509_set_pubkey(cert, key) == 1;
    }
    X509_NAME * name = ok ? X509_get_subject_name(cert) : nullptr;
    if (ok)
    {
        ok = name != nullptr &&
             X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                        reinterpret_cast<const unsigned char *>("dxh-net-transport-test"), -1, -1,
                                        0) == 1;
    }
    if (ok)
    {
        ok = X509_set_issuer_name(cert, name) == 1;
    }
    if (ok)
    {
        X509V3_CTX extensionContext;
        X509V3_set_ctx_nodb(&extensionContext);
        X509V3_set_ctx(&extensionContext, cert, cert, nullptr, nullptr, 0);
        X509_EXTENSION * extension = X509V3_EXT_conf_nid(nullptr, &extensionContext, NID_subject_alt_name,
                                                        "IP:127.0.0.1");
        ok = extension != nullptr;
        if (extension != nullptr)
        {
            if (X509_add_ext(cert, extension, -1) != 1)
            {
                ok = false;
            }
            X509_EXTENSION_free(extension);
        }
    }
    if (ok)
    {
        ok = X509_sign(cert, key, EVP_sha256()) > 0;
    }

    bool wrote = false;
    if (ok)
    {
        FILE * file = std::fopen(out.certPath.c_str(), "wb");
        if (file != nullptr)
        {
            wrote = PEM_write_X509(file, cert) == 1;
            std::fclose(file);
        }
    }
    if (ok)
    {
        FILE * file = std::fopen(out.keyPath.c_str(), "wb");
        if (file != nullptr)
        {
            wrote = PEM_write_PrivateKey(file, key, nullptr, nullptr, 0, nullptr, nullptr) == 1 && wrote;
            std::fclose(file);
        }
    }

    if (cert != nullptr)
    {
        X509_free(cert);
    }
    EVP_PKEY_free(key);
    return ok && wrote;
}

struct SniCapture
{
    std::mutex mutex;
    std::vector<std::string> names;

    bool ContainsName(std::string_view name)
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const std::string & seen : names)
        {
            if (seen == name)
            {
                return true;
            }
        }
        return false;
    }
};

int SniCallback(SSL * ssl, int *, void * argument)
{
    auto * capture = static_cast<SniCapture *>(argument);
    const char * name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    {
        std::lock_guard<std::mutex> lock(capture->mutex);
        capture->names.emplace_back(name != nullptr ? name : "");
    }
    return SSL_TLSEXT_ERR_OK;
}

SSL_CTX * CreateTestServerSslContext(const TestCertificate & cert, SniCapture * sni = nullptr)
{
    SSL_CTX * ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == nullptr)
    {
        return nullptr;
    }
    if (SSL_CTX_use_certificate_chain_file(ctx, cert.certPath.c_str()) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, cert.keyPath.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1)
    {
        SSL_CTX_free(ctx);
        return nullptr;
    }
    (void)SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    if (sni != nullptr)
    {
        SSL_CTX_set_tlsext_servername_callback(ctx, SniCallback);
        SSL_CTX_set_tlsext_servername_arg(ctx, sni);
    }
    return ctx;
}

// ---------------------------------------------------------------------------
// loopback test server: one accept thread, one worker thread per connection
// ---------------------------------------------------------------------------

class TestConnection
{
public:
    TestConnection(int fd, SSL * ssl) : mFd(fd), mSsl(ssl) {}
    ~TestConnection()
    {
        if (mSsl != nullptr)
        {
            (void)SSL_shutdown(mSsl);
            SSL_free(mSsl);
        }
        ::close(mFd);
    }

    TestConnection(const TestConnection &) = delete;
    TestConnection & operator=(const TestConnection &) = delete;

    /// Best effort write of all bytes (the client side asserts on content).
    void Write(std::string_view data)
    {
        std::size_t offset = 0;
        while (offset < data.size())
        {
            const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - offset, static_cast<std::size_t>(1) << 20));
            int n;
            if (mSsl != nullptr)
            {
                n = SSL_write(mSsl, data.data() + offset, chunk);
            }
            else
            {
                n = static_cast<int>(::send(mFd, data.data() + offset, static_cast<std::size_t>(chunk), 0));
            }
            if (n <= 0)
            {
                return;
            }
            offset += static_cast<std::size_t>(n);
        }
    }

    bool ReadLine(std::string & line)
    {
        for (;;)
        {
            const std::size_t newline = mIn.find("\r\n", mPos);
            if (newline != std::string::npos)
            {
                line.assign(mIn, mPos, newline - mPos);
                mPos = newline + 2;
                return true;
            }
            if (!Fill())
            {
                return false;
            }
        }
    }

    bool ReadExactBytes(std::size_t count, std::string & out)
    {
        out.clear();
        while (out.size() < count)
        {
            if (mPos >= mIn.size() && !Fill())
            {
                return false;
            }
            const std::size_t take = std::min(count - out.size(), mIn.size() - mPos);
            out.append(mIn, mPos, take);
            mPos += take;
        }
        return true;
    }

private:
    bool Fill()
    {
        if (mPos == mIn.size())
        {
            mIn.clear();
            mPos = 0;
        }
        else if (mPos > 0)
        {
            mIn.erase(0, mPos);
            mPos = 0;
        }
        char buffer[4096];
        int n;
        if (mSsl != nullptr)
        {
            n = SSL_read(mSsl, buffer, sizeof(buffer));
        }
        else
        {
            n = static_cast<int>(::recv(mFd, buffer, sizeof(buffer), 0));
        }
        if (n <= 0)
        {
            return false;
        }
        mIn.append(buffer, static_cast<std::size_t>(n));
        return true;
    }

    int mFd;
    SSL * mSsl;
    std::string mIn;
    std::size_t mPos = 0;
};

class TestServer
{
public:
    using Handler = std::function<void(TestConnection &)>;

    explicit TestServer(Handler handler, SSL_CTX * tlsContext = nullptr)
        : mHandler(std::move(handler)), mTlsContext(tlsContext)
    {
        mListenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(mListenFd >= 0);
        const int one = 1;
        (void)::setsockopt(mListenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        CHECK(::bind(mListenFd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
        CHECK(::listen(mListenFd, 16) == 0);
        socklen_t length = sizeof(address);
        CHECK(::getsockname(mListenFd, reinterpret_cast<sockaddr *>(&address), &length) == 0);
        mPort = ntohs(address.sin_port);
        mAcceptThread = std::thread([this] { AcceptLoop(); });
    }

    ~TestServer() { Join(); }

    TestServer(const TestServer &) = delete;
    TestServer & operator=(const TestServer &) = delete;

    std::uint16_t Port() const { return mPort; }

    std::string HttpUrl(const std::string & path = "/") const
    {
        return "http://127.0.0.1:" + std::to_string(static_cast<unsigned>(mPort)) + path;
    }
    std::string WsUrl(const std::string & path = "/") const
    {
        return "ws://127.0.0.1:" + std::to_string(static_cast<unsigned>(mPort)) + path;
    }

    /// Stops accepting, closes the listener and joins all worker threads.
    /// Idempotent; also called by the destructor.
    void Join()
    {
        if (mJoined.exchange(true))
        {
            return;
        }
        mStop.store(true);
        if (mAcceptThread.joinable())
        {
            mAcceptThread.join();
        }
        if (mListenFd >= 0)
        {
            ::close(mListenFd);
            mListenFd = -1;
        }
        std::vector<std::thread> workers;
        {
            std::lock_guard<std::mutex> lock(mWorkersMutex);
            workers.swap(mWorkers);
        }
        for (std::thread & worker : workers)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
    }

private:
    void AcceptLoop()
    {
        for (;;)
        {
            if (mStop.load())
            {
                break;
            }
            pollfd descriptor {};
            descriptor.fd = mListenFd;
            descriptor.events = POLLIN;
            const int rc = ::poll(&descriptor, 1, 50);
            if (rc <= 0)
            {
                continue;
            }
            const int fd = ::accept(mListenFd, nullptr, nullptr);
            if (fd < 0)
            {
                continue;
            }
            timeval timeout {};
            timeout.tv_sec = 5;
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
            const int one = 1;
            (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            std::lock_guard<std::mutex> lock(mWorkersMutex);
            if (mStop.load())
            {
                ::close(fd);
                break;
            }
            mWorkers.emplace_back([this, fd] { WorkerMain(fd); });
        }
    }

    void WorkerMain(int fd)
    {
        try
        {
            SSL * ssl = nullptr;
            if (mTlsContext != nullptr)
            {
                ssl = SSL_new(mTlsContext);
                if (ssl == nullptr || SSL_set_fd(ssl, fd) != 1 || SSL_accept(ssl) != 1)
                {
                    if (ssl != nullptr)
                    {
                        SSL_free(ssl);
                    }
                    ::close(fd);
                    return;
                }
            }
            TestConnection connection(fd, ssl);
            mHandler(connection);
        }
        catch (const std::exception & e)
        {
            Check(false, e.what(), __FILE__, __LINE__);
        }
        catch (...)
        {
            Check(false, "test server handler threw a non-std exception", __FILE__, __LINE__);
        }
    }

    Handler mHandler;
    SSL_CTX * mTlsContext;
    int mListenFd = -1;
    std::uint16_t mPort = 0;
    std::atomic<bool> mStop{ false };
    std::atomic<bool> mJoined{ false };
    std::thread mAcceptThread;
    std::mutex mWorkersMutex;
    std::vector<std::thread> mWorkers;
};

// ---------------------------------------------------------------------------
// HTTP test helpers
// ---------------------------------------------------------------------------

struct ServerRequest
{
    std::string method;
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

bool ReadServerHttpRequest(TestConnection & connection, ServerRequest & request)
{
    std::string line;
    if (!connection.ReadLine(line))
    {
        return false;
    }
    const std::size_t firstSpace = line.find(' ');
    const std::size_t secondSpace = firstSpace == std::string::npos ? std::string::npos : line.find(' ', firstSpace + 1);
    if (firstSpace == std::string::npos || secondSpace == std::string::npos)
    {
        return false;
    }
    request.method = line.substr(0, firstSpace);
    request.target = line.substr(firstSpace + 1, secondSpace - firstSpace - 1);
    request.headers.clear();
    for (;;)
    {
        if (!connection.ReadLine(line))
        {
            return false;
        }
        if (line.empty())
        {
            break;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos)
        {
            return false;
        }
        request.headers.emplace_back(line.substr(0, colon), Trim(line.substr(colon + 1)));
    }
    request.body.clear();
    const std::string lengthText = FindHeader(request.headers, "content-length");
    if (!lengthText.empty())
    {
        const unsigned long long length = std::strtoull(lengthText.c_str(), nullptr, 10);
        if (length > 0 && !connection.ReadExactBytes(static_cast<std::size_t>(length), request.body))
        {
            return false;
        }
    }
    return true;
}

std::string BuildHttpResponse(int status, std::string_view reason, std::string_view body,
                              std::string_view extraHeaders = std::string_view())
{
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + std::string(reason) + "\r\n";
    out += extraHeaders;
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "Connection: close\r\n\r\n";
    out += body;
    return out;
}

/// Runs one GET against a server that answers with |rawResponse| verbatim.
dxh::duwi::HttpResult GetWithRawResponse(const std::string & rawResponse, const dxh::duwi::HttpOptions & options = {},
                                         ServerRequest * captured = nullptr)
{
    std::mutex mutex;
    ServerRequest seen;
    TestServer server([&](TestConnection & connection) {
        ServerRequest request;
        if (!ReadServerHttpRequest(connection, request))
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            seen = request;
        }
        connection.Write(rawResponse);
    });
    dxh::duwi::HttpClient client(options);
    dxh::duwi::HttpResult result = client.Get(server.HttpUrl("/probe?x=1"));
    if (captured != nullptr)
    {
        std::lock_guard<std::mutex> lock(mutex);
        *captured = seen;
    }
    return result;
}

// ---------------------------------------------------------------------------
// WebSocket test helpers (minimal RFC 6455 server-side codec)
// ---------------------------------------------------------------------------

struct TestFrame
{
    bool fin = false;
    bool masked = false;
    int opcode = -1;
    std::string payload;
};

bool ReadClientFrame(TestConnection & connection, TestFrame & frame)
{
    std::string head;
    if (!connection.ReadExactBytes(2, head))
    {
        return false;
    }
    const unsigned char first = static_cast<unsigned char>(head[0]);
    const unsigned char second = static_cast<unsigned char>(head[1]);
    frame.fin = (first & 0x80) != 0;
    frame.opcode = first & 0x0F;
    frame.masked = (second & 0x80) != 0;
    std::uint64_t length = second & 0x7F;
    if (length == 126)
    {
        std::string extended;
        if (!connection.ReadExactBytes(2, extended))
        {
            return false;
        }
        length = static_cast<std::uint64_t>(static_cast<unsigned char>(extended[0])) << 8 |
                 static_cast<unsigned char>(extended[1]);
    }
    else if (length == 127)
    {
        std::string extended;
        if (!connection.ReadExactBytes(8, extended))
        {
            return false;
        }
        length = 0;
        for (const char c : extended)
        {
            length = (length << 8) | static_cast<unsigned char>(c);
        }
    }
    if (length > (static_cast<std::uint64_t>(1) << 24))
    {
        return false; // test server sanity bound
    }
    std::string mask;
    if (frame.masked && !connection.ReadExactBytes(4, mask))
    {
        return false;
    }
    std::string payload;
    if (length > 0 && !connection.ReadExactBytes(static_cast<std::size_t>(length), payload))
    {
        return false;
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
    return true;
}

std::string MakeServerFrame(bool fin, int opcode, std::string_view payload)
{
    std::string out;
    out.push_back(static_cast<char>((fin ? 0x80 : 0) | (opcode & 0x0F)));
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
    return out;
}

std::string Sha1Base64(std::string_view data)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_Digest(data.data(), data.size(), digest, &length, EVP_sha1(), nullptr) != 1 || length != 20)
    {
        return std::string();
    }
    std::string encoded(4 * ((length + 2) / 3) + 1, '\0');
    const int written = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&encoded[0]), digest,
                                        static_cast<int>(length));
    if (written < 0)
    {
        return std::string();
    }
    encoded.resize(static_cast<std::size_t>(written));
    return encoded;
}

std::string WebSocketAcceptFor(std::string_view key)
{
    return Sha1Base64(std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
}

bool AcceptWebSocketUpgrade(TestConnection & connection, const ServerRequest & request)
{
    const std::string key = FindHeader(request.headers, "sec-websocket-key");
    if (key.empty())
    {
        return false;
    }
    connection.Write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: " + WebSocketAcceptFor(key) + "\r\n\r\n");
    return true;
}

/// Server-side echo: text/binary and ping are echoed, a close is echoed and ends the loop.
void WebSocketEchoLoop(TestConnection & connection)
{
    TestFrame frame;
    while (ReadClientFrame(connection, frame))
    {
        if (frame.opcode == 1 || frame.opcode == 2)
        {
            connection.Write(MakeServerFrame(true, frame.opcode, frame.payload));
        }
        else if (frame.opcode == 9)
        {
            connection.Write(MakeServerFrame(true, 10, frame.payload));
        }
        else if (frame.opcode == 8)
        {
            connection.Write(MakeServerFrame(true, 8, frame.payload));
            break;
        }
    }
}

void WebSocketEchoHandler(TestConnection & connection)
{
    ServerRequest request;
    if (!ReadServerHttpRequest(connection, request))
    {
        return;
    }
    if (!AcceptWebSocketUpgrade(connection, request))
    {
        return;
    }
    WebSocketEchoLoop(connection);
}

std::string MakeClosePayload(std::uint16_t code, std::string_view reason)
{
    std::string payload(2, '\0');
    payload[0] = static_cast<char>((code >> 8) & 0xFF);
    payload[1] = static_cast<char>(code & 0xFF);
    payload += reason;
    return payload;
}

bool IsBase64Token(std::string_view text)
{
    for (const char c : text)
    {
        const bool alphaNum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!alphaNum && c != '+' && c != '/' && c != '=')
        {
            return false;
        }
    }
    return true;
}

/// Connects, accepts the Upgrade, writes |rawFrames|, then waits for the client
/// to close.  Returns the first ReceiveMessage() result of the client.
dxh::duwi::WebSocketReceiveResult ReceiveAfterRawFrames(const std::string & rawFrames,
                                                        std::size_t maxMessageBytes = 4 * 1024 * 1024)
{
    TestServer server([&](TestConnection & connection) {
        ServerRequest request;
        if (!ReadServerHttpRequest(connection, request))
        {
            return;
        }
        if (!AcceptWebSocketUpgrade(connection, request))
        {
            return;
        }
        connection.Write(rawFrames);
        TestFrame frame;
        while (ReadClientFrame(connection, frame))
        {
            if (frame.opcode == 8)
            {
                break;
            }
        }
    });
    dxh::duwi::WebSocketOptions options;
    options.maxMessageBytes = maxMessageBytes;
    dxh::duwi::WebSocketClient client(options);
    dxh::duwi::WebSocketReceiveResult result;
    const dxh::duwi::TransportError error = client.Connect(server.WsUrl("/raw"));
    if (!error.ok())
    {
        result.error = error;
        return result;
    }
    result = client.ReceiveMessage(std::chrono::milliseconds(2000));
    client.Close();
    return result;
}

// ---------------------------------------------------------------------------
// URL tests
// ---------------------------------------------------------------------------

void TestUrlParsing()
{
    std::string error;

    {
        const auto url = dxh::duwi::ParseUrl("http://example.com", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->scheme, "http");
        CHECK_EQ_STR(url->host, "example.com");
        CHECK_EQ_INT(url->port, 80);
        CHECK(!url->hasExplicitPort);
        CHECK_EQ_STR(url->path, "/");
        CHECK_EQ_STR(url->query, "");
        CHECK(!url->hasQuery);
        CHECK_EQ_STR(url->HostHeader(), "example.com");
        CHECK_EQ_STR(url->RequestTarget(), "/");
    }
    {
        const auto url = dxh::duwi::ParseUrl("https://example.com:8443/a/b?x=1&y=2#fragment", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->scheme, "https");
        CHECK_EQ_STR(url->host, "example.com");
        CHECK_EQ_INT(url->port, 8443);
        CHECK(url->hasExplicitPort);
        CHECK_EQ_STR(url->path, "/a/b");
        CHECK_EQ_STR(url->query, "x=1&y=2");
        CHECK(url->hasQuery);
        CHECK_EQ_STR(url->HostHeader(), "example.com:8443");
        CHECK_EQ_STR(url->RequestTarget(), "/a/b?x=1&y=2");
    }
    {
        const auto url = dxh::duwi::ParseUrl("HTTP://Example.COM/", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->scheme, "http"); // scheme lower-cased, host left as written
        CHECK_EQ_STR(url->host, "Example.COM");
        CHECK_EQ_STR(url->path, "/");
    }
    {
        const auto url = dxh::duwi::ParseUrl("http://127.0.0.1:8080/x", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->host, "127.0.0.1");
        CHECK_EQ_INT(url->port, 8080);
        CHECK(url->hasExplicitPort);
        CHECK_EQ_STR(url->HostHeader(), "127.0.0.1:8080");
        CHECK_EQ_STR(url->RequestTarget(), "/x");
    }
    {
        const auto url = dxh::duwi::ParseUrl("http://[::1]:8080/x?y=1", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->host, "::1");
        CHECK_EQ_INT(url->port, 8080);
        CHECK(url->hasExplicitPort);
        CHECK_EQ_STR(url->HostHeader(), "[::1]:8080");
        CHECK_EQ_STR(url->RequestTarget(), "/x?y=1");
    }
    {
        const auto url = dxh::duwi::ParseUrl("http://[::1]/", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->host, "::1");
        CHECK_EQ_INT(url->port, 80);
        CHECK(!url->hasExplicitPort);
        CHECK_EQ_STR(url->HostHeader(), "[::1]");
    }
    {
        const auto url = dxh::duwi::ParseUrl("ws://host:32001", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->scheme, "ws");
        CHECK_EQ_INT(url->port, 32001);
        CHECK_EQ_STR(url->path, "/");
        CHECK_EQ_STR(url->RequestTarget(), "/");
    }
    {
        const auto url = dxh::duwi::ParseUrl("wss://ws.duwi.com.cn:32012/", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->scheme, "wss");
        CHECK_EQ_INT(url->port, 32012);
        CHECK_EQ_STR(url->host, "ws.duwi.com.cn");
    }
    {
        const auto url = dxh::duwi::ParseUrl("https://host", &error);
        CHECK(url.has_value());
        CHECK_EQ_INT(url->port, 443);
    }
    {
        const auto url = dxh::duwi::ParseUrl("http://example.com?x=1", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->path, "/");
        CHECK_EQ_STR(url->query, "x=1");
        CHECK(url->hasQuery);
        CHECK_EQ_STR(url->RequestTarget(), "/?x=1");
    }
    {
        const auto url = dxh::duwi::ParseUrl("http://example.com/a?", &error);
        CHECK(url.has_value());
        CHECK(url->hasQuery);
        CHECK_EQ_STR(url->query, "");
        CHECK_EQ_STR(url->RequestTarget(), "/a?");
    }
    {
        const auto url = dxh::duwi::ParseUrl("http://example.com/a%20b?q=%E4%B8%AD", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->path, "/a%20b");
        CHECK_EQ_STR(url->query, "q=%E4%B8%AD");
    }
    {
        const auto url = dxh::duwi::ParseUrl("http://example.com/#frag", &error);
        CHECK(url.has_value());
        CHECK_EQ_STR(url->path, "/");
        CHECK_EQ_STR(url->query, "");
    }

    const char * invalid[] = {
        "",
        "example.com/path",
        "http://",
        "http:///path",
        "http://:80/",
        "http://host:abc/",
        "http://host:/",
        "http://host:0/",
        "http://host:65536/",
        "http://[::1/",
        "http://[gg::1]/",
        "http://host:80:90/",
        "ftp://host/",
        "//host/path",
        "http://host/a b",
        "http://host/a\r\nX: y",
        "http://host/%zz",
        "http://host/path%2",
        "http://user:pass@host/",
        "http://ho st/",
    };
    for (const char * text : invalid)
    {
        error.clear();
        const auto url = dxh::duwi::ParseUrl(text, &error);
        CHECK(!url.has_value());
        CHECK(!error.empty());
    }
}

void TestUrlEncoding()
{
    // Golden vectors produced with Go 1.27 net/url's QueryEscape / PathEscape.
    struct EscapeCase
    {
        const char * input;
        const char * query;
        const char * path;
    };
    const EscapeCase cases[] = {
        { "hello world", "hello+world", "hello%20world" },
        { "a+b&c=d/e?f", "a%2Bb%26c%3Dd%2Fe%3Ff", "a+b&c=d%2Fe%3Ff" },
        { "~-._", "~-._", "~-._" },
        { "!*'():@$,;[]", "%21%2A%27%28%29%3A%40%24%2C%3B%5B%5D", "%21%2A%27%28%29:@$%2C%3B%5B%5D" },
        { "\xE4\xB8\xAD\xE6\x96\x87", "%E4%B8%AD%E6%96%87", "%E4%B8%AD%E6%96%87" },
        { "\xC3\xA9", "%C3%A9", "%C3%A9" },
        // NB: control bytes are checked separately below (a "\x00..." C string
        // literal would end at the NUL before the string_view is built).
        { "100%", "100%25", "100%25" },
        { "a b\tc\nd", "a+b%09c%0Ad", "a%20b%09c%0Ad" },
        { "", "", "" },
        { "AZaz09", "AZaz09", "AZaz09" },
        { "%2F", "%252F", "%252F" },
        { "foo/bar", "foo%2Fbar", "foo%2Fbar" },
        { "x;y,z?q", "x%3By%2Cz%3Fq", "x%3By%2Cz%3Fq" },
        { "$&+:;=@", "%24%26%2B%3A%3B%3D%40", "$&+:%3B=@" },
        { "()*!'", "%28%29%2A%21%27", "%28%29%2A%21%27" },
    };
    for (const EscapeCase & escapeCase : cases)
    {
        CHECK_EQ_STR(dxh::duwi::QueryEscape(escapeCase.input), escapeCase.query);
        CHECK_EQ_STR(dxh::duwi::PathEscape(escapeCase.input), escapeCase.path);
    }
    {
        // Embedded NUL and other control bytes (Go oracle: "%00%01%7F").
        const std::string control("\x00\x01\x7F", 3);
        CHECK_EQ_STR(dxh::duwi::QueryEscape(control), "%00%01%7F");
        CHECK_EQ_STR(dxh::duwi::PathEscape(control), "%00%01%7F");
    }

    // Go url.Values.Encode(): keys sorted by byte value, stable for duplicate keys.
    const std::string encoded = dxh::duwi::EncodeQuery({
        { "b", "2" },
        { "a", "x y" },
        { "a", "z&w" },
        { "\xE4\xB8\xAD", "1" },
        { "", "empty" },
    });
    // "=empty&a=x+y&a=z%26w&b=2&%E4%B8%AD=1"
    CHECK_EQ_STR(encoded, "=empty&a=x+y&a=z%26w&b=2&%E4%B8%AD=1");

    CHECK_EQ_STR(dxh::duwi::EncodeQuery({ { "z", "1" }, { "a", "2" } }), "a=2&z=1");
    CHECK_EQ_STR(dxh::duwi::EncodeQuery({}), "");
}

// ---------------------------------------------------------------------------
// HTTP tests
// ---------------------------------------------------------------------------

void TestHttpBasicRequests()
{
    std::mutex mutex;
    std::vector<ServerRequest> seen;
    TestServer server([&](TestConnection & connection) {
        ServerRequest request;
        if (!ReadServerHttpRequest(connection, request))
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            seen.push_back(request);
        }
        if (request.method == "POST")
        {
            connection.Write(BuildHttpResponse(201, "Created", "{\"created\":true}",
                                               "X-Echo-Method: POST\r\nContent-Type: application/json\r\n"));
        }
        else if (request.method == "PUT")
        {
            connection.Write(BuildHttpResponse(200, "OK", "put-ok"));
        }
        else if (request.method == "DELETE")
        {
            connection.Write(BuildHttpResponse(204, "No Content", ""));
        }
        else
        {
            connection.Write(BuildHttpResponse(200, "OK", "{\"code\":\"10000\",\"message\":\"ok\",\"data\":null}",
                                               "Content-Type: application/json\r\nX-Mixed-Case: yes\r\n"));
        }
    });

    dxh::duwi::HttpClient client; // default options
    CHECK_EQ_INT(client.Options().totalTimeout.count(), 5000);
    CHECK_EQ_INT(client.Options().connectTimeout.count(), 5000);
    CHECK_EQ_INT(client.Options().readTimeout.count(), 5000);

    const dxh::duwi::HttpHeaders headers = {
        { "appkey", "fake-appkey" },
        { "time", "1700000000000" },
        { "sign", "0123456789abcdef0123456789abcdef" },
        { "X-Custom", "hello world" },
    };
    const auto get = client.Get(server.HttpUrl("/smarthome/v1/device/list?houseNo=abc&routeNum=1"), headers);
    CHECK(get.ok());
    CHECK_EQ_INT(get.response.statusCode, 200);
    CHECK_EQ_STR(get.response.reasonPhrase, "OK");
    CHECK_EQ_STR(get.response.httpVersion, "HTTP/1.1");
    CHECK_EQ_STR(get.response.body, "{\"code\":\"10000\",\"message\":\"ok\",\"data\":null}");
    CHECK_EQ_STR(get.response.Header("content-type").value_or(""), "application/json");
    CHECK_EQ_STR(get.response.Header("X-Mixed-Case").value_or(""), "yes");
    CHECK(!get.response.Header("not-there").has_value());
    CHECK(get.response.HasHeader("CONTENT-TYPE"));

    const std::string postBody = "{\"houseNo\":\"h1\",\"deviceNo\":\"d1\",\"commands\":[]}";
    const auto post = client.Post(server.HttpUrl("/smarthome/v1/device/batchCommandOperate"),
                                  { { "Content-Type", "application/json; charset=UTF-8" } }, postBody);
    CHECK(post.ok());
    CHECK_EQ_INT(post.response.statusCode, 201);
    CHECK_EQ_STR(post.response.reasonPhrase, "Created");
    CHECK_EQ_STR(post.response.Header("x-echo-method").value_or(""), "POST");
    CHECK_EQ_STR(post.response.body, "{\"created\":true}");

    const auto put = client.Put(server.HttpUrl("/account/token"),
                                { { "Content-Type", "application/json; charset=UTF-8" } }, "{\"refreshToken\":\"r\"}");
    CHECK(put.ok());
    CHECK_EQ_INT(put.response.statusCode, 200);
    CHECK_EQ_STR(put.response.body, "put-ok");

    const auto delWithBody = client.Delete(server.HttpUrl("/device/delete"), {}, "{\"houseNo\":\"h1\"}");
    CHECK(delWithBody.ok());
    CHECK_EQ_INT(delWithBody.response.statusCode, 204);
    CHECK_EQ_STR(delWithBody.response.body, "");

    const auto delNoBody = client.Delete(server.HttpUrl("/device/delete"), {});
    CHECK(delNoBody.ok());

    const auto hostOverride = client.Get(server.HttpUrl("/host-override"), { { "Host", "virtual.example.test" } });
    CHECK(hostOverride.ok());

    server.Join();
    CHECK_EQ_INT(seen.size(), 6u);
    if (seen.size() != 6u)
    {
        return;
    }
    const std::string host = "127.0.0.1:" + std::to_string(server.Port());

    CHECK_EQ_STR(seen[0].method, "GET");
    CHECK_EQ_STR(seen[0].target, "/smarthome/v1/device/list?houseNo=abc&routeNum=1");
    CHECK_EQ_STR(FindHeader(seen[0].headers, "host"), host);
    CHECK_EQ_STR(FindHeader(seen[0].headers, "appkey"), "fake-appkey");
    CHECK_EQ_STR(FindHeader(seen[0].headers, "time"), "1700000000000");
    CHECK_EQ_STR(FindHeader(seen[0].headers, "sign"), "0123456789abcdef0123456789abcdef");
    CHECK_EQ_STR(FindHeader(seen[0].headers, "x-custom"), "hello world");
    CHECK_EQ_STR(FindHeader(seen[0].headers, "connection"), "close");
    CHECK(!HasHeader(seen[0].headers, "content-length"));
    CHECK_EQ_STR(seen[0].body, "");

    CHECK_EQ_STR(seen[1].method, "POST");
    CHECK_EQ_STR(seen[1].target, "/smarthome/v1/device/batchCommandOperate");
    CHECK_EQ_STR(seen[1].body, postBody);
    CHECK_EQ_STR(FindHeader(seen[1].headers, "content-length"), std::to_string(postBody.size()));
    CHECK_EQ_STR(FindHeader(seen[1].headers, "content-type"), "application/json; charset=UTF-8");

    CHECK_EQ_STR(seen[2].method, "PUT");
    CHECK_EQ_STR(seen[2].body, "{\"refreshToken\":\"r\"}");

    CHECK_EQ_STR(seen[3].method, "DELETE");
    CHECK_EQ_STR(seen[3].body, "{\"houseNo\":\"h1\"}");
    CHECK_EQ_STR(FindHeader(seen[3].headers, "content-length"), std::to_string(seen[3].body.size()));

    CHECK_EQ_STR(seen[4].method, "DELETE");
    CHECK(!HasHeader(seen[4].headers, "content-length"));
    CHECK_EQ_STR(seen[4].body, "");

    CHECK_EQ_STR(FindHeader(seen[5].headers, "host"), "virtual.example.test");
}

void TestHttpChunkedResponses()
{
    {
        const std::string raw =
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nX-Transfer: chunked\r\n\r\n"
            "5\r\nHello\r\n"
            "6;ext=ignored\r\n world\r\n"
            "1\r\n!\r\n"
            "0\r\nX-Trailer: done\r\n\r\n";
        const auto result = GetWithRawResponse(raw);
        CHECK(result.ok());
        CHECK_EQ_INT(result.response.statusCode, 200);
        CHECK_EQ_STR(result.response.body, "Hello world!");
        CHECK_EQ_STR(result.response.Header("transfer-encoding").value_or(""), "chunked");
        CHECK(result.response.HasHeader("x-transfer"));
    }
    {
        // Upper-case hex size and a single chunk.
        const auto result = GetWithRawResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nA\r\n0123456789\r\n0\r\n\r\n");
        CHECK(result.ok());
        CHECK_EQ_STR(result.response.body, "0123456789");
    }
    {
        // Chunked with a split TCP-ish delivery: the whole head and first chunk
        // in separate writes (the small sleeps just encourage two reads).
        std::mutex mutex;
        TestServer server([&](TestConnection & connection) {
            ServerRequest request;
            if (!ReadServerHttpRequest(connection, request))
            {
                return;
            }
            connection.Write("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            connection.Write("3\r\nabc\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            connection.Write("3\r\ndef\r\n0\r\n\r\n");
        });
        dxh::duwi::HttpClient client;
        const auto result = client.Get(server.HttpUrl("/split"));
        CHECK(result.ok());
        CHECK_EQ_STR(result.response.body, "abcdef");
    }
}

void TestHttpFramingAndLimits()
{
    {
        // No Content-Length / Transfer-Encoding: body runs until connection close.
        const auto result = GetWithRawResponse("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nclose-delimited-body");
        CHECK(result.ok());
        CHECK_EQ_STR(result.response.body, "close-delimited-body");
    }
    {
        const auto result =
            GetWithRawResponse("HTTP/1.1 100 Continue\r\n\r\n" + BuildHttpResponse(200, "OK", "after-interim"));
        CHECK(result.ok());
        CHECK_EQ_STR(result.response.body, "after-interim");
    }
    {
        const auto result = GetWithRawResponse("HTTP/1.1 204 No Content\r\nContent-Length: 5\r\n\r\nhello");
        CHECK(result.ok());
        CHECK_EQ_INT(result.response.statusCode, 204);
        CHECK_EQ_STR(result.response.body, "");
    }
    {
        const auto result = GetWithRawResponse("HTTP/1.1 304 Not Modified\r\nContent-Length: 5\r\n\r\nhello");
        CHECK(result.ok());
        CHECK_EQ_INT(result.response.statusCode, 304);
        CHECK_EQ_STR(result.response.body, "");
    }

    dxh::duwi::HttpOptions smallHeader;
    smallHeader.maxResponseHeaderBytes = 96;
    {
        const std::string bigHeader = "HTTP/1.1 200 OK\r\nX-Padding: " + std::string(200, 'a') + "\r\n\r\n";
        const auto result = GetWithRawResponse(bigHeader, smallHeader);
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::ResponseTooLarge);
    }

    dxh::duwi::HttpOptions smallBody;
    smallBody.maxResponseBodyBytes = 8;
    {
        const auto tooLarge = GetWithRawResponse(BuildHttpResponse(200, "OK", "0123456789"), smallBody);
        CHECK(!tooLarge.ok());
        CHECK(tooLarge.error.kind == dxh::duwi::TransportErrorKind::ResponseTooLarge);

        const auto exact = GetWithRawResponse(BuildHttpResponse(200, "OK", "01234567"), smallBody);
        CHECK(exact.ok());
        CHECK_EQ_STR(exact.response.body, "01234567");

        const auto chunked =
            GetWithRawResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nA\r\n0123456789\r\n0\r\n\r\n", smallBody);
        CHECK(!chunked.ok());
        CHECK(chunked.error.kind == dxh::duwi::TransportErrorKind::ResponseTooLarge);

        const auto delimited = GetWithRawResponse("HTTP/1.1 200 OK\r\n\r\n0123456789", smallBody);
        CHECK(!delimited.ok());
        CHECK(delimited.error.kind == dxh::duwi::TransportErrorKind::ResponseTooLarge);
    }
}

void TestHttpHeadRequestAndStatusCodes()
{
    {
        TestServer server([](TestConnection & connection) {
            ServerRequest request;
            if (!ReadServerHttpRequest(connection, request))
            {
                return;
            }
            if (request.method == "HEAD")
            {
                // A HEAD response carries Content-Length of the would-be body but no body bytes.
                connection.Write("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Type: text/plain\r\n\r\n");
            }
            else
            {
                connection.Write(BuildHttpResponse(200, "OK", "hello"));
            }
        });
        dxh::duwi::HttpClient client;
        dxh::duwi::HttpRequest request;
        request.method = "HEAD";
        request.url = server.HttpUrl("/head");
        const auto result = client.Send(request);
        CHECK(result.ok());
        CHECK_EQ_INT(result.response.statusCode, 200);
        CHECK_EQ_STR(result.response.body, "");
        CHECK_EQ_STR(result.response.Header("content-length").value_or(""), "5");
    }
    {
        // HTTP error statuses are ordinary transport successes.
        const auto serverError = GetWithRawResponse(
            BuildHttpResponse(500, "Internal Server Error", "{\"code\":\"99999\",\"message\":\"busy\"}"));
        CHECK(serverError.ok());
        CHECK_EQ_INT(serverError.response.statusCode, 500);
        CHECK_EQ_STR(serverError.response.reasonPhrase, "Internal Server Error");
        CHECK_EQ_STR(serverError.response.body, "{\"code\":\"99999\",\"message\":\"busy\"}");

        const auto notFound = GetWithRawResponse("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        CHECK(notFound.ok());
        CHECK_EQ_INT(notFound.response.statusCode, 404);
        CHECK_EQ_STR(notFound.response.body, "");
    }
}

void TestHttpMalformedResponses()
{
    struct BadCase
    {
        const char * name;
        std::string raw;
        dxh::duwi::TransportErrorKind kind;
    };
    const BadCase cases[] = {
        { "garbage status line", "NOTHTTP\r\n\r\n", dxh::duwi::TransportErrorKind::ProtocolError },
        { "header without colon", "HTTP/1.1 200 OK\r\nNoColonHeader\r\n\r\n", dxh::duwi::TransportErrorKind::ProtocolError },
        { "short body", "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc", dxh::duwi::TransportErrorKind::ConnectionClosed },
        { "conflicting content-length", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n",
          dxh::duwi::TransportErrorKind::ProtocolError },
        { "non-numeric content-length", "HTTP/1.1 200 OK\r\nContent-Length: abc\r\n\r\n",
          dxh::duwi::TransportErrorKind::ProtocolError },
        { "bad chunk size", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\n",
          dxh::duwi::TransportErrorKind::ProtocolError },
        { "chunk not terminated", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nabcdXX\r\n",
          dxh::duwi::TransportErrorKind::ProtocolError },
        { "unsupported transfer-encoding", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n",
          dxh::duwi::TransportErrorKind::ProtocolError },
        { "stacked transfer-encoding", "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
          dxh::duwi::TransportErrorKind::ProtocolError },
        { "http/1.2", "HTTP/1.2 200 OK\r\n\r\n", dxh::duwi::TransportErrorKind::ProtocolError },
        { "two-digit status", "HTTP/1.1 20 OK\r\n\r\n", dxh::duwi::TransportErrorKind::ProtocolError },
        { "unexpected 101", "HTTP/1.1 101 Switching Protocols\r\n\r\n", dxh::duwi::TransportErrorKind::ProtocolError },
        { "obsolete header folding", "HTTP/1.1 200 OK\r\nX-A: b\r\n c\r\n\r\n",
          dxh::duwi::TransportErrorKind::ProtocolError },
        { "truncated chunked body", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nab",
          dxh::duwi::TransportErrorKind::ConnectionClosed },
    };
    for (const BadCase & badCase : cases)
    {
        const auto result = GetWithRawResponse(badCase.raw);
        CHECK(!result.ok());
        if (result.error.kind != badCase.kind)
        {
            std::fprintf(stderr, "  case '%s': got error %s (%s), expected %s\n", badCase.name,
                         dxh::duwi::TransportErrorKindName(result.error.kind), result.error.message.c_str(),
                         dxh::duwi::TransportErrorKindName(badCase.kind));
        }
        CHECK(result.error.kind == badCase.kind);
    }
}

void TestHttpTransportErrors()
{
    {
        // Read timeout: the server accepts the request then stays silent.
        TestServer server([](TestConnection & connection) {
            ServerRequest request;
            if (!ReadServerHttpRequest(connection, request))
            {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            connection.Write(BuildHttpResponse(200, "OK", "late"));
        });
        dxh::duwi::HttpOptions options;
        options.readTimeout = std::chrono::milliseconds(120);
        options.totalTimeout = std::chrono::milliseconds(2000);
        options.connectTimeout = std::chrono::milliseconds(500);
        dxh::duwi::HttpClient client(options);
        const auto start = std::chrono::steady_clock::now();
        const auto result = client.Get(server.HttpUrl("/slow"));
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::Timeout);
        CHECK(elapsed >= 100);
        CHECK(elapsed < 1500);
    }
    {
        // totalTimeout is an absolute cap even when readTimeout is larger.
        TestServer server([](TestConnection & connection) {
            ServerRequest request;
            if (!ReadServerHttpRequest(connection, request))
            {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        });
        dxh::duwi::HttpOptions options;
        options.readTimeout = std::chrono::milliseconds(2000);
        options.totalTimeout = std::chrono::milliseconds(120);
        options.connectTimeout = std::chrono::milliseconds(500);
        dxh::duwi::HttpClient client(options);
        const auto start = std::chrono::steady_clock::now();
        const auto result = client.Get(server.HttpUrl("/slow-total"));
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::Timeout);
        CHECK(elapsed < 1000);
    }
    {
        // Connection refused on a port that was bound but is now closed.
        std::uint16_t closedPort = 0;
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(fd >= 0);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        CHECK(::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
        socklen_t length = sizeof(address);
        CHECK(::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) == 0);
        closedPort = ntohs(address.sin_port);
        ::close(fd);

        dxh::duwi::HttpClient client;
        const auto result = client.Get("http://127.0.0.1:" + std::to_string(closedPort) + "/");
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::ConnectFailed);
    }
    {
        // Reserved .invalid domain: resolution must fail.
        dxh::duwi::HttpClient client;
        const auto result = client.Get("http://dxh-net-transport.invalid/");
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::DnsFailure);
    }
    {
        // The server reads the request and then closes without a response.
        TestServer server([](TestConnection & connection) {
            ServerRequest request;
            if (!ReadServerHttpRequest(connection, request))
            {
                return;
            }
        });
        dxh::duwi::HttpClient client;
        const auto result = client.Get(server.HttpUrl("/gone"));
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::ConnectionClosed);
    }
}

void TestHttpInvalidArguments()
{
    dxh::duwi::HttpClient client;
    {
        const auto result = client.Get("not-a-url");
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
    }
    {
        const auto result = client.Get("ws://127.0.0.1:1/x");
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::UnsupportedScheme);
    }
    {
        const auto result = client.Get("ftp://127.0.0.1:1/x");
        CHECK(!result.ok());
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
    }
    {
        dxh::duwi::HttpRequest request;
        request.url = "http://127.0.0.1:1/";
        request.method = "BAD METHOD";
        const auto result = client.Send(request);
        CHECK(result.error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
    }
    {
        dxh::duwi::HttpRequest request;
        request.url = "http://127.0.0.1:1/";
        request.headers = { { "X-Bad", "value\r\nInjected: yes" } };
        CHECK(client.Send(request).error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
    }
    {
        dxh::duwi::HttpRequest request;
        request.url = "http://127.0.0.1:1/";
        request.headers = { { "Content-Length", "10" } };
        CHECK(client.Send(request).error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
        request.headers = { { "Connection", "keep-alive" } };
        CHECK(client.Send(request).error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
        request.headers = { { "Transfer-Encoding", "chunked" } };
        CHECK(client.Send(request).error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
        request.headers = { { "Host", "a" }, { "Host", "b" } };
        CHECK(client.Send(request).error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
        request.headers = { { "Bad Name", "v" } };
        CHECK(client.Send(request).error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
    }
    {
        dxh::duwi::HttpOptions options;
        options.totalTimeout = std::chrono::milliseconds(0);
        dxh::duwi::HttpClient zeroClient(options);
        CHECK(zeroClient.Get("http://127.0.0.1:1/").error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);

        dxh::duwi::HttpOptions limitOptions;
        limitOptions.maxResponseBodyBytes = 0;
        dxh::duwi::HttpClient limitClient(limitOptions);
        CHECK(limitClient.Get("http://127.0.0.1:1/").error.kind == dxh::duwi::TransportErrorKind::InvalidArgument);
    }
}

void TestHttpConcurrency()
{
    TestServer server([](TestConnection & connection) {
        ServerRequest request;
        if (!ReadServerHttpRequest(connection, request))
        {
            return;
        }
        connection.Write(BuildHttpResponse(200, "OK", request.target));
    });

    constexpr int kThreads = 4;
    constexpr int kPerThread = 5;
    std::atomic<int> okCount{ 0 };
    dxh::duwi::HttpClient client;
    std::vector<std::thread> workers;
    for (int thread = 0; thread < kThreads; ++thread)
    {
        workers.emplace_back([&client, &server, &okCount, thread] {
            for (int i = 0; i < kPerThread; ++i)
            {
                const std::string path = "/c/" + std::to_string(thread) + "/" + std::to_string(i);
                const auto result = client.Get(server.HttpUrl(path));
                if (result.ok() && result.response.statusCode == 200 && result.response.body == path)
                {
                    okCount.fetch_add(1);
                }
            }
        });
    }
    for (std::thread & worker : workers)
    {
        worker.join();
    }
    CHECK_EQ_INT(okCount.load(), kThreads * kPerThread);
}

void TestWebSocketHandshakeAndTextEcho()
{
    std::mutex mutex;
    ServerRequest handshake;
    std::vector<TestFrame> frames;
    TestServer server([&](TestConnection & connection) {
        ServerRequest request;
        if (!ReadServerHttpRequest(connection, request))
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            handshake = request;
        }
        if (!AcceptWebSocketUpgrade(connection, request))
        {
            return;
        }
        TestFrame frame;
        while (ReadClientFrame(connection, frame))
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                frames.push_back(frame);
            }
            if (frame.opcode == 1 || frame.opcode == 2)
            {
                connection.Write(MakeServerFrame(true, frame.opcode, frame.payload));
            }
            else if (frame.opcode == 9)
            {
                connection.Write(MakeServerFrame(true, 10, frame.payload));
            }
            else if (frame.opcode == 8)
            {
                connection.Write(MakeServerFrame(true, 8, frame.payload));
                break;
            }
        }
    });

    dxh::duwi::WebSocketClient client;
    CHECK(!client.IsConnected());
    const auto connectError = client.Connect(server.WsUrl("/rps?token=abc"));
    CHECK(connectError.ok());
    CHECK(client.IsConnected());

    const std::string linkMessage =
        "LINK {\"clientID\":\"test-client\",\"appKey\":\"fake-appkey\",\"time\":\"1700000000000\",\"sign\":\"deadbeef\"}";
    CHECK(client.SendText(linkMessage).ok());
    const auto received = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(received.ok());
    CHECK(received.message.type == dxh::duwi::WebSocketMessageType::Text);
    CHECK_EQ_STR(received.message.data, linkMessage);

    client.Close();
    CHECK(!client.IsConnected());
    const auto afterClose = client.SendText("late");
    CHECK(afterClose.kind == dxh::duwi::TransportErrorKind::NotConnected);
    const auto afterCloseReceive = client.ReceiveMessage(std::chrono::milliseconds(10));
    CHECK(afterCloseReceive.status == dxh::duwi::WebSocketReceiveStatus::Error);
    CHECK(afterCloseReceive.error.kind == dxh::duwi::TransportErrorKind::NotConnected);
    client.Close(); // idempotent

    server.Join();

    CHECK_EQ_STR(handshake.method, "GET");
    CHECK_EQ_STR(handshake.target, "/rps?token=abc");
    CHECK_EQ_STR(FindHeader(handshake.headers, "host"), "127.0.0.1:" + std::to_string(server.Port()));
    CHECK(IEquals(FindHeader(handshake.headers, "upgrade"), "websocket"));
    CHECK(Contains(FindHeader(handshake.headers, "connection"), "Upgrade"));
    CHECK_EQ_STR(FindHeader(handshake.headers, "sec-websocket-version"), "13");
    const std::string key = FindHeader(handshake.headers, "sec-websocket-key");
    CHECK_EQ_INT(key.size(), 24u);
    CHECK(IsBase64Token(key));
    CHECK(key.size() >= 2 && key.substr(key.size() - 2) == "==");
    CHECK_EQ_STR(FindHeader(handshake.headers, "connection"), "Upgrade");

    CHECK(frames.size() >= 2u);
    if (frames.size() >= 2u)
    {
        CHECK(frames[0].opcode == 1);
        CHECK(frames[0].fin);
        CHECK(frames[0].masked);
        CHECK_EQ_STR(frames[0].payload, linkMessage);
        CHECK(frames[1].opcode == 8);
        CHECK(frames[1].masked);
        CHECK_EQ_INT(frames[1].payload.size(), 2u);
        CHECK_EQ_INT(GetU16BE(frames[1].payload), 1000);
    }
}

void TestWebSocketHandshakeFailures()
{
    std::mutex mutex;
    int variant = 0;
    TestServer server([&](TestConnection & connection) {
        ServerRequest request;
        if (!ReadServerHttpRequest(connection, request))
        {
            return;
        }
        const std::string key = FindHeader(request.headers, "sec-websocket-key");
        const std::string accept = WebSocketAcceptFor(key);
        int current = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            current = variant;
        }
        std::string response;
        switch (current)
        {
        case 1:
            response = "HTTP/1.1 200 OK\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                       accept + "\r\n\r\n";
            break;
        case 2:
            response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA\r\n\r\n";
            break;
        case 3:
            response = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                       accept + "\r\n\r\n";
            break;
        case 4:
            response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: keep-alive\r\n"
                       "Sec-WebSocket-Accept: " +
                       accept + "\r\n\r\n";
            break;
        case 5:
            response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
            break;
        case 6:
            response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: " +
                       accept + "\r\nSec-WebSocket-Extensions: permessage-deflate\r\n\r\n";
            break;
        case 7:
            response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: " +
                       accept + "\r\nSec-WebSocket-Protocol: chat\r\n\r\n";
            break;
        default:
            response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: " +
                       accept + "\r\n\r\n";
            break;
        }
        connection.Write(response);
    });

    for (int current = 1; current <= 7; ++current)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            variant = current;
        }
        dxh::duwi::WebSocketClient client;
        const auto error = client.Connect(server.WsUrl("/handshake"));
        CHECK(!error.ok());
        if (error.kind != dxh::duwi::TransportErrorKind::ProtocolError)
        {
            std::fprintf(stderr, "  handshake variant %d: got %s (%s)\n", current, dxh::duwi::TransportErrorKindName(error.kind),
                         error.message.c_str());
        }
        CHECK(error.kind == dxh::duwi::TransportErrorKind::ProtocolError);
        CHECK(!client.IsConnected());
    }

    {
        dxh::duwi::WebSocketClient client;
        CHECK(client.Connect("http://127.0.0.1:1/").kind == dxh::duwi::TransportErrorKind::UnsupportedScheme);
        CHECK(client.Connect("not a url").kind == dxh::duwi::TransportErrorKind::InvalidArgument);
        CHECK(client.SendText("x").kind == dxh::duwi::TransportErrorKind::NotConnected);
        CHECK(client.ReceiveMessage(std::chrono::milliseconds(10)).status == dxh::duwi::WebSocketReceiveStatus::Error);
        client.Close();
    }
}

void TestWebSocketFragmentationPingPong()
{
    std::mutex mutex;
    std::vector<TestFrame> frames;
    TestServer server([&](TestConnection & connection) {
        ServerRequest request;
        if (!ReadServerHttpRequest(connection, request))
        {
            return;
        }
        if (!AcceptWebSocketUpgrade(connection, request))
        {
            return;
        }
        TestFrame frame;
        if (!ReadClientFrame(connection, frame))
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            frames.push_back(frame);
        }
        connection.Write(MakeServerFrame(false, 1, "Hel"));
        connection.Write(MakeServerFrame(true, 9, "ping-payload"));
        connection.Write(MakeServerFrame(false, 0, "lo, "));
        connection.Write(MakeServerFrame(false, 0, "wor"));
        connection.Write(MakeServerFrame(true, 0, "ld"));
        connection.Write(MakeServerFrame(true, 1, "second"));
        while (ReadClientFrame(connection, frame))
        {
            if (frame.opcode == 8)
            {
                connection.Write(MakeServerFrame(true, 8, frame.payload));
                break;
            }
            std::lock_guard<std::mutex> lock(mutex);
            frames.push_back(frame);
        }
    });

    dxh::duwi::WebSocketClient client;
    CHECK(client.Connect(server.WsUrl("/fragments")).ok());
    CHECK(client.SendText("start").ok());
    const auto first = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(first.ok());
    CHECK_EQ_STR(first.message.data, "Hello, world");
    const auto second = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(second.ok());
    CHECK_EQ_STR(second.message.data, "second");
    client.Close();
    server.Join();

    bool sawPong = false;
    for (const TestFrame & frame : frames)
    {
        if (frame.opcode == 10)
        {
            sawPong = true;
            CHECK(frame.masked);
            CHECK_EQ_STR(frame.payload, "ping-payload");
        }
    }
    CHECK(sawPong);
    CHECK(frames.size() >= 2u);
    if (!frames.empty())
    {
        CHECK(frames[0].opcode == 1);
        CHECK_EQ_STR(frames[0].payload, "start");
    }
}

void TestWebSocketCloseHandling()
{
    {
        std::mutex mutex;
        std::vector<TestFrame> frames;
        TestServer server([&](TestConnection & connection) {
            ServerRequest request;
            if (!ReadServerHttpRequest(connection, request))
            {
                return;
            }
            if (!AcceptWebSocketUpgrade(connection, request))
            {
                return;
            }
            connection.Write(MakeServerFrame(true, 8, MakeClosePayload(1000, "bye")));
            TestFrame frame;
            if (ReadClientFrame(connection, frame))
            {
                std::lock_guard<std::mutex> lock(mutex);
                frames.push_back(frame);
            }
        });
        dxh::duwi::WebSocketClient client;
        CHECK(client.Connect(server.WsUrl("/close")).ok());
        const auto result = client.ReceiveMessage(std::chrono::milliseconds(2000));
        CHECK(result.status == dxh::duwi::WebSocketReceiveStatus::Closed);
        CHECK_EQ_INT(result.closeCode, 1000);
        CHECK_EQ_STR(result.closeReason, "bye");
        CHECK(!client.IsConnected());
        CHECK(client.SendText("x").kind == dxh::duwi::TransportErrorKind::NotConnected);
        const auto again = client.ReceiveMessage(std::chrono::milliseconds(10));
        CHECK(again.status == dxh::duwi::WebSocketReceiveStatus::Error);
        CHECK(again.error.kind == dxh::duwi::TransportErrorKind::NotConnected);
        client.Close();
        server.Join();
        CHECK_EQ_INT(frames.size(), 1u);
        if (!frames.empty())
        {
            CHECK(frames[0].opcode == 8);
            CHECK(frames[0].masked);
            CHECK_EQ_STR(frames[0].payload, MakeClosePayload(1000, "bye"));
        }
    }
    {
        // A close frame without a status code is reported as 1005 (RFC 6455).
        TestServer server([&](TestConnection & connection) {
            ServerRequest request;
            if (!ReadServerHttpRequest(connection, request))
            {
                return;
            }
            if (!AcceptWebSocketUpgrade(connection, request))
            {
                return;
            }
            connection.Write(MakeServerFrame(true, 8, ""));
            TestFrame frame;
            (void)ReadClientFrame(connection, frame);
        });
        dxh::duwi::WebSocketClient client;
        CHECK(client.Connect(server.WsUrl("/close-empty")).ok());
        const auto result = client.ReceiveMessage(std::chrono::milliseconds(2000));
        CHECK(result.status == dxh::duwi::WebSocketReceiveStatus::Closed);
        CHECK_EQ_INT(result.closeCode, 1005);
        CHECK_EQ_STR(result.closeReason, "");
    }
}

void TestWebSocketReceiveTimeout()
{
    TestServer server([](TestConnection & connection) {
        ServerRequest request;
        if (!ReadServerHttpRequest(connection, request))
        {
            return;
        }
        if (!AcceptWebSocketUpgrade(connection, request))
        {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    });
    dxh::duwi::WebSocketClient client;
    CHECK(client.Connect(server.WsUrl("/timed")).ok());
    const auto start = std::chrono::steady_clock::now();
    const auto result = client.ReceiveMessage(std::chrono::milliseconds(100));
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    CHECK(result.status == dxh::duwi::WebSocketReceiveStatus::Timeout);
    CHECK(result.error.kind == dxh::duwi::TransportErrorKind::Timeout);
    CHECK(elapsed < 350);
    CHECK(!client.IsConnected());
    CHECK(client.SendText("x").kind == dxh::duwi::TransportErrorKind::NotConnected);
    const auto again = client.ReceiveMessage(std::chrono::milliseconds(10));
    CHECK(again.status == dxh::duwi::WebSocketReceiveStatus::Error);
    CHECK(again.error.kind == dxh::duwi::TransportErrorKind::NotConnected);
    client.Close();
}

void TestWebSocketProtocolErrors()
{
    // Raw server->client bytes after a valid Upgrade; the client must reject each.
    std::string maskedText;
    {
        maskedText.push_back(static_cast<char>(0x81));
        maskedText.push_back(static_cast<char>(0x80 | 2));
        const unsigned char mask[4] = { 1, 2, 3, 4 };
        maskedText.append(reinterpret_cast<const char *>(mask), 4);
        maskedText.push_back(static_cast<char>('h' ^ mask[0]));
        maskedText.push_back(static_cast<char>('i' ^ mask[1]));
    }
    std::string hugeLength;
    hugeLength.push_back(static_cast<char>(0x82));
    hugeLength.push_back(static_cast<char>(127));
    hugeLength.append("\x80\x00\x00\x00\x00\x00\x00\x01", 8);

    struct BadFrameCase
    {
        const char * name;
        std::string raw;
        std::size_t maxMessageBytes;
        dxh::duwi::TransportErrorKind kind;
    };
    std::vector<BadFrameCase> cases;
    cases.push_back({ "masked server frame", maskedText, 4 * 1024 * 1024, dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "reserved bit set", std::string("\xC1\x02" "hi", 4), 4 * 1024 * 1024,
                      dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "continuation without start", std::string("\x80\x04" "more", 6), 4 * 1024 * 1024,
                      dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "invalid utf-8 text", std::string("\x81\x02\xC3\x28", 4), 4 * 1024 * 1024,
                      dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "unknown opcode", std::string("\x83\x00", 2), 4 * 1024 * 1024,
                      dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "close payload of one byte", std::string("\x88\x01\x03", 3), 4 * 1024 * 1024,
                      dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "new data frame while fragmenting",
                      std::string("\x01\x01" "a" "\x81\x01" "b", 6), 4 * 1024 * 1024,
                      dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "64-bit length MSB set", hugeLength, 4 * 1024 * 1024,
                      dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "oversized control frame", std::string("\x89\x7E\x00\xC8", 4) + std::string(200, 'x'),
                      4 * 1024 * 1024, dxh::duwi::TransportErrorKind::ProtocolError });
    cases.push_back({ "message over maxMessageBytes", MakeServerFrame(true, 1, std::string(20, 'a')), 16,
                      dxh::duwi::TransportErrorKind::MessageTooLarge });

    for (const BadFrameCase & badCase : cases)
    {
        const auto result = ReceiveAfterRawFrames(badCase.raw, badCase.maxMessageBytes);
        CHECK(result.status == dxh::duwi::WebSocketReceiveStatus::Error);
        if (result.error.kind != badCase.kind)
        {
            std::fprintf(stderr, "  frame case '%s': got %s (%s), expected %s\n", badCase.name,
                         dxh::duwi::TransportErrorKindName(result.error.kind), result.error.message.c_str(),
                         dxh::duwi::TransportErrorKindName(badCase.kind));
        }
        CHECK(result.error.kind == badCase.kind);
    }
}

void TestWebSocketReconnectAndConcurrency()
{
    TestServer server(WebSocketEchoHandler);

    dxh::duwi::WebSocketClient client;
    for (int round = 0; round < 2; ++round)
    {
        CHECK(client.Connect(server.WsUrl("/rps")).ok());
        CHECK(client.IsConnected());
        const std::string text = "round-" + std::to_string(round);
        CHECK(client.SendText(text).ok());
        const auto received = client.ReceiveText(std::chrono::milliseconds(2000));
        CHECK(received.ok());
        CHECK_EQ_STR(received.message.data, text);
        client.Close();
        CHECK(!client.IsConnected());
    }

    CHECK(client.Connect(server.WsUrl("/rps")).ok());
    std::atomic<int> count{ 0 };
    std::atomic<bool> mismatch{ false };
    std::thread reader([&client, &count, &mismatch] {
        for (;;)
        {
            const auto result = client.ReceiveText(std::chrono::milliseconds(5000));
            if (result.status != dxh::duwi::WebSocketReceiveStatus::Message)
            {
                break;
            }
            const int index = count.load();
            if (result.message.data != "message-" + std::to_string(index))
            {
                mismatch.store(true);
            }
            count.fetch_add(1);
        }
    });

    for (int i = 0; i < 20; ++i)
    {
        if (!client.SendText("message-" + std::to_string(i)).ok())
        {
            mismatch.store(true);
            break;
        }
    }
    const auto waitStart = std::chrono::steady_clock::now();
    while (count.load() < 20 &&
           std::chrono::steady_clock::now() - waitStart < std::chrono::milliseconds(5000))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_EQ_INT(count.load(), 20);
    const auto closeStart = std::chrono::steady_clock::now();
    client.Close();
    reader.join();
    const auto closeElapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - closeStart).count();
    CHECK(closeElapsed < 2000);
    CHECK(!mismatch.load());
    CHECK(!client.IsConnected());
}

void TestWebSocketLargeMessagesAndBinary()
{
    TestServer server(WebSocketEchoHandler);
    dxh::duwi::WebSocketClient client;
    CHECK(client.Connect(server.WsUrl("/echo")).ok());

    const std::string medium(300, 'm');
    CHECK(client.SendText(medium).ok());
    const auto mediumResult = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(mediumResult.ok());
    CHECK_EQ_STR(mediumResult.message.data, medium);

    const std::string large(70000, 'L');
    CHECK(client.SendText(large).ok());
    const auto largeResult = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(largeResult.ok());
    CHECK_EQ_STR(largeResult.message.data, large);

    CHECK(client.SendText("").ok());
    const auto emptyResult = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(emptyResult.ok());
    CHECK_EQ_STR(emptyResult.message.data, "");

    const std::string binary("bin\x00\x01\xFF", 7);
    CHECK(client.SendBinary(binary).ok());
    const auto binaryResult = client.ReceiveMessage(std::chrono::milliseconds(2000));
    CHECK(binaryResult.ok());
    CHECK(binaryResult.message.type == dxh::duwi::WebSocketMessageType::Binary);
    CHECK_EQ_STR(binaryResult.message.data, binary);

    // ReceiveText refuses a binary message but the connection is still usable.
    CHECK(client.SendBinary("xyz").ok());
    const auto refused = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(refused.status == dxh::duwi::WebSocketReceiveStatus::Error);
    CHECK(refused.error.kind == dxh::duwi::TransportErrorKind::ProtocolError);
    CHECK(client.SendText("after-binary").ok());
    const auto after = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(after.ok());
    CHECK_EQ_STR(after.message.data, "after-binary");
    client.Close();

    dxh::duwi::WebSocketOptions small;
    small.maxMessageBytes = 10;
    dxh::duwi::WebSocketClient smallClient(small);
    CHECK(smallClient.Connect(server.WsUrl("/echo")).ok());
    CHECK(smallClient.SendText(std::string(11, 'x')).kind == dxh::duwi::TransportErrorKind::MessageTooLarge);
    smallClient.Close();
}

// ---------------------------------------------------------------------------
// TLS tests: a run-time self-signed cert (SAN IP:127.0.0.1), never committed
// ---------------------------------------------------------------------------

void TestTlsHttp()
{
    TestCertificate certificate;
    const bool haveCertificate = CreateSelfSignedCertificate(certificate);
    CHECK(haveCertificate);
    if (!haveCertificate)
    {
        return;
    }

    SniCapture sni;
    SSL_CTX * rawContext = CreateTestServerSslContext(certificate, &sni);
    CHECK(rawContext != nullptr);
    if (rawContext == nullptr)
    {
        return;
    }
    struct ContextHolder
    {
        SSL_CTX * ctx;
        ~ContextHolder() { SSL_CTX_free(ctx); }
    } holder{ rawContext };

    TestServer server(
        [](TestConnection & connection) {
            ServerRequest request;
            if (!ReadServerHttpRequest(connection, request))
            {
                return;
            }
            connection.Write(BuildHttpResponse(200, "OK", "secure:" + request.target));
        },
        rawContext);

    const std::string port = std::to_string(server.Port());
    dxh::duwi::HttpOptions tlsOptions;
    tlsOptions.caFile = certificate.certPath;
    dxh::duwi::HttpClient tlsClient(tlsOptions);

    const auto trusted = tlsClient.Get("https://127.0.0.1:" + port + "/secure");
    CHECK(trusted.ok());
    CHECK_EQ_INT(trusted.response.statusCode, 200);
    CHECK_EQ_STR(trusted.response.body, "secure:/secure");

    // The same server with the default trust store must fail the chain check
    // (the test certificate is self-signed and not trusted).
    dxh::duwi::HttpClient plainClient;
    const auto untrusted = plainClient.Get("https://127.0.0.1:" + port + "/secure");
    CHECK(!untrusted.ok());
    CHECK(untrusted.error.kind == dxh::duwi::TransportErrorKind::TlsFailure);

    // A trusted CA but a name that is not in the certificate must fail the
    // hostname check (certificate SAN only contains IP 127.0.0.1).
    const auto wrongName = tlsClient.Get("https://localhost:" + port + "/secure");
    CHECK(!wrongName.ok());
    CHECK(wrongName.error.kind == dxh::duwi::TransportErrorKind::TlsFailure);

    // The DNS-name attempt must have sent SNI "localhost" (SNI for DNS names;
    // IP literals send no SNI).
    CHECK(sni.ContainsName("localhost"));
}

void TestTlsWebSocket()
{
    TestCertificate certificate;
    const bool haveCertificate = CreateSelfSignedCertificate(certificate);
    CHECK(haveCertificate);
    if (!haveCertificate)
    {
        return;
    }
    SSL_CTX * rawContext = CreateTestServerSslContext(certificate);
    CHECK(rawContext != nullptr);
    if (rawContext == nullptr)
    {
        return;
    }
    struct ContextHolder
    {
        SSL_CTX * ctx;
        ~ContextHolder() { SSL_CTX_free(ctx); }
    } holder{ rawContext };

    TestServer server(WebSocketEchoHandler, rawContext);
    const std::string port = std::to_string(server.Port());

    dxh::duwi::WebSocketOptions options;
    options.caFile = certificate.certPath;
    dxh::duwi::WebSocketClient client(options);
    const auto connectError = client.Connect("wss://127.0.0.1:" + port + "/rps");
    CHECK(connectError.ok());
    CHECK(client.IsConnected());
    CHECK(client.SendText("secure-ws").ok());
    const auto received = client.ReceiveText(std::chrono::milliseconds(2000));
    CHECK(received.ok());
    CHECK_EQ_STR(received.message.data, "secure-ws");
    client.Close();

    // Without the test CA: certificate chain verification must fail.
    dxh::duwi::WebSocketClient plainClient;
    const auto untrusted = plainClient.Connect("wss://127.0.0.1:" + port + "/rps");
    CHECK(!untrusted.ok());
    CHECK(untrusted.kind == dxh::duwi::TransportErrorKind::TlsFailure);
    CHECK(!plainClient.IsConnected());

    // Trusted CA but wrong hostname.
    const auto wrongName = client.Connect("wss://localhost:" + port + "/rps");
    CHECK(!wrongName.ok());
    CHECK(wrongName.kind == dxh::duwi::TransportErrorKind::TlsFailure);
}

void TestTlsWebSocketConcurrentReadWrite()
{
    TestCertificate certificate;
    const bool haveCertificate = CreateSelfSignedCertificate(certificate);
    CHECK(haveCertificate);
    if (!haveCertificate)
    {
        return;
    }
    SSL_CTX * rawContext = CreateTestServerSslContext(certificate);
    CHECK(rawContext != nullptr);
    if (rawContext == nullptr)
    {
        return;
    }
    struct ContextHolder
    {
        SSL_CTX * ctx;
        ~ContextHolder() { SSL_CTX_free(ctx); }
    } holder{ rawContext };

    TestServer server(WebSocketEchoHandler, rawContext);
    dxh::duwi::WebSocketOptions options;
    options.caFile = certificate.certPath;
    dxh::duwi::WebSocketClient client(options);
    CHECK(client.Connect("wss://127.0.0.1:" + std::to_string(server.Port()) + "/rps").ok());

    // One thread blocks in SSL_read (poll + short SSL_read attempts under the
    // SSL mutex) while the main thread calls SSL_write: both must make
    // progress without corrupting the TLS stream.
    std::atomic<int> count{ 0 };
    std::atomic<bool> failed{ false };
    std::thread reader([&client, &count, &failed] {
        for (;;)
        {
            const auto result = client.ReceiveText(std::chrono::milliseconds(5000));
            if (result.status != dxh::duwi::WebSocketReceiveStatus::Message)
            {
                break;
            }
            if (result.message.data != "tls-" + std::to_string(count.load()))
            {
                failed.store(true);
            }
            count.fetch_add(1);
        }
    });
    for (int i = 0; i < 10; ++i)
    {
        if (!client.SendText("tls-" + std::to_string(i)).ok())
        {
            failed.store(true);
            break;
        }
    }
    const auto waitStart = std::chrono::steady_clock::now();
    while (count.load() < 10 && std::chrono::steady_clock::now() - waitStart < std::chrono::milliseconds(5000))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_EQ_INT(count.load(), 10);
    client.Close();
    reader.join();
    CHECK(!failed.load());
}

} // namespace

int main()
{
    std::signal(SIGPIPE, SIG_IGN);

    std::printf("== URL parsing/encoding ==\n");
    TestUrlParsing();
    TestUrlEncoding();
    std::printf("== HTTP ==\n");
    TestHttpBasicRequests();
    TestHttpChunkedResponses();
    TestHttpFramingAndLimits();
    TestHttpHeadRequestAndStatusCodes();
    TestHttpMalformedResponses();
    TestHttpTransportErrors();
    TestHttpInvalidArguments();
    TestHttpConcurrency();
    std::printf("== WebSocket ==\n");
    TestWebSocketHandshakeAndTextEcho();
    TestWebSocketHandshakeFailures();
    TestWebSocketFragmentationPingPong();
    TestWebSocketCloseHandling();
    TestWebSocketReceiveTimeout();
    TestWebSocketProtocolErrors();
    TestWebSocketReconnectAndConcurrency();
    TestWebSocketLargeMessagesAndBinary();
    std::printf("== TLS (run-time self-signed loopback certificate) ==\n");
    TestTlsHttp();
    TestTlsWebSocket();
    TestTlsWebSocketConcurrentReadWrite();

    std::printf("\n%d checks, %d failure(s)\n", gChecks.load(), gFailures.load());
    return gFailures.load() == 0 ? 0 : 1;
}
