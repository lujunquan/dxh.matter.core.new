/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * LocalAdminHttp: minimal authenticated loopback HTTP server.  See the
 * header for the security contract and routes.  POSIX sockets only; no
 * connectedhomeip header, no OpenSSL, no third-party HTTP library.
 */

#include "LocalAdminHttp.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <limits>
#include <utility>
#include <vector>

#include "duwi/JsonValue.h"
#include "platform/Log.h"

namespace dxh::app {

namespace {

using duwi::JsonValue;

/// Syntactic upper bound on timeoutSeconds accepted in a request body.  The
/// real bound (Specification: 180..900 s, or up to 48 h for an uncommissioned
/// device with extended announcement) is enforced on the Matter thread from
/// CommissioningWindowManager::Min/MaxCommissioningTimeout().
constexpr std::uint32_t kMaxRequestedCommissioningTimeoutSeconds = 48u * 60u * 60u;

/// RFC 7230 token characters.
bool IsTokenChar(unsigned char c)
{
    if (std::isalnum(c) != 0)
    {
        return true;
    }
    switch (c)
    {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

std::string ToLowerAscii(std::string_view value)
{
    std::string out(value);
    for (char & c : out)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string_view TrimOws(std::string_view value)
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
    {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
    {
        value.remove_suffix(1);
    }
    return value;
}

/// Returns the first value for `key` in an application/x-www-form-urlencoded
/// query string (the subset of gin.Context.Query used by /homekit/pin).
std::optional<std::string_view> QueryParam(std::string_view query, std::string_view key)
{
    std::size_t position = 0;
    while (position <= query.size())
    {
        const std::size_t amp = query.find('&', position);
        const std::string_view pair =
            query.substr(position, amp == std::string_view::npos ? std::string_view::npos : amp - position);
        const std::size_t eq = pair.find('=');
        if (pair.substr(0, eq) == key)
        {
            return eq == std::string_view::npos ? std::string_view{} : pair.substr(eq + 1);
        }
        if (amp == std::string_view::npos)
        {
            break;
        }
        position = amp + 1;
    }
    return std::nullopt;
}

/// Go strconv.Atoi semantics: optional sign followed by decimal digits.
bool ParseGoInt(std::string_view text, std::int64_t & out)
{
    if (text.empty())
    {
        return false;
    }
    std::size_t index = 0;
    bool negative     = false;
    if (text[index] == '+' || text[index] == '-')
    {
        negative = text[index] == '-';
        ++index;
    }
    if (index == text.size())
    {
        return false;
    }
    const std::uint64_t limit =
        negative ? static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1u
                 : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    std::uint64_t value = 0;
    for (; index < text.size(); ++index)
    {
        const char c = text[index];
        if (c < '0' || c > '9')
        {
            return false;
        }
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (value > (limit - digit) / 10u)
        {
            return false;
        }
        value = value * 10u + digit;
    }
    if (negative)
    {
        out = value == limit ? std::numeric_limits<std::int64_t>::min() : -static_cast<std::int64_t>(value);
    }
    else
    {
        out = static_cast<std::int64_t>(value);
    }
    return true;
}

std::string LegacyHomekitPinError(const char * code, const char * message)
{
    JsonValue object = JsonValue::MakeObject();
    object.Set("code", code);
    object.Set("message", message);
    return object.Serialize();
}

/// Compares two byte strings without an early exit on the first difference.
/// The length mismatch is folded into the accumulator; only the lengths (not
/// the secret content) can influence timing.
bool ConstantTimeEquals(std::string_view a, std::string_view b)
{
    const std::size_t maxLength = std::max(a.size(), b.size());
    unsigned int difference   = (a.size() == b.size()) ? 0u : 1u;
    for (std::size_t i = 0; i < maxLength; ++i)
    {
        const unsigned char left  = i < a.size() ? static_cast<unsigned char>(a[i]) : 0u;
        const unsigned char right = i < b.size() ? static_cast<unsigned char>(b[i]) : 0u;
        difference |= static_cast<unsigned int>(left ^ right);
    }
    return difference == 0;
}

const char * ReasonPhrase(int status)
{
    switch (status)
    {
    case 200:
        return "OK";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 408:
        return "Request Timeout";
    case 413:
        return "Payload Too Large";
    case 415:
        return "Unsupported Media Type";
    case 431:
        return "Request Header Fields Too Large";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 503:
        return "Service Unavailable";
    case 504:
        return "Gateway Timeout";
    default:
        return "Error";
    }
}

std::string ErrorJson(std::string_view code, std::string_view detail = {})
{
    JsonValue object = JsonValue::MakeObject();
    object.Set("ok", false);
    object.Set("error", std::string(code));
    if (!detail.empty())
    {
        object.Set("detail", std::string(detail));
    }
    return object.Serialize();
}

JsonValue WindowJson(const LocalAdminCommissioningStatus & status)
{
    JsonValue window = JsonValue::MakeObject();
    window.Set("available", status.available);
    window.Set("open", status.open);
    window.Set("windowStatus", std::string(CommissioningWindowStateName(status.state)));
    window.Set("minTimeoutSeconds", static_cast<std::uint64_t>(status.minTimeoutSeconds));
    window.Set("maxTimeoutSeconds", static_cast<std::uint64_t>(status.maxTimeoutSeconds));
    return window;
}

std::string HealthJson(const std::string & serviceName, const std::string & serviceVersion, std::uint64_t uptimeSeconds)
{
    JsonValue object = JsonValue::MakeObject();
    object.Set("status", "ok");
    object.Set("service", serviceName);
    object.Set("version", serviceVersion);
    object.Set("apiVersion", static_cast<std::uint64_t>(1));
    object.Set("uptimeSeconds", uptimeSeconds);
    return object.Serialize();
}

std::string StatusJson(const LocalAdminStatus & status, const std::string & serviceName, const std::string & serviceVersion,
                       std::uint64_t uptimeSeconds, const std::string & bindAddress, std::uint16_t port,
                       std::uint64_t requestCount)
{
    JsonValue root = JsonValue::MakeObject();
    root.Set("status", "ok");
    root.Set("service", serviceName);
    root.Set("version", serviceVersion);
    root.Set("apiVersion", static_cast<std::uint64_t>(1));
    root.Set("uptimeSeconds", uptimeSeconds);

    JsonValue host = JsonValue::MakeObject();
    host.Set("initialized", status.hostInitialized);
    host.Set("synced", status.hostSynced);
    host.Set("hostEpoch", status.hostEpoch);
    host.Set("snapshotRevision", status.snapshotRevision);
    host.Set("records", static_cast<std::uint64_t>(status.records));
    host.Set("presentRecords", static_cast<std::uint64_t>(status.presentRecords));
    host.Set("pendingRecords", static_cast<std::uint64_t>(status.pendingRecords));
    host.Set("persistencePending", status.persistencePending);
    host.Set("pendingCommands", static_cast<std::uint64_t>(status.pendingCommands));

    JsonValue rps = JsonValue::MakeObject();
    rps.Set("started", status.rpsStarted);
    rps.Set("running", status.rpsRunning);
    rps.Set("bound", status.rpsBound);
    rps.Set("pendingEvents", static_cast<std::uint64_t>(status.pendingRpsEvents));
    host.Set("rps", std::move(rps));

    JsonValue lan = JsonValue::MakeObject();
    lan.Set("started", status.lanStarted);
    lan.Set("running", status.lanRunning);
    lan.Set("boundPort", static_cast<std::uint64_t>(status.lanBoundPort));
    lan.Set("pendingEvents", static_cast<std::uint64_t>(status.pendingLanEvents));
    lan.Set("lastError", status.lanLastError);
    host.Set("lan", std::move(lan));

    JsonValue mqtt = JsonValue::MakeObject();
    mqtt.Set("started", status.mqttStarted);
    mqtt.Set("running", status.mqttRunning);
    mqtt.Set("connected", status.mqttConnected);
    mqtt.Set("subscribed", status.mqttSubscribed);
    mqtt.Set("broker", status.mqttBroker);
    mqtt.Set("pendingEvents", static_cast<std::uint64_t>(status.pendingMqttEvents));
    mqtt.Set("droppedEvents", static_cast<std::uint64_t>(status.droppedMqttEvents));
    mqtt.Set("lastError", status.mqttLastError);
    host.Set("mqtt", std::move(mqtt));
    host.Set("hostControlMode", status.hostControlMode);

    root.Set("host", std::move(host));

    JsonValue matter = JsonValue::MakeObject();
    matter.Set("initialized", status.matterInitialized);
    matter.Set("added", static_cast<std::uint64_t>(status.matterAdded));
    matter.Set("updated", static_cast<std::uint64_t>(status.matterUpdated));
    matter.Set("removed", static_cast<std::uint64_t>(status.matterRemoved));
    matter.Set("unchanged", static_cast<std::uint64_t>(status.matterUnchanged));
    matter.Set("unsupported", static_cast<std::uint64_t>(status.matterUnsupported));
    matter.Set("skippedUnpublishable", static_cast<std::uint64_t>(status.matterSkippedUnpublishable));
    matter.Set("stale", static_cast<std::uint64_t>(status.matterStale));
    matter.Set("failed", static_cast<std::uint64_t>(status.matterFailed));
    root.Set("matter", std::move(matter));

    JsonValue ota = JsonValue::MakeObject();
    ota.Set("enabled", status.otaEnabled);
    ota.Set("action", status.otaAction);
    ota.Set("releaseId", status.otaReleaseId);
    ota.Set("trialBootCount", static_cast<std::uint64_t>(status.otaTrialBootCount));
    ota.Set("confirmationPending", status.otaConfirmationPending);
    root.Set("ota", std::move(ota));

    JsonValue http = JsonValue::MakeObject();
    http.Set("bindAddress", bindAddress);
    http.Set("port", static_cast<std::uint64_t>(port));
    http.Set("requests", requestCount);
    root.Set("http", std::move(http));

    return root.Serialize();
}

bool IsJsonContentType(std::string_view value)
{
    const std::size_t semicolon = value.find(';');
    const std::string_view media = TrimOws(value.substr(0, semicolon));
    return ToLowerAscii(media) == "application/json";
}

JsonValue OnboardingJson(const LocalAdminOnboardingStatus & status)
{
    JsonValue object = JsonValue::MakeObject();
    object.Set("payloadAvailable", status.payloadAvailable);
    object.Set("usable", status.usable);
    object.Set("windowOpen", status.windowOpen);
    object.Set("windowStatus", std::string(CommissioningWindowStateName(status.windowState)));
    object.Set("commissioned", status.commissioned);
    object.Set("fabricCount", static_cast<std::uint64_t>(status.fabricCount));
    object.Set("setupPayload", status.setupPayload);
    object.Set("manualPairingCode", status.manualPairingCode);
    object.Set("discriminator", static_cast<std::uint64_t>(status.discriminator));
    object.Set("vendorId", static_cast<std::uint64_t>(status.vendorId));
    object.Set("productId", static_cast<std::uint64_t>(status.productId));
    object.Set("commissioningFlow", status.commissioningFlow);
    if (!status.reason.empty())
    {
        object.Set("reason", status.reason);
    }
    return object;
}

JsonValue FabricsJson(const LocalAdminFabricsOutcome & outcome)
{
    JsonValue root = JsonValue::MakeObject();
    root.Set("fabricCount", static_cast<std::uint64_t>(outcome.fabricCount));
    JsonValue array = JsonValue::MakeArray();
    for (const LocalAdminFabricInfo & fabric : outcome.fabrics)
    {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("fabricIndex", static_cast<std::uint64_t>(fabric.fabricIndex));
        entry.Set("fabricId", fabric.fabricId);
        entry.Set("nodeId", fabric.nodeId);
        entry.Set("compressedFabricId", fabric.compressedFabricId);
        entry.Set("vendorId", static_cast<std::uint64_t>(fabric.vendorId));
        entry.Set("label", fabric.label);
        array.Push(std::move(entry));
    }
    root.Set("fabrics", std::move(array));
    return root;
}

} // namespace

const char * CommissioningWindowStateName(CommissioningWindowState state)
{
    switch (state)
    {
    case CommissioningWindowState::kWindowNotOpen:
        return "window_not_open";
    case CommissioningWindowState::kEnhancedWindowOpen:
        return "enhanced_window_open";
    case CommissioningWindowState::kBasicWindowOpen:
        return "basic_window_open";
    case CommissioningWindowState::kUnknown:
    default:
        return "unknown";
    }
}

struct LocalAdminHttp::ParsedRequest
{
    std::string method;
    std::string path;
    std::string query;
    std::string body;
    bool hasBearerToken = false;
    std::string bearerToken;
    bool hasContentLength = false;
    std::uint64_t contentLength = 0;
    bool hasContentType = false;
    std::string contentType;
};

std::optional<LocalAdminCommissioningRequest> LocalAdminHttp::ParseCommissioningRequest(std::string_view body, std::string * error)
{
    auto fail = [error](const char * code) -> std::optional<LocalAdminCommissioningRequest> {
        if (error != nullptr)
        {
            *error = code;
        }
        return std::nullopt;
    };

    std::string parseError;
    const std::optional<JsonValue> parsed = JsonValue::Parse(body, &parseError);
    if (!parsed.has_value() || !parsed->IsObject())
    {
        return fail("invalid_json");
    }

    const JsonValue * action = parsed->Find("action");
    if (action == nullptr || !action->IsString())
    {
        return fail("invalid_action");
    }

    const JsonValue * timeout = parsed->Find("timeoutSeconds");
    const std::string actionValue = action->AsString();

    if (actionValue == "close")
    {
        for (const auto & member : parsed->Members())
        {
            if (member.first != "action")
            {
                return fail("unexpected_field");
            }
        }
        LocalAdminCommissioningRequest request;
        request.action        = LocalAdminCommissioningRequest::Action::kClose;
        request.timeoutSeconds = 0;
        if (error != nullptr)
        {
            error->clear();
        }
        return request;
    }

    if (actionValue != "open")
    {
        return fail("invalid_action");
    }

    if (timeout == nullptr)
    {
        return fail("invalid_timeout");
    }
    // JsonValue::TryInt64() accepts decimal/exponent spellings and truncates
    // them, so require the token to be a plain integer as well.
    const std::string & timeoutText = timeout->NumberText();
    if (timeoutText.find('.') != std::string::npos || timeoutText.find('e') != std::string::npos ||
        timeoutText.find('E') != std::string::npos)
    {
        return fail("invalid_timeout");
    }
    const std::optional<std::int64_t> timeoutValue = timeout->TryInt64();
    if (!timeoutValue.has_value() || *timeoutValue <= 0 ||
        static_cast<std::uint64_t>(*timeoutValue) > kMaxRequestedCommissioningTimeoutSeconds)
    {
        return fail("invalid_timeout");
    }

    for (const auto & member : parsed->Members())
    {
        if (member.first != "action" && member.first != "timeoutSeconds")
        {
            return fail("unexpected_field");
        }
    }

    LocalAdminCommissioningRequest request;
    request.action         = LocalAdminCommissioningRequest::Action::kOpen;
    request.timeoutSeconds = static_cast<std::uint32_t>(*timeoutValue);
    if (error != nullptr)
    {
        error->clear();
    }
    return request;
}

namespace {

bool HasPlainIntegerNumberText(const JsonValue & value)
{
    if (!value.IsNumber())
    {
        return false;
    }
    const std::string & text = value.NumberText();
    return text.find('.') == std::string::npos && text.find('e') == std::string::npos &&
        text.find('E') == std::string::npos;
}

} // namespace

std::optional<LocalAdminFabricRemoveRequest> LocalAdminHttp::ParseFabricRemoveRequest(std::string_view body, std::string * error)
{
    auto fail = [error](const char * code) -> std::optional<LocalAdminFabricRemoveRequest> {
        if (error != nullptr)
        {
            *error = code;
        }
        return std::nullopt;
    };

    std::string parseError;
    const std::optional<JsonValue> parsed = JsonValue::Parse(body, &parseError);
    if (!parsed.has_value() || !parsed->IsObject())
    {
        return fail("invalid_json");
    }

    const JsonValue * index   = parsed->Find("fabricIndex");
    const JsonValue * confirm = parsed->Find("confirm");
    for (const auto & member : parsed->Members())
    {
        if (member.first != "fabricIndex" && member.first != "confirm")
        {
            return fail("unexpected_field");
        }
    }
    if (index == nullptr || !HasPlainIntegerNumberText(*index))
    {
        return fail("invalid_fabric_index");
    }
    const std::optional<std::int64_t> indexValue = index->TryInt64();
    if (!indexValue.has_value() || *indexValue < 1 || *indexValue > 254)
    {
        return fail("invalid_fabric_index");
    }
    if (confirm == nullptr)
    {
        return fail("confirmation_required");
    }
    if (!confirm->IsString())
    {
        return fail("confirmation_mismatch");
    }
    const std::string expected = "remove-fabric-" + std::to_string(*indexValue);
    if (confirm->AsString() != expected)
    {
        return fail("confirmation_mismatch");
    }

    LocalAdminFabricRemoveRequest request;
    request.fabricIndex = static_cast<std::uint32_t>(*indexValue);
    if (error != nullptr)
    {
        error->clear();
    }
    return request;
}

std::optional<LocalAdminFactoryResetRequest> LocalAdminHttp::ParseFactoryResetRequest(std::string_view body, std::string * error)
{
    auto fail = [error](const char * code) -> std::optional<LocalAdminFactoryResetRequest> {
        if (error != nullptr)
        {
            *error = code;
        }
        return std::nullopt;
    };

    std::string parseError;
    const std::optional<JsonValue> parsed = JsonValue::Parse(body, &parseError);
    if (!parsed.has_value() || !parsed->IsObject())
    {
        return fail("invalid_json");
    }
    for (const auto & member : parsed->Members())
    {
        if (member.first != "confirm")
        {
            return fail("unexpected_field");
        }
    }
    const JsonValue * confirm = parsed->Find("confirm");
    if (confirm == nullptr)
    {
        return fail("confirmation_required");
    }
    if (!confirm->IsString())
    {
        return fail("confirmation_mismatch");
    }
    if (confirm->AsString() != "factory-reset-matter")
    {
        return fail("confirmation_mismatch");
    }
    if (error != nullptr)
    {
        error->clear();
    }
    return LocalAdminFactoryResetRequest{};
}

LocalAdminHttp::LocalAdminHttp(LocalAdminHttpOptions options, LocalAdminCallbacks callbacks) :
    mOptions(std::move(options)), mCallbacks(std::move(callbacks))
{}

LocalAdminHttp::~LocalAdminHttp()
{
    Stop();
}

std::string LocalAdminHttp::LastError() const
{
    std::lock_guard<std::mutex> lock(mErrorMutex);
    return mLastError;
}

void LocalAdminHttp::SetLastError(const std::string & message)
{
    std::lock_guard<std::mutex> lock(mErrorMutex);
    mLastError = message;
}

bool LocalAdminHttp::DrainWakePipe()
{
    if (mWakeReadFd < 0)
    {
        return false;
    }
    char scratch[64];
    for (;;)
    {
        const ssize_t count = read(mWakeReadFd, scratch, sizeof(scratch));
        if (count > 0)
        {
            continue;
        }
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        break;
    }
    return mStopRequested.load();
}

void LocalAdminHttp::CloseFds()
{
    if (mListenFd >= 0)
    {
        close(mListenFd);
        mListenFd = -1;
    }
    if (mWakeReadFd >= 0)
    {
        close(mWakeReadFd);
        mWakeReadFd = -1;
    }
    if (mWakeWriteFd >= 0)
    {
        close(mWakeWriteFd);
        mWakeWriteFd = -1;
    }
}

bool LocalAdminHttp::Start()
{
    if (mRunning.load())
    {
        return true;
    }
    if (mOptions.maxHeaderBytes == 0 || mOptions.maxBodyBytes == 0 || mOptions.ioTimeout.count() <= 0 ||
        mOptions.listenBacklog <= 0)
    {
        SetLastError("invalid local admin HTTP limits");
        DXH_LOG_ERROR("admin-http: start failed: %s", LastError().c_str());
        return false;
    }

    mStopRequested.store(false);

    int wakePipe[2] = { -1, -1 };
    if (pipe(wakePipe) != 0)
    {
        SetLastError(std::string("pipe() failed: ") + std::strerror(errno));
        DXH_LOG_ERROR("admin-http: start failed: %s", LastError().c_str());
        return false;
    }
    for (int fd : wakePipe)
    {
        const int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0)
        {
            (void) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        (void) fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    mWakeReadFd  = wakePipe[0];
    mWakeWriteFd = wakePipe[1];

    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_NUMERICHOST | AI_PASSIVE;

    struct addrinfo * results = nullptr;
    const std::string portText = std::to_string(static_cast<unsigned>(mOptions.port));
    const int gaiResult = getaddrinfo(mOptions.bindAddress.c_str(), portText.c_str(), &hints, &results);
    if (gaiResult != 0 || results == nullptr)
    {
        SetLastError(std::string("invalid bind address: ") + gai_strerror(gaiResult));
        CloseFds();
        return false;
    }

    std::string lastBindError = "could not create a listen socket";
    for (struct addrinfo * entry = results; entry != nullptr; entry = entry->ai_next)
    {
        const int fd = socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
        if (fd < 0)
        {
            lastBindError = std::string("socket() failed: ") + std::strerror(errno);
            continue;
        }
        int one = 1;
        (void) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        (void) setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        if (bind(fd, entry->ai_addr, entry->ai_addrlen) != 0)
        {
            lastBindError = std::string("bind() failed: ") + std::strerror(errno);
            close(fd);
            continue;
        }
        if (listen(fd, mOptions.listenBacklog) != 0)
        {
            lastBindError = std::string("listen() failed: ") + std::strerror(errno);
            close(fd);
            continue;
        }
        mListenFd = fd;
        break;
    }
    freeaddrinfo(results);

    if (mListenFd < 0)
    {
        SetLastError(lastBindError);
        DXH_LOG_ERROR("admin-http: bind failed on %s:%u: %s", mOptions.bindAddress.c_str(),
                      static_cast<unsigned>(mOptions.port), LastError().c_str());
        CloseFds();
        return false;
    }

    // Resolve the real port (options.port == 0 selects an ephemeral one).
    struct sockaddr_storage boundAddress;
    socklen_t boundLength = sizeof(boundAddress);
    std::uint16_t boundPort = mOptions.port;
    if (getsockname(mListenFd, reinterpret_cast<struct sockaddr *>(&boundAddress), &boundLength) == 0)
    {
        if (boundAddress.ss_family == AF_INET)
        {
            const auto * address = reinterpret_cast<const struct sockaddr_in *>(&boundAddress);
            boundPort             = ntohs(address->sin_port);
        }
        else if (boundAddress.ss_family == AF_INET6)
        {
            const auto * address = reinterpret_cast<const struct sockaddr_in6 *>(&boundAddress);
            boundPort             = ntohs(address->sin6_port);
        }
    }
    mBoundPort.store(boundPort);
    mStartedAt = std::chrono::steady_clock::now();

    try
    {
        mThread = std::thread(&LocalAdminHttp::ThreadMain, this);
    } catch (const std::exception & error)
    {
        SetLastError(std::string("could not start the admin HTTP thread: ") + error.what());
        DXH_LOG_ERROR("admin-http: start failed: %s", LastError().c_str());
        mBoundPort.store(0);
        CloseFds();
        return false;
    }

    SetLastError(std::string());
    mRunning.store(true);
    DXH_LOG_INFO("admin-http: listening on %s:%u", mOptions.bindAddress.c_str(), static_cast<unsigned>(boundPort));
    return true;
}

void LocalAdminHttp::Stop()
{
    const bool wasRequested = mStopRequested.exchange(true);
    if (!wasRequested && mWakeWriteFd >= 0)
    {
        const char wake = 1;
        // A full pipe already means a wake-up is pending.
        (void) write(mWakeWriteFd, &wake, sizeof(wake));
    }
    if (mThread.joinable())
    {
        if (mThread.get_id() == std::this_thread::get_id())
        {
            mThread.detach();
        }
        else
        {
            mThread.join();
        }
    }
    CloseFds();
    mBoundPort.store(0);
    mRunning.store(false);
    DXH_LOG_INFO("admin-http: stopped");
}

void LocalAdminHttp::ThreadMain()
{
    while (!mStopRequested.load())
    {
        struct pollfd descriptors[2];
        descriptors[0].fd      = mListenFd;
        descriptors[0].events  = POLLIN;
        descriptors[0].revents = 0;
        descriptors[1].fd      = mWakeReadFd;
        descriptors[1].events  = POLLIN;
        descriptors[1].revents = 0;

        const int ready = poll(descriptors, 2, -1);
        if (ready < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            SetLastError(std::string("accept poll() failed: ") + std::strerror(errno));
            break;
        }
        if ((descriptors[1].revents & POLLIN) != 0)
        {
            if (DrainWakePipe())
            {
                break;
            }
        }
        if ((descriptors[0].revents & POLLIN) == 0)
        {
            continue;
        }

        struct sockaddr_storage peerAddress;
        socklen_t peerLength = sizeof(peerAddress);
        const int clientFd   = accept(mListenFd, reinterpret_cast<struct sockaddr *>(&peerAddress), &peerLength);
        if (clientFd < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            {
                continue;
            }
            if (errno == ECONNABORTED)
            {
                continue;
            }
            SetLastError(std::string("accept() failed: ") + std::strerror(errno));
            if (errno == EBADF || errno == EINVAL || errno == ENOTSOCK)
            {
                break;
            }
            continue;
        }
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void) setsockopt(clientFd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        HandleConnection(clientFd);
        close(clientFd);
    }
}

LocalAdminHttp::WaitResult LocalAdminHttp::WaitForFd(int fd, short events, std::chrono::steady_clock::time_point deadline)
{
    for (;;)
    {
        if (mStopRequested.load())
        {
            return WaitResult::kStopped;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
        {
            return WaitResult::kTimeout;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int timeoutMs  = static_cast<int>(std::min<long long>(remaining, std::numeric_limits<int>::max()));

        struct pollfd descriptors[2];
        descriptors[0].fd      = fd;
        descriptors[0].events  = events;
        descriptors[0].revents = 0;
        descriptors[1].fd      = mWakeReadFd;
        descriptors[1].events  = POLLIN;
        descriptors[1].revents = 0;

        const int ready = poll(descriptors, 2, timeoutMs);
        if (ready < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return WaitResult::kError;
        }
        if (ready == 0)
        {
            return WaitResult::kTimeout;
        }
        if ((descriptors[1].revents & POLLIN) != 0)
        {
            if (DrainWakePipe())
            {
                return WaitResult::kStopped;
            }
        }
        if ((descriptors[0].revents & (events | POLLERR | POLLHUP | POLLNVAL)) != 0)
        {
            return WaitResult::kReady;
        }
    }
}

bool LocalAdminHttp::SendResponse(int fd, int status, const std::string & body, const std::string & extraHeaderLines,
                                  std::chrono::steady_clock::time_point deadline)
{
    // A response always gets its own bounded write window: when the read
    // deadline has just expired (408 Request Timeout) or a 431/413 is sent
    // after a bounded read, the old deadline is already in the past.
    std::chrono::steady_clock::time_point writeDeadline = std::chrono::steady_clock::now() + mOptions.ioTimeout;
    if (deadline > writeDeadline)
    {
        writeDeadline = deadline;
    }

    std::string response = "HTTP/1.1 " + std::to_string(status) + " " + ReasonPhrase(status) + "\r\n";
    response += "Content-Type: application/json\r\n";
    response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    response += "Connection: close\r\n";
    response += "Cache-Control: no-store\r\n";
    response += "X-Content-Type-Options: nosniff\r\n";
    // No Access-Control-* header on purpose: this endpoint is not for browsers.
    if (!extraHeaderLines.empty())
    {
        response += extraHeaderLines;
    }
    response += "\r\n";
    response += body;

    std::size_t offset = 0;
    while (offset < response.size())
    {
        const WaitResult wait = WaitForFd(fd, POLLOUT, writeDeadline);
        if (wait != WaitResult::kReady)
        {
            return false;
        }
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        const ssize_t sent = send(fd, response.data() + offset, response.size() - offset, flags);
        if (sent < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            {
                continue;
            }
            return false;
        }
        if (sent == 0)
        {
            return false;
        }
        offset += static_cast<std::size_t>(sent);
    }
    return true;
}

void LocalAdminHttp::HandleConnection(int clientFd)
{
    const auto deadline = std::chrono::steady_clock::now() + mOptions.ioTimeout;

    // ---- read the request head, bounded by maxHeaderBytes -----------------
    std::string buffer;
    buffer.reserve(1024);
    std::size_t headEnd = std::string::npos;
    for (;;)
    {
        headEnd = buffer.find("\r\n\r\n");
        if (headEnd != std::string::npos)
        {
            break;
        }
        if (buffer.size() >= mOptions.maxHeaderBytes)
        {
            (void) SendResponse(clientFd, 431, ErrorJson("header_too_large"), {}, deadline);
            return;
        }
        const WaitResult wait = WaitForFd(clientFd, POLLIN, deadline);
        if (wait == WaitResult::kStopped || wait == WaitResult::kError)
        {
            return;
        }
        if (wait == WaitResult::kTimeout)
        {
            (void) SendResponse(clientFd, 408, ErrorJson("request_timeout"), {}, deadline);
            return;
        }
        char chunk[4096];
        const ssize_t received = recv(clientFd, chunk, sizeof(chunk), 0);
        if (received == 0)
        {
            return;
        }
        if (received < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            {
                continue;
            }
            return;
        }
        buffer.append(chunk, static_cast<std::size_t>(received));
    }

    if (headEnd + 4 > mOptions.maxHeaderBytes)
    {
        (void) SendResponse(clientFd, 431, ErrorJson("header_too_large"), {}, deadline);
        return;
    }

    const std::string_view head(buffer.data(), headEnd);

    // ---- request line ------------------------------------------------------
    const std::size_t firstBreak = head.find("\r\n");
    const std::string_view requestLine = head.substr(0, firstBreak == std::string_view::npos ? head.size() : firstBreak);
    const std::size_t firstSpace = requestLine.find(' ');
    const std::size_t secondSpace = firstSpace == std::string_view::npos ? std::string_view::npos
                                                                         : requestLine.find(' ', firstSpace + 1);
    if (firstSpace == std::string_view::npos || secondSpace == std::string_view::npos || firstSpace == 0 ||
        secondSpace == firstSpace + 1 || secondSpace + 1 >= requestLine.size() ||
        requestLine.find(' ', secondSpace + 1) != std::string_view::npos)
    {
        (void) SendResponse(clientFd, 400, ErrorJson("malformed_request_line"), {}, deadline);
        return;
    }

    const std::string_view method  = requestLine.substr(0, firstSpace);
    const std::string_view target  = requestLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);
    const std::string_view version = requestLine.substr(secondSpace + 1);

    for (const char c : method)
    {
        if (!IsTokenChar(static_cast<unsigned char>(c)))
        {
            (void) SendResponse(clientFd, 400, ErrorJson("malformed_method"), {}, deadline);
            return;
        }
    }
    if (target.empty() || target.front() != '/')
    {
        (void) SendResponse(clientFd, 400, ErrorJson("malformed_target"), {}, deadline);
        return;
    }
    for (const char c : target)
    {
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte == 0x7f)
        {
            (void) SendResponse(clientFd, 400, ErrorJson("malformed_target"), {}, deadline);
            return;
        }
    }
    if (version != "HTTP/1.1" && version != "HTTP/1.0")
    {
        (void) SendResponse(clientFd, 400, ErrorJson("unsupported_http_version"), {}, deadline);
        return;
    }

    ParsedRequest request;
    request.method = std::string(method);
    const std::size_t questionMark = target.find('?');
    request.path  = std::string(target.substr(0, questionMark));
    request.query = questionMark == std::string_view::npos ? std::string() : std::string(target.substr(questionMark + 1));

    // ---- headers -----------------------------------------------------------
    bool hasAuthorization = false;
    std::string authorizationValue;
    bool hasTransferEncoding = false;
    std::size_t headerCount  = 0;
    std::size_t position     = firstBreak == std::string_view::npos ? head.size() : firstBreak + 2;
    while (position < head.size())
    {
        if (headerCount >= 256)
        {
            (void) SendResponse(clientFd, 431, ErrorJson("too_many_headers"), {}, deadline);
            return;
        }
        const std::size_t nextBreak = head.find("\r\n", position);
        const std::string_view line =
            head.substr(position, nextBreak == std::string_view::npos ? head.size() - position : nextBreak - position);
        position = nextBreak == std::string_view::npos ? head.size() : nextBreak + 2;
        if (line.empty())
        {
            break;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0)
        {
            (void) SendResponse(clientFd, 400, ErrorJson("malformed_header"), {}, deadline);
            return;
        }
        const std::string_view name = line.substr(0, colon);
        for (const char c : name)
        {
            if (!IsTokenChar(static_cast<unsigned char>(c)))
            {
                (void) SendResponse(clientFd, 400, ErrorJson("malformed_header"), {}, deadline);
                return;
            }
        }
        const std::string_view value = TrimOws(line.substr(colon + 1));
        for (const char c : value)
        {
            const unsigned char byte = static_cast<unsigned char>(c);
            if ((byte < 0x20 && byte != '\t') || byte == 0x7f)
            {
                (void) SendResponse(clientFd, 400, ErrorJson("malformed_header"), {}, deadline);
                return;
            }
        }
        const std::string lowerName = ToLowerAscii(name);

        if (lowerName == "authorization")
        {
            if (hasAuthorization)
            {
                (void) SendResponse(clientFd, 400, ErrorJson("duplicate_authorization"), {}, deadline);
                return;
            }
            hasAuthorization   = true;
            authorizationValue = std::string(value);
            continue;
        }
        if (lowerName == "content-length")
        {
            if (request.hasContentLength)
            {
                (void) SendResponse(clientFd, 400, ErrorJson("duplicate_content_length"), {}, deadline);
                return;
            }
            if (value.empty() || value.size() > 18)
            {
                (void) SendResponse(clientFd, 400, ErrorJson("invalid_content_length"), {}, deadline);
                return;
            }
            std::uint64_t length = 0;
            for (const char c : value)
            {
                if (c < '0' || c > '9')
                {
                    (void) SendResponse(clientFd, 400, ErrorJson("invalid_content_length"), {}, deadline);
                    return;
                }
                length = length * 10u + static_cast<std::uint64_t>(c - '0');
            }
            request.hasContentLength = true;
            request.contentLength    = length;
            continue;
        }
        if (lowerName == "content-type")
        {
            if (request.hasContentType)
            {
                (void) SendResponse(clientFd, 400, ErrorJson("duplicate_content_type"), {}, deadline);
                return;
            }
            request.hasContentType = true;
            request.contentType    = std::string(value);
            continue;
        }
        if (lowerName == "transfer-encoding")
        {
            hasTransferEncoding = true;
            continue;
        }
        ++headerCount;
    }

    mRequestCount.fetch_add(1, std::memory_order_relaxed);

    // Legacy dxh.homekit.core webapi route; deliberately unauthenticated
    // (no token / no extra validation), matching that baseline exactly.
    if (request.path == "/homekit/pin")
    {
        if (request.method != "GET")
        {
            (void) SendResponse(clientFd, 405, ErrorJson("method_not_allowed"), "Allow: GET\r\n", deadline);
            return;
        }
        const std::optional<std::string_view> routeParam = QueryParam(request.query, "route");
        std::int64_t routeNumber                         = 0;
        if (!routeParam.has_value() || !ParseGoInt(*routeParam, routeNumber))
        {
            (void) SendResponse(clientFd, 200, LegacyHomekitPinError("10002", "请求参数异常"), {}, deadline);
            return;
        }
        if (!mCallbacks.onboarding)
        {
            (void) SendResponse(clientFd, 200, LegacyHomekitPinError("10001", "PIN码信息获取失败"), {}, deadline);
            return;
        }
        const LocalAdminOnboardingOutcome outcome = mCallbacks.onboarding();
        if (!outcome.error.empty() || outcome.httpStatus < 200 || outcome.httpStatus >= 300 ||
            outcome.status.setupPin.empty() || outcome.status.setupPayload.empty())
        {
            (void) SendResponse(clientFd, 200, LegacyHomekitPinError("10001", "PIN码信息获取失败"), {}, deadline);
            return;
        }
        JsonValue data = JsonValue::MakeObject();
        data.Set("route", routeNumber);
        data.Set("PIN", outcome.status.setupPin);
        data.Set("QR", outcome.status.setupPayload);
        data.Set("isBind", outcome.status.commissioned);
        JsonValue root = JsonValue::MakeObject();
        root.Set("code", "10000");
        root.Set("message", "操作成功");
        root.Set("data", std::move(data));
        (void) SendResponse(clientFd, 200, root.Serialize(), {}, deadline);
        return;
    }

    // ---- authentication: every route, before any routing information ------
    bool hasBearer = false;
    std::string presentedToken;
    if (hasAuthorization)
    {
        const std::string_view credential = authorizationValue;
        if (credential.size() >= 7 && ToLowerAscii(credential.substr(0, 7)) == "bearer ")
        {
            hasBearer      = true;
            presentedToken = std::string(TrimOws(credential.substr(7)));
        }
    }
    // When no bearer token is configured the server runs unauthenticated
    // (matching the dxh.homekit.core baseline).  Otherwise every request must
    // carry a valid Authorization: Bearer <token> header.
    if (!mOptions.bearerToken.empty())
    {
        // The comparison always runs over the configured token length so an
        // absent header is not distinguishable by an early return.
        const bool tokenMatches = ConstantTimeEquals(presentedToken, mOptions.bearerToken);
        if (!hasBearer || !tokenMatches)
        {
            DXH_LOG_WARN("admin-http: unauthorized request rejected");
            (void) SendResponse(clientFd, 401, ErrorJson("unauthorized"), "WWW-Authenticate: Bearer\r\n", deadline);
            return;
        }
    }

    // ---- routing -----------------------------------------------------------
    const std::string & path = request.path;
    const bool isHealth      = path == "/health";
    const bool isStatus      = path == "/api/status";
    const bool isCommissioningWindow = path == "/matter/commissioning-window";
    const bool isOnboarding  = path == "/matter/onboarding";
    const bool isFabrics      = path == "/matter/fabrics";
    const bool isFabricRemove = path == "/matter/fabrics/remove";
    const bool isFactoryReset = path == "/matter/factory-reset";

    if (!isHealth && !isStatus && !isCommissioningWindow && !isOnboarding && !isFabrics && !isFabricRemove &&
        !isFactoryReset)
    {
        (void) SendResponse(clientFd, 404, ErrorJson("not_found"), {}, deadline);
        return;
    }

    const bool isPost        = request.method == "POST";
    const bool getOnly       = isHealth || isStatus || isOnboarding || isFabrics;
    const bool postOnly      = isFabricRemove || isFactoryReset;
    const bool methodAllowed = getOnly ? request.method == "GET" : (postOnly ? isPost : (request.method == "GET" || isPost));
    if (!methodAllowed)
    {
        std::string allow;
        if (isCommissioningWindow)
        {
            allow = "Allow: GET, POST\r\n";
        }
        else if (postOnly)
        {
            allow = "Allow: POST\r\n";
        }
        else
        {
            allow = "Allow: GET\r\n";
        }
        (void) SendResponse(clientFd, 405, ErrorJson("method_not_allowed"), std::move(allow), deadline);
        return;
    }

    if (hasTransferEncoding)
    {
        // Chunked request bodies are not supported (and must not be guessed).
        (void) SendResponse(clientFd, 400, ErrorJson("unsupported_transfer_encoding"), {}, deadline);
        return;
    }

    if (request.hasContentLength && request.contentLength > mOptions.maxBodyBytes)
    {
        (void) SendResponse(clientFd, 413, ErrorJson("body_too_large"), {}, deadline);
        return;
    }
    if (!isPost && request.hasContentLength && request.contentLength > 0)
    {
        (void) SendResponse(clientFd, 400, ErrorJson("unexpected_body"), {}, deadline);
        return;
    }

    if (isPost && (!request.hasContentType || !IsJsonContentType(request.contentType)))
    {
        (void) SendResponse(clientFd, 415, ErrorJson("unsupported_media_type"), {}, deadline);
        return;
    }

    // ---- body --------------------------------------------------------------
    const std::size_t bodyOffset = headEnd + 4;
    const std::size_t wanted     = request.hasContentLength ? static_cast<std::size_t>(request.contentLength) : 0;
    std::size_t available        = buffer.size() - bodyOffset;
    while (available < wanted)
    {
        const WaitResult wait = WaitForFd(clientFd, POLLIN, deadline);
        if (wait == WaitResult::kStopped || wait == WaitResult::kError)
        {
            return;
        }
        if (wait == WaitResult::kTimeout)
        {
            (void) SendResponse(clientFd, 408, ErrorJson("request_timeout"), {}, deadline);
            return;
        }
        char chunk[4096];
        const std::size_t want = std::min(sizeof(chunk), wanted - available);
        const ssize_t received = recv(clientFd, chunk, want, 0);
        if (received == 0)
        {
            return;
        }
        if (received < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            {
                continue;
            }
            return;
        }
        buffer.append(chunk, static_cast<std::size_t>(received));
        available = buffer.size() - bodyOffset;
    }
    if (wanted > 0)
    {
        request.body = buffer.substr(bodyOffset, wanted);
    }

    // ---- dispatch ----------------------------------------------------------
    if (isHealth)
    {
        const auto now = std::chrono::steady_clock::now();
        const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - mStartedAt).count();
        (void) SendResponse(clientFd, 200,
                           HealthJson(mOptions.serviceName, mOptions.serviceVersion,
                                      uptime <= 0 ? 0u : static_cast<std::uint64_t>(uptime)),
                           {}, deadline);
        return;
    }

    if (isStatus)
    {
        if (!mCallbacks.status)
        {
            (void) SendResponse(clientFd, 503, ErrorJson("unavailable"), {}, deadline);
            return;
        }
        const LocalAdminStatus status = mCallbacks.status();
        const auto now                = std::chrono::steady_clock::now();
        const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - mStartedAt).count();
        (void) SendResponse(clientFd, 200,
                           StatusJson(status, mOptions.serviceName, mOptions.serviceVersion,
                                      uptime <= 0 ? 0u : static_cast<std::uint64_t>(uptime), mOptions.bindAddress,
                                      mBoundPort.load(), mRequestCount.load()),
                           {}, deadline);
        return;
    }

    if (isOnboarding)
    {
        if (!mCallbacks.onboarding)
        {
            (void) SendResponse(clientFd, 503, ErrorJson("unavailable"), {}, deadline);
            return;
        }
        const LocalAdminOnboardingOutcome outcome = mCallbacks.onboarding();
        const JsonValue onboarding                = OnboardingJson(outcome.status);
        if (outcome.error.empty() && outcome.httpStatus >= 200 && outcome.httpStatus < 300)
        {
            JsonValue success = onboarding;
            if (!outcome.detail.empty())
            {
                success.Set("detail", outcome.detail);
            }
            (void) SendResponse(clientFd, outcome.httpStatus, success.Serialize(), {}, deadline);
            return;
        }
        JsonValue error = JsonValue::MakeObject();
        error.Set("ok", false);
        error.Set("error", outcome.error.empty() ? std::string("error") : outcome.error);
        if (!outcome.detail.empty())
        {
            error.Set("detail", outcome.detail);
        }
        error.Set("onboarding", onboarding);
        (void) SendResponse(clientFd, outcome.httpStatus >= 400 ? outcome.httpStatus : 500, error.Serialize(), {}, deadline);
        return;
    }

    if (isFabrics)
    {
        if (!mCallbacks.fabrics)
        {
            (void) SendResponse(clientFd, 503, ErrorJson("unavailable"), {}, deadline);
            return;
        }
        const LocalAdminFabricsOutcome outcome = mCallbacks.fabrics();
        if (outcome.error.empty() && outcome.httpStatus >= 200 && outcome.httpStatus < 300)
        {
            JsonValue root = FabricsJson(outcome);
            if (!outcome.detail.empty())
            {
                root.Set("detail", outcome.detail);
            }
            (void) SendResponse(clientFd, outcome.httpStatus, root.Serialize(), {}, deadline);
            return;
        }
        JsonValue error = JsonValue::MakeObject();
        error.Set("ok", false);
        error.Set("error", outcome.error.empty() ? std::string("error") : outcome.error);
        if (!outcome.detail.empty())
        {
            error.Set("detail", outcome.detail);
        }
        (void) SendResponse(clientFd, outcome.httpStatus >= 400 ? outcome.httpStatus : 500, error.Serialize(), {}, deadline);
        return;
    }

    if (isFabricRemove)
    {
        std::string parseError;
        const std::optional<LocalAdminFabricRemoveRequest> fabricRequest =
            ParseFabricRemoveRequest(request.body, &parseError);
        if (!fabricRequest.has_value())
        {
            (void) SendResponse(clientFd, 400, ErrorJson(parseError), {}, deadline);
            return;
        }
        if (!mCallbacks.fabricRemove)
        {
            (void) SendResponse(clientFd, 503, ErrorJson("unavailable"), {}, deadline);
            return;
        }
        const LocalAdminFabricRemoveOutcome outcome = mCallbacks.fabricRemove(*fabricRequest);
        if (outcome.error.empty() && outcome.httpStatus >= 200 && outcome.httpStatus < 300)
        {
            JsonValue success = JsonValue::MakeObject();
            success.Set("ok", true);
            success.Set("removed", outcome.removed);
            success.Set("fabricIndex", static_cast<std::uint64_t>(outcome.fabricIndex));
            success.Set("remainingFabricCount", static_cast<std::uint64_t>(outcome.remainingFabricCount));
            if (!outcome.detail.empty())
            {
                success.Set("detail", outcome.detail);
            }
            (void) SendResponse(clientFd, outcome.httpStatus, success.Serialize(), {}, deadline);
            return;
        }
        JsonValue error = JsonValue::MakeObject();
        error.Set("ok", false);
        error.Set("fabricIndex", static_cast<std::uint64_t>(fabricRequest->fabricIndex));
        error.Set("error", outcome.error.empty() ? std::string("error") : outcome.error);
        if (!outcome.detail.empty())
        {
            error.Set("detail", outcome.detail);
        }
        error.Set("remainingFabricCount", static_cast<std::uint64_t>(outcome.remainingFabricCount));
        (void) SendResponse(clientFd, outcome.httpStatus >= 400 ? outcome.httpStatus : 500, error.Serialize(), {}, deadline);
        return;
    }

    if (isFactoryReset)
    {
        std::string parseError;
        const std::optional<LocalAdminFactoryResetRequest> resetRequest = ParseFactoryResetRequest(request.body, &parseError);
        if (!resetRequest.has_value())
        {
            (void) SendResponse(clientFd, 400, ErrorJson(parseError), {}, deadline);
            return;
        }
        if (!mCallbacks.factoryReset)
        {
            (void) SendResponse(clientFd, 503, ErrorJson("unavailable"), {}, deadline);
            return;
        }
        const LocalAdminFactoryResetOutcome outcome = mCallbacks.factoryReset();
        if (outcome.error.empty() && outcome.httpStatus >= 200 && outcome.httpStatus < 300)
        {
            JsonValue success = JsonValue::MakeObject();
            success.Set("ok", true);
            success.Set("scheduled", outcome.scheduled);
            success.Set("fabricTableCleared", outcome.fabricTableCleared);
            success.Set("fabricCount", static_cast<std::uint64_t>(outcome.fabricCount));
            if (!outcome.scope.empty())
            {
                success.Set("scope", outcome.scope);
            }
            if (!outcome.detail.empty())
            {
                success.Set("detail", outcome.detail);
            }
            (void) SendResponse(clientFd, outcome.httpStatus, success.Serialize(), {}, deadline);
            return;
        }
        JsonValue error = JsonValue::MakeObject();
        error.Set("ok", false);
        error.Set("error", outcome.error.empty() ? std::string("error") : outcome.error);
        if (!outcome.detail.empty())
        {
            error.Set("detail", outcome.detail);
        }
        error.Set("scheduled", outcome.scheduled);
        error.Set("fabricTableCleared", outcome.fabricTableCleared);
        (void) SendResponse(clientFd, outcome.httpStatus >= 400 ? outcome.httpStatus : 500, error.Serialize(), {}, deadline);
        return;
    }

    // /matter/commissioning-window
    if (request.method == "GET")
    {
        if (!mCallbacks.commissioningStatus)
        {
            (void) SendResponse(clientFd, 503, ErrorJson("unavailable"), {}, deadline);
            return;
        }
        const LocalAdminCommissioningOutcome outcome = mCallbacks.commissioningStatus();
        if (outcome.error.empty() && outcome.httpStatus == 200)
        {
            (void) SendResponse(clientFd, 200, WindowJson(outcome.status).Serialize(), {}, deadline);
            return;
        }
        JsonValue error = JsonValue::MakeObject();
        error.Set("ok", false);
        error.Set("error", outcome.error.empty() ? std::string("error") : outcome.error);
        if (!outcome.detail.empty())
        {
            error.Set("detail", outcome.detail);
        }
        error.Set("window", WindowJson(outcome.status));
        (void) SendResponse(clientFd, outcome.httpStatus == 200 ? 500 : outcome.httpStatus, error.Serialize(), {}, deadline);
        return;
    }

    std::string parseError;
    const std::optional<LocalAdminCommissioningRequest> commissioningRequest =
        ParseCommissioningRequest(request.body, &parseError);
    if (!commissioningRequest.has_value())
    {
        (void) SendResponse(clientFd, 400, ErrorJson(parseError), {}, deadline);
        return;
    }
    if (!mCallbacks.commissioningAction)
    {
        (void) SendResponse(clientFd, 503, ErrorJson("unavailable"), {}, deadline);
        return;
    }

    const LocalAdminCommissioningOutcome outcome = mCallbacks.commissioningAction(*commissioningRequest);
    const char * actionName =
        commissioningRequest->action == LocalAdminCommissioningRequest::Action::kOpen ? "open" : "close";
    if (outcome.error.empty() && outcome.httpStatus == 200)
    {
        JsonValue success = JsonValue::MakeObject();
        success.Set("ok", true);
        success.Set("action", actionName);
        success.Set("window", WindowJson(outcome.status));
        (void) SendResponse(clientFd, 200, success.Serialize(), {}, deadline);
        return;
    }
    JsonValue error = JsonValue::MakeObject();
    error.Set("ok", false);
    error.Set("action", actionName);
    error.Set("error", outcome.error.empty() ? std::string("error") : outcome.error);
    if (!outcome.detail.empty())
    {
        error.Set("detail", outcome.detail);
    }
    error.Set("window", WindowJson(outcome.status));
    (void) SendResponse(clientFd, outcome.httpStatus == 200 ? 500 : outcome.httpStatus, error.Serialize(), {}, deadline);
}

} // namespace dxh::app
