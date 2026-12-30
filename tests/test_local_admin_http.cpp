/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the local admin HTTP server (src/app/LocalAdminHttp.*).
 * No connectedhomeip / OpenSSL / sqlite dependency is needed.
 *
 * Build (macOS or Linux):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_local_admin_http.cpp src/app/LocalAdminHttp.cpp \
 *       src/duwi/JsonValue.cpp -pthread \
 *       -o out/tests/dxh-local-admin-http-tests
 *   out/tests/dxh-local-admin-http-tests
 *
 * or run tests/run_local_admin_http_test.sh.
 *
 * Covered:
 *   * Start() with an empty bearer token runs unauthenticated (no auth
 *     required on any route).
 *   * loopback bind/start/stop/restart; Stop() wakes a blocked request read.
 *   * no Authorization / wrong token / non-Bearer scheme -> 401 and the
 *     callbacks are never invoked; legacy /homekit/pin contract; unknown route -> 404;
 *     wrong method -> 405; no CORS headers.
 *   * authenticated GET /health and GET /api/status -> 200 with the expected
 *     JSON; commissioning-window GET/POST routing and JSON shape.
 *   * GET /matter/onboarding payload/window honesty, GET /matter/fabrics,
 *     POST /matter/fabrics/remove + POST /matter/factory-reset confirmation
 *     phrase enforcement (400 and no callback on missing/wrong confirmation).
 *   * max header/body limits (431 / 413), malformed requests (400), wrong
 *     content type (415); the server recovers for the next connection.
 *   * request read timeout (408) and client disconnect mid-request do not
 *     stop subsequent requests.
 *   * pure request parsing and commissioning window state-name mapping.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "app/LocalAdminHttp.h"
#include "duwi/JsonValue.h"

namespace {

int gChecks   = 0;
int gFailures = 0;

void Check(bool condition, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!condition)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)

using dxh::app::CommissioningWindowState;
using dxh::app::CommissioningWindowStateName;
using dxh::app::LocalAdminCallbacks;
using dxh::app::LocalAdminCommissioningOutcome;
using dxh::app::LocalAdminCommissioningRequest;
using dxh::app::LocalAdminCommissioningStatus;
using dxh::app::LocalAdminFabricInfo;
using dxh::app::LocalAdminFabricRemoveOutcome;
using dxh::app::LocalAdminFabricRemoveRequest;
using dxh::app::LocalAdminFabricsOutcome;
using dxh::app::LocalAdminFactoryResetOutcome;
using dxh::app::LocalAdminHttp;
using dxh::app::LocalAdminHttpOptions;
using dxh::app::LocalAdminOnboardingOutcome;
using dxh::app::LocalAdminStatus;
using dxh::duwi::JsonValue;

constexpr const char * kToken = "unit-test-bearer-token-0123456789-abcdef";

std::string ToLower(std::string value)
{
    for (char & c : value)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return value;
}

int ConnectLoopback(std::uint16_t port)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return -1;
    }
    struct timeval timeout;
    timeout.tv_sec  = 10;
    timeout.tv_usec = 0;
    (void) setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void) setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    struct sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family      = AF_INET;
    address.sin_port        = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) != 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

bool SendAll(int fd, std::string_view data)
{
    std::size_t offset = 0;
    while (offset < data.size())
    {
        const ssize_t sent = send(fd, data.data() + offset, data.size() - offset, 0);
        if (sent < 0)
        {
            if (errno == EINTR)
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

std::string ReadAll(int fd)
{
    std::string output;
    char buffer[4096];
    for (;;)
    {
        const ssize_t received = recv(fd, buffer, sizeof(buffer), 0);
        if (received == 0)
        {
            break;
        }
        if (received < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }
        output.append(buffer, static_cast<std::size_t>(received));
    }
    return output;
}

struct HttpResponse
{
    int status = 0;
    std::string headerBlock; // lowercased "HTTP/1.1 200 OK\r\n..." (without the final CRLFCRLF)
    std::string body;
    std::string raw;
};

HttpResponse ParseResponse(const std::string & raw)
{
    HttpResponse response;
    response.raw = raw;
    const std::size_t split = raw.find("\r\n\r\n");
    if (split == std::string::npos)
    {
        return response;
    }
    response.headerBlock = ToLower(raw.substr(0, split));
    response.body        = raw.substr(split + 4);
    const std::size_t lineEnd = response.headerBlock.find("\r\n");
    const std::string firstLine = response.headerBlock.substr(0, lineEnd);
    const std::size_t space     = firstLine.find(' ');
    if (space != std::string::npos)
    {
        response.status = std::atoi(firstLine.c_str() + space + 1);
    }
    return response;
}

HttpResponse RawRequest(std::uint16_t port, const std::string & request)
{
    const int fd = ConnectLoopback(port);
    CHECK(fd >= 0);
    if (fd < 0)
    {
        return HttpResponse{};
    }
    CHECK(SendAll(fd, request));
    const std::string raw = ReadAll(fd);
    close(fd);
    return ParseResponse(raw);
}

std::string Bearer(const std::string & token)
{
    return "Authorization: Bearer " + token + "\r\n";
}

std::string GetRequest(const std::string & path, const std::string & authorizationHeaderLine = std::string())
{
    std::string request = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    request += authorizationHeaderLine;
    request += "\r\n";
    return request;
}

std::string PostJsonRequest(const std::string & path, const std::string & body,
                            const std::string & authorizationHeaderLine, const std::string & contentType = "application/json")
{
    std::string request = "POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    request += authorizationHeaderLine;
    if (!contentType.empty())
    {
        request += "Content-Type: " + contentType + "\r\n";
    }
    request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    request += "\r\n";
    request += body;
    return request;
}

bool HasCorsHeader(const HttpResponse & response)
{
    return response.headerBlock.find("access-control-") != std::string::npos;
}

std::optional<JsonValue> ParseJson(const HttpResponse & response)
{
    std::string error;
    std::optional<JsonValue> parsed = JsonValue::Parse(response.body, &error);
    CHECK(parsed.has_value());
    if (parsed.has_value())
    {
        CHECK(parsed->IsObject());
    }
    return parsed;
}

std::uint16_t AcquireFreeLoopbackPort()
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return 0;
    }
    int one = 1;
    (void) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = 0;
    if (bind(fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) != 0)
    {
        close(fd);
        return 0;
    }
    socklen_t length = sizeof(address);
    if (getsockname(fd, reinterpret_cast<struct sockaddr *>(&address), &length) != 0)
    {
        close(fd);
        return 0;
    }
    const std::uint16_t port = ntohs(address.sin_port);
    close(fd);
    return port;
}

// ---------------------------------------------------------------------------
// Test 1: empty bearer token → unauthenticated mode (dxh.homekit.core baseline).
// ---------------------------------------------------------------------------
void TestNoTokenStartsWithoutAuth()
{
    const std::uint16_t freePort = AcquireFreeLoopbackPort();
    CHECK(freePort != 0);

    LocalAdminHttpOptions options;
    options.port = freePort;
    options.bearerToken.clear(); // no token: unauthenticated mode (dxh.homekit.core baseline)
    LocalAdminHttp server(options, LocalAdminCallbacks{});
    CHECK(server.Start());
    CHECK(server.IsRunning());
    CHECK(server.BoundPort() == freePort);

    // GET /health without any Authorization header must succeed (200).
    const HttpResponse response = RawRequest(freePort, GetRequest("/health"));
    CHECK(response.status == 200);
    const auto json = ParseJson(response);
    CHECK(json.has_value());
    if (json.has_value())
    {
        CHECK(json->Find("status") != nullptr);
    }

    server.Stop();
    CHECK(!server.IsRunning());
}

// ---------------------------------------------------------------------------
// Test 2: auth boundary, routes and JSON shape.
// ---------------------------------------------------------------------------
void TestAuthRoutesAndStatus()
{
    std::atomic<int> statusCalls{ 0 };
    std::atomic<int> commissioningQueryCalls{ 0 };
    std::atomic<int> commissioningActionCalls{ 0 };
    std::atomic<std::uint32_t> lastTimeoutSeconds{ 0 };
    std::atomic<int> lastAction{ -1 };
    std::atomic<bool> windowOpen{ false };
    std::atomic<int> onboardingCalls{ 0 };
    std::atomic<int> fabricsCalls{ 0 };
    std::atomic<int> fabricRemoveCalls{ 0 };
    std::atomic<int> factoryResetCalls{ 0 };
    std::atomic<unsigned> lastRemovedFabric{ 0 };

    LocalAdminCallbacks callbacks;
    callbacks.status = [&]() {
        statusCalls.fetch_add(1);
        LocalAdminStatus status;
        status.hostInitialized          = true;
        status.hostSynced               = true;
        status.hostEpoch                = "test-epoch";
        status.snapshotRevision         = 42;
        status.records                  = 5;
        status.presentRecords           = 4;
        status.pendingRecords           = 1;
        status.persistencePending       = true;
        status.pendingCommands          = 2;
        status.rpsStarted               = true;
        status.rpsRunning               = false;
        status.rpsBound                 = true;
        status.pendingRpsEvents         = 3;
        status.lanStarted               = true;
        status.lanRunning               = true;
        status.lanBoundPort             = 54321;
        status.pendingLanEvents         = 4;
        status.lanLastError             = "sentinel-lan-error";
        status.matterInitialized        = true;
        status.matterAdded              = 7;
        status.matterUpdated            = 8;
        status.matterRemoved            = 9;
        status.matterUnchanged          = 10;
        status.matterUnsupported        = 11;
        status.matterSkippedUnpublishable = 12;
        status.matterStale              = 13;
        status.matterFailed             = 14;
        status.otaEnabled               = true;
        status.otaAction                = "boot_trial";
        status.otaReleaseId             = "1.2.3-deadbeefdeadbeef";
        status.otaTrialBootCount        = 2;
        status.otaConfirmationPending   = true;
        return status;
    };
    callbacks.commissioningStatus = [&]() {
        commissioningQueryCalls.fetch_add(1);
        LocalAdminCommissioningOutcome outcome;
        outcome.status.available         = true;
        outcome.status.open              = windowOpen.load();
        outcome.status.state =
            windowOpen.load() ? CommissioningWindowState::kBasicWindowOpen : CommissioningWindowState::kWindowNotOpen;
        outcome.status.minTimeoutSeconds = 180;
        outcome.status.maxTimeoutSeconds = 900;
        return outcome;
    };
    callbacks.commissioningAction = [&](const LocalAdminCommissioningRequest & request) {
        commissioningActionCalls.fetch_add(1);
        lastAction.store(static_cast<int>(request.action));
        lastTimeoutSeconds.store(request.timeoutSeconds);
        LocalAdminCommissioningOutcome outcome;
        outcome.status.available         = true;
        outcome.status.minTimeoutSeconds = 180;
        outcome.status.maxTimeoutSeconds = 900;
        // The real MatterAdmin applies the SDK's Min/MaxCommissioningTimeout;
        // this fake mirrors those bounds so HTTP error propagation is covered.
        if (request.action == LocalAdminCommissioningRequest::Action::kOpen &&
            (request.timeoutSeconds < 180 || request.timeoutSeconds > 900))
        {
            outcome.httpStatus = 400;
            outcome.error      = "invalid_timeout";
            outcome.detail     = "timeoutSeconds must be between 180 and 900";
            return outcome;
        }
        if (request.action == LocalAdminCommissioningRequest::Action::kOpen)
        {
            windowOpen.store(true);
            outcome.status.open  = true;
            outcome.status.state = CommissioningWindowState::kBasicWindowOpen;
        }
        else
        {
            windowOpen.store(false);
            outcome.status.open  = false;
            outcome.status.state = CommissioningWindowState::kWindowNotOpen;
        }
        return outcome;
    };
    callbacks.onboarding = [&]() {
        onboardingCalls.fetch_add(1);
        LocalAdminOnboardingOutcome outcome;
        outcome.status.payloadAvailable  = true;
        outcome.status.windowOpen        = windowOpen.load();
        outcome.status.usable            = windowOpen.load();
        outcome.status.windowState =
            windowOpen.load() ? CommissioningWindowState::kBasicWindowOpen : CommissioningWindowState::kWindowNotOpen;
        outcome.status.commissioned      = true;
        outcome.status.fabricCount       = 1;
        outcome.status.setupPayload      = "MT:-FIELD-TEST-PAYLOAD";
        outcome.status.setupPin          = "24366135";
        outcome.status.manualPairingCode = "10054912339";
        outcome.status.discriminator     = 1234;
        outcome.status.vendorId          = 65521;
        outcome.status.productId         = 32769;
        outcome.status.commissioningFlow = "standard";
        if (!windowOpen.load())
        {
            outcome.status.reason = "commissioning_window_not_open";
        }
        return outcome;
    };
    callbacks.fabrics = [&]() {
        fabricsCalls.fetch_add(1);
        LocalAdminFabricsOutcome outcome;
        outcome.fabricCount = 1;
        LocalAdminFabricInfo fabric;
        fabric.fabricIndex        = 1;
        fabric.fabricId           = "1111222233334444";
        fabric.nodeId             = "1234567890";
        fabric.compressedFabricId = "987654321";
        fabric.vendorId           = 65521;
        fabric.label              = "Test Fabric";
        outcome.fabrics.push_back(fabric);
        return outcome;
    };
    callbacks.fabricRemove = [&](const LocalAdminFabricRemoveRequest & request) {
        fabricRemoveCalls.fetch_add(1);
        lastRemovedFabric.store(request.fabricIndex);
        LocalAdminFabricRemoveOutcome outcome;
        outcome.fabricIndex = request.fabricIndex;
        if (request.fabricIndex != 1)
        {
            outcome.httpStatus = 404;
            outcome.error      = "fabric_not_found";
            outcome.detail     = "fabric index not found";
            return outcome;
        }
        outcome.removed              = true;
        outcome.remainingFabricCount = 0;
        return outcome;
    };
    callbacks.factoryReset = [&]() {
        factoryResetCalls.fetch_add(1);
        LocalAdminFactoryResetOutcome outcome;
        outcome.httpStatus        = 202;
        outcome.scheduled         = true;
        outcome.fabricTableCleared = true;
        outcome.fabricCount       = 0;
        outcome.scope             = "matter-sdk-fabric-table";
        return outcome;
    };

    LocalAdminHttpOptions options;
    options.port           = 0;
    options.bearerToken    = kToken;
    options.serviceName    = "unit-test-service";
    options.serviceVersion = "9.9.9-test";
    LocalAdminHttp server(options, std::move(callbacks));
    CHECK(server.Start());
    CHECK(server.IsRunning());
    const std::uint16_t port = server.BoundPort();
    CHECK(port != 0);
    CHECK(server.BindAddress() == "127.0.0.1");

    // ---- unauthenticated: 401 everywhere, callbacks not invoked ----------
    HttpResponse response = RawRequest(port, GetRequest("/health"));
    CHECK(response.status == 401);
    CHECK(response.body.find("unauthorized") != std::string::npos);
    CHECK(response.headerBlock.find("www-authenticate: bearer") != std::string::npos);
    CHECK(!HasCorsHeader(response));

    response = RawRequest(port, GetRequest("/api/status"));
    CHECK(response.status == 401);
    CHECK(statusCalls.load() == 0);

    response = RawRequest(port, GetRequest("/health", Bearer("wrong-token")));
    CHECK(response.status == 401);

    response = RawRequest(port, GetRequest("/health", "Authorization: Basic dXNlcjpwYXNz\r\n"));
    CHECK(response.status == 401);

    response = RawRequest(port, GetRequest("/health", "Authorization: Bearer\r\n"));
    CHECK(response.status == 401);

    response = RawRequest(port, GetRequest("/health", "Authorization: Bearer " + std::string(kToken) + "X\r\n"));
    CHECK(response.status == 401);

    response = RawRequest(port, GetRequest("/health", "Authorization: Bearer  \r\n"));
    CHECK(response.status == 401);

    // Unauthenticated POST must not reach the commissioning callback either.
    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window", "{\"action\":\"open\",\"timeoutSeconds\":300}", ""));
    CHECK(response.status == 401);
    CHECK(commissioningActionCalls.load() == 0);

    // Legacy /homekit/pin is unauthenticated (dxh.homekit.core contract).
    response = RawRequest(port, GetRequest("/homekit/pin"));
    CHECK(response.status == 200);
    {
        const auto json = ParseJson(response);
        CHECK(json.has_value());
        if (json.has_value())
        {
            CHECK((*json)["code"].AsString() == "10002");
            CHECK((*json)["message"].AsString() == "请求参数异常");
        }
    }

    // ---- authenticated reads ----------------------------------------------
    const std::string bearer = Bearer(kToken);
    const std::uint64_t beforeHealth = server.RequestCount();
    response = RawRequest(port, GetRequest("/health", bearer));
    CHECK(response.status == 200);
    CHECK(server.RequestCount() == beforeHealth + 1);
    CHECK(!HasCorsHeader(response));
    CHECK(response.headerBlock.find("content-type: application/json") != std::string::npos);
    CHECK(response.headerBlock.find("connection: close") != std::string::npos);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["status"].AsString() == "ok");
            CHECK((*json)["service"].AsString() == "unit-test-service");
            CHECK((*json)["version"].AsString() == "9.9.9-test");
            CHECK((*json)["apiVersion"].AsInt64() == 1);
        }
    }

    // Case-insensitive Bearer scheme and optional surrounding OWS.
    response = RawRequest(port, GetRequest("/health", "Authorization: bearer " + std::string(kToken) + "\r\n"));
    CHECK(response.status == 200);

    response = RawRequest(port, GetRequest("/api/status", bearer));
    CHECK(response.status == 200);
    CHECK(statusCalls.load() == 1);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            const JsonValue & host = (*json)["host"];
            CHECK(host["initialized"].AsBool());
            CHECK(host["synced"].AsBool());
            CHECK(host["hostEpoch"].AsString() == "test-epoch");
            CHECK(host["snapshotRevision"].AsInt64() == 42);
            CHECK(host["records"].AsInt64() == 5);
            CHECK(host["presentRecords"].AsInt64() == 4);
            CHECK(host["pendingRecords"].AsInt64() == 1);
            CHECK(host["persistencePending"].AsBool());
            CHECK(host["pendingCommands"].AsInt64() == 2);
            CHECK(host["rps"]["started"].AsBool());
            CHECK(!host["rps"]["running"].AsBool());
            CHECK(host["rps"]["bound"].AsBool());
            CHECK(host["rps"]["pendingEvents"].AsInt64() == 3);
            CHECK(host["lan"]["started"].AsBool());
            CHECK(host["lan"]["running"].AsBool());
            CHECK(host["lan"]["boundPort"].AsInt64() == 54321);
            CHECK(host["lan"]["pendingEvents"].AsInt64() == 4);
            CHECK(host["lan"]["lastError"].AsString() == "sentinel-lan-error");

            const JsonValue & matter = (*json)["matter"];
            CHECK(matter["initialized"].AsBool());
            CHECK(matter["added"].AsInt64() == 7);
            CHECK(matter["updated"].AsInt64() == 8);
            CHECK(matter["removed"].AsInt64() == 9);
            CHECK(matter["unchanged"].AsInt64() == 10);
            CHECK(matter["unsupported"].AsInt64() == 11);
            CHECK(matter["skippedUnpublishable"].AsInt64() == 12);
            CHECK(matter["stale"].AsInt64() == 13);
            CHECK(matter["failed"].AsInt64() == 14);

            const JsonValue & ota = (*json)["ota"];
            CHECK(ota["enabled"].AsBool());
            CHECK(ota["action"].AsString() == "boot_trial");
            CHECK(ota["releaseId"].AsString() == "1.2.3-deadbeefdeadbeef");
            CHECK(ota["trialBootCount"].AsInt64() == 2);
            CHECK(ota["confirmationPending"].AsBool());

            CHECK((*json)["http"]["bindAddress"].AsString() == "127.0.0.1");
            CHECK((*json)["http"]["port"].AsInt64() == static_cast<std::int64_t>(port));
            CHECK((*json)["http"]["requests"].AsInt64() >= 1);
        }
    }

    // ---- legacy /homekit/pin contract -------------------------------------
    response = RawRequest(port, GetRequest("/homekit/pin?route=1", bearer));
    CHECK(response.status == 200);
    {
        const auto json = ParseJson(response);
        CHECK(json.has_value());
        if (json.has_value())
        {
            CHECK((*json)["code"].AsString() == "10000");
            CHECK((*json)["message"].AsString() == "操作成功");
            const JsonValue & data = (*json)["data"];
            CHECK(data["route"].AsInt64() == 1);
            CHECK(data["PIN"].AsString() == "24366135");
            CHECK(data["QR"].AsString() == "MT:-FIELD-TEST-PAYLOAD");
            CHECK(data["isBind"].AsBool());
        }
    }
    response = RawRequest(port, GetRequest("/homekit/pin?route=abc", bearer));
    CHECK(response.status == 200);
    {
        const auto json = ParseJson(response);
        CHECK(json.has_value());
        if (json.has_value())
        {
            CHECK((*json)["code"].AsString() == "10002");
            CHECK((*json)["message"].AsString() == "请求参数异常");
        }
    }

    // ---- 404 / 405 / no CORS ---------------------------------------------
    response = RawRequest(port, GetRequest("/nonexistent", bearer));
    CHECK(response.status == 404);

    response = RawRequest(port, GetRequest("/api/status/extra", bearer));
    CHECK(response.status == 404);

    response = RawRequest(port, "POST /health HTTP/1.1\r\nHost: x\r\n" + bearer + "Content-Length: 0\r\n\r\n");
    CHECK(response.status == 405);
    CHECK(response.headerBlock.find("allow: get") != std::string::npos);
    CHECK(!HasCorsHeader(response));

    response = RawRequest(port, "OPTIONS /health HTTP/1.1\r\nHost: x\r\n" + bearer + "\r\n");
    CHECK(response.status == 405);
    CHECK(!HasCorsHeader(response));

    response = RawRequest(port, "DELETE /api/status HTTP/1.1\r\nHost: x\r\n" + bearer + "\r\n");
    CHECK(response.status == 405);

    // ---- commissioning-window GET and POST --------------------------------
    response = RawRequest(port, GetRequest("/matter/commissioning-window", bearer));
    CHECK(response.status == 200);
    CHECK(commissioningQueryCalls.load() == 1);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["available"].AsBool());
            CHECK(!(*json)["open"].AsBool());
            CHECK((*json)["windowStatus"].AsString() == "window_not_open");
            CHECK((*json)["minTimeoutSeconds"].AsInt64() == 180);
            CHECK((*json)["maxTimeoutSeconds"].AsInt64() == 900);
        }
    }

    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window",
                                                "{\"action\":\"open\",\"timeoutSeconds\":300}", bearer));
    CHECK(response.status == 200);
    CHECK(commissioningActionCalls.load() == 1);
    CHECK(lastAction.load() == static_cast<int>(LocalAdminCommissioningRequest::Action::kOpen));
    CHECK(lastTimeoutSeconds.load() == 300);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["ok"].AsBool());
            CHECK((*json)["action"].AsString() == "open");
            CHECK((*json)["window"]["available"].AsBool());
            CHECK((*json)["window"]["open"].AsBool());
            CHECK((*json)["window"]["windowStatus"].AsString() == "basic_window_open");
        }
    }

    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window", "{\"action\":\"close\"}", bearer));
    CHECK(response.status == 200);
    CHECK(commissioningActionCalls.load() == 2);
    CHECK(lastAction.load() == static_cast<int>(LocalAdminCommissioningRequest::Action::kClose));
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["ok"].AsBool());
            CHECK((*json)["action"].AsString() == "close");
            CHECK(!(*json)["window"]["open"].AsBool());
        }
    }

    // Invalid JSON and wrong content type never reach the action callback.
    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window", "not json", bearer));
    CHECK(response.status == 400);
    CHECK(commissioningActionCalls.load() == 2);

    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window",
                                                "{\"action\":\"open\",\"timeoutSeconds\":300}", bearer, "text/plain"));
    CHECK(response.status == 415);
    CHECK(commissioningActionCalls.load() == 2);

    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window",
                                                "{\"action\":\"explode\"}", bearer));
    CHECK(response.status == 400);
    CHECK(commissioningActionCalls.load() == 2);

    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window",
                                                "{\"action\":\"open\"}", bearer));
    CHECK(response.status == 400);
    CHECK(commissioningActionCalls.load() == 2);

    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window",
                                                "{\"action\":\"open\",\"timeoutSeconds\":1}", bearer));
    CHECK(response.status == 400);

    response = RawRequest(port, GetRequest("/matter/onboarding", bearer));
    CHECK(response.status == 200);
    CHECK(onboardingCalls.load() >= 1);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["payloadAvailable"].AsBool());
            CHECK(!(*json)["windowOpen"].AsBool());
            CHECK(!(*json)["usable"].AsBool());
            CHECK((*json)["commissioned"].AsBool());
            CHECK((*json)["fabricCount"].AsInt64() == 1);
            CHECK((*json)["windowStatus"].AsString() == "window_not_open");
            CHECK((*json)["setupPayload"].AsString() == "MT:-FIELD-TEST-PAYLOAD");
            CHECK((*json)["manualPairingCode"].AsString() == "10054912339");
            CHECK((*json)["discriminator"].AsInt64() == 1234);
            CHECK((*json)["vendorId"].AsInt64() == 65521);
            CHECK((*json)["productId"].AsInt64() == 32769);
            CHECK((*json)["commissioningFlow"].AsString() == "standard");
            CHECK((*json)["reason"].AsString() == "commissioning_window_not_open");
        }
    }

    // Onboarding is a GET-only read; it reports usable=true once a window is open.
    response = RawRequest(port, PostJsonRequest("/matter/onboarding", "{}", bearer));
    CHECK(response.status == 405);
    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window",
                                                "{\"action\":\"open\",\"timeoutSeconds\":300}", bearer));
    CHECK(response.status == 200);
    response = RawRequest(port, GetRequest("/matter/onboarding", bearer));
    CHECK(response.status == 200);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["windowOpen"].AsBool());
            CHECK((*json)["usable"].AsBool());
            CHECK((*json)["windowStatus"].AsString() == "basic_window_open");
            CHECK((*json)["reason"].AsString().empty());
        }
    }
    response = RawRequest(port, PostJsonRequest("/matter/commissioning-window", "{\"action\":\"close\"}", bearer));
    CHECK(response.status == 200);

    // Unauthenticated onboarding/fabric routes stay 401 and never reach callbacks.
    response = RawRequest(port, GetRequest("/matter/onboarding"));
    CHECK(response.status == 401);
    response = RawRequest(port, GetRequest("/matter/fabrics"));
    CHECK(response.status == 401);
    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove",
                                                "{\"fabricIndex\":1,\"confirm\":\"remove-fabric-1\"}", ""));
    CHECK(response.status == 401);
    response = RawRequest(port, PostJsonRequest("/matter/factory-reset",
                                                "{\"confirm\":\"factory-reset-matter\"}", ""));
    CHECK(response.status == 401);
    CHECK(fabricRemoveCalls.load() == 0);
    CHECK(factoryResetCalls.load() == 0);

    // ---- fabric list ------------------------------------------------------
    response = RawRequest(port, GetRequest("/matter/fabrics", bearer));
    CHECK(response.status == 200);
    CHECK(fabricsCalls.load() == 1);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["fabricCount"].AsInt64() == 1);
            const JsonValue & list = (*json)["fabrics"];
            CHECK(list.IsArray());
            CHECK(list.Size() == 1);
            const JsonValue & fabric = list[std::size_t{ 0 }];
            CHECK(fabric["fabricIndex"].AsInt64() == 1);
            CHECK(fabric["fabricId"].AsString() == "1111222233334444");
            CHECK(fabric["nodeId"].AsString() == "1234567890");
            CHECK(fabric["compressedFabricId"].AsString() == "987654321");
            CHECK(fabric["vendorId"].AsInt64() == 65521);
            CHECK(fabric["label"].AsString() == "Test Fabric");
        }
    }
    response = RawRequest(port, PostJsonRequest("/matter/fabrics", "{}", bearer));
    CHECK(response.status == 405);

    // ---- fabric removal: confirmation is mandatory and bound to the index --
    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove", "{\"fabricIndex\":1}", bearer));
    CHECK(response.status == 400);
    CHECK(response.body.find("confirmation_required") != std::string::npos);
    CHECK(fabricRemoveCalls.load() == 0);

    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove",
                                                "{\"fabricIndex\":1,\"confirm\":\"remove-fabric-2\"}", bearer));
    CHECK(response.status == 400);
    CHECK(response.body.find("confirmation_mismatch") != std::string::npos);
    CHECK(fabricRemoveCalls.load() == 0);

    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove",
                                                "{\"fabricIndex\":1,\"confirm\":true}", bearer));
    CHECK(response.status == 400);
    CHECK(fabricRemoveCalls.load() == 0);

    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove",
                                                "{\"fabricIndex\":0,\"confirm\":\"remove-fabric-0\"}", bearer));
    CHECK(response.status == 400);
    CHECK(response.body.find("invalid_fabric_index") != std::string::npos);

    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove",
                                                "{\"fabricIndex\":255,\"confirm\":\"remove-fabric-255\"}", bearer));
    CHECK(response.status == 400);

    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove",
                                                "{\"fabricIndex\":1,\"confirm\":\"remove-fabric-1\",\"force\":true}", bearer));
    CHECK(response.status == 400);
    CHECK(response.body.find("unexpected_field") != std::string::npos);
    CHECK(fabricRemoveCalls.load() == 0);

    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove", "not json", bearer));
    CHECK(response.status == 400);
    CHECK(fabricRemoveCalls.load() == 0);

    response = RawRequest(port, GetRequest("/matter/fabrics/remove", bearer));
    CHECK(response.status == 405);

    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove",
                                                "{\"fabricIndex\":1,\"confirm\":\"remove-fabric-1\"}", bearer));
    CHECK(response.status == 200);
    CHECK(fabricRemoveCalls.load() == 1);
    CHECK(lastRemovedFabric.load() == 1);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["ok"].AsBool());
            CHECK((*json)["removed"].AsBool());
            CHECK((*json)["fabricIndex"].AsInt64() == 1);
            CHECK((*json)["remainingFabricCount"].AsInt64() == 0);
        }
    }

    // A valid index that the runtime says does not exist is a 404, not success.
    response = RawRequest(port, PostJsonRequest("/matter/fabrics/remove",
                                                "{\"fabricIndex\":2,\"confirm\":\"remove-fabric-2\"}", bearer));
    CHECK(response.status == 404);
    CHECK(response.body.find("fabric_not_found") != std::string::npos);
    CHECK(fabricRemoveCalls.load() == 2);

    // ---- Matter factory reset: fixed confirmation phrase only -------------
    response = RawRequest(port, PostJsonRequest("/matter/factory-reset", "{}", bearer));
    CHECK(response.status == 400);
    CHECK(response.body.find("confirmation_required") != std::string::npos);
    CHECK(factoryResetCalls.load() == 0);

    response = RawRequest(port, PostJsonRequest("/matter/factory-reset",
                                                "{\"confirm\":\"factory-reset\"}", bearer));
    CHECK(response.status == 400);
    CHECK(response.body.find("confirmation_mismatch") != std::string::npos);
    CHECK(factoryResetCalls.load() == 0);

    response = RawRequest(port, PostJsonRequest("/matter/factory-reset",
                                                "{\"confirm\":\"factory-reset-matter\",\"force\":true}", bearer));
    CHECK(response.status == 400);
    CHECK(factoryResetCalls.load() == 0);

    response = RawRequest(port, GetRequest("/matter/factory-reset", bearer));
    CHECK(response.status == 405);

    response = RawRequest(port, PostJsonRequest("/matter/factory-reset",
                                                "{\"confirm\":\"factory-reset-matter\"}", bearer));
    CHECK(response.status == 202);
    CHECK(factoryResetCalls.load() == 1);
    {
        const auto json = ParseJson(response);
        if (json.has_value())
        {
            CHECK((*json)["ok"].AsBool());
            CHECK((*json)["scheduled"].AsBool());
            CHECK((*json)["fabricTableCleared"].AsBool());
            CHECK((*json)["fabricCount"].AsInt64() == 0);
            CHECK((*json)["scope"].AsString() == "matter-sdk-fabric-table");
        }
    }

    server.Stop();
    CHECK(!server.IsRunning());
    CHECK(server.BoundPort() == 0);
    server.Stop(); // idempotent
}

// ---------------------------------------------------------------------------
// Test 3: header/body limits and malformed requests; the server recovers.
// ---------------------------------------------------------------------------
void TestLimitsAndRecovery()
{
    LocalAdminHttpOptions options;
    options.port           = 0;
    options.bearerToken    = kToken;
    options.serviceName    = "unit-test-service";
    options.serviceVersion = "9.9.9-test";
    options.maxHeaderBytes = 512;
    options.maxBodyBytes   = 256;
    options.ioTimeout      = std::chrono::milliseconds(1500);

    LocalAdminCallbacks callbacks;
    callbacks.status = []() { return LocalAdminStatus{}; };
    LocalAdminHttp server(options, std::move(callbacks));
    CHECK(server.Start());
    const std::uint16_t port = server.BoundPort();
    CHECK(port != 0);

    const std::string bearer = Bearer(kToken);

    // Oversized request head -> 431 and the connection is closed.
    std::string oversized = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer;
    oversized += "X-Fill: " + std::string(600, 'a') + "\r\n\r\n";
    HttpResponse response = RawRequest(port, oversized);
    CHECK(response.status == 431);
    CHECK(response.body.find("header_too_large") != std::string::npos);

    // Content-Length over the limit -> 413 without reading that body.
    std::string bigBodyHeader = "POST /matter/commissioning-window HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer;
    bigBodyHeader += "Content-Type: application/json\r\nContent-Length: 257\r\n\r\n";
    response = RawRequest(port, bigBodyHeader);
    CHECK(response.status == 413);
    CHECK(response.body.find("body_too_large") != std::string::npos);

    // A huge declared Content-Length is rejected before any size_t cast.
    std::string hugeBodyHeader = "POST /matter/commissioning-window HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer;
    hugeBodyHeader += "Content-Type: application/json\r\nContent-Length: 999999999999999999\r\n\r\n";
    response = RawRequest(port, hugeBodyHeader);
    CHECK(response.status == 413);

    // Non-numeric Content-Length -> 400.
    response = RawRequest(port, "POST /matter/commissioning-window HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer +
                                    "Content-Type: application/json\r\nContent-Length: abc\r\n\r\n");
    CHECK(response.status == 400);

    // Transfer-Encoding: chunked is refused.
    response = RawRequest(port, "POST /matter/commissioning-window HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer +
                                    "Content-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
    CHECK(response.status == 400);

    // Duplicate Authorization is refused before the token is examined.
    response = RawRequest(port, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer + bearer + "\r\n");
    CHECK(response.status == 400);

    // A request without the terminating empty line times out (408), and the
    // server still answers the next connection.
    {
        const int fd = ConnectLoopback(port);
        CHECK(fd >= 0);
        if (fd >= 0)
        {
            CHECK(SendAll(fd, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer));
            response = ParseResponse(ReadAll(fd));
            close(fd);
            CHECK(response.status == 408);
        }
    }

    // Server is still healthy after all the rejected requests.
    response = RawRequest(port, GetRequest("/health", bearer));
    CHECK(response.status == 200);

    server.Stop();
}

// ---------------------------------------------------------------------------
// Test 4: client disconnect mid-request does not poison the server.
// ---------------------------------------------------------------------------
void TestDisconnectRecovery()
{
    LocalAdminHttpOptions options;
    options.port        = 0;
    options.bearerToken = kToken;
    options.ioTimeout   = std::chrono::milliseconds(1500);

    LocalAdminCallbacks callbacks;
    callbacks.status = []() { return LocalAdminStatus{}; };
    LocalAdminHttp server(options, std::move(callbacks));
    CHECK(server.Start());
    const std::uint16_t port = server.BoundPort();
    CHECK(port != 0);

    const std::string bearer = Bearer(kToken);

    // Partial head then close without waiting for a response.
    {
        const int fd = ConnectLoopback(port);
        CHECK(fd >= 0);
        if (fd >= 0)
        {
            CHECK(SendAll(fd, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer));
            close(fd);
        }
    }

    HttpResponse response = RawRequest(port, GetRequest("/health", bearer));
    CHECK(response.status == 200);

    // Partial POST body then close: the connection thread must recover.
    {
        const int fd = ConnectLoopback(port);
        CHECK(fd >= 0);
        if (fd >= 0)
        {
            std::string partial = "POST /matter/commissioning-window HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer;
            partial += "Content-Type: application/json\r\nContent-Length: 100\r\n\r\n{\"action\":";
            CHECK(SendAll(fd, partial));
            close(fd);
        }
    }

    response = RawRequest(port, GetRequest("/health", bearer));
    CHECK(response.status == 200);

    server.Stop();
}

// ---------------------------------------------------------------------------
// Test 5: Stop() wakes a connection thread blocked in a long read, then the
// server can be started again on a fresh loopback socket.
// ---------------------------------------------------------------------------
void TestStopWakesBlockedRead()
{
    LocalAdminHttpOptions options;
    options.port        = 0;
    options.bearerToken = kToken;
    options.ioTimeout   = std::chrono::seconds(30);

    LocalAdminCallbacks callbacks;
    callbacks.status = []() { return LocalAdminStatus{}; };
    LocalAdminHttp server(options, std::move(callbacks));
    CHECK(server.Start());
    const std::uint16_t port = server.BoundPort();
    CHECK(port != 0);

    // Put the connection thread into a read that would otherwise block for
    // up to 30 seconds.
    const int fd = ConnectLoopback(port);
    CHECK(fd >= 0);
    if (fd >= 0)
    {
        CHECK(SendAll(fd, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n"));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        const auto started = std::chrono::steady_clock::now();
        server.Stop();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        CHECK(elapsed < std::chrono::milliseconds(2000));
        CHECK(!server.IsRunning());
        CHECK(server.BoundPort() == 0);
        close(fd);
    }

    // Restart on a fresh ephemeral port.
    CHECK(server.Start());
    const std::uint16_t restartedPort = server.BoundPort();
    CHECK(restartedPort != 0);
    const HttpResponse response = RawRequest(restartedPort, GetRequest("/health", Bearer(kToken)));
    CHECK(response.status == 200);
    server.Stop();
    CHECK(!server.IsRunning());
}

// ---------------------------------------------------------------------------
// Test 6: pure request parsing.
// ---------------------------------------------------------------------------
void TestCommissioningRequestParsing()
{
    std::string error;

    std::optional<LocalAdminCommissioningRequest> request =
        LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":300}", &error);
    CHECK(request.has_value());
    if (request.has_value())
    {
        CHECK(request->action == LocalAdminCommissioningRequest::Action::kOpen);
        CHECK(request->timeoutSeconds == 300);
    }
    CHECK(error.empty());

    request = LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"close\"}", &error);
    CHECK(request.has_value());
    if (request.has_value())
    {
        CHECK(request->action == LocalAdminCommissioningRequest::Action::kClose);
    }
    CHECK(error.empty());

    request = LocalAdminHttp::ParseCommissioningRequest(" {\"action\":\"open\",\"timeoutSeconds\":180} ", &error);
    CHECK(request.has_value());
    CHECK(request.has_value() && request->timeoutSeconds == 180);

    request = LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":172800}", &error);
    CHECK(request.has_value());
    CHECK(request.has_value() && request->timeoutSeconds == 172800);

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{}", &error).has_value());
    CHECK(error == "invalid_action");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\"}", &error).has_value());
    CHECK(error == "invalid_timeout");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":0}", &error).has_value());
    CHECK(error == "invalid_timeout");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":-5}", &error).has_value());
    CHECK(error == "invalid_timeout");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":172801}", &error).has_value());
    CHECK(error == "invalid_timeout");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":300.5}", &error).has_value());
    CHECK(error == "invalid_timeout");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":\"300\"}", &error).has_value());
    CHECK(error == "invalid_timeout");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":null}", &error).has_value());
    CHECK(error == "invalid_timeout");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":42,\"timeoutSeconds\":300}", &error).has_value());
    CHECK(error == "invalid_action");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"reset\"}", &error).has_value());
    CHECK(error == "invalid_action");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"close\",\"timeoutSeconds\":300}", &error).has_value());
    CHECK(error == "unexpected_field");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"open\",\"timeoutSeconds\":300,\"force\":true}", &error)
               .has_value());
    CHECK(error == "unexpected_field");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("", &error).has_value());
    CHECK(error == "invalid_json");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("not json", &error).has_value());
    CHECK(error == "invalid_json");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("[1,2,3]", &error).has_value());
    CHECK(error == "invalid_json");

    CHECK(!LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"close\"} trailing", &error).has_value());
    CHECK(error == "invalid_json");

    // A null error pointer must be accepted.
    CHECK(LocalAdminHttp::ParseCommissioningRequest("{\"action\":\"close\"}", nullptr).has_value());
}

// ---------------------------------------------------------------------------
// Test 7: confirmation-phrase parsing for the destructive admin routes.
// ---------------------------------------------------------------------------
void TestFabricAdminRequestParsing()
{
    std::string error;

    auto remove = LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":1,\"confirm\":\"remove-fabric-1\"}", &error);
    CHECK(remove.has_value());
    if (remove.has_value())
    {
        CHECK(remove->fabricIndex == 1);
    }
    CHECK(error.empty());

    remove = LocalAdminHttp::ParseFabricRemoveRequest("{\"confirm\":\"remove-fabric-254\",\"fabricIndex\":254}", &error);
    CHECK(remove.has_value());
    if (remove.has_value())
    {
        CHECK(remove->fabricIndex == 254);
    }
    CHECK(error.empty());

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{}", &error).has_value());
    CHECK(error == "invalid_fabric_index");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":1}", &error).has_value());
    CHECK(error == "confirmation_required");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":1,\"confirm\":\"remove-fabric-2\"}", &error).has_value());
    CHECK(error == "confirmation_mismatch");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":1,\"confirm\":\"REMOVE-FABRIC-1\"}", &error).has_value());
    CHECK(error == "confirmation_mismatch");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":1,\"confirm\":true}", &error).has_value());
    CHECK(error == "confirmation_mismatch");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":0,\"confirm\":\"remove-fabric-0\"}", &error).has_value());
    CHECK(error == "invalid_fabric_index");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":255,\"confirm\":\"remove-fabric-255\"}", &error).has_value());
    CHECK(error == "invalid_fabric_index");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":\"1\",\"confirm\":\"remove-fabric-1\"}", &error).has_value());
    CHECK(error == "invalid_fabric_index");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":1.0,\"confirm\":\"remove-fabric-1\"}", &error).has_value());
    CHECK(error == "invalid_fabric_index");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("{\"fabricIndex\":1,\"confirm\":\"remove-fabric-1\",\"force\":true}", &error)
               .has_value());
    CHECK(error == "unexpected_field");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("", &error).has_value());
    CHECK(error == "invalid_json");

    CHECK(!LocalAdminHttp::ParseFabricRemoveRequest("[]", &error).has_value());
    CHECK(error == "invalid_json");

    const auto reset = LocalAdminHttp::ParseFactoryResetRequest("{\"confirm\":\"factory-reset-matter\"}", &error);
    CHECK(reset.has_value());
    CHECK(error.empty());

    CHECK(!LocalAdminHttp::ParseFactoryResetRequest("{}", &error).has_value());
    CHECK(error == "confirmation_required");

    CHECK(!LocalAdminHttp::ParseFactoryResetRequest("{\"confirm\":\"factory-reset\"}", &error).has_value());
    CHECK(error == "confirmation_mismatch");

    CHECK(!LocalAdminHttp::ParseFactoryResetRequest("{\"confirm\":true}", &error).has_value());
    CHECK(error == "confirmation_mismatch");

    CHECK(!LocalAdminHttp::ParseFactoryResetRequest("{\"confirm\":\"factory-reset-matter\",\"force\":true}", &error).has_value());
    CHECK(error == "unexpected_field");

    CHECK(!LocalAdminHttp::ParseFactoryResetRequest("nope", &error).has_value());
    CHECK(error == "invalid_json");

    CHECK(LocalAdminHttp::ParseFactoryResetRequest("{\"confirm\":\"factory-reset-matter\"}", nullptr).has_value());
}

// ---------------------------------------------------------------------------
// Test 8: commissioning window state names.
// ---------------------------------------------------------------------------
void TestCommissioningStateNames()
{
    CHECK(std::string(CommissioningWindowStateName(CommissioningWindowState::kWindowNotOpen)) == "window_not_open");
    CHECK(std::string(CommissioningWindowStateName(CommissioningWindowState::kEnhancedWindowOpen)) == "enhanced_window_open");
    CHECK(std::string(CommissioningWindowStateName(CommissioningWindowState::kBasicWindowOpen)) == "basic_window_open");
    CHECK(std::string(CommissioningWindowStateName(CommissioningWindowState::kUnknown)) == "unknown");
    CHECK(std::string(CommissioningWindowStateName(static_cast<CommissioningWindowState>(250))) == "unknown");
}

} // namespace

int main()
{
    TestNoTokenStartsWithoutAuth();
    TestAuthRoutesAndStatus();
    TestLimitsAndRecovery();
    TestDisconnectRecovery();
    TestStopWakesBlockedRead();
    TestCommissioningRequestParsing();
    TestFabricAdminRequestParsing();
    TestCommissioningStateNames();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}