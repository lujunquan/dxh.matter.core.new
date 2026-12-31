/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Internal building blocks shared by HttpClient.cpp and WebSocketClient.cpp:
 * deadline arithmetic, poll-based non-blocking socket I/O, the blocking TLS
 * handshake (certificate chain + hostname verification always on) and the
 * HTTP/1.x response-head reader.
 *
 * This header is NOT part of the public transport API.  Like the public
 * headers it deliberately avoids OpenSSL types.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duwi/TransportError.h"

typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;

namespace dxh::duwi::internal {

using Clock = std::chrono::steady_clock;

/// Absolute point in time after which an operation fails with Timeout.
/// A default-constructed Deadline never expires.
class Deadline
{
public:
    Deadline() = default;

    static Deadline After(std::chrono::milliseconds timeout);
    static Deadline Earlier(const Deadline & a, const Deadline & b) noexcept;

    bool Expired() const noexcept;

    /// Milliseconds until the deadline rounded up, 0 when expired, -1 when the
    /// deadline never expires.  Suitable as a poll() timeout.
    int RemainingMs() const noexcept;

private:
    Clock::time_point mAt = Clock::time_point::max();
};

/// Waits until |fd| is readable (|forRead|) or writable.  Returns true when
/// ready; on expiry sets Timeout, on poll() failure sets ReadFailed /
/// WriteFailed.  |action| appears in the timeout message ("connect", "read",
/// "write", "TLS handshake" ...).
bool WaitFd(int fd, bool forRead, const Deadline & deadline, const char * action, TransportError & error);

/// Resolves |host| (DNS name, IPv4 or IPv6 literal without brackets) and
/// opens a non-blocking TCP connection to port.  Returns the fd, or -1 with
/// error set (DnsFailure / ConnectFailed / Timeout).  A getaddrinfo() call
/// itself is not bounded by the deadline (POSIX has no portable timeout).
int ConnectTcp(const std::string & host, std::uint16_t port, const Deadline & deadline, TransportError & error);

/// Creates a client SSL_CTX with certificate-chain verification enabled and
/// the OpenSSL default trust store loaded.  caFile / caPath optionally add
/// extra trust anchors (a private CA); they never disable verification.
/// There is deliberately no API to skip certificate or hostname checks.
SSL_CTX * CreateClientSslContext(const std::string & caFile, const std::string & caPath, TransportError & error);

/// Performs a TLS client handshake on the already-connected, non-blocking
/// |fd|.  Sends SNI for DNS names (not for IP literals), then verifies the
/// certificate chain and that the certificate matches |host| (DNS name or IP
/// address).  Returns the SSL object on success (owned by the caller, freed
/// with SSL_free) or nullptr with error set (TlsFailure / Timeout).
SSL * TlsHandshake(SSL_CTX * ctx, int fd, const std::string & host, bool hostIsIpLiteral, const Deadline & deadline,
                   TransportError & error);

/// Human-readable text for the pending OpenSSL error queue (which is drained).
/// When |ssl| is non-null a non-OK verify result is included as well.
std::string DescribeSslFailure(SSL * ssl);

bool HostIsIpLiteral(std::string_view host);

/// Deadline-aware byte stream over a non-blocking socket, optionally TLS.
/// When |sslMutex| is non-null every SSL_* call is made while holding it; the
/// lock is released around poll() so a reader and a writer can share one SSL
/// object (OpenSSL does not allow two simultaneous SSL_* calls, but serialized
/// calls are fine).  When |usable| is non-null it is checked before I/O and a
/// false value aborts with ConnectionClosed.
class SocketStream
{
public:
    SocketStream(int fd, SSL * ssl, std::mutex * sslMutex = nullptr, const std::atomic<bool> * usable = nullptr);

    SocketStream(const SocketStream &) = delete;
    SocketStream & operator=(const SocketStream &) = delete;

    /// Read up to |length| bytes.  Returns > 0 bytes read, 0 on orderly EOF,
    /// -1 on error (error set: Timeout, ReadFailed, ConnectionClosed,
    /// TlsFailure).  Retries on EINTR / EAGAIN and SSL WANT_READ/WANT_WRITE.
    long ReadSome(void * buffer, std::size_t length, const Deadline & deadline, TransportError & error);

    /// Write exactly |length| bytes; false with error set on failure.
    bool WriteAll(const void * data, std::size_t length, const Deadline & deadline, TransportError & error);

    /// Buffered line read without the trailing '\n' (and an optional '\r'
    /// before it).  maxLineBytes bounds a single line.  Only one thread may
    /// use ReadLine/ReadExact/ReadUntilEof on a stream at a time.
    bool ReadLine(std::string & line, std::size_t maxLineBytes, const Deadline & deadline, TransportError & error);

    /// Appends exactly |count| bytes to |out|.
    bool ReadExact(std::size_t count, std::string & out, const Deadline & deadline, TransportError & error);

    /// Appends everything until orderly EOF, failing with ResponseTooLarge as
    /// soon as |out| would exceed |maxBytes|.
    bool ReadUntilEof(std::string & out, std::size_t maxBytes, const Deadline & deadline, TransportError & error);

    std::size_t BufferedBytes() const noexcept { return mBuffer.size() - mPos; }

private:
    /// 1 = bytes appended, 0 = EOF, -1 = error.
    int Fill(const Deadline & deadline, TransportError & error);

    int mFd;
    SSL * mSsl;
    std::mutex * mSslMutex;
    const std::atomic<bool> * mUsable;
    std::string mBuffer;
    std::size_t mPos = 0;
};

/// Parsed HTTP/1.x response status line + header list (field names keep their
/// original case; lookup helpers below compare ASCII case-insensitively).
struct HttpHead
{
    std::string version; ///< "HTTP/1.0" or "HTTP/1.1"
    int status = 0;
    std::string reason;
    std::vector<std::pair<std::string, std::string>> headers;
};

/// Reads one final HTTP response head, skipping informational 1xx responses
/// other than 101.  |maxHeaderBytes| bounds the total bytes read for this
/// response (status lines, headers, interim heads) - a larger response yields
/// ResponseTooLarge.  Malformed lines yield ProtocolError; premature EOF
/// yields ConnectionClosed.  Leftover bytes stay buffered in the stream.
bool ReadHttpResponseHead(SocketStream & stream, std::size_t maxHeaderBytes, const Deadline & deadline, HttpHead & head,
                          TransportError & error);

/// ASCII helpers also used by the HTTP clients.
bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept;
std::string LowerAscii(std::string_view text);
std::string TrimOws(std::string_view text);
bool IsValidHttpToken(std::string_view text) noexcept;

/// True when any header called |name| contains |token| in its comma-separated
/// value list (case-insensitive).
bool HttpHeaderHasToken(const std::vector<std::pair<std::string, std::string>> & headers, std::string_view name,
                        std::string_view token);

/// First value of the header with this name, or nullptr.
const std::string * FindHttpHeader(const std::vector<std::pair<std::string, std::string>> & headers, std::string_view name);

} // namespace dxh::duwi::internal