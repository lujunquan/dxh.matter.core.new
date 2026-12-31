/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Blocking HTTP/1.1 client for the DUWI cloud API, ported in spirit from the
 * Go baseline (dxh.homekit.core src/internal/smarthome/apiservice/module.go):
 *
 *   - apiRequest(): url = apiUrl + method; GET query via url.Values.Encode();
 *     POST/PUT/DELETE send a JSON body with Content-Type
 *     "application/json; charset=UTF-8"; headers appkey, time, appVersion,
 *     clientVersion, clientModel, sign, accessToken are caller-supplied.
 *   - production apiUrl is e.g. https://homeapi.duwi.com.cn/smarthome/v1 and
 *     the Go client uses http.Client{Timeout: 5 * time.Second} per call and a
 *     TLS config with InsecureSkipVerify: true (NOT reproduced here).
 *
 * This v2 client:
 *   - verifies the TLS certificate chain and that the certificate matches the
 *     URL host (DNS name via SNI, or IP address); there is no option to turn
 *     verification off;
 *   - returns any HTTP status (including 4xx/5xx) as a normal response: the
 *     business layer decides what a status or JSON error means;
 *   - is a value type without mutable shared state, so one HttpClient can be
 *     called from several worker threads;
 *   - opens one TCP connection per Send(), sends "Connection: close" and
 *     never reuses the socket after the response is complete.  There is no
 *     connection-pool state to race on.  Callers may call Send() again and
 *     again on the same object.
 *
 * Deliberate differences from the Go baseline's wire bytes:
 *   - Go's apiRequest sets req.Body after http.NewRequest, so Go emits
 *     "Transfer-Encoding: chunked" for POST/PUT/DELETE bodies.  This client
 *     always frames the body with Content-Length (valid HTTP/1.1; no request
 *     chunked encoding is supported).
 *   - No implicit User-Agent / Accept-Encoding: gzip is added and responses
 *     are not transparently decompressed.  Callers that need such a header
 *     add it to HttpRequest::headers.
 *   - Redirects are not followed; a 3xx response is returned to the caller.
 *   - Only HTTP/1.0 and HTTP/1.1 responses are accepted; HTTP/2 is not
 *     negotiated (the TLS handshake offers ALPN "http/1.1" only).
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duwi/TransportError.h"

namespace dxh::duwi {

struct HttpHeader
{
    std::string name;
    std::string value;
};

using HttpHeaders = std::vector<HttpHeader>;

struct HttpRequest
{
    std::string method = "GET"; ///< any RFC 7230 token; GET/POST/PUT/DELETE are the expected ones
    std::string url;            ///< absolute http:// or https:// URL
    HttpHeaders headers;        ///< sent in order; Host may be overridden, framing headers are rejected
    std::string body;           ///< raw bytes; framed with Content-Length
};

struct HttpResponse
{
    int statusCode = 0;          ///< e.g. 200, 404, 500
    std::string reasonPhrase;    ///< may be empty
    std::string httpVersion;     ///< "HTTP/1.0" or "HTTP/1.1"
    HttpHeaders headers;         ///< all received header lines in order (original names/case)
    std::string body;            ///< de-chunked payload bytes; empty for HEAD / 204 / 304

    /// First header with this name, ASCII case-insensitive; nullopt if absent.
    std::optional<std::string> Header(std::string_view name) const;

    /// True when at least one header with this name exists (case-insensitive).
    bool HasHeader(std::string_view name) const;
};

/// Timeouts and limits.  Every timeout must be > 0 and both limits > 0; an
/// invalid combination makes Send() fail with InvalidArgument.
struct HttpOptions
{
    /// TCP connect + TLS handshake budget.
    std::chrono::milliseconds connectTimeout{ 5000 };
    /// Budget for writing the whole request (request line, headers, body).
    std::chrono::milliseconds writeTimeout{ 5000 };
    /// Budget for reading the response head, then (again) for the response body.
    std::chrono::milliseconds readTimeout{ 5000 };
    /// Absolute cap for one Send(): connect, write, response head and body.
    /// Defaults to the Go baseline's 5 second http.Client.Timeout.
    std::chrono::milliseconds totalTimeout{ 5000 };

    std::size_t maxResponseHeaderBytes{ 64 * 1024 };
    std::size_t maxResponseBodyBytes{ 8 * 1024 * 1024 };

    /// Optional extra trust anchors (PEM bundle / directory) ADDED to the
    /// OpenSSL default store.  Useful for a private CA in tests.  They never
    /// disable chain or hostname verification.
    std::string caFile;
    std::string caPath;
};

struct HttpResult
{
    HttpResponse response; ///< meaningful only when error.ok()
    TransportError error;

    bool ok() const noexcept { return error.ok(); }
    explicit operator bool() const noexcept { return ok(); }
};

class HttpClient
{
public:
    HttpClient() = default;
    explicit HttpClient(HttpOptions options) : mOptions(std::move(options)) {}

    /// Performs one complete HTTP request/response exchange.  Never throws for
    /// network failures: inspect HttpResult::error.  An HTTP error status is
    /// a successful transport exchange (result.ok() is true, response.statusCode
    /// carries the status).
    HttpResult Send(const HttpRequest & request) const;

    HttpResult Get(std::string_view url, const HttpHeaders & headers = {}) const;
    HttpResult Post(std::string_view url, const HttpHeaders & headers, std::string_view body) const;
    HttpResult Put(std::string_view url, const HttpHeaders & headers, std::string_view body) const;
    HttpResult Delete(std::string_view url, const HttpHeaders & headers, std::string_view body = {}) const;

    const HttpOptions & Options() const noexcept { return mOptions; }

private:
    HttpOptions mOptions;
};

} // namespace dxh::duwi