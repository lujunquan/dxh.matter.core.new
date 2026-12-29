/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * DUWI cloud HTTP API (C++17 port of the Go baseline
 * dxh.homekit.core/src/internal/smarthome/apiservice/{module,account,device,
 * device_group,base}.go).  Everything is injectable and SDK-independent:
 * no connectedhomeip header, no baked-in URL or credential, no global state.
 *
 * Wire contract
 * -------------
 *   POST /account/hostlogin                 body: hostSequence, randomCode, authCode
 *   PUT  /account/token                     body: refreshToken
 *   GET  /homeAssistant/deviceInfos          query: terminalSequence, routeNum, houseNo
 *   GET  /homeAssistant/deviceGroupInfos     query: terminalSequence, routeNum, houseNo
 *   GET  /device/getRemoteLearnItem          query: deviceNo
 *   POST /device/batchCommandOperate          body: houseNo, deviceNo, commands
 *   POST /deviceGroup/batchCommandOperate     body: houseNo, deviceGroupNo, commands
 *
 *   URL = baseUrl + path (baseUrl has any trailing '/' removed).  GET query
 *   params are URL-encoded with Go url.Values.Encode order/semantics
 *   (EncodeQuery in Url.h); the signature covers the RAW, unencoded values.
 *   Every request carries appkey, time (unix milliseconds as decimal),
 *   appVersion, clientVersion, clientModel and sign; authenticated requests
 *   carry accessToken.  POST/PUT/DELETE send the exact UTF-8 JSON bytes and
 *   Content-Type: application/json; charset=UTF-8.  Signature: see
 *   Signatures.h / ApiRequestSign.  Timeout/TLS/HTTP handling is HttpClient's
 *   (TLS verification is never disabled).
 *
 * Auth lifecycle (token state is memory-only, there is no persistence)
 * --------------------------------------------------------------------
 *   - HostLogin() POSTs /account/hostlogin and stores the returned
 *     accessToken / refreshToken + expiry strings and houseNo.  The random
 *     code and current time are injectable through CloudApiOptions.
 *   - Before an authenticated call: a missing/expired access token is
 *     refreshed with PUT /account/token {"refreshToken":...}; the refresh
 *     token's own expiry is checked first.
 *   - On cloud code 10005 (access token expired) the call refreshes and is
 *     retried; on 10006 (refresh token expired) HostLogin() is called and the
 *     call is retried.  10006 from /account/token likewise falls back to
 *     HostLogin().  A request gets at most kCloudMaxAuthAttempts attempts
 *     (the Go baseline's reNum = 3).  If recovery fails the last error is
 *     returned.
 *   - A business error (any code other than 10000/10005/10006) is returned
 *     verbatim as CloudError{kind=kApi, code, message, httpStatus}.
 *   - Expiry strings use the Go layout "2006-01-02 15:04:05" and are compared
 *     in the process' local time zone (Go: time.ParseInLocation(..., time.Local)).
 *
 * The caller is responsible for calling HostLogin() (e.g. at startup) before
 * other calls; without a successful login those calls fail with kNotReady
 * (no houseNo) or kAuth (no token) and do not touch the network.
 *
 * All public methods are thread-safe by serializing on one internal mutex.
 * HTTP I/O happens under that lock, so concurrent calls queue behind the
 * current one (there is at most one cloud request in flight per CloudApi).
 */

#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duwi/HttpClient.h"
#include "duwi/JsonValue.h"
#include "duwi/Signatures.h"

namespace dxh::duwi {

/// Response `code` values from apiservice/base.go (plus HostLogin's codes).
inline constexpr std::string_view kCloudCodeSuccess             = "10000";
inline constexpr std::string_view kCloudCodeAccessTokenExpired  = "10005";
inline constexpr std::string_view kCloudCodeRefreshTokenExpired = "10006";
inline constexpr std::string_view kCloudCodeDeviceNotExists     = "16001";
inline constexpr std::string_view kCloudCodeHouseNotAuthorized  = "13001";
inline constexpr std::string_view kCloudCodeSceneNotExists      = "20001";
inline constexpr std::string_view kCloudCodeInvalidAuthCode     = "11009";
inline constexpr std::string_view kCloudCodeNotBoundToAccount   = "14000";
inline constexpr std::string_view kCloudCodeNotRegistered       = "14001";
inline constexpr std::string_view kCloudCodeProductNotSupported = "15002";

/// Total sends per authenticated API call (including retries after token
/// expiry recovery).  Matches the Go baseline's initial reNum = 3.
inline constexpr int kCloudMaxAuthAttempts = 3;

enum class CloudErrorKind : std::uint8_t
{
    kNone = 0,
    kTransport,       ///< no usable HTTP response (connect/TLS/timeout/...)
    kProtocol,        ///< HTTP response did not carry the expected JSON envelope / shape
    kApi,             ///< cloud business code other than 10000
    kAuth,            ///< local token state unusable; refresh could not be performed
    kNotReady,        ///< HostLogin() has not succeeded yet (houseNo is empty)
    kInvalidArgument, ///< caller/configuration argument is missing or malformed
};

/// Short stable name ("none", "transport", "protocol", "api", "auth",
/// "not-ready", "invalid-argument").
const char * CloudErrorKindName(CloudErrorKind kind) noexcept;

struct CloudError
{
    CloudErrorKind kind = CloudErrorKind::kNone;
    std::string code;    ///< cloud `code` string when the failure came from the API
    std::string message; ///< cloud `message` or a local description (never credentials)
    int httpStatus = 0;  ///< HTTP status when a response was received, else 0

    bool ok() const noexcept { return kind == CloudErrorKind::kNone; }
    explicit operator bool() const noexcept { return !ok(); }
    std::string ToString() const;
};

template <typename T>
struct CloudResult
{
    T value{};
    CloudError error;

    bool ok() const noexcept { return error.ok(); }
    explicit operator bool() const noexcept { return ok(); }
};

/// Result of HostLogin(): the Go baseline's integer return code mapped to an
/// enum (kCallFailed == -1, kSuccess == 0, ...).
enum class HostLoginOutcome : int
{
    kCallFailed          = -1,
    kSuccess             = 0,
    kInvalidAuthCode     = 1, ///< cloud code 11009
    kNotBoundToAccount   = 2, ///< cloud code 14000 (controller not added to the account)
    kNotRegistered       = 3, ///< cloud code 14001 (controller not registered)
    kProductNotSupported = 4, ///< cloud code 15002
};

struct HostLoginResult
{
    HostLoginOutcome outcome = HostLoginOutcome::kCallFailed;
    std::string houseNo;
    std::string lanSecretKey;
    CloudError error;

    bool ok() const noexcept { return outcome == HostLoginOutcome::kSuccess; }
    explicit operator bool() const noexcept { return ok(); }
};

/// 遥控器已学习按键信息 (apiservice/base.go RemoteInfo).
struct RemoteInfo
{
    std::string remoteBindItemNo;
    std::string remoteBindNo;
    int keyNum = 0;
    std::string keyName;
    std::string commandValue;
    std::string bindType;
};

/// Device record from GET /homeAssistant/deviceInfos (apiservice/base.go Device).
/// `value` is the raw JSON object, not a fixed field set: query it through
/// JsonValue::Find()/operator[] so new device families need no parser change.
/// Missing or null scalar fields become the Go zero value (empty string / 0 /
/// false) and an absent `value` becomes the empty object; a present field with
/// the wrong JSON type is a kProtocol error, never a silent default.
struct Device
{
    std::string deviceNo;
    std::string deviceName;
    std::string terminalSequence;
    std::string hostSequence;
    int routeNum = 0;
    std::string houseNo;
    std::string roomNo;
    int isUse     = 0;
    bool isOnline = false;
    std::string deviceTypeNo;
    std::string deviceSubTypeNo;
    JsonValue value = JsonValue::MakeObject();
    std::vector<RemoteInfo> remoteInfos;
};

/// Device record from GET /homeAssistant/deviceGroupInfos (base.go DeviceGroup).
struct DeviceGroup
{
    std::string deviceGroupNo;
    std::string deviceGroupName;
    std::string houseNo;
    std::string roomNo;
    std::vector<std::string> syncHostSequences; ///< non-string array items are skipped, like Go
    std::string deviceGroupType;
    JsonValue value = JsonValue::MakeObject();
};

/// Read-only snapshot of the in-memory token state (Go: GetTokenAndHouseNoInfo()
/// plus the rest of DUWIAccountInfo).
struct CloudSessionInfo
{
    std::string accessToken;
    std::string accessTokenExpireTime;
    std::string refreshToken;
    std::string refreshTokenExpireTime;
    std::string houseNo;
    std::string lanSecretKey;
};

/// Injection seam for HTTP: receives the fully-built request (URL, signed
/// headers, body) and returns the HttpClient result.  Empty means "use a real
/// HttpClient built from CloudApiOptions::http".
using CloudTransport = std::function<HttpResult(const HttpRequest &)>;

/// Millisecond clock used for the `time` header, signatures and token expiry
/// checks.  Empty means std::chrono::system_clock in UTC milliseconds.
using CloudClock = std::function<std::int64_t()>;

/// Generates the HostLogin randomCode.  Empty means an 8-character
/// [A-Za-z0-9] string (Go baseline: random.RandomString(8)).
using CloudRandomCode = std::function<std::string()>;

struct CloudApiOptions
{
    /// e.g. "http://127.0.0.1:12345/smarthome/v1" (a trailing '/' is ignored).
    /// Production URLs are supplied by the embedding application, never here.
    std::string baseUrl;
    std::string appKey;
    std::string appSecret;
    std::string appVersion;
    std::string clientVersion;
    std::string clientModel;
    std::string hostSequence;
    std::string hostSecretKey;

    /// Full URL of the cloud health check (Go duwiApiConfig.healthCheckUrl).
    /// Used by HealthCheck() / the HostRuntime network monitor; empty means
    /// HealthCheck() fails with kInvalidArgument.
    std::string healthCheckUrl;

    /// Timeouts/limits for the default HttpClient.  TLS verification is
    /// always on; caFile/caPath only add trust anchors.
    HttpOptions http;

    CloudTransport transport;   ///< optional test/mock seam (all HTTP goes through it)
    CloudClock nowMillis;       ///< optional deterministic clock
    CloudRandomCode randomCode; ///< optional deterministic random code generator
};

/// Result of CloudApi::HealthCheck().
struct CloudHealthResult
{
    bool ok = false;
    CloudError error;

    explicit operator bool() const noexcept { return ok; }
};

class CloudApi
{
public:
    explicit CloudApi(CloudApiOptions options);
    CloudApi(const CloudApi &)             = delete;
    CloudApi & operator=(const CloudApi &) = delete;
    ~CloudApi()                            = default;

    /// POST /account/hostlogin.  Builds hostSequence + randomCode + UPPER(MD5)
    /// authCode and updates the in-memory token state on success.  The request
    /// does not carry accessToken.
    HostLoginResult HostLogin();

    /// GET /homeAssistant/deviceInfos.  Devices with deviceTypeNo "9-002"
    /// additionally fetch /device/getRemoteLearnItem; a failure of that
    /// secondary call fails the whole result (it is never reported as an
    /// empty list).  A missing or wrongly-typed `devices` collection is a
    /// kProtocol error, not an empty list; an explicit null means empty.
    CloudResult<std::vector<Device>> GetDevices(std::string_view routeNum);

    /// GET /homeAssistant/deviceGroupInfos.  `deviceGroups` must be an array
    /// (or explicit null, which means an empty list).
    CloudResult<std::vector<DeviceGroup>> GetDeviceGroups(std::string_view routeNum);

    /// GET /device/getRemoteLearnItem for one device.
    CloudResult<std::vector<RemoteInfo>> GetRemoteLearnInfo(std::string_view deviceNo);

    /// POST /device/batchCommandOperate.  `commands` elements must be JSON
    /// objects and are embedded value-for-value (strings, numbers, nested
    /// objects/arrays).  On cloud code 10000 the result is value=true.
    CloudResult<bool> DeviceBatchCommandOperate(std::string_view deviceNo, const std::vector<JsonValue> & commands);

    /// POST /deviceGroup/batchCommandOperate (body field deviceGroupNo).
    CloudResult<bool> DeviceGroupBatchCommandOperate(std::string_view deviceGroupNo, const std::vector<JsonValue> & commands);

    /// GET healthCheckUrl with the "appkey" header and no signature/auth
    /// (Go hostSystem.checkDuwiCloudService): ok when the JSON reply has
    /// code == "10000".  Thread-safe like every other method.
    CloudHealthResult HealthCheck();

    CloudSessionInfo SessionInfo() const;
    std::string AccessToken() const;
    std::string HouseNo() const;

    /// Immutable construction options (including the injected seams).
    const CloudApiOptions & Options() const noexcept { return mOptions; }

private:
    struct TokenState
    {
        std::string accessToken;
        std::string accessTokenExpireTime;
        std::string refreshToken;
        std::string refreshTokenExpireTime;
        std::string houseNo;
        std::string lanSecretKey;
    };

    struct CloudReply
    {
        std::string code;
        std::string message;
        JsonValue data;
        int httpStatus = 0;
    };

    HostLoginResult HostLoginLocked();
    bool EnsureTokenLocked(CloudError & error);
    bool RefreshAccessTokenLocked(CloudError & error);
    CloudResult<CloudReply> CallLocked(std::string_view method, std::string_view path, const std::function<ApiSignParams()> & query,
                                       std::string_view body);
    CloudResult<CloudReply> SendRequestLocked(std::string_view method, std::string_view path, const ApiSignParams & query,
                                              std::string_view body);
    bool ParseReply(const HttpResponse & response, CloudReply & reply, CloudError & error) const;
    CloudResult<std::vector<RemoteInfo>> GetRemoteLearnInfoLocked(std::string_view deviceNo);

    CloudApiOptions mOptions;
    HttpClient mHttpClient;
    mutable std::mutex mMutex;
    TokenState mToken;
};

} // namespace dxh::duwi
