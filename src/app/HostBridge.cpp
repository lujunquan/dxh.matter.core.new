/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * HostBridge: first-phase composition root for the real v2 path
 * (HostRuntime + MatterRuntime).  See HostBridge.h for the contract.
 */

#include "HostBridge.h"

#include <lib/support/CHIPMem.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/PlatformManager.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <optional>
#include <string>
#include <utility>

#include "MatterAdmin.h"
#include "bridge/BridgeEndpointManager.h"
#include "bridge/EndpointIdAllocator.h"
#include "host/LegacyHomeKitImport.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"
#include "platform/Log.h"
#include "platform/LogUploader.h"
#include "platform/HostPower.h"
#include "platform/OtaCloudUpdater.h"
#include "platform/SecureRandom.h"
#include "host/MqttCloudService.h"

using namespace chip;

namespace dxh::app {

namespace {

constexpr uint32_t kPublicationTimerMs   = 500;
constexpr auto kHostTickInterval         = std::chrono::milliseconds(200);
constexpr auto kSyncRetryInterval        = std::chrono::seconds(30);
constexpr std::size_t kMaxQueuedCommands = 64;

const char * RestoreResultName(bridge::EndpointIdAllocator::RestoreResult result)
{
    using RestoreResult = bridge::EndpointIdAllocator::RestoreResult;
    switch (result)
    {
    case RestoreResult::kOk:
        return "ok";
    case RestoreResult::kInvalidId:
        return "invalid_endpoint_id";
    case RestoreResult::kInvalidUid:
        return "invalid_stable_uid";
    case RestoreResult::kDuplicateId:
        return "duplicate_endpoint_id";
    case RestoreResult::kDuplicateUid:
        return "duplicate_stable_uid";
    case RestoreResult::kCapacityExceeded:
        return "capacity_exceeded";
    }
    return "unknown";
}

host::StateStoreStatus PublicationError(const std::string & detail)
{
    host::StateStoreStatus status;
    status.code   = host::StateStoreErrorCode::kInvalidArgument;
    status.detail = detail;
    return status;
}

void MapMatterAdminError(MatterAdminError error, int & httpStatus, std::string & code)
{
    httpStatus = 200;
    code.clear();
    switch (error)
    {
    case MatterAdminError::kNone:
        break;
    case MatterAdminError::kInvalidTimeout:
        httpStatus = 400;
        code       = "invalid_timeout";
        break;
    case MatterAdminError::kAlreadyOpen:
        httpStatus = 409;
        code       = "window_already_open";
        break;
    case MatterAdminError::kUnavailable:
        httpStatus = 501;
        code       = "unavailable";
        break;
    case MatterAdminError::kSdkError:
        httpStatus = 500;
        code       = "sdk_error";
        break;
    case MatterAdminError::kSchedulerRejected:
        httpStatus = 503;
        code       = "scheduler_rejected";
        break;
    case MatterAdminError::kCancelled:
        httpStatus = 503;
        code       = "cancelled";
        break;
    case MatterAdminError::kTimeout:
        httpStatus = 504;
        code       = "matter_thread_timeout";
        break;
    case MatterAdminError::kFabricNotFound:
        httpStatus = 404;
        code       = "fabric_not_found";
        break;
    }
}

LocalAdminCommissioningOutcome MapMatterAdminResult(const MatterAdminResult & result)
{
    LocalAdminCommissioningOutcome outcome;
    outcome.detail = result.detail;
    outcome.status = result.status;
    MapMatterAdminError(result.error, outcome.httpStatus, outcome.error);
    return outcome;
}

std::string FormatVaMessage(const char * format, va_list args) DXH_LOG_PRINTF_FORMAT(1, 0);
std::string FormatVaMessage(const char * format, va_list args)
{
    if (format == nullptr)
    {
        return std::string();
    }
    char stackBuffer[512];
    va_list copy;
    va_copy(copy, args);
    const int needed = std::vsnprintf(stackBuffer, sizeof(stackBuffer), format, copy);
    va_end(copy);
    if (needed < 0)
    {
        return std::string(format);
    }
    if (static_cast<std::size_t>(needed) < sizeof(stackBuffer))
    {
        return std::string(stackBuffer, static_cast<std::size_t>(needed));
    }
    std::string result(static_cast<std::size_t>(needed) + 1, '\0');
    va_list full;
    va_copy(full, args);
    (void) std::vsnprintf(&result[0], result.size(), format, full);
    va_end(full);
    result.resize(static_cast<std::size_t>(needed));
    return result;
}

/// Forwards Matter SDK ChipLog records into the process-wide platform::Logger
/// (installed by CreateFromEnvironment).  Registered with
/// chip::Logging::SetLogRedirectCallback(), which replaces the SDK's default
/// stdout platform logger: in Debug/Develop the platform Logger writes the
/// record to the console itself, in Production only the JSON file (and the
/// uploader) see it, matching the dxh.homekit.core baseline.
void ChipLogRedirect(const char * module, uint8_t category, const char * msg, va_list args) DXH_LOG_PRINTF_FORMAT(3, 0);
void ChipLogRedirect(const char * module, uint8_t category, const char * msg, va_list args)
{
    platform::Logger * logger = platform::DefaultLogger();
    if (logger == nullptr)
    {
        return;
    }
    platform::LogLevel level = platform::LogLevel::kInfo;
    switch (category)
    {
    case Logging::kLogCategory_Error:
        level = platform::LogLevel::kError;
        break;
    case Logging::kLogCategory_Progress:
        level = platform::LogLevel::kInfo;
        break;
    case Logging::kLogCategory_Detail:
    case Logging::kLogCategory_Automation:
        level = platform::LogLevel::kDebug;
        break;
    default:
        level = platform::LogLevel::kInfo;
        break;
    }
    if (!logger->IsLevelEnabled(level))
    {
        return;
    }
    std::string caller = "chip/";
    caller += (module != nullptr && module[0] != '\0') ? module : "-";
    logger->WriteWithCaller(level, caller, FormatVaMessage(msg, args));
}

} // namespace

// PostedApply owns the snapshot/publication batch handed from the host worker
// thread to the Matter thread.  It also keeps the HostBridge alive until the
// scheduled work has run and can check the stop flag.
struct HostBridge::PostedApply
{
    std::shared_ptr<HostBridge> owner;
    std::vector<host::StoredEndpointPublication> publications;
    host::CatalogSnapshot snapshot;
    bool resetEndpointAllocator = false;
};

HostBridge::HostBridge(host::HostRuntimeOptions options, std::uint16_t adminHttpPort,
                       std::string legacyHomeKitDbPath, std::shared_ptr<platform::Logger> logger,
                       std::optional<platform::LogUploaderOptions> logUploaderOptions) :
    mOptions(std::move(options)),
    mAdminHttpPort(adminHttpPort), mLegacyHomeKitDbPath(std::move(legacyHomeKitDbPath)),
    mLogger(std::move(logger)), mLogUploaderOptions(std::move(logUploaderOptions))
{}

HostBridge::~HostBridge()
{
    Stop();
    StopLogging();
}

void HostBridge::StopLogging()
{
    if (mLogger == nullptr)
    {
        return;
    }
    // Detach the SDK redirect before the Logger goes away: a late ChipLog
    // record must never reach a destroyed Logger.  Clearing the default
    // pointer first makes an in-flight redirect callback return immediately.
    platform::SetDefaultLogger(nullptr);
    Logging::SetLogRedirectCallback(nullptr);
    mLogger.reset();
}

std::string HostBridge::AppConfigPath()
{
    const char * env = std::getenv("DXH_APP_CONFIG");
    if (env != nullptr && env[0] != '\0')
    {
        return std::string(env);
    }
    {
        std::ifstream probe("config/appconfig.yaml", std::ios::binary);
        if (probe.good())
        {
            return "config/appconfig.yaml";
        }
    }
    return "/etc/hostconfig/appconfig.yaml";
}

std::string HostBridge::LegacyHomeKitDbPath()
{
    const char * env = std::getenv("DXH_LEGACY_HOMEKIT_DB");
    if (env != nullptr && env[0] != '\0')
    {
        return std::string(env);
    }
    return std::string();
}

std::shared_ptr<HostBridge> HostBridge::CreateFromEnvironment()
{
    platform::HostConfigError hostError;
    const std::optional<platform::HostConfig> hostConfig = platform::LoadDefaultHostConfig(&hostError);
    if (!hostConfig.has_value())
    {
        ChipLogProgress(AppServer,
                        "HostConfig not loadable (LoadDefaultHostConfig: code=%u field=%s detail=%s); using the legacy "
                        "MockDeviceAdapter path",
                        static_cast<unsigned>(hostError.code), hostError.field.c_str(), hostError.detail.c_str());
        return nullptr;
    }

    const std::string appConfigPath = AppConfigPath();
    platform::AppConfigError appError;
    const std::optional<platform::AppConfig> appConfig = platform::LoadAppConfigFile(appConfigPath, &appError);
    if (!appConfig.has_value())
    {
        ChipLogProgress(AppServer,
                        "AppConfig not loadable at %s (code=%u section=%s field=%s detail=%s); using the legacy "
                        "MockDeviceAdapter path",
                        appConfigPath.c_str(), static_cast<unsigned>(appError.code), appError.section.c_str(),
                        appError.field.c_str(), appError.detail.c_str());
        return nullptr;
    }

    // Logging (mirrors dxh.homekit.core src/pkg/logs): JSON file log at
    // ./logs/log.log filtered by systemConfig.logReportLevels, console output
    // only in Debug/Develop, rotation and the background HTTP uploader driven
    // by logHttpClientConfig.  Installing the Logger as the process-wide
    // default and redirecting Matter SDK ChipLog into it means every
    // bridge/host record after this point lands in the same log file.
    platform::LogOptions logOptions         = platform::MakeLogOptions(*hostConfig, *appConfig);
    std::shared_ptr<platform::Logger> logger = std::make_shared<platform::Logger>(logOptions);
    platform::SetDefaultLogger(logger.get());
    Logging::SetLogRedirectCallback(&ChipLogRedirect);

    std::optional<platform::LogUploaderOptions> logUploaderOptions = platform::MakeLogUploaderOptions(*appConfig);
    if (logUploaderOptions.has_value())
    {
        logUploaderOptions->logDirectory = logOptions.logDirectory;
        logUploaderOptions->logger       = logger.get();
    }
    else
    {
        ChipLogError(AppServer, "AppConfig logHttpClientConfig is missing or unusable; HTTP log upload stays disabled");
    }

    host::HostRuntimeOptions options = host::MakeHostRuntimeOptions(*hostConfig, *appConfig);
    if (appConfig->duwiMqttBrokerConfig.has_value() && !options.mqtt.has_value())
    {
        std::string mqttError;
        (void) host::MakeMqttCloudServiceOptions(*hostConfig, *appConfig, &mqttError);
        ChipLogError(AppServer, "AppConfig duwiMqttBrokerConfig is unusable (%s); MQTT cloud channel stays disabled",
                     mqttError.c_str());
    }

    // AppConfig has no LAN switch (MakeHostRuntimeOptions leaves `lan`
    // disengaged): opt in explicitly so the LAN state-push listener is part
    // of the real path.  HostRuntime starts it only after a successful login
    // whose session carries a non-empty lanSecretKey.
    options.lan = host::LanUdpServiceOptions{};

    // Local admin HTTP listens only when systemConfig.httpServiceListenPort
    // is a usable TCP port.  The bearer token requirement is enforced in
    // StartAdminHttp(): without DXH_ADMIN_TOKEN no socket is created at all.
    std::uint16_t adminHttpPort = 0;
    if (appConfig->systemConfig.has_value())
    {
        const int configuredPort = appConfig->systemConfig->httpServiceListenPort;
        if (configuredPort > 0 && configuredPort <= 65535)
        {
            adminHttpPort = static_cast<std::uint16_t>(configuredPort);
        }
        else if (configuredPort != 0)
        {
            ChipLogError(AppServer,
                         "AppConfig systemConfig.httpServiceListenPort=%d is not a valid TCP port; local admin HTTP "
                         "stays disabled",
                         configuredPort);
        }
    }

    ChipLogProgress(AppServer, "HostConfig + AppConfig loaded (appConfig=%s stateStore=%s); starting the real HostRuntime path",
                    appConfigPath.c_str(), options.stateStorePath.c_str());

    const std::string legacyHomeKitDbPath = LegacyHomeKitDbPath();
    if (!legacyHomeKitDbPath.empty())
    {
        ChipLogProgress(AppServer, "Legacy HomeKit auto import enabled from DXH_LEGACY_HOMEKIT_DB=%s",
                        legacyHomeKitDbPath.c_str());
    }

    return std::shared_ptr<HostBridge>(new HostBridge(std::move(options), adminHttpPort, legacyHomeKitDbPath,
                                                      std::move(logger), std::move(logUploaderOptions)));
}

bool HostBridge::Start()
{
    if (mStarted.load())
    {
        return true;
    }
    mStopRequested.store(false);

    // Optional OTA boot gate (Gate 5).  Only DXH_OTA_ROOT enables it; with the
    // variable unset/empty mOtaGate stays null and the existing path is
    // untouched.  This only reads the environment: the filesystem recovery
    // runs at the top of ThreadMain on the host worker thread, never here.
    if (mOtaGate == nullptr)
    {
        platform::OtaBootGateOptions otaOptions = platform::OtaBootGateOptionsFromEnvironment();
        if (!otaOptions.rootDirectory.empty())
        {
            ChipLogProgress(AppServer, "OTA boot recovery enabled: DXH_OTA_ROOT=%s trialConfirmDelayMs=%lld",
                            otaOptions.rootDirectory.c_str(), static_cast<long long>(otaOptions.trialConfirmDelay.count()));
            mOtaGate = std::make_unique<platform::OtaBootGate>(std::move(otaOptions));
        }
    }

    try
    {
        mThread = std::thread(&HostBridge::ThreadMain, this);
    } catch (const std::exception & error)
    {
        ChipLogError(AppServer, "Could not start the HostRuntime worker thread: %s", error.what());
        return false;
    }
    mStarted.store(true);

    // MatterRuntime invokes the command sink on the Matter thread.  The sink
    // only copies the request into HostBridge's queue; HostRuntime::
    // SubmitCommand() runs on the host worker thread (HostRuntime.h).
    bridge::MatterRuntime::Instance().SetCommandSink(
        [this](const bridge::MatterRuntime::CommandRequest & request) { return EnqueueCommand(request); });

    ArmPublicationTimer();

    // Log uploader (mirrors dxh.homekit.core startUpload()): scans the log
    // directory every minute for rotated files and POSTs them to
    // logHttpClientConfig.  The uploader holds a raw Logger pointer and is
    // joined in Stop() before ~HostBridge clears the logger.
    if (mLogUploaderOptions.has_value() && mLogUploader == nullptr)
    {
        auto uploader = std::make_unique<platform::LogUploader>(*mLogUploaderOptions);
        if (uploader->Start())
        {
            ChipLogProgress(AppServer, "Log uploader started: %s",
                            platform::BuildLogUploadUrl(*mLogUploaderOptions).c_str());
            mLogUploader = std::move(uploader);
        }
        else
        {
            ChipLogError(AppServer, "Could not start the log uploader thread; HTTP log upload stays disabled");
        }
    }

    // Gate 4 local management seam.  Initialize() must run on the Matter
    // thread after Server::Init() (ApplicationInit does) and before the HTTP
    // server can accept commissioning-window requests.
    MatterAdmin::Instance().Initialize();
    UpdateAdminMatterStatus();
    if (!StartAdminHttp())
    {
        ChipLogProgress(AppServer, "Local admin HTTP is not running for this HostBridge instance");
    }
    return true;
}

void HostBridge::Stop()
{
    if (!mStarted.load() && !mThread.joinable())
    {
        return;
    }

    // 0. Stop the local admin HTTP server first.  MatterAdmin::Shutdown()
    //    cancels every waiter and makes queued admin work a no-op; Stop() then
    //    joins the HTTP accept thread (a blocked request read is woken by its
    //    self-pipe).
    MatterAdmin::Instance().Shutdown();
    StopAdminHttp();

    // 1. Stop the Matter-thread publication timer.
    StopPublicationTimer();

    // 2. Hand over the journal entries recorded since the last timer tick so
    //    the host worker can persist them before HostRuntime::Stop().
    CollectPublicationChanges();

    // 3. Leave the host loop and join: HostRuntime::Stop() runs on the host
    //    worker thread before the join returns.
    mStopRequested.store(true);
    mCv.notify_all();
    if (mThread.joinable())
    {
        mThread.join();
    }

    // 4. Clear the MatterRuntime command sink (Matter thread only).  The
    //    OnOff/WindowCovering write handlers are cleared by
    //    MatterRuntime::Shutdown() right after this returns.
    bridge::MatterRuntime::Instance().SetCommandSink(nullptr);

    // 5. Stop the background log uploader; ~HostBridge() clears the Logger
    //    afterwards, so the uploader must be joined first.
    if (mLogUploader != nullptr)
    {
        mLogUploader->Stop();
        mLogUploader.reset();
    }
    StopCloudOtaUpgrade();
    mStarted.store(false);
}

void HostBridge::ArmPublicationTimer()
{
    (void) DeviceLayer::SystemLayer().StartTimer(System::Clock::Milliseconds32(kPublicationTimerMs),
                                                 &HostBridge::OnPublicationTimer, this);
}

void HostBridge::StopPublicationTimer()
{
    DeviceLayer::SystemLayer().CancelTimer(&HostBridge::OnPublicationTimer, this);
}

void HostBridge::OnPublicationTimer(chip::System::Layer * layer, void * appState)
{
    (void) layer;
    auto * self = static_cast<HostBridge *>(appState);
    if (self == nullptr || self->mStopRequested.load())
    {
        return;
    }

    // Refresh the cached Matter fields of GET /api/status here (this timer is
    // already periodic and cheap): the HTTP thread must never read
    // MatterRuntime state directly.
    self->UpdateAdminMatterStatus();

    // BridgeEndpointManager is Matter-thread owned: pull its successful
    // add/remove publication changes here (never in the host worker) and
    // queue them for the host-thread StateStore write.
    self->CollectPublicationChanges();

    if (self->mStopRequested.load())
    {
        return;
    }
    self->ArmPublicationTimer();
}

void HostBridge::CollectPublicationChanges()
{
    std::vector<bridge::EndpointPublicationChange> changes =
        bridge::BridgeEndpointManager::Instance().TakePendingEndpointPublicationChanges();
    if (changes.empty())
    {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (const bridge::EndpointPublicationChange & change : changes)
        {
            mPublicationQueue.push_back(change);
        }
    }
    mCv.notify_one();
}

void HostBridge::PostApply(std::vector<host::StoredEndpointPublication> publications, host::CatalogSnapshot snapshot,
                           bool resetEndpointAllocator)
{
    if (mStopRequested.load())
    {
        return;
    }

    for (const model::EntityRecord & record : snapshot.records)
    {
        RememberProfile(record);
    }

    auto * batch = Platform::New<PostedApply>();
    if (batch == nullptr)
    {
        ChipLogError(AppServer, "HostBridge: out of memory while posting a host snapshot to the Matter thread");
        return;
    }
    batch->owner                  = shared_from_this();
    batch->publications           = std::move(publications);
    batch->snapshot               = std::move(snapshot);
    batch->resetEndpointAllocator = resetEndpointAllocator;

    const CHIP_ERROR err =
        DeviceLayer::PlatformMgr().ScheduleWork(&HostBridge::ApplyPostedBatch, reinterpret_cast<intptr_t>(batch));
    if (err != CHIP_NO_ERROR)
    {
        Platform::Delete(batch);
        ChipLogError(AppServer, "HostBridge: ScheduleWork(ApplyPostedBatch) failed: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

void HostBridge::ApplyPostedBatch(intptr_t context)
{
    auto * batch                      = reinterpret_cast<PostedApply *>(context);
    std::shared_ptr<HostBridge> owner = std::move(batch->owner);
    if (owner->mStopRequested.load())
    {
        Platform::Delete(batch);
        return;
    }

    // Restore persisted publications BEFORE the snapshot creates endpoints:
    // AddDevice() acquires from the same allocator and must get the original
    // endpointId for a previously published stableUid (active or retired row).
    if (!batch->publications.empty())
    {
        std::size_t restored = 0;
        std::size_t failed   = 0;
        for (const host::StoredEndpointPublication & publication : batch->publications)
        {
            const auto result = bridge::BridgeEndpointManager::Instance().RestoreEndpointPublication(
                publication.stableUid, publication.endpointId, publication.active);
            if (result == bridge::EndpointIdAllocator::RestoreResult::kOk)
            {
                ++restored;
            }
            else
            {
                ++failed;
                ChipLogError(AppServer, "Endpoint publication %s -> endpoint %u (active=%d) not restored: %s",
                             model::ToUniqueId(publication.stableUid).c_str(), publication.endpointId, publication.active ? 1 : 0,
                             RestoreResultName(result));
            }
        }
        ChipLogProgress(AppServer, "Restored %zu endpoint publication row(s) into the endpointId allocator (%zu failed)", restored,
                        failed);
    }

    const bridge::MatterRuntime::ApplyStats stats = bridge::MatterRuntime::Instance().ApplySnapshot(batch->snapshot);
    if (batch->resetEndpointAllocator)
    {
        bridge::BridgeEndpointManager::Instance().ResetEndpointIdAllocatorForFactoryReset();
        ChipLogProgress(AppServer, "Endpoint id allocator reset after complete snapshot removal");
    }
    ChipLogProgress(AppServer,
                    "Applied host snapshot to MatterRuntime: added=%u updated=%u removed=%u unchanged=%u unsupported=%u "
                    "skippedUnpublishable=%u stale=%u failed=%u%s",
                    stats.added, stats.updated, stats.removed, stats.unchanged, stats.unsupported, stats.skippedUnpublishable,
                    stats.stale, stats.failed, stats.notInitialized ? " (MatterRuntime not initialized; nothing applied)" : "");

    owner->UpdateAdminMatterStatus();
    Platform::Delete(batch);
}

bool HostBridge::EnqueueCommand(const bridge::MatterRuntime::CommandRequest & request)
{
    // Matter thread.  Copy the whole value object; the host thread consumes
    // it later (HostRuntime::SubmitCommand must not be called from here).
    if (!request.onOff.has_value() && !request.brightnessPercent.has_value() &&
        !request.colorTemperatureKelvin.has_value() && !request.color.has_value() &&
        !request.tiltDegrees.has_value() && !request.liftPercent.has_value() &&
        !request.windowMotion.has_value() && !request.hvacMode.has_value() &&
        !request.targetTemperatureCentiC.has_value() && !request.ventilationMode.has_value())
    {
        ChipLogError(AppServer, "HostBridge: empty Matter command for %s rejected", model::ToUniqueId(request.stableUid).c_str());
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mStopRequested.load() || mCommandQueue.size() >= kMaxQueuedCommands)
        {
            ChipLogError(AppServer, "HostBridge: command queue full or stopping; rejecting command for %s",
                         model::ToUniqueId(request.stableUid).c_str());
            return false;
        }
        mCommandQueue.push_back(request);
    }
    mCv.notify_one();
    return true;
}

host::StateStoreStatus HostBridge::PersistPublicationChange(const bridge::EndpointPublicationChange & change)
{
    if (!change.active)
    {
        // Retirement normally only flips the active flag; the row (and the
        // endpointId it reserves) already exists.
        host::StateStoreStatus status = mRuntime->SetEndpointPublicationActive(change.stableUid, false);
        if (status.ok() || status.code != host::StateStoreErrorCode::kNotFound)
        {
            return status;
        }
        // No row yet (for example the earlier activation save failed): fall
        // through to the full upsert below with the cached profile metadata.
    }

    host::StoredEndpointPublication publication;
    publication.stableUid            = change.stableUid;
    publication.endpointId           = change.endpointId;
    publication.uniqueId             = model::ToUniqueId(change.stableUid);
    publication.active               = change.active;
    publication.configurationVersion = 1; // EntityRecord has no configurationVersion yet; BDBI default is 1.

    const auto cached = mProfileCache.find(change.stableUid);
    if (cached != mProfileCache.end())
    {
        publication.profile         = cached->second.profile;
        publication.profileRevision = cached->second.profileRevision;
    }
    else
    {
        const std::optional<model::EntityRecord> record = mRuntime->Find(change.stableUid);
        if (!record.has_value() || record->profile == model::ProfileId::kUnknown)
        {
            return PublicationError("no known profile for publication stableUid " + model::ToUniqueId(change.stableUid));
        }
        publication.profile         = record->profile;
        publication.profileRevision = record->profileRevision;
    }

    return mRuntime->SaveEndpointPublication(publication);
}

void HostBridge::FlushPublicationQueue()
{
    std::deque<bridge::EndpointPublicationChange> pending;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        pending.swap(mPublicationQueue);
    }
    if (pending.empty())
    {
        return;
    }

    std::size_t saved = 0;
    for (; saved < pending.size(); ++saved)
    {
        const host::StateStoreStatus status = PersistPublicationChange(pending[saved]);
        if (!status.ok())
        {
            if (!mPublicationFailureLogged)
            {
                mPublicationFailureLogged = true;
                ChipLogError(AppServer,
                             "Endpoint publication persist failed for %s -> endpoint %u (active=%d): %s (%s); will retry",
                             model::ToUniqueId(pending[saved].stableUid).c_str(), pending[saved].endpointId,
                             pending[saved].active ? 1 : 0, host::StateStoreErrorName(status.code), status.detail.c_str());
            }
            break;
        }
        if (mPublicationFailureLogged)
        {
            mPublicationFailureLogged = false;
            ChipLogProgress(AppServer, "Endpoint publication persistence recovered");
        }
        ChipLogDetail(AppServer, "Persisted endpoint publication %s -> endpoint %u (active=%d)",
                      model::ToUniqueId(pending[saved].stableUid).c_str(), pending[saved].endpointId,
                      pending[saved].active ? 1 : 0);
    }

    if (saved < pending.size())
    {
        // Put the not-yet-persisted tail back in front of any newer changes so
        // ordering is preserved.  Nothing is dropped: the next tick retries.
        std::lock_guard<std::mutex> lock(mMutex);
        for (std::size_t index = pending.size(); index > saved; --index)
        {
            mPublicationQueue.push_front(pending[index - 1]);
        }
    }
}

void HostBridge::RememberProfile(const model::EntityRecord & record)
{
    mProfileCache[record.stableUid] = CachedProfile{ record.profile, record.profileRevision };
}

void HostBridge::SubmitQueuedCommand(const bridge::MatterRuntime::CommandRequest & request)
{
    host::HostCommandRequest hostRequest;
    hostRequest.stableUid = request.stableUid;
    if (request.onOff.has_value())
    {
        hostRequest.command.onOff = request.onOff;
    }
    if (request.brightnessPercent.has_value())
    {
        hostRequest.command.brightnessPercent = request.brightnessPercent;
    }
    if (request.colorTemperatureKelvin.has_value())
    {
        hostRequest.command.colorTemperatureKelvin = request.colorTemperatureKelvin;
    }
    if (request.color.has_value())
    {
        hostRequest.command.color = request.color;
    }
    if (request.tiltDegrees.has_value())
    {
        hostRequest.command.tiltDegrees = request.tiltDegrees;
    }
    if (request.liftPercent.has_value())
    {
        hostRequest.command.liftPercent = request.liftPercent;
    }
    if (request.windowMotion.has_value())
    {
        hostRequest.command.windowMotion = request.windowMotion;
    }
    if (request.hvacMode.has_value())
    {
        hostRequest.command.hvacMode = request.hvacMode;
    }
    if (request.targetTemperatureCentiC.has_value())
    {
        hostRequest.command.targetTemperatureCentiC = request.targetTemperatureCentiC;
    }
    if (request.ventilationMode.has_value())
    {
        hostRequest.command.ventilationMode = request.ventilationMode;
    }

    const std::string requestId = mRuntime->SubmitCommand(std::move(hostRequest), [](const host::HostCommandResult & result) {
        if (result.ok())
        {
            ChipLogProgress(AppServer, "Host command %s accepted (state follows the host snapshot/events)",
                            result.requestId.c_str());
        }
        else
        {
            ChipLogError(AppServer, "Host command %s failed: %s%s%s", result.requestId.c_str(),
                         host::HostCommandStatusName(result.status), result.detail.empty() ? "" : ": ", result.detail.c_str());
        }
    });
    if (requestId.empty())
    {
        ChipLogError(AppServer, "HostRuntime::SubmitCommand() rejected a Matter command for %s (runtime not ready/busy)",
                     model::ToUniqueId(request.stableUid).c_str());
    }
}

std::uint16_t HostBridge::AdminHttpPort() const
{
    return mAdminHttp != nullptr ? mAdminHttp->BoundPort() : 0;
}

bool HostBridge::IsAdminHttpRunning() const
{
    return mAdminHttp != nullptr && mAdminHttp->IsRunning();
}

bool HostBridge::StartAdminHttp()
{
    if (mAdminHttpPort == 0)
    {
        ChipLogProgress(AppServer,
                        "Local admin HTTP disabled: AppConfig systemConfig.httpServiceListenPort is not configured");
        return false;
    }
    const char * token = std::getenv("DXH_ADMIN_TOKEN");
    if (token == nullptr || token[0] == '\0')
    {
        ChipLogError(AppServer,
                     "Local admin HTTP disabled: DXH_ADMIN_TOKEN is not set; refusing to start an unauthenticated listener");
        return false;
    }

    LocalAdminHttpOptions options;
    // Loopback only.  This composition root never overrides the bind address.
    options.bindAddress    = "127.0.0.1";
    options.port           = mAdminHttpPort;
    options.bearerToken    = token;
    options.serviceVersion = host::ResolveHostVersion();

    LocalAdminCallbacks callbacks;
    callbacks.status = [this]() { return AdminStatusSnapshot(); };
    callbacks.commissioningStatus = [this]() { return AdminCommissioningStatus(); };
    callbacks.commissioningAction = [this](const LocalAdminCommissioningRequest & request) {
        return AdminCommissioningAction(request);
    };
    callbacks.onboarding     = [this]() { return AdminOnboarding(); };
    callbacks.fabrics        = [this]() { return AdminFabrics(); };
    callbacks.fabricRemove   = [this](const LocalAdminFabricRemoveRequest & request) { return AdminFabricRemove(request); };
    callbacks.factoryReset   = [this]() { return AdminFactoryReset(); };

    auto server = std::make_unique<LocalAdminHttp>(std::move(options), std::move(callbacks));
    if (!server->Start())
    {
        ChipLogError(AppServer, "Local admin HTTP could not start on 127.0.0.1:%u: %s",
                     static_cast<unsigned>(mAdminHttpPort), server->LastError().c_str());
        return false;
    }
    ChipLogProgress(AppServer,
                    "Local admin HTTP listening on 127.0.0.1:%u (bearer authentication required; DXH_ADMIN_TOKEN is "
                    "never logged)",
                    static_cast<unsigned>(server->BoundPort()));
    mAdminHttp = std::move(server);
    return true;
}

void HostBridge::StopAdminHttp()
{
    if (mAdminHttp != nullptr)
    {
        mAdminHttp->Stop();
        mAdminHttp.reset();
    }
}

LocalAdminStatus HostBridge::AdminStatusSnapshot() const
{
    std::lock_guard<std::mutex> lock(mAdminStatusMutex);
    return mAdminStatus;
}

LocalAdminCommissioningOutcome HostBridge::AdminCommissioningStatus()
{
    return MapMatterAdminResult(MatterAdmin::Instance().QueryStatus());
}

LocalAdminCommissioningOutcome HostBridge::AdminCommissioningAction(const LocalAdminCommissioningRequest & request)
{
    const bool opening = request.action == LocalAdminCommissioningRequest::Action::kOpen;
    const MatterAdminResult result =
        opening ? MatterAdmin::Instance().OpenWindow(request.timeoutSeconds) : MatterAdmin::Instance().CloseWindow();
    // Audit trail for the authenticated admin operation.  The bearer token is
    // never part of this line; the timeout and the SDK error are not secret.
    if (result.error == MatterAdminError::kNone)
    {
        ChipLogProgress(AppServer, "Local admin HTTP: commissioning-window %s (timeoutSeconds=%u) succeeded",
                        opening ? "open" : "close", static_cast<unsigned>(request.timeoutSeconds));
    }
    else
    {
        ChipLogError(AppServer, "Local admin HTTP: commissioning-window %s (timeoutSeconds=%u) failed: %s%s%s",
                     opening ? "open" : "close", static_cast<unsigned>(request.timeoutSeconds),
                     MatterAdminErrorName(result.error), result.detail.empty() ? "" : " - ", result.detail.c_str());
    }
    return MapMatterAdminResult(result);
}

LocalAdminOnboardingOutcome HostBridge::AdminOnboarding()
{
    const MatterAdminResult result = MatterAdmin::Instance().ReadOnboarding();
    LocalAdminOnboardingOutcome outcome;
    outcome.status = result.onboarding;
    outcome.detail = result.detail;
    MapMatterAdminError(result.error, outcome.httpStatus, outcome.error);
    return outcome;
}

LocalAdminFabricsOutcome HostBridge::AdminFabrics()
{
    const MatterAdminResult result = MatterAdmin::Instance().ListFabrics();
    LocalAdminFabricsOutcome outcome;
    outcome.fabricCount = result.fabricCount;
    outcome.fabrics     = result.fabrics;
    outcome.detail      = result.detail;
    MapMatterAdminError(result.error, outcome.httpStatus, outcome.error);
    return outcome;
}

LocalAdminFabricRemoveOutcome HostBridge::AdminFabricRemove(const LocalAdminFabricRemoveRequest & request)
{
    const MatterAdminResult result = MatterAdmin::Instance().RemoveFabric(static_cast<std::uint8_t>(request.fabricIndex));
    LocalAdminFabricRemoveOutcome outcome;
    outcome.fabricIndex          = request.fabricIndex;
    outcome.removed              = result.removed;
    outcome.remainingFabricCount = result.remainingFabricCount;
    outcome.detail               = result.detail;
    MapMatterAdminError(result.error, outcome.httpStatus, outcome.error);
    if (result.error == MatterAdminError::kNone)
    {
        ChipLogProgress(AppServer, "Local admin HTTP: removed Matter fabric %u (%u fabric(s) remain)",
                        static_cast<unsigned>(request.fabricIndex), static_cast<unsigned>(result.remainingFabricCount));
    }
    else
    {
        ChipLogError(AppServer, "Local admin HTTP: remove Matter fabric %u failed: %s%s%s",
                     static_cast<unsigned>(request.fabricIndex), MatterAdminErrorName(result.error),
                     result.detail.empty() ? "" : " - ", result.detail.c_str());
    }
    return outcome;
}

LocalAdminFactoryResetOutcome HostBridge::AdminFactoryReset()
{
    const MatterAdminResult result = MatterAdmin::Instance().FactoryReset();
    LocalAdminFactoryResetOutcome outcome;
    outcome.scheduled          = result.factoryResetScheduled;
    outcome.fabricTableCleared = result.fabricTableCleared;
    outcome.fabricCount        = result.fabricCount;
    outcome.detail             = result.detail;
    outcome.scope              = "matter-sdk-fabric-table";
    MapMatterAdminError(result.error, outcome.httpStatus, outcome.error);
    if (outcome.error.empty())
    {
        outcome.httpStatus = 202;
        if (outcome.detail.empty())
        {
            outcome.detail = "All Matter fabrics were deleted (SDK fabric delegates clear ACL/group/session state) and "
                             "Server::ScheduleFactoryReset() ran; ConfigurationMgr().InitiateFactoryReset() is "
                             "platform-specific (no-op on Darwin). Host entity state, endpoint publication registry, "
                             "endpoint-id history and cloud binding are NOT cleared";
        }
        ChipLogProgress(AppServer, "Local admin HTTP: Matter factory reset scheduled; fabric table cleared=%d count=%u",
                        outcome.fabricTableCleared ? 1 : 0, static_cast<unsigned>(outcome.fabricCount));
    }
    else
    {
        ChipLogError(AppServer, "Local admin HTTP: Matter factory reset failed: %s%s%s", MatterAdminErrorName(result.error),
                     result.detail.empty() ? "" : " - ", result.detail.c_str());
    }
    return outcome;
}

void HostBridge::UpdateAdminMatterStatus()
{
    // Matter thread only.  Publish copies of MatterRuntime's accumulated
    // counters for GET /api/status; the HTTP thread only reads this snapshot.
    bridge::MatterRuntime & runtime                  = bridge::MatterRuntime::Instance();
    const bridge::MatterRuntime::ApplyStats & stats  = runtime.GetStats();
    std::lock_guard<std::mutex> lock(mAdminStatusMutex);
    mAdminStatus.matterInitialized          = runtime.IsInitialized();
    mAdminStatus.matterAdded                = stats.added;
    mAdminStatus.matterUpdated              = stats.updated;
    mAdminStatus.matterRemoved              = stats.removed;
    mAdminStatus.matterUnchanged            = stats.unchanged;
    mAdminStatus.matterUnsupported          = stats.unsupported;
    mAdminStatus.matterSkippedUnpublishable = stats.skippedUnpublishable;
    mAdminStatus.matterStale                = stats.stale;
    mAdminStatus.matterFailed               = stats.failed;
}

void HostBridge::UpdateAdminHostStatus()
{
    // Host worker thread only.  Publishes a copy of existing HostRuntime
    // getters for GET /api/status; no HTTP thread touches HostRuntime.
    std::lock_guard<std::mutex> lock(mAdminStatusMutex);
    LocalAdminStatus & status = mAdminStatus;
    status.hostSynced         = mSyncedOk;
    if (mRuntime == nullptr)
    {
        status.hostInitialized = false;
        return;
    }
    status.hostInitialized = mRuntime->IsInitialized();
    status.hostEpoch       = mRuntime->HostEpoch();
    const host::CatalogSnapshot snapshot = mRuntime->Snapshot();
    status.snapshotRevision = snapshot.revision;
    status.records          = snapshot.records.size();
    std::size_t present     = 0;
    for (const model::EntityRecord & record : snapshot.records)
    {
        if (record.present)
        {
            ++present;
        }
    }
    status.presentRecords    = present;
    status.pendingRecords    = mRuntime->PendingCount();
    status.persistencePending = mRuntime->PersistencePending();
    status.pendingCommands   = mRuntime->PendingCommandCount();
    status.rpsStarted        = mRuntime->IsRpsStarted();
    status.rpsRunning        = mRuntime->IsRpsRunning();
    status.rpsBound          = mRuntime->IsRpsBound();
    status.pendingRpsEvents  = mRuntime->PendingRpsEventCount();
    status.lanStarted        = mRuntime->IsLanStarted();
    status.lanRunning        = mRuntime->IsLanRunning();
    status.lanBoundPort      = mRuntime->LanBoundPort();
    status.pendingLanEvents  = mRuntime->PendingLanEventCount();
    status.lanLastError      = mRuntime->LanLastError();
    status.mqttStarted       = mRuntime->IsMqttStarted();
    status.mqttRunning       = mRuntime->IsMqttRunning();
    status.mqttConnected     = mRuntime->IsMqttConnected();
    status.mqttSubscribed    = mRuntime->IsMqttSubscribed();
    status.mqttBroker        = mRuntime->MqttBrokerAddress();
    status.pendingMqttEvents = mRuntime->PendingMqttEventCount();
    status.droppedMqttEvents = mRuntime->DroppedMqttEventCount();
    status.mqttLastError     = mRuntime->MqttLastError();
    status.hostControlMode   = mRuntime->HostControlMode();
}

void HostBridge::RetrySynchronize()
{
    host::HostRuntimeSyncResult sync = mRuntime->SynchronizeOnce();
    if (!sync.ok())
    {
        mNextSyncAttempt = std::chrono::steady_clock::now() + kSyncRetryInterval;
        ChipLogError(AppServer, "HostRuntime re-synchronization failed: %s (%s); retrying in 30 s",
                     host::HostRuntimeErrorCodeName(sync.status.code), sync.status.detail.c_str());
        return;
    }

    mSyncedOk = true;
    ChipLogProgress(AppServer, "HostRuntime re-synchronization succeeded: devices=%zu groups=%zu revision=%llu",
                    sync.stats.devicesListed, sync.stats.groupsListed, static_cast<unsigned long long>(sync.snapshotRevision));
    PostApply({}, mRuntime->Snapshot());
}

void HostBridge::SynchronizeFromMqtt()
{
    const host::HostRuntimeSyncResult sync = mRuntime->SynchronizeOnce();
    if (!sync.ok())
    {
        ChipLogError(AppServer, "MQTT-triggered device re-synchronization failed: %s (%s)",
                     host::HostRuntimeErrorCodeName(sync.status.code), sync.status.detail.c_str());
        if (!mSyncedOk)
        {
            mNextSyncAttempt = std::chrono::steady_clock::now() + kSyncRetryInterval;
        }
        return;
    }
    mSyncedOk = true;
    ChipLogProgress(AppServer,
                    "MQTT-triggered device re-synchronization succeeded: devices=%zu groups=%zu revision=%llu",
                    sync.stats.devicesListed, sync.stats.groupsListed,
                    static_cast<unsigned long long>(sync.snapshotRevision));
    PostApply({}, mRuntime->Snapshot());
}

void HostBridge::PollHostOnce()
{
    if (mRuntime == nullptr)
    {
        return;
    }

    // Host worker tick: confirms a healthy trial candidate once its delay has
    // elapsed (no-op when the optional OTA gate is not configured).
    PollOtaConfirmation();

    // Commands accepted from the Matter thread (CommandSink) are submitted on
    // this host thread; HostRuntime validates/builds here and queues the
    // blocking cloud call on its own worker thread.
    std::deque<bridge::MatterRuntime::CommandRequest> commands;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        commands.swap(mCommandQueue);
    }
    for (const bridge::MatterRuntime::CommandRequest & command : commands)
    {
        SubmitQueuedCommand(command);
    }

    FlushPublicationQueue();

    if (mRuntime->PersistencePending())
    {
        const host::HostRuntimeStatus flushStatus = mRuntime->FlushPendingWrites();
        if (!flushStatus.ok())
        {
            ChipLogError(AppServer, "HostRuntime pending-write flush failed: %s (%s)",
                         host::HostRuntimeErrorCodeName(flushStatus.code), flushStatus.detail.c_str());
        }
    }

    const host::HostRuntimeRpsResult rps = mRuntime->DrainRpsEvents();
    if (!rps.ok())
    {
        ChipLogError(AppServer, "HostRuntime RPS drain failed: %s (%s)", host::HostRuntimeErrorCodeName(rps.status.code),
                     rps.status.detail.c_str());
    }

    const host::HostRuntimeLanResult lan = mRuntime->DrainLanEvents();
    if (!lan.ok())
    {
        ChipLogError(AppServer, "HostRuntime LAN drain failed: %s (%s)", host::HostRuntimeErrorCodeName(lan.status.code),
                     lan.status.detail.c_str());
    }

    if (mRuntime->IsMqttStarted())
    {
        const host::HostRuntimeMqttResult mqtt = mRuntime->DrainMqttEvents();
        if (!mqtt.ok())
        {
            ChipLogError(AppServer, "HostRuntime MQTT drain failed: %s (%s)",
                         host::HostRuntimeErrorCodeName(mqtt.status.code), mqtt.status.detail.c_str());
        }
        else
        {
            for (const std::string & warning : mqtt.warnings)
            {
                ChipLogDetail(AppServer, "MQTT: %s", warning.c_str());
            }
        }
        if (mqtt.resyncRequested)
        {
            // Go device service data_change_notice -> syncHapDeviceList():
            // refresh the cloud device list and apply the snapshot to Matter.
            SynchronizeFromMqtt();
        }
        if (mqtt.terminalUnbindRequested || mqtt.deviceClearRequested)
        {
            const bool clearBinding = mqtt.terminalUnbindRequested;
            const host::HostRuntimeStatus cleared = mRuntime->ClearHostEntities(clearBinding);
            if (!cleared.ok())
            {
                ChipLogError(AppServer, "MQTT %s: clearing host entities failed: %s (%s)",
                             clearBinding ? "terminal_unbind/terminal_clear" : "device_clear",
                             host::HostRuntimeErrorCodeName(cleared.code), cleared.detail.c_str());
            }
            else
            {
                ChipLogProgress(AppServer, "MQTT %s: cleared host entities (binding=%d); removing endpoints and resetting Matter fabrics",
                                clearBinding ? "terminal_unbind/terminal_clear" : "device_clear", clearBinding ? 1 : 0);
                mProfileCache.clear();
                PostApply({}, mRuntime->Snapshot(), true);
                const MatterAdminResult reset = MatterAdmin::Instance().FactoryReset();
                if (reset.error != MatterAdminError::kNone)
                {
                    ChipLogError(AppServer, "MQTT %s: Matter fabric reset failed (%s): %s",
                                 clearBinding ? "terminal_unbind/terminal_clear" : "device_clear",
                                 MatterAdminErrorName(reset.error), reset.detail.c_str());
                }
                else
                {
                    ChipLogProgress(AppServer, "MQTT %s: Matter fabrics cleared (remaining=%u)",
                                    clearBinding ? "terminal_unbind/terminal_clear" : "device_clear",
                                    static_cast<unsigned>(reset.fabricCount));
                }
            }
        }
        if (mqtt.rebootRequested)
        {
            const platform::HostPowerStatus reboot = platform::RequestSystemReboot();
            if (!reboot.ok)
            {
                ChipLogError(AppServer, "MQTT terminal_reboot failed: %s", reboot.detail.c_str());
            }
            else
            {
                ChipLogProgress(AppServer, "MQTT terminal_reboot: system reboot requested");
            }
        }
        if (mqtt.otaUpgradeUrl.has_value())
        {
            StartCloudOtaUpgrade(mqtt.otaUpgradeVersion.value_or(std::string()), *mqtt.otaUpgradeUrl);
        }
    }

    PollCloudOtaProgress();
    (void) mRuntime->DrainCommandCompletions();

    // Retry a failed initial snapshot synchronization every 30 s.  The call
    // blocks this host worker thread only, never the Matter thread.
    if (!mSyncedOk && std::chrono::steady_clock::now() >= mNextSyncAttempt)
    {
        RetrySynchronize();
    }

    // Cached copy for GET /api/status (the HTTP thread never calls into
    // HostRuntime).  Refresh at most once a second: Snapshot() copies the
    // whole catalog, so this stays cheap even with 255 records.
    const auto now = std::chrono::steady_clock::now();
    if (now >= mNextAdminHostStatusRefresh)
    {
        mNextAdminHostStatusRefresh = now + std::chrono::seconds(1);
        UpdateAdminHostStatus();
    }
}

void HostBridge::StartCloudOtaUpgrade(const std::string & version, const std::string & url)
{
    {
        std::lock_guard<std::mutex> lock(mOtaUpgradeMutex);
        if (mOtaUpgradeRunning)
        {
            ChipLogError(AppServer, "OTA: cloud upgrade already in progress; ignoring version=%s", version.c_str());
            return;
        }
    }
    if (mOtaUpgradeThread.joinable())
    {
        mOtaUpgradeThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(mOtaUpgradeMutex);
        mOtaUpgradeRunning = true;
        mOtaExitRequested  = false;
    }
    ChipLogProgress(AppServer, "OTA: starting cloud upgrade to version=%s url=%s", version.c_str(), url.c_str());
    try
    {
        mOtaUpgradeThread = std::thread(&HostBridge::RunCloudOtaUpgrade, this, version, url);
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(mOtaUpgradeMutex);
        mOtaUpgradeRunning = false;
        ChipLogError(AppServer, "OTA: could not start the cloud upgrade worker thread");
    }
}

void HostBridge::RunCloudOtaUpgrade(std::string version, std::string url)
{
    platform::OtaCloudUpgradeOptions options;
    const char * root = std::getenv("DXH_OTA_ROOT");
    if (root != nullptr && root[0] != '\0')
    {
        options.otaRoot = std::string(root);
    }
    options.url        = std::move(url);
    options.version    = std::move(version);
    options.onProgress = [this](int percent) {
        std::lock_guard<std::mutex> lock(mOtaUpgradeMutex);
        mOtaProgressQueue.push_back(percent);
    };
    const platform::OtaCloudUpgradeResult result = platform::DownloadAndInstallOtaPackage(options);
    if (!result.ok)
    {
        ChipLogError(AppServer, "OTA: cloud upgrade failed: %s", result.error.c_str());
        std::lock_guard<std::mutex> lock(mOtaUpgradeMutex);
        mOtaUpgradeRunning = false;
        return;
    }
    ChipLogProgress(AppServer, "OTA: cloud upgrade activated release %s; restarting in 2 s", result.releaseId.c_str());
    std::this_thread::sleep_for(std::chrono::seconds(2));
    {
        std::lock_guard<std::mutex> lock(mOtaUpgradeMutex);
        mOtaExitRequested  = true;
        mOtaUpgradeRunning = false;
    }
}

void HostBridge::StopCloudOtaUpgrade()
{
    if (mOtaUpgradeThread.joinable())
    {
        mOtaUpgradeThread.join();
    }
    std::lock_guard<std::mutex> lock(mOtaUpgradeMutex);
    mOtaUpgradeRunning = false;
    mOtaExitRequested  = false;
    mOtaProgressQueue.clear();
}

void HostBridge::PollCloudOtaProgress()
{
    std::vector<int> progress;
    bool exitRequested = false;
    {
        std::lock_guard<std::mutex> lock(mOtaUpgradeMutex);
        progress.swap(mOtaProgressQueue);
        exitRequested     = mOtaExitRequested;
        mOtaExitRequested = false;
    }
    if (mRuntime != nullptr && !progress.empty())
    {
        const std::string hostSequence = mRuntime->HostSequence();
        for (const int percent : progress)
        {
            duwi::JsonValue event = duwi::JsonValue::MakeObject();
            event.Set("ota_process", static_cast<std::int64_t>(percent));
            duwi::JsonValue data = duwi::JsonValue::MakeObject();
            data.Set("sequence", hostSequence);
            data.Set("event", event);
            duwi::JsonValue command = duwi::JsonValue::MakeObject();
            const long long stamp = static_cast<long long>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
            command.Set("traceId", std::string("ota-") + std::to_string(stamp) + "-" + std::to_string(percent));
            command.Set("version", std::string("1.0"));
            command.Set("type", std::string("terminal.host"));
            command.Set("data", data);
            (void) mRuntime->PublishMqttCommand(duwi::DuwiMqttPublishChannel::TerminalEvent, command);
        }
    }
    if (exitRequested)
    {
        RequestMatterEventLoopStop("cloud OTA release activated");
    }
}

void HostBridge::PollOtaConfirmation()
{
    if (mOtaGate == nullptr || !mOtaGate->ConfirmationPending())
    {
        return;
    }
    platform::OtaStatus otaStatus;
    const platform::OtaBootGate::PollOutcome outcome = mOtaGate->PollConfirmation(std::chrono::steady_clock::now(), &otaStatus);
    if (outcome == platform::OtaBootGate::PollOutcome::kConfirmed)
    {
        ChipLogProgress(AppServer, "OTA: release %s confirmed healthy", mOtaGate->Result().releaseId.c_str());
        UpdateAdminOtaStatus();
    }
    else if (outcome == platform::OtaBootGate::PollOutcome::kConfirmationFailed)
    {
        ChipLogError(AppServer, "OTA: ConfirmHealthy failed (%s: %s); the boot count will roll the trial back after a restart",
                     platform::OtaErrorName(otaStatus.code), otaStatus.detail.c_str());
        UpdateAdminOtaStatus();
    }
}

void HostBridge::UpdateAdminOtaStatus()
{
    // Host worker thread only.  Publishes a copy for GET /api/status; HTTP
    // threads only read the snapshot under mAdminStatusMutex.
    std::lock_guard<std::mutex> lock(mAdminStatusMutex);
    LocalAdminStatus & status = mAdminStatus;
    if (mOtaGate == nullptr)
    {
        status.otaEnabled = false;
        status.otaAction.clear();
        status.otaReleaseId.clear();
        status.otaTrialBootCount      = 0;
        status.otaConfirmationPending = false;
        return;
    }
    const platform::OtaBootGateResult & ota = mOtaGate->Result();
    status.otaEnabled                       = ota.enabled;
    status.otaAction                        = ota.enabled ? platform::OtaBootActionName(ota.action) : "";
    status.otaReleaseId                     = ota.releaseId;
    status.otaTrialBootCount                = ota.trialBootCount;
    status.otaConfirmationPending           = mOtaGate->ConfirmationPending();
}

void HostBridge::RequestMatterEventLoopStop(const char * reason)
{
    ChipLogError(AppServer,
                 "OTA: posting a Matter event-loop stop request (%s); the process must exit so the service manager "
                 "restarts the binary from <root>/current",
                 reason);
    // Called from the host worker thread.  ScheduleLambda posts to the Matter
    // thread; calling StopEventLoopTask from inside a work item makes
    // RunEventLoop() return, after which ChipLinuxAppMainLoop runs
    // ApplicationShutdown() and the process exits for the service manager.
    DeviceLayer::SystemLayer().ScheduleLambda([]() { (void) DeviceLayer::PlatformMgr().StopEventLoopTask(); });
}

void HostBridge::ThreadMain()
{
    try
    {
        // Optional OTA boot recovery: runs on the host worker thread, before
        // the legacy import and HostRuntime::Initialize().  With no gate
        // (DXH_OTA_ROOT unset/empty) this whole block does nothing.
        if (mOtaGate != nullptr)
        {
            const platform::OtaBootGateResult & ota = mOtaGate->Start();
            switch (ota.action)
            {
            case platform::OtaBootAction::kNoRelease:
                ChipLogProgress(AppServer, "OTA: no installed release; continuing with the bundled binary");
                break;
            case platform::OtaBootAction::kBootConfirmed:
                ChipLogProgress(AppServer, "OTA: current release %s is confirmed", ota.releaseId.c_str());
                break;
            case platform::OtaBootAction::kBootTrial:
                ChipLogProgress(AppServer,
                                "OTA: release %s is a trial candidate (trial boot %d); waiting for host health confirmation",
                                ota.releaseId.c_str(), ota.trialBootCount);
                break;
            case platform::OtaBootAction::kRolledBack:
            case platform::OtaBootAction::kRestored:
                ChipLogError(AppServer,
                             "OTA: startup recovery switched current to release %s (action=%s); requesting a restart so "
                             "the service manager starts the switched binary",
                             ota.releaseId.c_str(), platform::OtaBootActionName(ota.action));
                UpdateAdminOtaStatus();
                RequestMatterEventLoopStop(platform::OtaBootActionName(ota.action));
                return;
            case platform::OtaBootAction::kError:
                ChipLogError(AppServer, "OTA: boot recovery failed (%s: %s); continuing boot without OTA confirmation",
                             platform::OtaErrorName(ota.status.code), ota.status.detail.c_str());
                break;
            }
            UpdateAdminOtaStatus();
        }

        if (!mLegacyHomeKitDbPath.empty())
        {
            host::LegacyStableUidFactory stableUidFactory = mOptions.stableUidFactory;
            if (!stableUidFactory)
            {
                stableUidFactory = []() { return platform::GenerateStableUid(); };
            }
            host::LegacyHomeKitImportReport legacyReport;
            const host::StateStoreStatus legacyStatus = host::RunLegacyHomeKitStartupImport(
                mOptions.stateStorePath, mLegacyHomeKitDbPath, stableUidFactory, legacyReport);
            if (!legacyStatus.ok())
            {
                ChipLogError(AppServer,
                             "Legacy HomeKit import failed before HostRuntime initialization "
                             "(DXH_LEGACY_HOMEKIT_DB=%s stateStore=%s): %s (%s); HostRuntime not initialized",
                             mLegacyHomeKitDbPath.c_str(), mOptions.stateStorePath.c_str(),
                             host::StateStoreErrorName(legacyStatus.code), legacyStatus.detail.c_str());
                return;
            }
            ChipLogProgress(AppServer,
                            "Legacy HomeKit import complete: devices rows=%llu imported=%llu linkedExisting=%llu "
                            "alreadyImported=%llu skippedInvalid=%llu unknownProfile=%llu; groups rows=%llu imported=%llu "
                            "linkedExisting=%llu alreadyImported=%llu skippedInvalid=%llu unknownProfile=%llu; "
                            "bindingRows=%llu (counted only, not imported); warnings=%zu",
                            static_cast<unsigned long long>(legacyReport.deviceRows),
                            static_cast<unsigned long long>(legacyReport.devicesImported),
                            static_cast<unsigned long long>(legacyReport.devicesLinkedExisting),
                            static_cast<unsigned long long>(legacyReport.devicesAlreadyImported),
                            static_cast<unsigned long long>(legacyReport.devicesSkippedInvalid),
                            static_cast<unsigned long long>(legacyReport.devicesUnknownProfile),
                            static_cast<unsigned long long>(legacyReport.groupRows),
                            static_cast<unsigned long long>(legacyReport.groupsImported),
                            static_cast<unsigned long long>(legacyReport.groupsLinkedExisting),
                            static_cast<unsigned long long>(legacyReport.groupsAlreadyImported),
                            static_cast<unsigned long long>(legacyReport.groupsSkippedInvalid),
                            static_cast<unsigned long long>(legacyReport.groupsUnknownProfile),
                            static_cast<unsigned long long>(legacyReport.bindingRows),
                            legacyReport.warnings.size());
        }

        mRuntime = std::make_unique<host::HostRuntime>(mOptions);

        const host::HostRuntimeStatus initStatus = mRuntime->Initialize();
        if (!initStatus.ok())
        {
            ChipLogError(AppServer, "HostRuntime initialization failed: %s (%s)", host::HostRuntimeErrorCodeName(initStatus.code),
                         initStatus.detail.c_str());
            mRuntime.reset();
            return;
        }
        ChipLogProgress(AppServer, "HostRuntime initialized: stateStore=%s hostEpoch=%s", mOptions.stateStorePath.c_str(),
                        mRuntime->HostEpoch().c_str());
        UpdateAdminHostStatus();

        // The host worker is healthy enough to start the trial confirmation
        // countdown: HostRuntime::Initialize() succeeded.  PollHostOnce() then
        // calls ConfirmHealthy() once the delay has elapsed.
        if (mOtaGate != nullptr && mOtaGate->ConfirmationPending() && mOtaGate->ReportHostHealthy(std::chrono::steady_clock::now()))
        {
            ChipLogProgress(AppServer, "OTA: host runtime initialized; trial release %s will be confirmed healthy after the delay",
                            mOtaGate->Result().releaseId.c_str());
        }

        // 1. Durable endpoint publications come first: the endpointId
        //    allocator must know every persisted stableUid -> endpointId row
        //    before the first snapshot creates any endpoint.
        std::vector<host::StoredEndpointPublication> publications;
        const host::StateStoreStatus publicationStatus = mRuntime->LoadEndpointPublications(publications);
        if (!publicationStatus.ok())
        {
            ChipLogError(AppServer, "HostRuntime: LoadEndpointPublications failed: %s (%s)",
                         host::StateStoreErrorName(publicationStatus.code), publicationStatus.detail.c_str());
        }

        // 2. Last-known snapshot restored from the StateStore: availability is
        //    kStale, so cached endpoints are created with Reachable=false until
        //    a fresh host snapshot arrives.
        PostApply(std::move(publications), mRuntime->Snapshot());

        // 3. Entity events: fired on this host thread; PostApplyRecord copies
        //    the record and schedules Matter-thread work (safe from any thread).
        mRuntime->SetEventSink([this](std::shared_ptr<const model::EntityRecord> record) {
            if (record != nullptr)
            {
                RememberProfile(*record);
                bridge::MatterRuntime::Instance().PostApplyRecord(*record);
            }
        });

        // 4. First full synchronization on this worker thread (never on the
        //    Matter thread).  Changed records are delivered through the sink
        //    above; the full snapshot below is the authoritative reconciliation
        //    (records with equal revisions are no-ops in MatterRuntime).
        host::HostRuntimeSyncResult sync = mRuntime->SynchronizeOnce();
        if (sync.ok())
        {
            mSyncedOk = true;
            ChipLogProgress(AppServer, "HostRuntime initial synchronization complete: devices=%zu groups=%zu revision=%llu",
                            sync.stats.devicesListed, sync.stats.groupsListed,
                            static_cast<unsigned long long>(sync.snapshotRevision));
        }
        else
        {
            mNextSyncAttempt = std::chrono::steady_clock::now() + kSyncRetryInterval;
            ChipLogError(AppServer, "HostRuntime initial synchronization failed: %s (%s); retrying every 30 s",
                         host::HostRuntimeErrorCodeName(sync.status.code), sync.status.detail.c_str());
        }
        PostApply({}, mRuntime->Snapshot());

        // Minimal host tick loop (NOT a general Host event loop yet).
        // TODO(v2): periodic successful re-synchronisation and the general
        // Host event loop (MQTT etc.) are later phases.  Only a failed initial
        // SynchronizeOnce() is retried (see PollHostOnce()).
        while (!mStopRequested.load())
        {
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mCv.wait_for(lock, kHostTickInterval, [this] { return mStopRequested.load(); });
            }
            if (mStopRequested.load())
            {
                break;
            }
            PollHostOnce();
        }

        // Final attempt to persist what is still queued before the StateStore
        // closes inside HostRuntime::Stop().
        FlushPublicationQueue();
    } catch (const std::exception & error)
    {
        ChipLogError(AppServer, "HostRuntime worker thread aborted by an exception: %s", error.what());
    } catch (...)
    {
        ChipLogError(AppServer, "HostRuntime worker thread aborted by an unknown exception");
    }

    if (mRuntime != nullptr)
    {
        const host::HostRuntimeStatus stopStatus = mRuntime->Stop();
        if (!stopStatus.ok())
        {
            ChipLogError(AppServer, "HostRuntime stop failed: %s (%s)", host::HostRuntimeErrorCodeName(stopStatus.code),
                         stopStatus.detail.c_str());
        }
        else
        {
            ChipLogProgress(AppServer, "HostRuntime stopped (host worker thread)");
        }
        mRuntime.reset();
    }
}

} // namespace dxh::app
