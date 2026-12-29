/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Pure protocol signature helpers, ported from the Go baseline:
 *   - HostLogin authCode            (apiservice/account.go)
 *   - cloud HTTP common sign        (apiservice/module.go computationalSign)
 *   - RPS LINK sign + wire messages (rpsservice/module.go)
 *
 * None of these functions performs I/O, and none embeds a credential: the
 * caller passes app/host secrets (tests use fake values only).
 */

#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace dxh::duwi {

/// HostLogin authCode: upper-case hex MD5(hostSequence + randomCode +
/// hostSecretKey). The Go baseline builds exactly this string and then wraps
/// it in strings.ToUpper.
std::string HostLoginAuthCode(std::string_view hostSequence, std::string_view randomCode, std::string_view hostSecretKey);

/// Query parameters for ApiRequestSign. std::map orders keys by byte value,
/// the same order as Go's sort.Strings.
using ApiSignParams = std::map<std::string, std::string>;

/// Cloud HTTP API request signature (lower-case 32-char MD5 hex), exactly as
/// Go's DUWICloudApi.computationalSign:
///
///   GET with params: MD5(sorted "k=v&k=v..." + appSecret + timestamp)
///   GET without params: MD5(appSecret + timestamp)
///   POST/PUT/DELETE with body: MD5(body + appSecret + timestamp)
///   POST/PUT/DELETE with empty body: MD5("{}" + appSecret + timestamp)
///
/// GET values are used verbatim in the sign input (no URL encoding), exactly
/// like the Go code, even though the wire query string is URL-encoded.
/// Returns nullopt for any requestType other than the upper-case literals
/// GET, POST, PUT, DELETE (Go returns an error for those).
std::optional<std::string> ApiRequestSign(std::string_view requestType, std::string_view timestamp, const ApiSignParams & params,
                                          std::string_view body, std::string_view appSecret);

/// RPS LINK sign: lower-case MD5(clientId + rpsSecretKey + timeMs).
/// The time is a decimal Unix-millisecond timestamp supplied by the caller.
std::string RpsLinkSign(std::string_view clientId, std::string_view rpsSecretKey, std::string_view timeMs);

/// RPS "LINK {...}" text frame. JSON field order matches the Go struct:
/// clientID, appKey, time, sign. The sign is derived with RpsLinkSign.
std::string RpsLinkMessage(std::string_view clientId, std::string_view appKey, std::string_view timeMs,
                           std::string_view rpsSecretKey);

/// RPS "BIND {...}" text frame. The Go baseline has no signature on BIND;
/// the access token and house number are the only fields.
std::string RpsBindMessage(std::string_view accessToken, std::string_view houseNo);

inline constexpr std::string_view kRpsCloseMessage     = "CLOSE";
inline constexpr std::string_view kRpsKeepAliveMessage = "KEEPALIVE";

} // namespace dxh::duwi
