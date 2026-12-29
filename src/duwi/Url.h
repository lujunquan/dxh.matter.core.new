/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Small absolute-URL parser and the Go net/url-compatible escaping helpers the
 * DUWI cloud API contract needs.  No I/O, no OpenSSL, no connectedhomeip.
 *
 * Go baseline references (dxh.homekit.core):
 *   - apiservice/module.go apiRequest(): url := duwiApiURL + method, and for
 *     GET: q := req.URL.Query(); ... req.URL.RawQuery = q.Encode()
 *   - config/config.go / embed/config_*.yaml: apiUrl is an absolute base URL
 *     (production: https://homeapi.duwi.com.cn/smarthome/v1), rpsScheme/
 *     rpsHost are ws|wss and host[:port] (production: wss ws.duwi.com.cn:32012)
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dxh::duwi {

/// Absolute URL.  ParseUrl accepts exactly the four schemes used by the DUWI
/// host: http, https, ws, wss.  The struct is a plain value type.
struct Url
{
    std::string scheme;        ///< lower-case: "http", "https", "ws" or "wss"
    std::string host;          ///< DNS name, IPv4, or IPv6 literal without the brackets
    std::uint16_t port = 0;    ///< effective port: explicit port, else the scheme default
    bool hasExplicitPort = false;
    std::string path;          ///< always starts with '/'; "/" when the URL had no path
    std::string query;         ///< raw query without '?', never re-encoded
    bool hasQuery = false;     ///< true when the URL contained '?' (even an empty query)

    /// "host[:port]" for the HTTP Host header. IPv6 literals are bracketed in
    /// '[' ... ']'; the port is only included when it was explicit.
    std::string HostHeader() const;

    /// Request-target: path, plus "?" + query when a query was present.
    std::string RequestTarget() const;
};

/// Parses an absolute http/https/ws/wss URL.  Supported authority forms:
/// host, host:port, [IPv6], [IPv6]:port.  Userinfo (user:pass@host) and a
/// missing scheme are rejected.  A fragment is ignored.  Spaces, control
/// characters and invalid percent escapes are rejected.
///
/// On failure returns nullopt and writes a short reason to *error when it is
/// non-null.  The reason never contains the whole URL (it could carry data).
std::optional<Url> ParseUrl(std::string_view text, std::string * error = nullptr);

/// Go net/url.QueryEscape: unreserved characters (A-Z a-z 0-9 - _ . ~) stay
/// as-is, space becomes '+', every other byte becomes %XX (upper-case hex).
/// This is what url.Values.Encode() applies to keys and values.
std::string QueryEscape(std::string_view value);

/// Go net/url.PathEscape (encoding mode encodePathSegment): like QueryEscape
/// but space becomes %20 and the reserved set '$', '&', '+', ':', '=', '@'
/// stays unescaped; '/', ';', ',', '?' and all other bytes are escaped.
std::string PathEscape(std::string_view value);

/// Equivalent to Go url.Values.Encode() for the map[string]string the cloud
/// API hands to req.URL.Query().Add(...): sort keys by byte value (stable for
/// duplicate keys), QueryEscape both key and value, join with '&'.
/// An empty input produces an empty string.
std::string EncodeQuery(std::vector<std::pair<std::string, std::string>> params);

} // namespace dxh::duwi