/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/NetInternal.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <system_error>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <signal.h>

namespace dxh::duwi::internal {

namespace {

std::string ErrnoMessage(int code)
{
    return std::error_code(code, std::generic_category()).message();
}

/// OpenSSL's socket BIO writes with write(), which raises SIGPIPE on Linux when
/// the peer has gone (there is no SO_NOSIGPIPE there).  Our plain-socket path
/// uses send(..., MSG_NOSIGNAL), but SSL_write cannot pass that flag.  The
/// process-wide ignore is installed exactly once, on first connect: the host
/// is a single-purpose daemon, and a dead peer must not kill it.
void EnsureSigpipeIgnored()
{
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction action {};
        action.sa_handler = SIG_IGN;
        sigemptyset(&action.sa_mask);
        action.sa_flags = 0;
        (void)::sigaction(SIGPIPE, &action, nullptr);
    });
}

void SetError(TransportError & error, TransportErrorKind kind, int systemError, std::string message)
{
    error.kind = kind;
    error.systemError = systemError;
    error.message = std::move(message);
}

int SendFlags()
{
#ifdef MSG_NOSIGNAL
    return MSG_NOSIGNAL;
#else
    return 0;
#endif
}

/// Non-blocking + close-on-exec + TCP_NODELAY + no SIGPIPE.  Best effort:
/// failures here surface later as ordinary socket errors.
void ConfigureSocket(int fd)
{
    const int fdFlags = ::fcntl(fd, F_GETFD);
    if (fdFlags >= 0)
    {
        (void)::fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC);
    }
    const int statusFlags = ::fcntl(fd, F_GETFL);
    if (statusFlags >= 0)
    {
        (void)::fcntl(fd, F_SETFL, statusFlags | O_NONBLOCK);
    }
    int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

char LowerAsciiChar(char c)
{
    if (c >= 'A' && c <= 'Z')
    {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

bool IsAsciiDigit(char c)
{
    return c >= '0' && c <= '9';
}

constexpr std::size_t kIoChunkBytes = 16 * 1024;

} // namespace

Deadline Deadline::After(std::chrono::milliseconds timeout)
{
    Deadline result;
    result.mAt = Clock::now() + (timeout.count() > 0 ? timeout : std::chrono::milliseconds::zero());
    return result;
}

Deadline Deadline::Earlier(const Deadline & a, const Deadline & b) noexcept
{
    Deadline result;
    result.mAt = std::min(a.mAt, b.mAt);
    return result;
}

bool Deadline::Expired() const noexcept
{
    return Clock::now() >= mAt;
}

int Deadline::RemainingMs() const noexcept
{
    if (mAt == Clock::time_point::max())
    {
        return -1;
    }
    const auto now = Clock::now();
    if (now >= mAt)
    {
        return 0;
    }
    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(mAt - now).count();
    auto millis = (micros + 999) / 1000; // round up: never report 0 while time remains
    if (millis < 1)
    {
        millis = 1;
    }
    if (millis > static_cast<long long>(std::numeric_limits<int>::max()))
    {
        millis = static_cast<long long>(std::numeric_limits<int>::max());
    }
    return static_cast<int>(millis);
}

bool WaitFd(int fd, bool forRead, const Deadline & deadline, const char * action, TransportError & error)
{
    for (;;)
    {
        const int timeoutMs = deadline.RemainingMs();
        if (timeoutMs == 0)
        {
            SetError(error, TransportErrorKind::Timeout, 0, std::string("timed out while waiting to ") + action);
            return false;
        }
        pollfd pfd {};
        pfd.fd = fd;
        pfd.events = forRead ? POLLIN : POLLOUT;
        const int rc = ::poll(&pfd, 1, timeoutMs);
        if (rc > 0)
        {
            // Let the following recv()/send()/SSL_* call observe the exact
            // outcome (EOF, POLLERR, POLLHUP, ...).
            return true;
        }
        if (rc == 0)
        {
            SetError(error, TransportErrorKind::Timeout, 0, std::string("timed out while waiting to ") + action);
            return false;
        }
        if (errno == EINTR)
        {
            continue;
        }
        const int saved = errno;
        SetError(error, forRead ? TransportErrorKind::ReadFailed : TransportErrorKind::WriteFailed, saved,
                 std::string("poll() failed while waiting to ") + action + ": " + ErrnoMessage(saved));
        return false;
    }
}

int ConnectTcp(const std::string & host, std::uint16_t port, const Deadline & deadline, TransportError & error)
{
    EnsureSigpipeIgnored();

    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const std::string portText = std::to_string(static_cast<unsigned>(port));
    addrinfo * result = nullptr;
    const int gai = ::getaddrinfo(host.c_str(), portText.c_str(), &hints, &result);
    if (gai != 0)
    {
        SetError(error, TransportErrorKind::DnsFailure, gai,
                 "cannot resolve host '" + host + "': " + ::gai_strerror(gai));
        return -1;
    }

    int lastErrno = 0;
    for (addrinfo * ai = result; ai != nullptr; ai = ai->ai_next)
    {
        const int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
        {
            lastErrno = errno;
            continue;
        }
        ConfigureSocket(fd);

        const int rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0)
        {
            ::freeaddrinfo(result);
            return fd;
        }

        bool connected = false;
        int connectErrno = 0;
        if (errno == EINPROGRESS || errno == EINTR)
        {
            if (!WaitFd(fd, false, deadline, "connect", error))
            {
                ::close(fd);
                ::freeaddrinfo(result);
                return -1;
            }
            int soError = 0;
            socklen_t soLength = sizeof(soError);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soError, &soLength) != 0)
            {
                soError = errno;
            }
            if (soError == 0)
            {
                connected = true;
            }
            else
            {
                connectErrno = soError;
            }
        }
        else
        {
            connectErrno = errno;
        }

        if (connected)
        {
            ::freeaddrinfo(result);
            return fd;
        }
        lastErrno = connectErrno;
        ::close(fd);
    }

    ::freeaddrinfo(result);
    if (lastErrno != 0)
    {
        SetError(error, TransportErrorKind::ConnectFailed, lastErrno,
                 "connect to " + host + ":" + portText + " failed: " + ErrnoMessage(lastErrno));
    }
    else
    {
        SetError(error, TransportErrorKind::ConnectFailed, 0,
                 "connect to " + host + ":" + portText + " failed: no usable address");
    }
    return -1;
}

std::string DescribeSslFailure(SSL * ssl)
{
    std::string out;
    if (ssl != nullptr)
    {
        const long verify = SSL_get_verify_result(ssl);
        if (verify != X509_V_OK)
        {
            out += "certificate verify error: ";
            out += X509_verify_cert_error_string(verify);
        }
    }
    for (;;)
    {
        const unsigned long code = ERR_get_error();
        if (code == 0)
        {
            break;
        }
        char buffer[256];
        // OpenSSL declares the error code as unsigned long, BoringSSL as
        // uint32_t.  A narrowing cast is correct for both (the BoringSSL
        // build only widens a uint32_t value here).
        ERR_error_string_n(static_cast<uint32_t>(code), buffer, sizeof(buffer));
        if (!out.empty())
        {
            out += "; ";
        }
        out += buffer;
    }
    if (out.empty())
    {
        out = "no OpenSSL error details";
    }
    return out;
}

SSL_CTX * CreateClientSslContext(const std::string & caFile, const std::string & caPath, TransportError & error)
{
    ERR_clear_error();
    SSL_CTX * ctx = SSL_CTX_new(TLS_client_method());
    if (ctx == nullptr)
    {
        SetError(error, TransportErrorKind::TlsFailure, 0, "SSL_CTX_new failed: " + DescribeSslFailure(nullptr));
        return nullptr;
    }

    auto fail = [&ctx, &error](std::string message) -> SSL_CTX * {
        error.kind = TransportErrorKind::TlsFailure;
        error.systemError = 0;
        error.message = std::move(message) + ": " + DescribeSslFailure(nullptr);
        SSL_CTX_free(ctx);
        return nullptr;
    };

    // Verification is unconditional: chain + hostname (set per connection in
    // TlsHandshake).  There is no code path that sets SSL_VERIFY_NONE.
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1)
    {
        return fail("cannot require TLS 1.2 or newer");
    }
    (void)SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);

    static const unsigned char kAlpn[] = { 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
    (void)SSL_CTX_set_alpn_protos(ctx, kAlpn, sizeof(kAlpn));

    const bool haveExtraAnchors = !caFile.empty() || !caPath.empty();
    if (SSL_CTX_set_default_verify_paths(ctx) != 1 && !haveExtraAnchors)
    {
        return fail("cannot load the default CA trust store");
    }
    ERR_clear_error();

    if (!caFile.empty() && SSL_CTX_load_verify_locations(ctx, caFile.c_str(), nullptr) != 1)
    {
        return fail("cannot load CA file '" + caFile + "'");
    }
    if (!caPath.empty() && SSL_CTX_load_verify_locations(ctx, nullptr, caPath.c_str()) != 1)
    {
        return fail("cannot load CA path '" + caPath + "'");
    }
    return ctx;
}

SSL * TlsHandshake(SSL_CTX * ctx, int fd, const std::string & host, bool hostIsIpLiteral, const Deadline & deadline,
                   TransportError & error)
{
    SSL * ssl = SSL_new(ctx);
    if (ssl == nullptr)
    {
        SetError(error, TransportErrorKind::TlsFailure, 0, "SSL_new failed: " + DescribeSslFailure(nullptr));
        return nullptr;
    }

    auto fail = [&ssl, &error](std::string message) -> SSL * {
        error.kind = TransportErrorKind::TlsFailure;
        error.systemError = 0;
        error.message = std::move(message);
        SSL_free(ssl);
        return nullptr;
    };

    if (SSL_set_fd(ssl, fd) != 1)
    {
        return fail("SSL_set_fd failed: " + DescribeSslFailure(ssl));
    }
    SSL_set_connect_state(ssl);

    if (hostIsIpLiteral)
    {
        // IP literals are verified as IP addresses; no SNI is sent (RFC 6066).
        X509_VERIFY_PARAM * param = SSL_get0_param(ssl);
        if (param == nullptr || X509_VERIFY_PARAM_set1_ip_asc(param, host.c_str()) != 1)
        {
            return fail("cannot set the expected server IP address: " + DescribeSslFailure(ssl));
        }
    }
    else
    {
        if (SSL_set_tlsext_host_name(ssl, host.c_str()) != 1)
        {
            return fail("cannot set SNI host name: " + DescribeSslFailure(ssl));
        }
        if (SSL_set1_host(ssl, host.c_str()) != 1)
        {
            return fail("cannot set the expected server host name: " + DescribeSslFailure(ssl));
        }
    }

    for (;;)
    {
        ERR_clear_error();
        const int rc = SSL_connect(ssl);
        if (rc == 1)
        {
            break;
        }
        const int sslError = SSL_get_error(ssl, rc);
        if (sslError == SSL_ERROR_WANT_READ || sslError == SSL_ERROR_WANT_WRITE)
        {
            if (!WaitFd(fd, sslError == SSL_ERROR_WANT_READ, deadline, "TLS handshake", error))
            {
                SSL_free(ssl);
                return nullptr;
            }
            continue;
        }
        return fail("TLS handshake failed: " + DescribeSslFailure(ssl));
    }

    const long verify = SSL_get_verify_result(ssl);
    if (verify != X509_V_OK)
    {
        return fail(std::string("TLS certificate verification failed: ") + X509_verify_cert_error_string(verify));
    }
    return ssl;
}

bool HostIsIpLiteral(std::string_view host)
{
    in_addr v4 {};
    if (host.size() <= 15 && inet_pton(AF_INET, std::string(host).c_str(), &v4) == 1)
    {
        return true;
    }
    in6_addr v6 {};
    if (host.size() <= 45 && inet_pton(AF_INET6, std::string(host).c_str(), &v6) == 1)
    {
        return true;
    }
    return false;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (LowerAsciiChar(a[i]) != LowerAsciiChar(b[i]))
        {
            return false;
        }
    }
    return true;
}

std::string LowerAscii(std::string_view text)
{
    std::string out(text);
    for (char & c : out)
    {
        c = LowerAsciiChar(c);
    }
    return out;
}

std::string TrimOws(std::string_view text)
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

bool IsValidHttpToken(std::string_view text) noexcept
{
    if (text.empty())
    {
        return false;
    }
    for (const char c : text)
    {
        const unsigned char u = static_cast<unsigned char>(c);
        const bool alphaNum = (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z');
        const bool special = c == '!' || c == '#' || c == '$' || c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' ||
                             c == '-' || c == '.' || c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
        if (!alphaNum && !special)
        {
            return false;
        }
    }
    return true;
}

bool HttpHeaderHasToken(const std::vector<std::pair<std::string, std::string>> & headers, std::string_view name,
                        std::string_view token)
{
    for (const auto & header : headers)
    {
        if (!EqualsIgnoreCase(header.first, name))
        {
            continue;
        }
        std::string_view value = header.second;
        std::size_t start = 0;
        while (start <= value.size())
        {
            const std::size_t comma = value.find(',', start);
            const std::string_view item = value.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
            const std::string trimmed = TrimOws(item);
            if (EqualsIgnoreCase(trimmed, token))
            {
                return true;
            }
            if (comma == std::string_view::npos)
            {
                break;
            }
            start = comma + 1;
        }
    }
    return false;
}

const std::string * FindHttpHeader(const std::vector<std::pair<std::string, std::string>> & headers, std::string_view name)
{
    for (const auto & header : headers)
    {
        if (EqualsIgnoreCase(header.first, name))
        {
            return &header.second;
        }
    }
    return nullptr;
}

bool ReadHttpResponseHead(SocketStream & stream, std::size_t maxHeaderBytes, const Deadline & deadline, HttpHead & head,
                          TransportError & error)
{
    std::size_t consumed = 0;
    auto tooLarge = [&error, maxHeaderBytes]() -> bool {
        SetError(error, TransportErrorKind::ResponseTooLarge, 0,
                 "HTTP response headers exceed the configured limit of " + std::to_string(maxHeaderBytes) + " bytes");
        return false;
    };

    for (;;)
    {
        std::string line;
        if (!stream.ReadLine(line, maxHeaderBytes, deadline, error))
        {
            return false;
        }
        consumed += line.size() + 2;
        if (consumed > maxHeaderBytes)
        {
            return tooLarge();
        }

        HttpHead current;
        if (line.size() < 12 || line.compare(0, 5, "HTTP/") != 0)
        {
            SetError(error, TransportErrorKind::ProtocolError, 0, "malformed HTTP status line");
            return false;
        }
        const std::size_t sp = line.find(' ');
        if (sp == std::string::npos)
        {
            SetError(error, TransportErrorKind::ProtocolError, 0, "malformed HTTP status line");
            return false;
        }
        current.version = line.substr(0, sp);
        if (current.version != "HTTP/1.1" && current.version != "HTTP/1.0")
        {
            SetError(error, TransportErrorKind::ProtocolError, 0, "unsupported HTTP version '" + current.version + "'");
            return false;
        }
        const std::size_t codeStart = sp + 1;
        if (line.size() < codeStart + 3 || !IsAsciiDigit(line[codeStart]) || !IsAsciiDigit(line[codeStart + 1]) ||
            !IsAsciiDigit(line[codeStart + 2]) || (line.size() > codeStart + 3 && line[codeStart + 3] != ' '))
        {
            SetError(error, TransportErrorKind::ProtocolError, 0, "malformed HTTP status line");
            return false;
        }
        current.status = (line[codeStart] - '0') * 100 + (line[codeStart + 1] - '0') * 10 + (line[codeStart + 2] - '0');
        if (current.status < 100)
        {
            SetError(error, TransportErrorKind::ProtocolError, 0, "HTTP status code is out of range");
            return false;
        }
        if (line.size() > codeStart + 4)
        {
            current.reason = line.substr(codeStart + 4);
        }

        for (;;)
        {
            std::string headerLine;
            if (!stream.ReadLine(headerLine, maxHeaderBytes, deadline, error))
            {
                return false;
            }
            consumed += headerLine.size() + 2;
            if (consumed > maxHeaderBytes)
            {
                return tooLarge();
            }
            if (headerLine.empty())
            {
                break;
            }
            const std::size_t colon = headerLine.find(':');
            if (colon == std::string::npos || colon == 0)
            {
                SetError(error, TransportErrorKind::ProtocolError, 0, "malformed HTTP header line");
                return false;
            }
            std::string name = headerLine.substr(0, colon);
            if (!IsValidHttpToken(name))
            {
                SetError(error, TransportErrorKind::ProtocolError, 0, "invalid HTTP header field name");
                return false;
            }
            current.headers.emplace_back(std::move(name), TrimOws(headerLine.substr(colon + 1)));
        }

        // Informational responses other than 101 are skipped (e.g. 100 Continue).
        if (current.status >= 100 && current.status < 200 && current.status != 101)
        {
            continue;
        }
        head = std::move(current);
        return true;
    }
}

SocketStream::SocketStream(int fd, SSL * ssl, std::mutex * sslMutex, const std::atomic<bool> * usable)
    : mFd(fd), mSsl(ssl), mSslMutex(sslMutex), mUsable(usable)
{
}

long SocketStream::ReadSome(void * buffer, std::size_t length, const Deadline & deadline, TransportError & error)
{
    if (length == 0)
    {
        return 0;
    }
    for (;;)
    {
        if (mUsable != nullptr && !mUsable->load())
        {
            SetError(error, TransportErrorKind::ConnectionClosed, 0, "connection is closed");
            return -1;
        }
        if (mSsl == nullptr)
        {
            const ssize_t n = ::recv(mFd, buffer, length, 0);
            if (n > 0)
            {
                return static_cast<long>(n);
            }
            if (n == 0)
            {
                return 0;
            }
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                if (!WaitFd(mFd, true, deadline, "read", error))
                {
                    return -1;
                }
                continue;
            }
            const int saved = errno;
            SetError(error, TransportErrorKind::ReadFailed, saved, "recv() failed: " + ErrnoMessage(saved));
            return -1;
        }

        bool wantRead = true;
        {
            std::unique_lock<std::mutex> lock;
            if (mSslMutex != nullptr)
            {
                lock = std::unique_lock<std::mutex>(*mSslMutex);
            }
            if (mUsable != nullptr && !mUsable->load())
            {
                SetError(error, TransportErrorKind::ConnectionClosed, 0, "connection is closed");
                return -1;
            }
            ERR_clear_error();
            const int maxChunk = static_cast<int>(std::min<std::size_t>(length, static_cast<std::size_t>(1) << 30));
            const int rc = SSL_read(mSsl, buffer, maxChunk);
            if (rc > 0)
            {
                return static_cast<long>(rc);
            }
            const int sslError = SSL_get_error(mSsl, rc);
            if (sslError == SSL_ERROR_ZERO_RETURN)
            {
                return 0;
            }
            if (sslError == SSL_ERROR_WANT_READ)
            {
                wantRead = true;
            }
            else if (sslError == SSL_ERROR_WANT_WRITE)
            {
                wantRead = false;
            }
            else if (sslError == SSL_ERROR_SYSCALL && errno != 0)
            {
                const int saved = errno;
                SetError(error, TransportErrorKind::ReadFailed, saved, "TLS read failed: " + ErrnoMessage(saved));
                return -1;
            }
            else if (sslError == SSL_ERROR_SYSCALL)
            {
                SetError(error, TransportErrorKind::ConnectionClosed, 0, "connection closed by peer without a TLS close_notify");
                return -1;
            }
            else
            {
                SetError(error, TransportErrorKind::TlsFailure, 0, "TLS read failed: " + DescribeSslFailure(mSsl));
                return -1;
            }
        }
        if (!WaitFd(mFd, wantRead, deadline, "read", error))
        {
            return -1;
        }
    }
}

bool SocketStream::WriteAll(const void * data, std::size_t length, const Deadline & deadline, TransportError & error)
{
    const char * bytes = static_cast<const char *>(data);
    std::size_t written = 0;

    while (written < length)
    {
        if (mUsable != nullptr && !mUsable->load())
        {
            SetError(error, TransportErrorKind::ConnectionClosed, 0, "connection is closed");
            return false;
        }
        if (mSsl == nullptr)
        {
            const ssize_t n = ::send(mFd, bytes + written, length - written, SendFlags());
            if (n > 0)
            {
                written += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                if (!WaitFd(mFd, false, deadline, "write", error))
                {
                    return false;
                }
                continue;
            }
            const int saved = (n < 0) ? errno : EPIPE;
            SetError(error, TransportErrorKind::WriteFailed, saved, "send() failed: " + ErrnoMessage(saved));
            return false;
        }

        bool wantRead = false;
        bool wrote = false;
        {
            std::unique_lock<std::mutex> lock;
            if (mSslMutex != nullptr)
            {
                lock = std::unique_lock<std::mutex>(*mSslMutex);
            }
            if (mUsable != nullptr && !mUsable->load())
            {
                SetError(error, TransportErrorKind::ConnectionClosed, 0, "connection is closed");
                return false;
            }
            ERR_clear_error();
            const int chunk = static_cast<int>(
                std::min<std::size_t>(length - written, static_cast<std::size_t>(1) << 30));
            const int rc = SSL_write(mSsl, bytes + written, chunk);
            if (rc > 0)
            {
                written += static_cast<std::size_t>(rc);
                wrote = true;
            }
            else
            {
                const int sslError = SSL_get_error(mSsl, rc);
                if (sslError == SSL_ERROR_WANT_READ)
                {
                    wantRead = true;
                }
                else if (sslError == SSL_ERROR_WANT_WRITE)
                {
                    wantRead = false;
                }
                else if (sslError == SSL_ERROR_SYSCALL && errno != 0)
                {
                    const int saved = errno;
                    SetError(error, TransportErrorKind::WriteFailed, saved, "TLS write failed: " + ErrnoMessage(saved));
                    return false;
                }
                else if (sslError == SSL_ERROR_SYSCALL)
                {
                    SetError(error, TransportErrorKind::ConnectionClosed, 0, "connection closed by peer during TLS write");
                    return false;
                }
                else
                {
                    SetError(error, TransportErrorKind::TlsFailure, 0, "TLS write failed: " + DescribeSslFailure(mSsl));
                    return false;
                }
            }
        }
        if (wrote)
        {
            continue;
        }
        if (!WaitFd(mFd, wantRead, deadline, "write", error))
        {
            return false;
        }
    }
    return true;
}

int SocketStream::Fill(const Deadline & deadline, TransportError & error)
{
    if (mPos == mBuffer.size())
    {
        mBuffer.clear();
        mPos = 0;
    }
    else if (mPos > 0)
    {
        mBuffer.erase(0, mPos);
        mPos = 0;
    }
    char chunk[kIoChunkBytes];
    const long n = ReadSome(chunk, sizeof(chunk), deadline, error);
    if (n < 0)
    {
        return -1;
    }
    if (n == 0)
    {
        return 0;
    }
    mBuffer.append(chunk, static_cast<std::size_t>(n));
    return 1;
}

bool SocketStream::ReadLine(std::string & line, std::size_t maxLineBytes, const Deadline & deadline, TransportError & error)
{
    for (;;)
    {
        const std::size_t newline = mBuffer.find('\n', mPos);
        if (newline != std::string::npos)
        {
            std::size_t end = newline;
            if (end > mPos && mBuffer[end - 1] == '\r')
            {
                --end;
            }
            const std::size_t size = end - mPos;
            if (size > maxLineBytes)
            {
                SetError(error, TransportErrorKind::ResponseTooLarge, 0, "HTTP line exceeds the configured limit");
                return false;
            }
            line.assign(mBuffer, mPos, size);
            mPos = newline + 1;
            if (mPos == mBuffer.size())
            {
                mBuffer.clear();
                mPos = 0;
            }
            return true;
        }
        if (mBuffer.size() - mPos > maxLineBytes)
        {
            SetError(error, TransportErrorKind::ResponseTooLarge, 0, "HTTP line exceeds the configured limit");
            return false;
        }
        const int rc = Fill(deadline, error);
        if (rc < 0)
        {
            return false;
        }
        if (rc == 0)
        {
            SetError(error, TransportErrorKind::ConnectionClosed, 0, "connection closed while reading a line");
            return false;
        }
    }
}

bool SocketStream::ReadExact(std::size_t count, std::string & out, const Deadline & deadline, TransportError & error)
{
    while (count > 0)
    {
        if (mPos < mBuffer.size())
        {
            const std::size_t take = std::min(count, mBuffer.size() - mPos);
            out.append(mBuffer, mPos, take);
            mPos += take;
            count -= take;
            if (mPos == mBuffer.size())
            {
                mBuffer.clear();
                mPos = 0;
            }
            continue;
        }
        const int rc = Fill(deadline, error);
        if (rc < 0)
        {
            return false;
        }
        if (rc == 0)
        {
            SetError(error, TransportErrorKind::ConnectionClosed, 0,
                     "connection closed before the expected bytes were received");
            return false;
        }
    }
    return true;
}

bool SocketStream::ReadUntilEof(std::string & out, std::size_t maxBytes, const Deadline & deadline, TransportError & error)
{
    for (;;)
    {
        const std::size_t available = mBuffer.size() - mPos;
        if (available > 0)
        {
            if (available > maxBytes || out.size() > maxBytes - available)
            {
                SetError(error, TransportErrorKind::ResponseTooLarge, 0,
                         "HTTP response body exceeds the configured limit of " + std::to_string(maxBytes) + " bytes");
                return false;
            }
            out.append(mBuffer, mPos, available);
            mBuffer.clear();
            mPos = 0;
        }
        const int rc = Fill(deadline, error);
        if (rc < 0)
        {
            return false;
        }
        if (rc == 0)
        {
            return true;
        }
    }
}

} // namespace dxh::duwi::internal
