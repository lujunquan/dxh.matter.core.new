/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/CloudApi.h"

#include "platform/Log.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duwi/Url.h"

namespace dxh::duwi {
namespace {

constexpr std::string_view kHostLoginPath        = "/account/hostlogin";
constexpr std::string_view kAccountLoginPath     = "/account/login";
constexpr std::string_view kTokenPath            = "/account/token";
constexpr std::string_view kDeviceInfosPath      = "/homeAssistant/deviceInfos";
constexpr std::string_view kDeviceGroupInfosPath = "/homeAssistant/deviceGroupInfos";
constexpr std::string_view kRemoteLearnItemPath  = "/device/getRemoteLearnItem";
constexpr std::string_view kDeviceBatchPath      = "/device/batchCommandOperate";
constexpr std::string_view kDeviceGroupBatchPath = "/deviceGroup/batchCommandOperate";

std::int64_t SystemNowMillis()
{
    const auto elapsed = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
}

std::int64_t NowMillis(const CloudApiOptions & options)
{
    return options.nowMillis ? options.nowMillis() : SystemNowMillis();
}

/// 8 characters from [A-Za-z0-9], the same alphabet as Go's random.RandomString(8).
std::string DefaultRandomCode()
{
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    thread_local std::mt19937_64 generator([] {
        std::random_device device;
        const auto seed = (static_cast<std::uint64_t>(device()) << 32) ^ static_cast<std::uint64_t>(device()) ^
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        return seed;
    }());
    std::uniform_int_distribution<std::size_t> distribution(0, sizeof(kAlphabet) - 2);
    std::string code(8, '\0');
    for (char & c : code)
    {
        c = kAlphabet[distribution(generator)];
    }
    return code;
}

bool IsLeapYear(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

/// Parses the Go baseline's token expiry layout "2006-01-02 15:04:05" in the
/// local time zone (Go: time.ParseInLocation(..., time.Local)).  Returns unix
/// milliseconds, or nullopt for anything that is not a valid date time.
std::optional<std::int64_t> ParseCloudTimeMillis(std::string_view text)
{
    if (text.size() != 19 || text[4] != '-' || text[7] != '-' || text[10] != ' ' || text[13] != ':' || text[16] != ':')
    {
        return std::nullopt;
    }

    auto read = [&text](std::size_t pos, std::size_t count, int & value) -> bool {
        int v = 0;
        for (std::size_t i = 0; i < count; ++i)
        {
            const char c = text[pos + i];
            if (c < '0' || c > '9')
            {
                return false;
            }
            v = v * 10 + (c - '0');
        }
        value = v;
        return true;
    };

    int year   = 0;
    int month  = 0;
    int day    = 0;
    int hour   = 0;
    int minute = 0;
    int second = 0;
    if (!read(0, 4, year) || !read(5, 2, month) || !read(8, 2, day) || !read(11, 2, hour) || !read(14, 2, minute) ||
        !read(17, 2, second))
    {
        return std::nullopt;
    }
    if (year < 1900 || year > 9999 || month < 1 || month > 12 || hour > 23 || minute > 59 || second > 59)
    {
        return std::nullopt;
    }

    static constexpr int kDaysPerMonth[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    const int daysInMonth                = (month == 2 && IsLeapYear(year)) ? 29 : kDaysPerMonth[month - 1];
    if (day < 1 || day > daysInMonth)
    {
        return std::nullopt;
    }

    std::tm local{};
    local.tm_year             = year - 1900;
    local.tm_mon              = month - 1;
    local.tm_mday             = day;
    local.tm_hour             = hour;
    local.tm_min              = minute;
    local.tm_sec              = second;
    local.tm_isdst            = -1;
    const std::time_t seconds = std::mktime(&local);
    if (seconds == static_cast<std::time_t>(-1))
    {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(seconds) * 1000;
}

bool CloudTimeStillValid(std::string_view expiryText, std::int64_t nowMs)
{
    const std::optional<std::int64_t> expiry = ParseCloudTimeMillis(expiryText);
    return expiry.has_value() && nowMs <= *expiry;
}

CloudError MakeProtocolError(std::string message, int httpStatus = 0)
{
    CloudError error;
    error.kind       = CloudErrorKind::kProtocol;
    error.message    = std::move(message);
    error.httpStatus = httpStatus;
    return error;
}

CloudError MakeApiError(std::string code, std::string message, int httpStatus)
{
    CloudError error;
    error.kind       = CloudErrorKind::kApi;
    error.code       = std::move(code);
    error.message    = std::move(message);
    error.httpStatus = httpStatus;
    return error;
}

CloudError MakeNotReadyError()
{
    CloudError error;
    error.kind    = CloudErrorKind::kNotReady;
    error.message = "the parameter [HouseNo] has a null value";
    return error;
}

CloudError MakeInvalidArgumentError(std::string message)
{
    CloudError error;
    error.kind    = CloudErrorKind::kInvalidArgument;
    error.message = std::move(message);
    return error;
}

// ---------------------------------------------------------------------------
// lenient field readers: a missing or null field yields the zero value (the
// Go baseline's json.Unmarshal semantics); a present field of the wrong JSON
// type is an error.  No parser switch per device family.
// ---------------------------------------------------------------------------

bool ReadStringField(const JsonValue & object, std::string_view key, std::string & out, std::string & problem)
{
    const JsonValue * field = object.Find(key);
    if (field == nullptr || field->IsNull())
    {
        out.clear();
        return true;
    }
    if (!field->IsString())
    {
        problem = "field '";
        problem += key;
        problem += "' is not a string";
        return false;
    }
    out = field->AsString();
    return true;
}

bool ReadIntField(const JsonValue & object, std::string_view key, int & out, std::string & problem)
{
    const JsonValue * field = object.Find(key);
    if (field == nullptr || field->IsNull())
    {
        out = 0;
        return true;
    }
    if (!field->IsNumber())
    {
        problem = "field '";
        problem += key;
        problem += "' is not a number";
        return false;
    }
    const std::optional<std::int64_t> value = field->TryInt64();
    if (!value.has_value() || *value < std::numeric_limits<int>::min() || *value > std::numeric_limits<int>::max())
    {
        problem = "field '";
        problem += key;
        problem += "' is not a valid integer";
        return false;
    }
    out = static_cast<int>(*value);
    return true;
}

bool ReadBoolField(const JsonValue & object, std::string_view key, bool & out, std::string & problem)
{
    const JsonValue * field = object.Find(key);
    if (field == nullptr || field->IsNull())
    {
        out = false;
        return true;
    }
    if (!field->IsBool())
    {
        problem = "field '";
        problem += key;
        problem += "' is not a boolean";
        return false;
    }
    out = field->AsBool();
    return true;
}

bool ReadObjectField(const JsonValue & object, std::string_view key, JsonValue & out, std::string & problem)
{
    const JsonValue * field = object.Find(key);
    if (field == nullptr || field->IsNull())
    {
        out = JsonValue::MakeObject();
        return true;
    }
    if (!field->IsObject())
    {
        problem = "field '";
        problem += key;
        problem += "' is not an object";
        return false;
    }
    out = *field;
    return true;
}

bool ParseDevice(const JsonValue & entry, Device & device, std::string & problem)
{
    if (!entry.IsObject())
    {
        problem = "device entry is not an object";
        return false;
    }
    return ReadStringField(entry, "deviceNo", device.deviceNo, problem) &&
        ReadStringField(entry, "deviceName", device.deviceName, problem) &&
        ReadStringField(entry, "terminalSequence", device.terminalSequence, problem) &&
        ReadStringField(entry, "hostSequence", device.hostSequence, problem) &&
        ReadIntField(entry, "routeNum", device.routeNum, problem) && ReadStringField(entry, "houseNo", device.houseNo, problem) &&
        ReadStringField(entry, "roomNo", device.roomNo, problem) && ReadIntField(entry, "isUse", device.isUse, problem) &&
        ReadBoolField(entry, "isOnline", device.isOnline, problem) &&
        ReadStringField(entry, "deviceTypeNo", device.deviceTypeNo, problem) &&
        ReadStringField(entry, "deviceSubTypeNo", device.deviceSubTypeNo, problem) &&
        ReadObjectField(entry, "value", device.value, problem);
}

bool ParseRemoteInfo(const JsonValue & entry, RemoteInfo & info, std::string & problem)
{
    if (!entry.IsObject())
    {
        problem = "remoteBindingItems entry is not an object";
        return false;
    }
    return ReadStringField(entry, "remoteBindItemNo", info.remoteBindItemNo, problem) &&
        ReadStringField(entry, "remoteBindNo", info.remoteBindNo, problem) && ReadIntField(entry, "keyNum", info.keyNum, problem) &&
        ReadStringField(entry, "keyName", info.keyName, problem) &&
        ReadStringField(entry, "commandValue", info.commandValue, problem) &&
        ReadStringField(entry, "bindType", info.bindType, problem);
}

bool ParseDeviceGroup(const JsonValue & entry, DeviceGroup & group, std::string & problem)
{
    if (!entry.IsObject())
    {
        problem = "deviceGroups entry is not an object";
        return false;
    }
    if (!ReadStringField(entry, "deviceGroupNo", group.deviceGroupNo, problem) ||
        !ReadStringField(entry, "deviceGroupName", group.deviceGroupName, problem) ||
        !ReadStringField(entry, "houseNo", group.houseNo, problem) || !ReadStringField(entry, "roomNo", group.roomNo, problem) ||
        !ReadStringField(entry, "deviceGroupType", group.deviceGroupType, problem))
    {
        return false;
    }

    group.syncHostSequences.clear();
    const JsonValue * sequences = entry.Find("syncHostSequences");
    if (sequences != nullptr && !sequences->IsNull())
    {
        if (!sequences->IsArray())
        {
            problem = "field 'syncHostSequences' is not an array";
            return false;
        }
        // Go's convertSyncHostSequences keeps string items and ignores others.
        for (const JsonValue & item : sequences->Items())
        {
            if (item.IsString())
            {
                group.syncHostSequences.push_back(item.AsString());
            }
        }
    }
    return ReadObjectField(entry, "value", group.value, problem);
}

std::string BuildBatchCommandBody(std::string_view houseNo, std::string_view targetField, std::string_view targetNo,
                                  const std::vector<JsonValue> & commands)
{
    JsonValue::Object members;
    members.emplace_back("houseNo", JsonValue(houseNo));
    members.emplace_back(std::string(targetField), JsonValue(targetNo));
    JsonValue commandArray = JsonValue::MakeArray();
    for (const JsonValue & command : commands)
    {
        commandArray.Push(command);
    }
    members.emplace_back("commands", std::move(commandArray));
    return JsonValue(std::move(members)).Serialize();
}

CloudResult<bool> InvalidCommandsResult(const std::vector<JsonValue> & commands)
{
    CloudResult<bool> result;
    for (std::size_t i = 0; i < commands.size(); ++i)
    {
        if (!commands[i].IsObject())
        {
            result.error = MakeInvalidArgumentError("commands[" + std::to_string(i) + "] is not a JSON object");
            return result;
        }
    }
    return result;
}

HostLoginOutcome HostLoginOutcomeForCode(std::string_view code)
{
    if (code == kCloudCodeInvalidAuthCode)
    {
        return HostLoginOutcome::kInvalidAuthCode;
    }
    if (code == kCloudCodeNotBoundToAccount)
    {
        return HostLoginOutcome::kNotBoundToAccount;
    }
    if (code == kCloudCodeNotRegistered)
    {
        return HostLoginOutcome::kNotRegistered;
    }
    if (code == kCloudCodeProductNotSupported)
    {
        return HostLoginOutcome::kProductNotSupported;
    }
    return HostLoginOutcome::kCallFailed;
}

} // namespace

// ---------------------------------------------------------------------------
// small public helpers
// ---------------------------------------------------------------------------

const char * CloudErrorKindName(CloudErrorKind kind) noexcept
{
    switch (kind)
    {
    case CloudErrorKind::kNone:
        return "none";
    case CloudErrorKind::kTransport:
        return "transport";
    case CloudErrorKind::kProtocol:
        return "protocol";
    case CloudErrorKind::kApi:
        return "api";
    case CloudErrorKind::kAuth:
        return "auth";
    case CloudErrorKind::kNotReady:
        return "not-ready";
    case CloudErrorKind::kInvalidArgument:
        return "invalid-argument";
    }
    return "unknown";
}

std::string CloudError::ToString() const
{
    if (kind == CloudErrorKind::kNone)
    {
        return "ok";
    }
    std::string text = CloudErrorKindName(kind);
    if (!code.empty())
    {
        text += ' ';
        text += code;
    }
    if (httpStatus != 0)
    {
        text += " (HTTP ";
        text += std::to_string(httpStatus);
        text += ')';
    }
    if (!message.empty())
    {
        text += ": ";
        text += message;
    }
    return text;
}

// ---------------------------------------------------------------------------
// CloudApi
// ---------------------------------------------------------------------------

CloudApi::CloudApi(CloudApiOptions options) : mOptions(std::move(options)), mHttpClient(mOptions.http)
{
    while (!mOptions.baseUrl.empty() && mOptions.baseUrl.back() == '/')
    {
        mOptions.baseUrl.pop_back();
    }
}

bool CloudApi::ParseReply(const HttpResponse & response, CloudReply & reply, CloudError & error) const
{
    std::string parseError;
    const std::optional<JsonValue> parsed = JsonValue::Parse(response.body, &parseError);
    if (!parsed.has_value())
    {
        error = MakeProtocolError("cloud response is not valid JSON: " + parseError, response.statusCode);
        return false;
    }
    if (!parsed->IsObject())
    {
        error = MakeProtocolError("cloud response is not a JSON object", response.statusCode);
        return false;
    }

    const JsonValue * code = parsed->Find("code");
    if (code == nullptr)
    {
        error = MakeProtocolError("cloud response is missing the code field", response.statusCode);
        return false;
    }
    reply            = CloudReply{};
    reply.httpStatus = response.statusCode;
    if (code->IsString())
    {
        reply.code = code->AsString();
    }
    else if (code->IsNumber())
    {
        // Tolerate a numeric code (many JSON APIs send 10000 as a number).
        reply.code = code->NumberText();
    }
    else
    {
        error = MakeProtocolError("cloud response code is not a string", response.statusCode);
        return false;
    }

    const JsonValue * message = parsed->Find("message");
    if (message != nullptr && !message->IsNull())
    {
        if (!message->IsString())
        {
            error = MakeProtocolError("cloud response message is not a string", response.statusCode);
            return false;
        }
        reply.message = message->AsString();
    }
    const JsonValue * data = parsed->Find("data");
    if (data != nullptr)
    {
        reply.data = *data;
    }
    return true;
}

CloudResult<CloudApi::CloudReply> CloudApi::SendRequestLocked(std::string_view method, std::string_view path,
                                                              const ApiSignParams & query, std::string_view body)
{
    CloudResult<CloudReply> result;

    const std::int64_t nowMs              = NowMillis(mOptions);
    const std::string timeText            = std::to_string(nowMs);
    const std::optional<std::string> sign = ApiRequestSign(method, timeText, query, body, mOptions.appSecret);
    if (!sign.has_value())
    {
        result.error = MakeInvalidArgumentError("unsupported HTTP method");
        return result;
    }

    std::string url = mOptions.baseUrl;
    url.append(path);
    if (method == "GET" && !query.empty())
    {
        url.push_back('?');
        url += EncodeQuery(std::vector<std::pair<std::string, std::string>>(query.begin(), query.end()));
    }

    HttpRequest request;
    request.method.assign(method);
    request.url = std::move(url);
    request.headers.push_back(HttpHeader{ "appkey", mOptions.appKey });
    request.headers.push_back(HttpHeader{ "time", timeText });
    request.headers.push_back(HttpHeader{ "appVersion", mOptions.appVersion });
    request.headers.push_back(HttpHeader{ "clientVersion", mOptions.clientVersion });
    request.headers.push_back(HttpHeader{ "clientModel", mOptions.clientModel });
    request.headers.push_back(HttpHeader{ "sign", *sign });
    if (path != kHostLoginPath && path != kAccountLoginPath)
    {
        request.headers.push_back(HttpHeader{ "accessToken", mToken.accessToken });
    }
    if (method == "POST" || method == "PUT" || method == "DELETE")
    {
        request.headers.push_back(HttpHeader{ "Content-Type", "application/json; charset=UTF-8" });
        request.body.assign(body);
    }

    HttpResult httpResult = mOptions.transport ? mOptions.transport(request) : mHttpClient.Send(request);
    if (!httpResult.ok())
    {
        result.error.kind    = CloudErrorKind::kTransport;
        result.error.message = httpResult.error.ToString();
        DXH_LOG_WARN("cloud: %.*s %.*s transport error: %s", static_cast<int>(method.size()), method.data(),
                     static_cast<int>(path.size()), path.data(), result.error.message.c_str());
        return result;
    }
    if (!ParseReply(httpResult.response, result.value, result.error))
    {
        DXH_LOG_WARN("cloud: %.*s %.*s reply parse error: %s", static_cast<int>(method.size()), method.data(),
                     static_cast<int>(path.size()), path.data(), result.error.ToString().c_str());
        return result;
    }
    return result;
}

CloudHealthResult CloudApi::HealthCheck()
{
    CloudHealthResult result;
    std::lock_guard<std::mutex> lock(mMutex);
    if (mOptions.healthCheckUrl.empty())
    {
        result.error.kind    = CloudErrorKind::kInvalidArgument;
        result.error.message = "healthCheckUrl is empty";
        return result;
    }
    HttpRequest request;
    request.method = "GET";
    request.url    = mOptions.healthCheckUrl;
    request.headers.push_back(HttpHeader{ "appkey", mOptions.appKey });
    HttpResult httpResult = mOptions.transport ? mOptions.transport(request) : mHttpClient.Send(request);
    if (!httpResult.ok())
    {
        result.error.kind    = CloudErrorKind::kTransport;
        result.error.message = httpResult.error.ToString();
        return result;
    }
    CloudReply reply;
    CloudError parseError;
    if (!ParseReply(httpResult.response, reply, parseError))
    {
        result.error = std::move(parseError);
        return result;
    }
    if (reply.code != std::string(kCloudCodeSuccess))
    {
        result.error.kind       = CloudErrorKind::kApi;
        result.error.code       = reply.code;
        result.error.message    = reply.message;
        result.error.httpStatus = reply.httpStatus;
        return result;
    }
    result.ok = true;
    return result;
}

bool CloudApi::EnsureTokenLocked(CloudError & error)
{
    if (!mToken.accessToken.empty())
    {
        if (CloudTimeStillValid(mToken.accessTokenExpireTime, NowMillis(mOptions)))
        {
            return true;
        }
        return RefreshAccessTokenLocked(error);
    }
    if (mToken.refreshToken.empty())
    {
        error         = CloudError{};
        error.kind    = CloudErrorKind::kAuth;
        error.message = "the token is invalid";
        return false;
    }
    return RefreshAccessTokenLocked(error);
}

bool CloudApi::RefreshAccessTokenLocked(CloudError & error)
{
    if (mToken.refreshToken.empty() || !CloudTimeStillValid(mToken.refreshTokenExpireTime, NowMillis(mOptions)))
    {
        error         = CloudError{};
        error.kind    = CloudErrorKind::kAuth;
        error.message = "the refresh token is missing or expired";
        return false;
    }

    JsonValue body = JsonValue::MakeObject();
    body.Set("refreshToken", JsonValue(mToken.refreshToken));
    const std::string bodyText = body.Serialize();

    CloudResult<CloudReply> replied = SendRequestLocked("PUT", kTokenPath, ApiSignParams{}, bodyText);
    if (!replied.ok())
    {
        error = std::move(replied.error);
        return false;
    }
    const CloudReply & reply = replied.value;
    if (reply.code == kCloudCodeSuccess)
    {
        if (!reply.data.IsObject())
        {
            error = MakeProtocolError("account token response data is not an object", reply.httpStatus);
            return false;
        }

        std::string accessToken;
        std::string accessTokenExpireTime;
        std::string refreshToken;
        std::string refreshTokenExpireTime;
        std::string problem;
        if (!ReadStringField(reply.data, "accessToken", accessToken, problem) ||
            !ReadStringField(reply.data, "accessTokenExpireTime", accessTokenExpireTime, problem) ||
            !ReadStringField(reply.data, "refreshToken", refreshToken, problem) ||
            !ReadStringField(reply.data, "refreshTokenExpireTime", refreshTokenExpireTime, problem))
        {
            error = MakeProtocolError("account token response: " + problem, reply.httpStatus);
            return false;
        }
        mToken.accessToken            = std::move(accessToken);
        mToken.accessTokenExpireTime  = std::move(accessTokenExpireTime);
        mToken.refreshToken           = std::move(refreshToken);
        mToken.refreshTokenExpireTime = std::move(refreshTokenExpireTime);
        return true;
    }
    if (reply.code == kCloudCodeRefreshTokenExpired)
    {
        HostLoginResult login = HostLoginLocked();
        if (login.ok())
        {
            return true;
        }
        error = login.error;
        if (error.ok())
        {
            error = MakeApiError(reply.code, reply.message, reply.httpStatus);
        }
        return false;
    }
    error = MakeApiError(reply.code, reply.message, reply.httpStatus);
    return false;
}

CloudResult<CloudApi::CloudReply> CloudApi::CallLocked(std::string_view method, std::string_view path,
                                                       const std::function<ApiSignParams()> & query, std::string_view body)
{
    CloudResult<CloudReply> result;
    CloudError tokenError;
    if (!EnsureTokenLocked(tokenError))
    {
        result.error = std::move(tokenError);
        return result;
    }

    for (int attempt = 0; attempt < kCloudMaxAuthAttempts; ++attempt)
    {
        const ApiSignParams params = query ? query() : ApiSignParams{};
        result                     = SendRequestLocked(method, path, params, body);
        if (!result.ok())
        {
            return result;
        }

        const CloudReply & reply = result.value;
        if (reply.code == kCloudCodeSuccess)
        {
            return result;
        }

        const bool accessTokenExpired  = reply.code == kCloudCodeAccessTokenExpired;
        const bool refreshTokenExpired = reply.code == kCloudCodeRefreshTokenExpired;
        if (!accessTokenExpired && !refreshTokenExpired)
        {
            result.error = MakeApiError(reply.code, reply.message, reply.httpStatus);
            DXH_LOG_WARN("cloud: %.*s %.*s api error code=%s http=%d message=%s", static_cast<int>(method.size()),
                         method.data(), static_cast<int>(path.size()), path.data(), result.error.code.c_str(),
                         result.error.httpStatus, result.error.message.c_str());
            return result;
        }
        if (attempt + 1 >= kCloudMaxAuthAttempts)
        {
            result.error = MakeApiError(reply.code, reply.message, reply.httpStatus);
            return result;
        }

        CloudError recoveryError;
        bool recovered = false;
        if (accessTokenExpired)
        {
            recovered = RefreshAccessTokenLocked(recoveryError);
        }
        else
        {
            HostLoginResult login = HostLoginLocked();
            recovered             = login.ok();
            if (!recovered)
            {
                recoveryError = login.error;
            }
        }
        if (!recovered)
        {
            if (!recoveryError.ok())
            {
                result.error = std::move(recoveryError);
            }
            else
            {
                result.error = MakeApiError(reply.code, reply.message, reply.httpStatus);
            }
            return result;
        }
        // The next attempt rebuilds its GET query through `query`, so a
        // HostLogin that changed houseNo is reflected (Go uses goto LOOP).
    }

    result.error         = CloudError{};
    result.error.kind    = CloudErrorKind::kAuth;
    result.error.message = "cloud API retry budget exhausted";
    return result;
}

HostLoginResult CloudApi::HostLoginLocked()
{
    HostLoginResult result;
    if (mOptions.hostSequence.empty() || mOptions.hostSecretKey.empty())
    {
        result.error = MakeInvalidArgumentError("hostSequence and hostSecretKey must be configured for HostLogin");
        return result;
    }

    const std::string randomCode = mOptions.randomCode ? mOptions.randomCode() : DefaultRandomCode();
    const std::string authCode   = HostLoginAuthCode(mOptions.hostSequence, randomCode, mOptions.hostSecretKey);

    JsonValue request = JsonValue::MakeObject();
    request.Set("hostSequence", JsonValue(mOptions.hostSequence));
    request.Set("randomCode", JsonValue(randomCode));
    request.Set("authCode", JsonValue(authCode));
    const std::string requestBody = request.Serialize();

    CloudResult<CloudReply> replied = SendRequestLocked("POST", kHostLoginPath, ApiSignParams{}, requestBody);
    if (!replied.ok())
    {
        result.error = std::move(replied.error);
        DXH_LOG_WARN("cloud: host login transport/protocol error: %s", result.error.ToString().c_str());
        return result;
    }
    const CloudReply & reply = replied.value;
    if (reply.code != kCloudCodeSuccess)
    {
        result.outcome = HostLoginOutcomeForCode(reply.code);
        result.error   = MakeApiError(reply.code, reply.message, reply.httpStatus);
        DXH_LOG_WARN("cloud: host login rejected (%s): %s", result.error.code.c_str(), result.error.message.c_str());
        return result;
    }
    if (!reply.data.IsObject())
    {
        result.error = MakeProtocolError("hostlogin response data is not an object", reply.httpStatus);
        return result;
    }

    std::string accessToken;
    std::string accessTokenExpireTime;
    std::string refreshToken;
    std::string refreshTokenExpireTime;
    std::string houseNo;
    std::string lanSecretKey;
    std::string problem;
    if (!ReadStringField(reply.data, "accessToken", accessToken, problem) ||
        !ReadStringField(reply.data, "accessTokenExpireTime", accessTokenExpireTime, problem) ||
        !ReadStringField(reply.data, "refreshToken", refreshToken, problem) ||
        !ReadStringField(reply.data, "refreshTokenExpireTime", refreshTokenExpireTime, problem) ||
        !ReadStringField(reply.data, "houseNo", houseNo, problem) ||
        !ReadStringField(reply.data, "lanSecretKey", lanSecretKey, problem))
    {
        result.error = MakeProtocolError("hostlogin response: " + problem, reply.httpStatus);
        return result;
    }

    mToken.accessToken            = std::move(accessToken);
    mToken.accessTokenExpireTime  = std::move(accessTokenExpireTime);
    mToken.refreshToken           = std::move(refreshToken);
    mToken.refreshTokenExpireTime = std::move(refreshTokenExpireTime);
    mToken.houseNo                = houseNo;
    mToken.lanSecretKey           = std::move(lanSecretKey);

    result.outcome      = HostLoginOutcome::kSuccess;
    result.houseNo      = std::move(houseNo);
    result.lanSecretKey = mToken.lanSecretKey;
    DXH_LOG_INFO("cloud: host login succeeded houseNo=%s", result.houseNo.c_str());
    return result;
}

HostLoginResult CloudApi::HostLogin()
{
    std::lock_guard<std::mutex> lock(mMutex);
    return HostLoginLocked();
}

CloudResult<std::vector<Device>> CloudApi::GetDevices(std::string_view routeNum)
{
    std::lock_guard<std::mutex> lock(mMutex);
    CloudResult<std::vector<Device>> result;
    if (mToken.houseNo.empty())
    {
        result.error = MakeNotReadyError();
        return result;
    }

    const auto query = [this, routeNum]() {
        ApiSignParams params;
        params.emplace("terminalSequence", mOptions.hostSequence);
        params.emplace("routeNum", std::string(routeNum));
        params.emplace("houseNo", mToken.houseNo);
        return params;
    };
    CloudResult<CloudReply> replied = CallLocked("GET", kDeviceInfosPath, query, {});
    if (!replied.ok())
    {
        result.error = std::move(replied.error);
        return result;
    }
    if (!replied.value.data.IsObject())
    {
        result.error = MakeProtocolError("deviceInfos response data is not an object", replied.value.httpStatus);
        return result;
    }
    const JsonValue * devices = replied.value.data.Find("devices");
    if (devices == nullptr)
    {
        result.error = MakeProtocolError("deviceInfos response is missing the devices array", replied.value.httpStatus);
        return result;
    }
    if (devices->IsNull())
    {
        return result; // explicit null means an empty list
    }
    if (!devices->IsArray())
    {
        result.error = MakeProtocolError("deviceInfos response devices field is not an array", replied.value.httpStatus);
        return result;
    }

    for (const JsonValue & entry : devices->Items())
    {
        Device device;
        std::string problem;
        if (!ParseDevice(entry, device, problem))
        {
            result.error = MakeProtocolError("deviceInfos response: " + problem, replied.value.httpStatus);
            return result;
        }
        if (device.deviceTypeNo == "9-002")
        {
            CloudResult<std::vector<RemoteInfo>> remote = GetRemoteLearnInfoLocked(device.deviceNo);
            if (!remote.ok())
            {
                result.error = std::move(remote.error);
                return result;
            }
            device.remoteInfos = std::move(remote.value);
        }
        result.value.push_back(std::move(device));
    }
    return result;
}

CloudResult<std::vector<DeviceGroup>> CloudApi::GetDeviceGroups(std::string_view routeNum)
{
    std::lock_guard<std::mutex> lock(mMutex);
    CloudResult<std::vector<DeviceGroup>> result;
    if (mToken.houseNo.empty())
    {
        result.error = MakeNotReadyError();
        return result;
    }

    const auto query = [this, routeNum]() {
        ApiSignParams params;
        params.emplace("terminalSequence", mOptions.hostSequence);
        params.emplace("routeNum", std::string(routeNum));
        params.emplace("houseNo", mToken.houseNo);
        return params;
    };
    CloudResult<CloudReply> replied = CallLocked("GET", kDeviceGroupInfosPath, query, {});
    if (!replied.ok())
    {
        result.error = std::move(replied.error);
        return result;
    }
    if (!replied.value.data.IsObject())
    {
        result.error = MakeProtocolError("deviceGroupInfos response data is not an object", replied.value.httpStatus);
        return result;
    }
    const JsonValue * groups = replied.value.data.Find("deviceGroups");
    if (groups == nullptr)
    {
        result.error = MakeProtocolError("deviceGroupInfos response is missing the deviceGroups array", replied.value.httpStatus);
        return result;
    }
    if (groups->IsNull())
    {
        return result; // explicit null means an empty list
    }
    if (!groups->IsArray())
    {
        result.error = MakeProtocolError("deviceGroupInfos response deviceGroups field is not an array", replied.value.httpStatus);
        return result;
    }

    for (const JsonValue & entry : groups->Items())
    {
        DeviceGroup group;
        std::string problem;
        if (!ParseDeviceGroup(entry, group, problem))
        {
            result.error = MakeProtocolError("deviceGroupInfos response: " + problem, replied.value.httpStatus);
            return result;
        }
        result.value.push_back(std::move(group));
    }
    return result;
}

CloudResult<std::vector<RemoteInfo>> CloudApi::GetRemoteLearnInfoLocked(std::string_view deviceNo)
{
    CloudResult<std::vector<RemoteInfo>> result;
    if (mToken.houseNo.empty())
    {
        result.error = MakeNotReadyError();
        return result;
    }

    const auto query = [deviceNo]() {
        ApiSignParams params;
        params.emplace("deviceNo", std::string(deviceNo));
        return params;
    };
    CloudResult<CloudReply> replied = CallLocked("GET", kRemoteLearnItemPath, query, {});
    if (!replied.ok())
    {
        result.error = std::move(replied.error);
        return result;
    }
    if (!replied.value.data.IsObject())
    {
        result.error = MakeProtocolError("remote learn response data is not an object", replied.value.httpStatus);
        return result;
    }
    const JsonValue * items = replied.value.data.Find("remoteBindingItems");
    if (items == nullptr || items->IsNull())
    {
        return result; // Go baseline: absent remoteBindingItems -> nil, nil
    }
    if (!items->IsArray())
    {
        result.error = MakeProtocolError("remote learn response remoteBindingItems is not an array", replied.value.httpStatus);
        return result;
    }
    for (const JsonValue & entry : items->Items())
    {
        RemoteInfo info;
        std::string problem;
        if (!ParseRemoteInfo(entry, info, problem))
        {
            result.error = MakeProtocolError("remote learn response: " + problem, replied.value.httpStatus);
            return result;
        }
        result.value.push_back(std::move(info));
    }
    return result;
}

CloudResult<std::vector<RemoteInfo>> CloudApi::GetRemoteLearnInfo(std::string_view deviceNo)
{
    std::lock_guard<std::mutex> lock(mMutex);
    return GetRemoteLearnInfoLocked(deviceNo);
}

CloudResult<bool> CloudApi::DeviceBatchCommandOperate(std::string_view deviceNo, const std::vector<JsonValue> & commands)
{
    std::lock_guard<std::mutex> lock(mMutex);
    CloudResult<bool> result;
    if (mToken.houseNo.empty())
    {
        result.error = MakeNotReadyError();
        return result;
    }
    result = InvalidCommandsResult(commands);
    if (!result.ok())
    {
        return result;
    }

    const std::string body          = BuildBatchCommandBody(mToken.houseNo, "deviceNo", deviceNo, commands);
    CloudResult<CloudReply> replied = CallLocked("POST", kDeviceBatchPath, nullptr, body);
    if (!replied.ok())
    {
        result.error = std::move(replied.error);
        return result;
    }
    result.value = true;
    return result;
}

CloudResult<bool> CloudApi::DeviceGroupBatchCommandOperate(std::string_view deviceGroupNo, const std::vector<JsonValue> & commands)
{
    std::lock_guard<std::mutex> lock(mMutex);
    CloudResult<bool> result;
    if (mToken.houseNo.empty())
    {
        result.error = MakeNotReadyError();
        return result;
    }
    result = InvalidCommandsResult(commands);
    if (!result.ok())
    {
        return result;
    }

    const std::string body          = BuildBatchCommandBody(mToken.houseNo, "deviceGroupNo", deviceGroupNo, commands);
    CloudResult<CloudReply> replied = CallLocked("POST", kDeviceGroupBatchPath, nullptr, body);
    if (!replied.ok())
    {
        result.error = std::move(replied.error);
        return result;
    }
    result.value = true;
    return result;
}

CloudSessionInfo CloudApi::SessionInfo() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    CloudSessionInfo info;
    info.accessToken            = mToken.accessToken;
    info.accessTokenExpireTime  = mToken.accessTokenExpireTime;
    info.refreshToken           = mToken.refreshToken;
    info.refreshTokenExpireTime = mToken.refreshTokenExpireTime;
    info.houseNo                = mToken.houseNo;
    info.lanSecretKey           = mToken.lanSecretKey;
    return info;
}

std::string CloudApi::AccessToken() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mToken.accessToken;
}

std::string CloudApi::HouseNo() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mToken.houseNo;
}

} // namespace dxh::duwi
