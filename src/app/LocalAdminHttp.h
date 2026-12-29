/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * LocalAdminHttp: the local management HTTP endpoint of the single-process
 * bridge (DESIGN.md section 2.6 / Gate 4).
 *
 * SECURITY CONTRACT
 * =================
 *   * Default bind address is 127.0.0.1; only an explicit option may change
 *     it.  There is no wildcard default and no environment variable here.
 *   * A non-empty bearer token is mandatory.  Start() refuses to create a
 *     socket or call bind() when the token is empty (there is deliberately no
 *     unauthenticated mode).  Every route -- including unknown paths -- is
 *     authenticated first with a constant-time comparison of the
 *     "Authorization: Bearer <token>" credential.  Tokens are never logged.
 *   * No CORS headers are emitted.  POST bodies must be application/json
 *     (a plain HTML form cannot produce that content type), which plus the
 *     Authorization header requirement keeps browser-originated requests out.
 *   * Request head/body sizes and the whole request read are bounded
 *     (maxHeaderBytes / maxBodyBytes / ioTimeout).  Transfer-Encoding is
 *     rejected; Content-Length is required to be a plain decimal number.
 *     Every response sends "Connection: close".
 *   * GET/POST only.  The legacy HomeKit PIN route is not implemented and
 *     answers 404.  Fabric removal and Matter factory reset exist only behind
 *     the token and an exact, target-bound confirmation phrase in the JSON
 *     body (see the route list); no other destructive route exists.
 *
 * TRANSPORT / THREADING
 * =====================
 * The server owns one accept thread and handles one connection at a time
 * (bounded by ioTimeout).  Callbacks run on that connection thread and must
 * be thread-safe: they may read an application snapshot under a mutex or post
 * work to the owning runtime, but must never call into the Matter stack or
 * HostRuntime themselves.  Start()/Stop() are called from the owning
 * (Matter) thread; Stop() wakes the accept thread (and an in-flight request
 * read) through a self-pipe, joins it, and is idempotent.
 *
 * ROUTES (all require the bearer token)
 * =====================================
 *   GET  /health                    -> 200 service/version JSON
 *   GET  /api/status                -> 200 host/matter status JSON
 *   GET  /matter/commissioning-window
 *                                   -> 200 commissioning window status JSON
 *   POST /matter/commissioning-window
 *        {"action":"open","timeoutSeconds":N}  or  {"action":"close"}
 *                                   -> 200 {"ok":true,"window":{...}}
 *                                      or a non-2xx JSON error from the
 *                                      application callback
 *   GET  /matter/onboarding         -> 200 setup payload (QR base38), manual
 *                                      pairing code, commissioned / window
 *                                      state and a `usable` flag (true only
 *                                      while a commissioning window is open)
 *   GET  /matter/fabrics            -> 200 fabric list
 *   POST /matter/fabrics/remove     {"fabricIndex":N,
 *                                     "confirm":"remove-fabric-N"}
 *                                   -> 200 {"ok":true,"removed":true,...}
 *   POST /matter/factory-reset      {"confirm":"factory-reset-matter"}
 *                                   -> 202 {"ok":true,"scheduled":true,...}
 *                                      (Matter SDK fabric table reset; the
 *                                      SDK config reset is platform-specific;
 *                                      host state and cloud binding stay)
 *
 * The class has no connectedhomeip dependency: it can be compiled and unit
 * tested standalone together with duwi/JsonValue.cpp.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace dxh::app {

/// Commissioning window state as reported by the admin API.  The numeric
/// values are deliberately NOT the Matter enum values; MatterAdmin maps the
/// SDK enum explicitly.
enum class CommissioningWindowState : std::uint8_t
{
    kUnknown = 0,
    kWindowNotOpen,
    kEnhancedWindowOpen,
    kBasicWindowOpen,
};

/// "unknown" | "window_not_open" | "enhanced_window_open" |
/// "basic_window_open".
const char * CommissioningWindowStateName(CommissioningWindowState state);

struct LocalAdminCommissioningStatus
{
    bool available = false;
    bool open = false;
    CommissioningWindowState state = CommissioningWindowState::kUnknown;
    std::uint32_t minTimeoutSeconds = 0;
    std::uint32_t maxTimeoutSeconds = 0;
};

struct LocalAdminCommissioningRequest
{
    enum class Action : std::uint8_t
    {
        kOpen,
        kClose,
    };

    Action action = Action::kOpen;
    std::uint32_t timeoutSeconds = 0;
};

/// Result of a commissioning status query or action.  `httpStatus` is the
/// status code the HTTP layer returns; `error` is empty exactly on success.
struct LocalAdminCommissioningOutcome
{
    int httpStatus = 200;
    std::string error;
    std::string detail;
    LocalAdminCommissioningStatus status;
};

/// Result of GET /matter/onboarding.  The setup payload / QR-code base38
/// string and the manual pairing code are produced by the SDK's SetupPayload
/// encoders from the provisioned CommissionableData (never hand-assembled).
/// `payloadAvailable` says whether that succeeded; `usable` is true only
/// while a commissioning window is open as well.
struct LocalAdminOnboardingStatus
{
    bool payloadAvailable = false;
    bool usable = false;
    bool windowOpen = false;
    bool commissioned = false;
    std::uint32_t fabricCount = 0;
    CommissioningWindowState windowState = CommissioningWindowState::kUnknown;
    std::string setupPayload;      ///< "MT:..." base38 QR-code payload
    std::string manualPairingCode; ///< decimal manual pairing code
    std::uint16_t discriminator = 0;
    std::uint16_t vendorId = 0;
    std::uint16_t productId = 0;
    std::string commissioningFlow; ///< "standard" | "user-action-required" | "custom" | "unknown"
    std::string reason;            ///< empty when usable; a stable code otherwise
};

struct LocalAdminOnboardingOutcome
{
    int httpStatus = 200;
    std::string error;
    std::string detail;
    LocalAdminOnboardingStatus status;
};

/// One fabric from GET /matter/fabrics.  64-bit identifiers are decimal
/// strings so JSON consumers never lose precision.
struct LocalAdminFabricInfo
{
    std::uint32_t fabricIndex = 0;
    std::string fabricId;
    std::string nodeId;
    std::string compressedFabricId;
    std::uint16_t vendorId = 0;
    std::string label;
};

struct LocalAdminFabricsOutcome
{
    int httpStatus = 200;
    std::string error;
    std::string detail;
    std::uint32_t fabricCount = 0;
    std::vector<LocalAdminFabricInfo> fabrics;
};

/// POST /matter/fabrics/remove.  The body must be exactly
///   {"fabricIndex":N,"confirm":"remove-fabric-N"}
/// The confirmation phrase is bound to the target index, so a stale or
/// accidentally repeated request cannot remove a different fabric.
struct LocalAdminFabricRemoveRequest
{
    std::uint32_t fabricIndex = 0;
};

struct LocalAdminFabricRemoveOutcome
{
    int httpStatus = 200;
    std::string error;
    std::string detail;
    bool removed = false;
    std::uint32_t fabricIndex = 0;
    std::uint32_t remainingFabricCount = 0;
};

/// POST /matter/factory-reset accepts exactly
///   {"confirm":"factory-reset-matter"}
struct LocalAdminFactoryResetRequest
{
    // Empty on purpose: the confirmation body is validated by the parser.
};

struct LocalAdminFactoryResetOutcome
{
    int httpStatus = 200;
    std::string error;
    std::string detail;
    bool scheduled = false;          ///< SDK factory-reset work was posted
    bool fabricTableCleared = false; ///< verified: FabricCount()==0 afterwards
    std::uint32_t fabricCount = 0;   ///< fabric count after the reset work
    std::string scope;               ///< what this reset does and does not clear
};

/// Snapshot of the data shown by GET /api/status.  It is filled from data
/// copied on the owning threads (HostRuntime on the host worker thread,
/// MatterRuntime counters on the Matter thread); the HTTP thread never calls
/// either runtime directly.  Fields that do not exist upstream are not
/// invented: the structure only mirrors existing getters.
struct LocalAdminStatus
{
    // HostRuntime state (copied on the host worker thread).
    bool hostInitialized = false;
    bool hostSynced = false;
    std::string hostEpoch;
    std::uint64_t snapshotRevision = 0;
    std::size_t records = 0;
    std::size_t presentRecords = 0;
    std::size_t pendingRecords = 0;
    bool persistencePending = false;
    std::size_t pendingCommands = 0;
    bool rpsStarted = false;
    bool rpsRunning = false;
    bool rpsBound = false;
    std::size_t pendingRpsEvents = 0;
    bool lanStarted = false;
    bool lanRunning = false;
    std::uint16_t lanBoundPort = 0;
    std::size_t pendingLanEvents = 0;
    std::string lanLastError;
    bool mqttStarted = false;
    bool mqttRunning = false;
    bool mqttConnected = false;
    bool mqttSubscribed = false;
    std::string mqttBroker;
    std::size_t pendingMqttEvents = 0;
    std::size_t droppedMqttEvents = 0;
    std::string mqttLastError;
    std::string hostControlMode;

    // MatterRuntime accumulated ApplyStats (copied on the Matter thread).
    bool matterInitialized = false;
    std::uint32_t matterAdded = 0;
    std::uint32_t matterUpdated = 0;
    std::uint32_t matterRemoved = 0;
    std::uint32_t matterUnchanged = 0;
    std::uint32_t matterUnsupported = 0;
    std::uint32_t matterSkippedUnpublishable = 0;
    std::uint32_t matterStale = 0;
    std::uint32_t matterFailed = 0;

    // Optional OTA boot gate snapshot (copied on the host worker thread).
    // otaEnabled is false when DXH_OTA_ROOT was not configured; otaAction is
    // then empty.  Otherwise otaAction is an OtaBootActionName() value
    // (no_release/boot_confirmed/boot_trial/rolled_back/restored/error).
    bool otaEnabled = false;
    std::string otaAction;
    std::string otaReleaseId;
    int otaTrialBootCount       = 0;
    bool otaConfirmationPending = false;
};

struct LocalAdminCallbacks
{
    /// GET /api/status.  Must return a consistent copy (thread-safe).
    std::function<LocalAdminStatus()> status;
    /// GET /matter/commissioning-window.  May post work to the Matter thread
    /// and wait for its result; the HTTP thread is the one that blocks.
    std::function<LocalAdminCommissioningOutcome()> commissioningStatus;
    /// POST /matter/commissioning-window.  The request body has already been
    /// parsed and range-checked syntactically; the callback performs the real
    /// authorization-relevant SDK operation and returns its outcome.
    std::function<LocalAdminCommissioningOutcome(const LocalAdminCommissioningRequest &)> commissioningAction;
    /// GET /matter/onboarding.  Read-only; reports real SDK state/payload.
    std::function<LocalAdminOnboardingOutcome()> onboarding;
    /// GET /matter/fabrics.
    std::function<LocalAdminFabricsOutcome()> fabrics;
    /// POST /matter/fabrics/remove (the confirmation phrase was validated
    /// by ParseFabricRemoveRequest before this callback is invoked).
    std::function<LocalAdminFabricRemoveOutcome(const LocalAdminFabricRemoveRequest &)> fabricRemove;
    /// POST /matter/factory-reset (the confirmation phrase was validated by
    /// ParseFactoryResetRequest before this callback is invoked).
    std::function<LocalAdminFactoryResetOutcome()> factoryReset;
};

struct LocalAdminHttpOptions
{
    std::string bindAddress = "127.0.0.1";
    /// 0 selects an ephemeral port (BoundPort() reports the real one).
    std::uint16_t port = 0;
    /// Mandatory.  Empty => Start() fails without creating a socket.
    std::string bearerToken;
    std::string serviceName = "dxh-matter-bridge";
    std::string serviceVersion = "dev";
    std::size_t maxHeaderBytes = 16 * 1024;
    std::size_t maxBodyBytes = 64 * 1024;
    std::chrono::milliseconds ioTimeout{ 5000 };
    int listenBacklog = 16;
};

class LocalAdminHttp
{
public:
    LocalAdminHttp(LocalAdminHttpOptions options, LocalAdminCallbacks callbacks);
    ~LocalAdminHttp();

    LocalAdminHttp(const LocalAdminHttp &)             = delete;
    LocalAdminHttp & operator=(const LocalAdminHttp &) = delete;

    /// Binds the listen socket and starts the accept thread.  Fails without
    /// binding when the bearer token is empty.  Idempotent while running.
    bool Start();
    /// Stops the accept thread (wakes a blocked accept / request read) and
    /// closes the listen socket.  Idempotent, safe to call without Start().
    void Stop();

    bool IsRunning() const { return mRunning.load(); }
    /// Real bound TCP port (0 while not running).
    std::uint16_t BoundPort() const { return mBoundPort.load(); }
    /// Number of parsed HTTP requests handled (any response status).
    std::uint64_t RequestCount() const { return mRequestCount.load(); }
    /// Last bind / accept / limit error text; never contains the token.
    std::string LastError() const;
    const std::string & BindAddress() const { return mOptions.bindAddress; }

    /// Parses a POST /matter/commissioning-window JSON body:
    ///   {"action":"open","timeoutSeconds":N}   with 1 <= N <= 48h
    ///   {"action":"close"}
    /// Unknown fields, wrong types and out-of-range timeouts are rejected.
    /// On failure returns nullopt and writes a stable, log-safe error code
    /// ("invalid_json", "invalid_action", "invalid_timeout",
    /// "unexpected_field", "invalid_request") through `error` when non-null.
    static std::optional<LocalAdminCommissioningRequest> ParseCommissioningRequest(std::string_view body,
                                                                                   std::string * error = nullptr);
    /// Parses {"fabricIndex":N,"confirm":"remove-fabric-N"} with
    /// 1 <= N <= 254.  Error codes: "invalid_json", "invalid_fabric_index",
    /// "confirmation_required", "confirmation_mismatch", "unexpected_field".
    static std::optional<LocalAdminFabricRemoveRequest> ParseFabricRemoveRequest(std::string_view body,
                                                                                 std::string * error = nullptr);
    /// Parses {"confirm":"factory-reset-matter"} exactly.
    static std::optional<LocalAdminFactoryResetRequest> ParseFactoryResetRequest(std::string_view body,
                                                                                std::string * error = nullptr);

private:
    struct ParsedRequest;
    enum class WaitResult
    {
        kReady,
        kTimeout,
        kStopped,
        kError,
    };

    void ThreadMain();
    void HandleConnection(int fd);
    WaitResult WaitForFd(int fd, short events, std::chrono::steady_clock::time_point deadline);
    bool SendResponse(int fd, int status, const std::string & body, const std::string & extraHeaderLines,
                      std::chrono::steady_clock::time_point deadline);
    bool DrainWakePipe();
    void CloseFds();
    void SetLastError(const std::string & message);

    LocalAdminHttpOptions mOptions;
    LocalAdminCallbacks mCallbacks;

    int mListenFd   = -1;
    int mWakeReadFd = -1;
    int mWakeWriteFd = -1;
    std::thread mThread;

    std::atomic<bool> mRunning{ false };
    std::atomic<bool> mStopRequested{ false };
    std::atomic<std::uint16_t> mBoundPort{ 0 };
    std::atomic<std::uint64_t> mRequestCount{ 0 };
    std::chrono::steady_clock::time_point mStartedAt{};

    mutable std::mutex mErrorMutex;
    std::string mLastError;
};

} // namespace dxh::app
