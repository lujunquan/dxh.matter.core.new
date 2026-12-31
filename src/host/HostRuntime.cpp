/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * HostRuntime phase 1 + 2 + 3 + 5: synchronous cloud snapshot sync core, the
 * RPS status-push apply path, the LAN UDP status-push path and the MQTT cloud
 * channel.  The policy contract is documented in HostRuntime.h; only
 * implementation notes live here.
 */

#include "host/HostRuntime.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#if defined(__APPLE__)
#include <net/if_dl.h>
#else
#include <netpacket/packet.h>
#endif

#include "duwi/Crypto.h"
#include "host/DeviceStateMapper.h"
#include "model/ProfileValidation.h"
#include "platform/AppConfig.h"
#include "platform/Log.h"
#include "platform/SecureRandom.h"

namespace dxh::host {

namespace {

constexpr int kMaxRandomAttempts = 8;

bool IsZeroUid(const model::StableUid & uid)
{
    for (const uint8_t byte : uid)
    {
        if (byte != 0)
        {
            return false;
        }
    }
    return true;
}

// Go command.IsDeviceCommandType: the LAN device-command types that produce
// DeviceStatusSyncEvent -> UpdateHapDeviceStatus.
bool IsLanDeviceCommandType(const std::string & type)
{
    return type == "device.power" || type == "device.light" || type == "device.curtain" || type == "device.hvac" ||
        type == "device.remote" || type == "device.video" || type == "device.switch_panel" || type == "device.protocol" ||
        type == "device.security_sensor";
}

HostRuntimeStatus MakeError(HostRuntimeErrorCode code, std::string detail)
{
    HostRuntimeStatus status;
    status.code   = code;
    status.detail = std::move(detail);
    return status;
}

void AppendDetail(HostRuntimeStatus & status, const std::string & text)
{
    if (text.empty())
    {
        return;
    }
    if (!status.detail.empty())
    {
        status.detail += "; ";
    }
    status.detail += text;
}

std::string DescribeStoreStatus(const char * operation, const StateStoreStatus & status)
{
    std::string text = operation;
    text += ": ";
    text += StateStoreErrorName(status.code);
    if (status.sqliteCode != 0)
    {
        text += " (sqlite ";
        text += std::to_string(status.sqliteCode);
        text += ')';
    }
    if (!status.detail.empty())
    {
        text += ": ";
        text += status.detail;
    }
    return text;
}

StateStoreStatus MakeStoreError(StateStoreErrorCode code, const char * detail)
{
    StateStoreStatus status;
    status.code   = code;
    status.detail = detail;
    return status;
}

bool SourceListContains(const std::vector<model::SourceKey> & sources, const model::SourceKey & key)
{
    return std::any_of(sources.begin(), sources.end(),
                       [&key](const model::SourceKey & item) { return model::SameEntityIdentity(item, key); });
}

std::string DescribeSourceKey(const model::SourceKey & key)
{
    std::string text = key.kind == model::EntityKind::kGroup ? "group " : "device ";
    text += key.houseNo;
    text += '/';
    text += key.terminalSequence;
    text += '/';
    text += std::to_string(key.routeNum);
    text += '/';
    text += key.objectNo;
    return text;
}

model::EntityRecord RecordFromMapped(const MappedEntity & mapped, const model::StableUid & uid)
{
    model::EntityRecord record;
    record.stableUid       = uid;
    record.kind            = mapped.kind;
    record.sourceKey       = mapped.sourceKey;
    record.present         = true;
    record.name            = mapped.name;
    record.profile         = mapped.profile;
    record.profileRevision = 1;
    record.online          = mapped.online;
    record.availability    = model::Availability::kFresh;
    record.state           = mapped.state;
    record.sourceTypeNo    = mapped.sourceTypeNo;
    record.sourceSubTypeNo = mapped.sourceSubTypeNo;
    record.model           = mapped.model;
    record.firmware        = mapped.firmware;
    record.hostSequence    = mapped.hostSequence;
    record.syncHostSequences = mapped.syncHostSequences;
    return record;
}

void ApplyCommandCloudResult(HostCommandResult & result, const duwi::CloudResult<bool> & cloud)
{
    if (cloud.ok() && cloud.value)
    {
        result.status = HostCommandStatus::kAccepted;
        result.detail.clear();
        return;
    }
    if (cloud.ok())
    {
        result.status = HostCommandStatus::kIndeterminate;
        result.detail = "CloudApi batch command returned ok without a confirmation value";
        return;
    }
    result.cloudError = cloud.error;
    result.detail     = cloud.error.ToString();
    switch (cloud.error.kind)
    {
    case duwi::CloudErrorKind::kTransport:
    case duwi::CloudErrorKind::kProtocol:
        result.status = HostCommandStatus::kIndeterminate;
        break;
    case duwi::CloudErrorKind::kApi:
    case duwi::CloudErrorKind::kAuth:
    case duwi::CloudErrorKind::kNotReady:
    case duwi::CloudErrorKind::kInvalidArgument:
    case duwi::CloudErrorKind::kNone:
        result.status = HostCommandStatus::kRejected;
        break;
    }
}

const char * kMqttResultSuccess = "0000";
const char * kMqttResultFail    = "9999";
const char * kMqttCommandVersion = "1.0";
const char * kMqttTypeSysReply   = "sys.reply";
const char * kMqttTypeTerminalHost = "terminal.host";
const char * kMqttTypeDeviceProtocol = "device.protocol";
const char * kMqttHostControlModeAuto = "auto";
const char * kMqttHostControlModeLan  = "lan";

std::string JsonStringField(const duwi::JsonValue & object, std::string_view key)
{
    const duwi::JsonValue * value = object.Find(key);
    return (value != nullptr && value->IsString()) ? value->AsString() : std::string();
}

const duwi::JsonValue * FindJsonObject(const duwi::JsonValue & object, std::string_view key)
{
    const duwi::JsonValue * value = object.Find(key);
    return (value != nullptr && value->IsObject()) ? value : nullptr;
}

duwi::JsonValue MakeDuwiCommand(const std::string & traceId, const std::string & type, const duwi::JsonValue & data)
{
    duwi::JsonValue command = duwi::JsonValue::MakeObject();
    command.Set("traceId", traceId);
    command.Set("version", std::string(kMqttCommandVersion));
    command.Set("type", type);
    command.Set("data", data);
    return command;
}

const char * MqttPublishChannelName(duwi::DuwiMqttPublishChannel channel) noexcept
{
    switch (channel)
    {
    case duwi::DuwiMqttPublishChannel::SystemService:
        return "system_service";
    case duwi::DuwiMqttPublishChannel::TerminalProperty:
        return "terminal_property";
    case duwi::DuwiMqttPublishChannel::TerminalService:
        return "terminal_service";
    case duwi::DuwiMqttPublishChannel::TerminalEvent:
        return "terminal_event";
    case duwi::DuwiMqttPublishChannel::DeviceProperty:
        return "device_property";
    case duwi::DuwiMqttPublishChannel::DeviceService:
        return "device_service";
    }
    return "unknown";
}

std::string FormatMacAddress(const unsigned char * bytes)
{
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(17);
    for (int index = 0; index < 6; ++index)
    {
        if (index > 0)
        {
            out.push_back(':');
        }
        out.push_back(kHex[(bytes[index] >> 4) & 0x0Fu]);
        out.push_back(kHex[bytes[index] & 0x0Fu]);
    }
    return out;
}

/// Best-effort equivalent of Go network.GetIpAndMac(): first non-loopback,
/// up interface that has an IPv4 address and a 6-byte link address.
void CollectHostIpAndMac(std::string & outIp, std::string & outMac)
{
    outIp.clear();
    outMac.clear();
    ifaddrs * head = nullptr;
    if (::getifaddrs(&head) != 0)
    {
        return;
    }
    std::string fallbackIp;
    for (ifaddrs * item = head; item != nullptr; item = item->ifa_next)
    {
        if (item->ifa_addr == nullptr || item->ifa_name == nullptr)
        {
            continue;
        }
        if ((item->ifa_flags & IFF_UP) == 0 || (item->ifa_flags & IFF_LOOPBACK) != 0)
        {
            continue;
        }
        if (item->ifa_addr->sa_family != AF_INET)
        {
            continue;
        }
        const sockaddr_in * address = reinterpret_cast<const sockaddr_in *>(item->ifa_addr);
        char text[INET_ADDRSTRLEN]        = {};
        if (::inet_ntop(AF_INET, &address->sin_addr, text, sizeof(text)) == nullptr)
        {
            continue;
        }
        if (fallbackIp.empty())
        {
            fallbackIp = text;
        }
        std::string mac;
        for (ifaddrs * link = head; link != nullptr; link = link->ifa_next)
        {
            if (link->ifa_addr == nullptr || link->ifa_name == nullptr)
            {
                continue;
            }
            if (std::string(link->ifa_name) != item->ifa_name)
            {
                continue;
            }
#if defined(__APPLE__)
            if (link->ifa_addr->sa_family != AF_LINK)
            {
                continue;
            }
            const sockaddr_dl * linkData = reinterpret_cast<const sockaddr_dl *>(link->ifa_addr);
            if (linkData->sdl_alen != 6)
            {
                continue;
            }
            const unsigned char * bytes = reinterpret_cast<const unsigned char *>(LLADDR(linkData));
#else
            if (link->ifa_addr->sa_family != AF_PACKET)
            {
                continue;
            }
            const sockaddr_ll * linkData = reinterpret_cast<const sockaddr_ll *>(link->ifa_addr);
            if (linkData->sll_halen != 6)
            {
                continue;
            }
            const unsigned char * bytes = linkData->sll_addr;
#endif
            mac = FormatMacAddress(bytes);
            break;
        }
        if (!mac.empty())
        {
            outIp  = text;
            outMac = mac;
            break;
        }
    }
    ::freeifaddrs(head);
    if (outIp.empty())
    {
        outIp = fallbackIp;
    }
}

/// Go hostSystemHandler.GetStorageInfo(): disk.Usage("/").UsedPercent,
/// truncated to int (int(float64) in Go).
int HostStorageUsedPercent()
{
    std::error_code ec;
    const std::filesystem::space_info info = std::filesystem::space("/", ec);
    if (ec || info.capacity == 0)
    {
        return -1;
    }
    const std::uintmax_t used = info.capacity - info.free;
    const double percent      = (static_cast<double>(used) * 100.0) / static_cast<double>(info.capacity);
    if (percent <= 0.0)
    {
        return 0;
    }
    if (percent >= 100.0)
    {
        return 100;
    }
    return static_cast<int>(percent);
}

} // namespace

const char * HostRuntimeErrorCodeName(HostRuntimeErrorCode code) noexcept
{
    switch (code)
    {
    case HostRuntimeErrorCode::kNone:
        return "none";
    case HostRuntimeErrorCode::kInvalidOptions:
        return "invalid-options";
    case HostRuntimeErrorCode::kNotInitialized:
        return "not-initialized";
    case HostRuntimeErrorCode::kAlreadyInitialized:
        return "already-initialized";
    case HostRuntimeErrorCode::kBusy:
        return "busy";
    case HostRuntimeErrorCode::kRandomFailed:
        return "random-failed";
    case HostRuntimeErrorCode::kStateStoreOpenFailed:
        return "state-store-open-failed";
    case HostRuntimeErrorCode::kStateStoreLoadFailed:
        return "state-store-load-failed";
    case HostRuntimeErrorCode::kCatalogRestoreFailed:
        return "catalog-restore-failed";
    case HostRuntimeErrorCode::kLoginFailed:
        return "login-failed";
    case HostRuntimeErrorCode::kDevicesFetchFailed:
        return "devices-fetch-failed";
    case HostRuntimeErrorCode::kGroupsFetchFailed:
        return "groups-fetch-failed";
    case HostRuntimeErrorCode::kStateMappingFailed:
        return "state-mapping-failed";
    case HostRuntimeErrorCode::kInvalidSourceKey:
        return "invalid-source-key";
    case HostRuntimeErrorCode::kDuplicateSourceKey:
        return "duplicate-source-key";
    case HostRuntimeErrorCode::kProfileChanged:
        return "profile-changed";
    case HostRuntimeErrorCode::kCatalogRejected:
        return "catalog-rejected";
    case HostRuntimeErrorCode::kPersistenceFailed:
        return "persistence-failed";
    case HostRuntimeErrorCode::kStateStoreCloseFailed:
        return "state-store-close-failed";
    case HostRuntimeErrorCode::kInternalError:
        return "internal-error";
    }
    return "unknown";
}

const char * HostCommandRouteName(HostCommandRoute route) noexcept
{
    switch (route)
    {
    case HostCommandRoute::kCloud:
        return "cloud";
    case HostCommandRoute::kLan:
        return "lan";
    }
    return "unknown";
}

std::string ResolveHostVersion()
{
    const char * env = std::getenv("DXH_VERSION");
    if (env != nullptr && env[0] != '\0')
    {
        return std::string(env);
    }
#ifdef DXH_HOST_VERSION
    if (DXH_HOST_VERSION[0] != '\0')
    {
        return std::string(DXH_HOST_VERSION);
    }
#endif
    return std::string("dev");
}

const char * HostCommandStatusName(HostCommandStatus status) noexcept
{
    switch (status)
    {
    case HostCommandStatus::kNone:
        return "none";
    case HostCommandStatus::kAccepted:
        return "accepted";
    case HostCommandStatus::kRejected:
        return "rejected";
    case HostCommandStatus::kUnsupported:
        return "unsupported";
    case HostCommandStatus::kIndeterminate:
        return "indeterminate";
    case HostCommandStatus::kTimeout:
        return "timeout";
    case HostCommandStatus::kUnknownUid:
        return "unknown-uid";
    case HostCommandStatus::kNotPresent:
        return "not-present";
    case HostCommandStatus::kNotPublishable:
        return "not-publishable";
    case HostCommandStatus::kNotInitialized:
        return "not-initialized";
    case HostCommandStatus::kBusy:
        return "busy";
    }
    return "unknown";
}

HostRuntime::HostRuntime(HostRuntimeOptions options) : mOptions(std::move(options)) {}

HostRuntime::~HostRuntime()
{
    // Do not deliver entity callbacks while the runtime is being destroyed.
    mUserSink = {};
    if (mState == State::kReady)
    {
        (void) Stop();
    }
}

HostRuntimeOptions MakeHostRuntimeOptions(const platform::HostConfig & hostConfig, const platform::AppConfig & appConfig,
                                          std::string stateStorePath)
{
    HostRuntimeOptions options;
    options.cloud = platform::MakeCloudApiOptions(appConfig, hostConfig);
    if (stateStorePath.empty() && appConfig.duwiSqliteConfig.has_value())
    {
        stateStorePath = platform::ResolveSqliteDatabasePath(*appConfig.duwiSqliteConfig);
    }
    options.stateStorePath = std::move(stateStorePath);
    options.hostSequence   = hostConfig.hostSequence;
    options.shortCode      = hostConfig.shortCode;
    options.hostVersion    = ResolveHostVersion();
    options.mqtt           = MakeMqttCloudServiceOptions(hostConfig, appConfig);

    if (appConfig.duwiRpsConfig.has_value())
    {
        const platform::DuwiRpsConfig & rps = *appConfig.duwiRpsConfig;
        options.rps.appKey                  = rps.appKey;
        options.rps.secretKey               = rps.secretKey;
        if (!rps.rpsScheme.empty() && !rps.rpsHost.empty())
        {
            // Go baseline: url.URL{Scheme: RPSScheme, Host: RPSHost, Path: "/"}.
            options.rps.url = rps.rpsScheme + "://" + rps.rpsHost + "/";
        }
    }
    return options;
}

RpsBindCredentialsProvider MakeCloudRpsBindCredentialsProvider(duwi::CloudApi & cloud)
{
    duwi::CloudApi * const cloudPtr = &cloud;
    return [cloudPtr]() -> std::optional<RpsBindCredentials> {
        const duwi::CloudSessionInfo info = cloudPtr->SessionInfo();
        if (info.accessToken.empty() || info.houseNo.empty())
        {
            return std::nullopt;
        }
        RpsBindCredentials credentials;
        credentials.accessToken = info.accessToken;
        credentials.houseNo     = info.houseNo;
        return credentials;
    };
}

LanUdpSecretKeyProvider MakeCloudLanSecretKeyProvider(duwi::CloudApi & cloud)
{
    duwi::CloudApi * const cloudPtr = &cloud;
    return [cloudPtr]() { return cloudPtr->SessionInfo().lanSecretKey; };
}

std::vector<std::string> CollectLocalIpv4Addresses()
{
    std::vector<std::string> addresses;
    ifaddrs * head = nullptr;
    if (::getifaddrs(&head) != 0)
    {
        return addresses;
    }
    for (ifaddrs * item = head; item != nullptr; item = item->ifa_next)
    {
        if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET || (item->ifa_flags & IFF_LOOPBACK) != 0 ||
            (item->ifa_flags & IFF_UP) == 0)
        {
            continue;
        }
        const sockaddr_in * address = reinterpret_cast<const sockaddr_in *>(item->ifa_addr);
        char text[INET_ADDRSTRLEN]  = {};
        if (::inet_ntop(AF_INET, &address->sin_addr, text, sizeof(text)) == nullptr)
        {
            continue;
        }
        if (std::find(addresses.begin(), addresses.end(), text) == addresses.end())
        {
            addresses.emplace_back(text);
        }
    }
    ::freeifaddrs(head);
    return addresses;
}

HostRuntimeStatus HostRuntime::Initialize()
{
    if (mState == State::kReady)
    {
        return MakeError(HostRuntimeErrorCode::kAlreadyInitialized, "HostRuntime is already initialized");
    }
    if (mOptions.stateStorePath.empty())
    {
        return MakeError(HostRuntimeErrorCode::kInvalidOptions, "stateStorePath must not be empty");
    }
    if (mOptions.cloud.baseUrl.empty())
    {
        return MakeError(HostRuntimeErrorCode::kInvalidOptions, "cloud.baseUrl must not be empty");
    }
    if (mOptions.routeNum.empty())
    {
        return MakeError(HostRuntimeErrorCode::kInvalidOptions, "routeNum must not be empty");
    }

    // Drop anything left over from an earlier failed/stopped session.
    StopNetworkMonitorLocked();
    StopLanLocked();
    StopRpsLocked();
    StopMqttLocked();
    mHostControlMode = kMqttHostControlModeAuto;
    mTraceCounter    = 0;
    mNetworkNormal.store(mOptions.networkNormal);
    mHostIpBySequence.clear();
    mLanLifecycleStarted = false;
    {
        std::lock_guard<std::mutex> lock(mBindingMutex);
        mPersistedLanSecretKey.clear();
    }
    {
        std::lock_guard<std::mutex> lock(mMqttQueueMutex);
        mMqttQueue.clear();
        mMqttDroppedEvents = 0;
    }
    StopCommandWorkerLocked();
    {
        std::lock_guard<std::mutex> lock(mCommandMutex);
        mCommandWorkQueue.clear();
        mCommandCompletions.clear();
        mCommandWorkerStarted         = false;
        mCommandWorkerStopRequested   = false;
        mCommandWorkerBusy            = false;
        mDeliveringCommandCompletions = false;
    }
    mNextCommandSequence.store(0, std::memory_order_relaxed);
    mCloud.reset();
    mStore.reset();
    mCatalog.reset();
    mPending.clear();
    mDirty.clear();
    mDeleted.clear();
    mOutbox.clear();
    mHasCloudSession    = false;
    mInProgress         = false;
    mDispatching        = false;
    mLocalIpv4Addresses = CollectLocalIpv4Addresses();

    std::string hostEpoch;
    for (int attempt = 0; attempt < kMaxRandomAttempts; ++attempt)
    {
        std::optional<std::string> candidate =
            mOptions.hostEpochFactory ? mOptions.hostEpochFactory() : platform::GenerateHostEpoch();
        if (candidate.has_value() && !candidate->empty())
        {
            hostEpoch = std::move(*candidate);
            break;
        }
    }
    if (hostEpoch.empty())
    {
        return MakeError(HostRuntimeErrorCode::kRandomFailed, "could not generate a non-empty hostEpoch");
    }

    // The Go baseline creates the configured SQLite directory before
    // opening the database (database.go MakeDir).  Do it here, on the host
    // worker thread, so a fresh deployment with path "db/" works.
    {
        std::error_code ec;
        const std::filesystem::path dbPath(mOptions.stateStorePath);
        const std::filesystem::path parent = dbPath.parent_path();
        if (!parent.empty() && !std::filesystem::is_directory(parent, ec))
        {
            ec.clear();
            std::filesystem::create_directories(parent, ec);
            if (ec || !std::filesystem::is_directory(parent))
            {
                return MakeError(HostRuntimeErrorCode::kStateStoreOpenFailed,
                                 "cannot create stateStore directory '" + parent.string() + "': " +
                                     (ec ? ec.message() : "not a directory"));
            }
        }
    }

    auto store                   = std::make_unique<StateStore>();
    StateStoreStatus storeStatus = store->Open(mOptions.stateStorePath);
    if (!storeStatus.ok())
    {
        return MakeError(HostRuntimeErrorCode::kStateStoreOpenFailed, DescribeStoreStatus("StateStore::Open", storeStatus));
    }
    std::vector<model::EntityRecord> loaded;
    storeStatus = store->LoadEntities(loaded);
    if (!storeStatus.ok())
    {
        (void) store->Close();
        return MakeError(HostRuntimeErrorCode::kStateStoreLoadFailed, DescribeStoreStatus("StateStore::LoadEntities", storeStatus));
    }

    auto catalog = std::make_unique<EntityCatalog>(hostEpoch);
    catalog->SetEventSink([this](std::shared_ptr<const model::EntityRecord> record) { mOutbox.push_back(std::move(record)); });

    std::vector<model::EntityRecord> pending;
    pending.reserve(loaded.size());
    for (const model::EntityRecord & stored : loaded)
    {
        if (IsZeroUid(stored.stableUid))
        {
            mOutbox.clear();
            return MakeError(HostRuntimeErrorCode::kCatalogRestoreFailed, "stored entity has a zero stableUid");
        }
        model::EntityRecord record = stored;
        record.availability        = model::Availability::kStale;
        record.hostEpoch.clear();
        record.revision = 0;
        if (record.profile != model::ProfileId::kUnknown && model::IsStatePublishable(record.profile, record.state))
        {
            const bool wasPresent = record.present;
            record.present        = true; // Add() refuses tombstones; set it below.
            if (!catalog->Add(record))
            {
                mOutbox.clear();
                return MakeError(HostRuntimeErrorCode::kCatalogRestoreFailed,
                                 "EntityCatalog rejected stored entity " + model::ToUniqueId(record.stableUid));
            }
            if (!wasPresent)
            {
                const UpdateResult restored = catalog->SetPresent(record.stableUid, false);
                if (restored == UpdateResult::kUnknown)
                {
                    mOutbox.clear();
                    return MakeError(HostRuntimeErrorCode::kCatalogRestoreFailed,
                                     "EntityCatalog lost stored tombstone " + model::ToUniqueId(record.stableUid));
                }
            }
        }
        else
        {
            // Not publishable (yet): keep the identity but do not add it to
            // the catalog; it must never become a Matter endpoint in this state.
            record.hostEpoch = hostEpoch;
            pending.push_back(std::move(record));
        }
    }

    // Restore is the initial snapshot, not an event stream.
    mOutbox.clear();
    mDirty.clear();
    mDeleted.clear();
    mPending         = std::move(pending);
    mCatalog         = std::move(catalog);
    mStore           = std::move(store);
    mCloud           = std::make_unique<duwi::CloudApi>(mOptions.cloud);
    mHasCloudSession = false;
    LoadBindingLocked();
    mState = State::kReady;
    // With a persisted LAN secret a previous session's binding lets the LAN
    // listener start before the cloud login (Go loads t_binding at startup).
    if (!mPersistedLanSecretKey.empty())
    {
        EnsureLanStartedLocked();
    }
    StartNetworkMonitorLocked();
    // MQTT connects independently of the HTTP login (Go cloud service start).
    EnsureMqttStartedLocked();
    return {};
}

HostRuntimeStatus HostRuntime::Stop()
{
    if (mState != State::kReady)
    {
        return {};
    }
    if (mInProgress || mDispatching)
    {
        return MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
    }

    mInProgress = true;
    // The command worker may be using mLan (LAN-routed commands), so it must
    // be joined before the LAN service is torn down.
    StopCommandWorkerLocked();
    StopNetworkMonitorLocked();
    StopLanLocked();
    StopRpsLocked();
    StopMqttLocked();
    mHostIpBySequence.clear();
    HostRuntimeStatus status = FlushPendingWritesLocked();
    if (!status.ok())
    {
        mInProgress = false;
        return status; // stay initialized so the caller can retry the flush
    }
    mState = State::kStopped;
    mCatalog->SetEventSink({});
    const StateStoreStatus closeStatus = mStore->Close();

    mCloud.reset();
    mStore.reset();
    mCatalog.reset();
    mPending.clear();
    mDirty.clear();
    mDeleted.clear();
    mOutbox.clear();
    mHasCloudSession = false;
    mInProgress      = false;
    mDispatching     = false;

    if (!closeStatus.ok())
    {
        return MakeError(HostRuntimeErrorCode::kStateStoreCloseFailed, DescribeStoreStatus("StateStore::Close", closeStatus));
    }
    return {};
}

bool HostRuntime::IsInitialized() const noexcept
{
    return mState == State::kReady;
}

HostRuntimeSyncResult HostRuntime::SynchronizeOnce()
{
    HostRuntimeSyncResult result;
    if (mState != State::kReady)
    {
        result.status = MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
        return result;
    }
    result.snapshotRevision = mCatalog->SnapshotRevision();
    if (mInProgress || mDispatching)
    {
        result.status = MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
        return result;
    }
    mInProgress = true;
    result      = SynchronizeOnceLocked();

    mInProgress = false;
    return result;
}

HostRuntimeStatus HostRuntime::FlushPendingWrites()
{
    if (mState != State::kReady)
    {
        return MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
    }
    if (mInProgress || mDispatching)
    {
        return MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
    }
    mInProgress              = true;
    HostRuntimeStatus status = FlushPendingWritesLocked();
    mInProgress              = false;
    return status;
}

HostRuntimeStatus HostRuntime::FlushPendingWritesLocked()
{
    if (!mDirty.empty() || !mDeleted.empty())
    {
        HostRuntimeStatus status = PersistDirtyLocked();
        if (!status.ok())
        {
            return status;
        }
    }
    DispatchEvents();
    return {};
}

void HostRuntime::EnqueueRpsEvent(const RpsEvent & event)
{
    std::lock_guard<std::mutex> lock(mRpsQueueMutex);
    mRpsQueue.push_back(event);
}

size_t HostRuntime::PendingRpsEventCount() const
{
    std::lock_guard<std::mutex> lock(mRpsQueueMutex);
    return mRpsQueue.size();
}

void HostRuntime::StopRpsLocked()
{
    if (mRps != nullptr)
    {
        mRps->Stop();
        mRps.reset();
    }
    mRpsStarted = false;
    mRpsBound   = false;
    std::lock_guard<std::mutex> lock(mRpsQueueMutex);
    mRpsQueue.clear();
}

void HostRuntime::EnsureRpsStartedLocked()
{
    if (mOptions.rps.url.empty())
    {
        return;
    }
    if (mCloud == nullptr)
    {
        return;
    }
    if (mRps == nullptr)
    {
        RpsClientOptions rpsOptions = mOptions.rps;
        // The provider runs on the RPS client thread.  CloudApi::SessionInfo()
        // is internally locked and the CloudApi object outlives the client
        // (Stop() joins the RpsClient before mCloud is reset).
        rpsOptions.bindCredentials = MakeCloudRpsBindCredentialsProvider(*mCloud);
        // Queue only; the RPS thread must never touch catalog/StateStore.
        rpsOptions.onEvent = [this](const RpsEvent & event) { EnqueueRpsEvent(event); };
        mRps               = std::make_unique<RpsClient>(std::move(rpsOptions));
    }

    if (mRps->IsRunning())
    {
        mRpsStarted = true;
        return;
    }
    if (mRps->Start())
    {
        mRpsStarted = true;
        mRpsBound   = false;
    }
    else
    {
        mRpsStarted = false;
    }
}

HostRuntimeStatus HostRuntime::CommitPendingChangesLocked()
{
    if (!mDirty.empty() || !mDeleted.empty())
    {
        const HostRuntimeStatus persisted = PersistDirtyLocked();
        if (!persisted.ok())
        {
            return persisted;
        }
    }
    DispatchEvents();
    return {};
}

HostRuntimeRpsResult HostRuntime::ApplyRpsEvent(const RpsEvent & event)
{
    HostRuntimeRpsResult result;
    if (mState != State::kReady)
    {
        result.status = MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
        return result;
    }
    if (mInProgress || mDispatching)
    {
        result.status = MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
        return result;
    }
    mInProgress = true;
    ApplyRpsEventStateLocked(event, result.stats, result.warnings);
    const HostRuntimeStatus commit = CommitPendingChangesLocked();
    if (!commit.ok())
    {
        result.status = commit;
    }
    mInProgress = false;
    return result;
}

HostRuntimeRpsResult HostRuntime::DrainRpsEvents()
{
    HostRuntimeRpsResult result;
    if (mState != State::kReady)
    {
        result.status = MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
        return result;
    }
    if (mInProgress || mDispatching)
    {
        result.status = MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
        return result;
    }
    mInProgress = true;
    result      = DrainRpsEventsLocked();
    mInProgress = false;
    return result;
}

HostRuntimeRpsResult HostRuntime::DrainRpsEventsLocked()
{
    HostRuntimeRpsResult result;
    for (;;)
    {
        RpsEvent event;
        {
            std::lock_guard<std::mutex> lock(mRpsQueueMutex);
            if (mRpsQueue.empty())
            {
                break;
            }
            event = std::move(mRpsQueue.front());
            mRpsQueue.pop_front();
        }
        ApplyRpsEventStateLocked(event, result.stats, result.warnings);
    }
    const HostRuntimeStatus commit = CommitPendingChangesLocked();
    if (!commit.ok())
    {
        result.status = commit;
    }
    return result;
}

void HostRuntime::ApplyRpsEventStateLocked(const RpsEvent & event, HostRuntimeRpsStats & stats, std::vector<std::string> & warnings)
{
    ++stats.eventsSeen;

    switch (event.type)
    {
    case RpsEventType::kBound:
        mRpsBound = true;
        return;
    case RpsEventType::kConnected:
    case RpsEventType::kLinkAccepted:
    case RpsEventType::kFailure:
    case RpsEventType::kDisconnected:
        mRpsBound = false;
        return;
    case RpsEventType::kProtocolWarning:
        return;
    case RpsEventType::kDeviceValue:
    case RpsEventType::kDeviceGroupValue:
        break;
    }

    const bool isDevice   = event.type == RpsEventType::kDeviceValue;
    const char * kindText = isDevice ? "DeviceValue" : "DeviceGroupValue";

    // Go updateHapDeviceStatusByRPS: in "lan" mode RPS state pushes are ignored.
    if (mHostControlMode == kMqttHostControlModeLan)
    {
        ++stats.skippedByControlMode;
        ++stats.skippedEvents;
        warnings.push_back(std::string("RPS ") + kindText + " ignored: host_control_mode=lan");
        return;
    }

    if (!mRpsBound)
    {
        ++stats.skippedEvents;
        warnings.push_back(std::string("RPS ") + kindText + " ignored: stream is not bound");
        return;
    }
    if (!event.code.has_value() || *event.code != "success")
    {
        ++stats.skippedEvents;
        warnings.push_back(std::string("RPS ") + kindText + " ignored: result.code is not success");
        return;
    }
    if (!event.msg.has_value() || event.msg->IsNull())
    {
        ++stats.skippedEvents;
        warnings.push_back(std::string("RPS ") + kindText + " ignored: result.msg is absent or null");
        return;
    }

    const auto applyItem = [&](const duwi::JsonValue & item) {
        if (!item.IsObject())
        {
            ++stats.malformedItems;
            warnings.push_back(std::string("RPS ") + kindText + " item is not an object");
            return;
        }
        const char * idKey              = isDevice ? "deviceNo" : "deviceGroupNo";
        const duwi::JsonValue * idField = item.Find(idKey);
        if (idField == nullptr || !idField->IsString() || idField->AsString().empty())
        {
            ++stats.malformedItems;
            warnings.push_back(std::string("RPS ") + kindText + " item has no non-empty string " + idKey);
            return;
        }

        const std::string objectNo                      = idField->AsString();
        bool ambiguous                                  = false;
        const std::optional<model::EntityRecord> record = FindPresentTargetByObjectNoLocked(
            objectNo, isDevice ? model::EntityKind::kDevice : model::EntityKind::kGroup, ambiguous);
        if (!record.has_value())
        {
            if (ambiguous)
            {
                ++stats.ambiguousIds;
                warnings.push_back(std::string("RPS ") + idKey + " '" + objectNo + "' matches several entities");
            }
            else
            {
                ++stats.unknownIds;
                warnings.push_back(std::string("RPS ") + idKey + " '" + objectNo + "' is not a present entity");
            }
            return;
        }

        // Go handlers read the RPS fields flat from the item; an object
        // "value" member (the shape used by tests/test_rps_client.cpp) is
        // also accepted.  Neither key is a DeviceStateMapper state key.
        const duwi::JsonValue * nestedValue = item.Find("value");
        const duwi::JsonValue & stateValue  = (nestedValue != nullptr && nestedValue->IsObject()) ? *nestedValue : item;
        const StateMapResult<model::EntityState> mapped =
            isDevice ? MapDeviceValue(record->profile, stateValue) : MapGroupValue(record->profile, stateValue);
        if (!mapped.ok())
        {
            ++stats.mappingErrors;
            warnings.push_back(std::string("RPS ") + idKey + " '" + objectNo + "': " + mapped.error.ToString());
            return;
        }

        bool changed                   = false;
        const UpdateResult stateUpdate = mCatalog->ApplyState(record->stableUid, mapped.value);
        if (stateUpdate == UpdateResult::kChanged)
        {
            changed = true;
            mDirty.insert(record->stableUid);
        }
        else if (stateUpdate == UpdateResult::kUnknown)
        {
            ++stats.unknownIds;
            warnings.push_back(std::string("RPS ") + idKey + " '" + objectNo + "' is no longer in the catalog");
            return;
        }

        if (record->availability != model::Availability::kFresh)
        {
            const UpdateResult availabilityUpdate = mCatalog->SetAvailability(record->stableUid, model::Availability::kFresh);
            if (availabilityUpdate == UpdateResult::kChanged)
            {
                changed = true;
                mDirty.insert(record->stableUid);
            }
            else if (availabilityUpdate == UpdateResult::kUnknown)
            {
                ++stats.unknownIds;
                warnings.push_back(std::string("RPS ") + idKey + " '" + objectNo + "' is no longer in the catalog");
                return;
            }
        }

        ++stats.applied;
        if (changed)
        {
            ++stats.changed;
        }
        else
        {
            ++stats.unchanged;
        }
    };

    const duwi::JsonValue & msg = *event.msg;
    if (msg.IsArray())
    {
        for (const duwi::JsonValue & item : msg.Items())
        {
            ++stats.itemsSeen;
            applyItem(item);
        }
        return;
    }
    if (msg.IsObject())
    {
        ++stats.itemsSeen;
        applyItem(msg);
        return;
    }
    ++stats.malformedItems;
    warnings.push_back(std::string("RPS ") + kindText + " ignored: result.msg is not an object or array");
}

void HostRuntime::EnqueueLanEvent(const LanUdpEvent & event)
{
    std::lock_guard<std::mutex> lock(mLanQueueMutex);
    mLanQueue.push_back(event);
}

size_t HostRuntime::PendingLanEventCount() const
{
    std::lock_guard<std::mutex> lock(mLanQueueMutex);
    return mLanQueue.size();
}

void HostRuntime::StopLanLocked()
{
    if (mLan != nullptr)
    {
        mLan->Stop();
        mLan.reset();
    }
    mLanStarted = false;
    std::lock_guard<std::mutex> lock(mLanQueueMutex);
    mLanQueue.clear();
}

void HostRuntime::EnsureLanStartedLocked()
{
    if (!mOptions.lan.has_value() || mCloud == nullptr)
    {
        return;
    }
    const duwi::CloudSessionInfo info = mCloud->SessionInfo();
    std::string persistedKey;
    {
        std::lock_guard<std::mutex> lock(mBindingMutex);
        persistedKey = mPersistedLanSecretKey;
    }
    if (info.lanSecretKey.empty() && persistedKey.empty())
    {
        return; // not logged in yet and no persisted binding key
    }
    if (mLan == nullptr)
    {
        LanUdpServiceOptions options = *mOptions.lan;
        options.lanSecretKey         = std::string(); // never use a caller static key
        duwi::CloudApi * const cloudPtr = mCloud.get();
        // Session key (fresh login) wins over the binding-table key; the
        // provider is called on the LAN receive/send threads.
        options.lanSecretKeyProvider = [this, cloudPtr]() {
            const std::string sessionKey = cloudPtr->SessionInfo().lanSecretKey;
            if (!sessionKey.empty())
            {
                return sessionKey;
            }
            std::lock_guard<std::mutex> lock(mBindingMutex);
            return mPersistedLanSecretKey;
        };
        // Queue only; the LAN receive thread must never touch catalog/StateStore.
        options.onEvent = [this](const LanUdpEvent & event) { EnqueueLanEvent(event); };
        mLan            = std::make_unique<LanUdpService>(std::move(options));
    }
    if (mLan->IsRunning())
    {
        mLanStarted = true;
        return;
    }
    if (mLan->Start())
    {
        mLanStarted = true;
    }
    else
    {
        mLanStarted = false;
    }
}

HostRuntimeLanResult HostRuntime::ApplyLanEvent(const LanUdpEvent & event)
{
    HostRuntimeLanResult result;
    if (mState != State::kReady)
    {
        result.status = MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
        return result;
    }
    if (mInProgress || mDispatching)
    {
        result.status = MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
        return result;
    }
    mInProgress = true;
    ApplyLanEventStateLocked(event, result.stats, result.warnings);
    const HostRuntimeStatus commit = CommitPendingChangesLocked();
    if (!commit.ok())
    {
        result.status = commit;
    }
    mInProgress = false;
    return result;
}

HostRuntimeLanResult HostRuntime::DrainLanEvents()
{
    HostRuntimeLanResult result;
    if (mState != State::kReady)
    {
        result.status = MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
        return result;
    }
    if (mInProgress || mDispatching)
    {
        result.status = MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
        return result;
    }
    mInProgress = true;
    result      = DrainLanEventsLocked();
    mInProgress = false;
    return result;
}

HostRuntimeLanResult HostRuntime::DrainLanEventsLocked()
{
    HostRuntimeLanResult result;
    for (;;)
    {
        LanUdpEvent event;
        {
            std::lock_guard<std::mutex> lock(mLanQueueMutex);
            if (mLanQueue.empty())
            {
                break;
            }
            event = std::move(mLanQueue.front());
            mLanQueue.pop_front();
        }
        ApplyLanEventStateLocked(event, result.stats, result.warnings);
    }
    const HostRuntimeStatus commit = CommitPendingChangesLocked();
    if (!commit.ok())
    {
        result.status = commit;
    }
    return result;
}

void HostRuntime::ApplyLanEventStateLocked(const LanUdpEvent & event, HostRuntimeLanStats & stats,
                                           std::vector<std::string> & warnings)
{
    ++stats.eventsSeen;

    // Go udp_service.listenUDPPackage drops frames whose source IP equals the
    // host IP (GetHostIp).  This phase uses all non-loopback IPv4 addresses
    // collected by getifaddrs() when Initialize() ran.
    if (!event.sourceAddress.empty() &&
        std::find(mLocalIpv4Addresses.begin(), mLocalIpv4Addresses.end(), event.sourceAddress) != mLocalIpv4Addresses.end())
    {
        ++stats.filteredSelfIp;
        ++stats.skippedEvents;
        warnings.push_back("LAN event dropped: source address is a local IPv4 address");
        return;
    }

    const std::string sendDeviceId = mOptions.lan.has_value() ? mOptions.lan->sendDeviceId : std::string(kLanUdpSendDeviceId);
    if (!sendDeviceId.empty() && event.deviceId == sendDeviceId)
    {
        ++stats.filteredDeviceId;
        ++stats.skippedEvents;
        warnings.push_back("LAN event dropped: DeviceID equals the service sendDeviceId");
        return;
    }

    // Track the LAN address of each peer host (Go HouseHostTerminalInfoMap
    // HostIp): any non-self frame updates it, including heartbeats.
    if (!event.deviceId.empty() && !event.sourceAddress.empty())
    {
        mHostIpBySequence[event.deviceId] = event.sourceAddress;
    }

    // Go command_handler: msgType 2 with an empty payload is the heartbeat
    // branch; any other empty payload is ignored as well.
    if (event.heartbeat || (event.msgType == static_cast<uint8_t>(LanUdpMessageType::kReply) && event.payload.empty()))
    {
        ++stats.heartbeatEvents;
        ++stats.emptyPayloadEvents;
        ++stats.skippedEvents;
        return;
    }
    if (event.payload.empty())
    {
        ++stats.emptyPayloadEvents;
        ++stats.skippedEvents;
        return;
    }
    // Go updateHapDeviceStatusByDuwiLan: in auto mode LAN status is only
    // trusted while the cloud is unreachable; "lan" mode always trusts it.
    if (mHostControlMode == kMqttHostControlModeAuto && mNetworkNormal.load())
    {
        ++stats.skippedByControlMode;
        ++stats.skippedEvents;
        warnings.push_back("LAN event dropped: host_control_mode=auto and network is normal");
        return;
    }
    if (!event.json.has_value())
    {
        ++stats.skippedEvents;
        warnings.push_back("LAN event dropped: no parsed JSON");
        return;
    }

    const duwi::JsonValue & command = *event.json;
    if (!command.IsObject())
    {
        ++stats.malformedItems;
        ++stats.skippedEvents;
        warnings.push_back("LAN JSON is not a DuwiCommand object");
        return;
    }
    const duwi::JsonValue * typeField = command.Find("type");
    if (typeField == nullptr || !typeField->IsString())
    {
        ++stats.malformedItems;
        ++stats.skippedEvents;
        warnings.push_back("LAN DuwiCommand has no string type");
        return;
    }
    if (!IsLanDeviceCommandType(typeField->AsString()))
    {
        ++stats.skippedEvents;
        warnings.push_back("LAN command type '" + typeField->AsString() + "' is not a Go device command type");
        return;
    }
    ++stats.commandsSeen;

    const duwi::JsonValue * dataField = command.Find("data");
    if (dataField == nullptr || !dataField->IsObject())
    {
        ++stats.malformedItems;
        warnings.push_back("LAN device command has no object data");
        return;
    }
    const duwi::JsonValue * sequenceField = dataField->Find("sequence");
    if (sequenceField == nullptr || !sequenceField->IsString() || sequenceField->AsString().empty())
    {
        ++stats.malformedItems;
        warnings.push_back("LAN device command has no non-empty string sequence");
        return;
    }
    const duwi::JsonValue * routeField = dataField->Find("route");
    if (routeField == nullptr || !routeField->IsNumber())
    {
        ++stats.malformedItems;
        warnings.push_back("LAN device command has no numeric route");
        return;
    }
    const std::optional<std::int64_t> route = routeField->TryInt64();
    if (!route.has_value() || *route < 0)
    {
        ++stats.malformedItems;
        warnings.push_back("LAN device command route is not a non-negative integer");
        return;
    }
    const duwi::JsonValue * propertyField = dataField->Find("property");
    if (propertyField == nullptr || !propertyField->IsObject())
    {
        ++stats.malformedItems;
        warnings.push_back("LAN device command has no object property");
        return;
    }

    // Go: DeviceNo = Sequence + "-" + strconv.Itoa(Route).
    const std::string deviceNo = sequenceField->AsString() + "-" + std::to_string(*route);
    bool ambiguous             = false;
    const std::optional<model::EntityRecord> record =
        FindPresentTargetByObjectNoLocked(deviceNo, model::EntityKind::kDevice, ambiguous);
    if (!record.has_value())
    {
        if (ambiguous)
        {
            ++stats.ambiguousIds;
            warnings.push_back("LAN deviceNo '" + deviceNo + "' matches several entities");
        }
        else
        {
            ++stats.unknownIds;
            warnings.push_back("LAN deviceNo '" + deviceNo + "' is not a present entity");
        }
        return;
    }

    const StateMapResult<model::EntityState> mapped = MapDeviceValue(record->profile, *propertyField);
    if (!mapped.ok())
    {
        ++stats.mappingErrors;
        warnings.push_back("LAN deviceNo '" + deviceNo + "': " + mapped.error.ToString());
        return;
    }

    bool changed                   = false;
    const UpdateResult stateUpdate = mCatalog->ApplyState(record->stableUid, mapped.value);
    if (stateUpdate == UpdateResult::kChanged)
    {
        changed = true;
        mDirty.insert(record->stableUid);
    }
    else if (stateUpdate == UpdateResult::kUnknown)
    {
        ++stats.unknownIds;
        warnings.push_back("LAN deviceNo '" + deviceNo + "' is no longer in the catalog");
        return;
    }
    if (record->availability != model::Availability::kFresh)
    {
        const UpdateResult availabilityUpdate = mCatalog->SetAvailability(record->stableUid, model::Availability::kFresh);
        if (availabilityUpdate == UpdateResult::kChanged)
        {
            changed = true;
            mDirty.insert(record->stableUid);
        }
        else if (availabilityUpdate == UpdateResult::kUnknown)
        {
            ++stats.unknownIds;
            warnings.push_back("LAN deviceNo '" + deviceNo + "' is no longer in the catalog");
            return;
        }
    }

    ++stats.applied;
    if (changed)
    {
        ++stats.changed;
    }
    else
    {
        ++stats.unchanged;
    }
}

void HostRuntime::EnqueueMqttMessage(const MqttCloudMessage & message)
{
    std::lock_guard<std::mutex> lock(mMqttQueueMutex);
    const std::size_t limit = mOptions.maxQueuedMqttEvents > 0 ? mOptions.maxQueuedMqttEvents : 256;
    if (mMqttQueue.size() >= limit)
    {
        ++mMqttDroppedEvents;
        return;
    }
    mMqttQueue.push_back(message);
}

std::size_t HostRuntime::PendingMqttEventCount() const
{
    std::lock_guard<std::mutex> lock(mMqttQueueMutex);
    return mMqttQueue.size();
}

std::size_t HostRuntime::DroppedMqttEventCount() const
{
    std::lock_guard<std::mutex> lock(mMqttQueueMutex);
    return mMqttDroppedEvents;
}

void HostRuntime::StopMqttLocked()
{
    if (mMqtt != nullptr)
    {
        mMqtt->Stop();
        mMqtt.reset();
    }
    mMqttStarted = false;
    std::lock_guard<std::mutex> lock(mMqttQueueMutex);
    mMqttQueue.clear();
}

void HostRuntime::EnsureMqttStartedLocked()
{
    if (!mOptions.mqtt.has_value())
    {
        return;
    }
    if (mMqtt == nullptr)
    {
        MqttCloudServiceOptions mqttOptions = *mOptions.mqtt;
        // The sink runs on the MQTT worker thread and only queues; it never
        // touches catalog/StateStore.
        mqttOptions.onMessage = [this](const MqttCloudMessage & message) { EnqueueMqttMessage(message); };
        mMqtt                  = std::make_unique<MqttCloudService>(std::move(mqttOptions));
    }
    if (mMqtt->IsRunning())
    {
        mMqttStarted = true;
        return;
    }
    if (mMqtt->Start())
    {
        mMqttStarted = true;
    }
    else
    {
        mMqttStarted = false;
        DXH_LOG_ERROR("MQTT cloud service failed to start: %s", mMqtt->LastError().c_str());
    }
}

std::string HostRuntime::MqttBrokerAddress() const
{
    if (mMqtt == nullptr)
    {
        return std::string();
    }
    const MqttCloudServiceOptions & options = mMqtt->Options();
    return options.host + ":" + std::to_string(static_cast<unsigned>(options.port));
}

MqttCloudServiceStats HostRuntime::MqttServiceStats() const
{
    return mMqtt != nullptr ? mMqtt->Stats() : MqttCloudServiceStats{};
}

std::string HostRuntime::HostControlMode() const
{
    return mHostControlMode;
}

bool HostRuntime::PublishMqttCommand(duwi::DuwiMqttPublishChannel channel, const duwi::JsonValue & command)
{
    if (mState != State::kReady || mMqtt == nullptr)
    {
        return false;
    }
    return mMqtt->PublishCommand(channel, command);
}

HostRuntimeMqttResult HostRuntime::ApplyMqttMessage(const MqttCloudMessage & message)
{
    HostRuntimeMqttResult result;
    if (mState != State::kReady)
    {
        result.status = MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
        return result;
    }
    if (mInProgress || mDispatching)
    {
        result.status = MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
        return result;
    }
    mInProgress = true;
    ApplyMqttMessageStateLocked(message, result);
    mInProgress = false;
    return result;
}

HostRuntimeMqttResult HostRuntime::DrainMqttEvents()
{
    HostRuntimeMqttResult result;
    if (mState != State::kReady)
    {
        result.status = MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
        return result;
    }
    if (mInProgress || mDispatching)
    {
        result.status = MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
        return result;
    }
    mInProgress = true;
    if (mMqtt != nullptr)
    {
        mMqtt->Tick();
    }
    result      = DrainMqttEventsLocked();
    mInProgress = false;
    return result;
}

HostRuntimeMqttResult HostRuntime::DrainMqttEventsLocked()
{
    HostRuntimeMqttResult result;
    for (;;)
    {
        MqttCloudMessage message;
        {
            std::lock_guard<std::mutex> lock(mMqttQueueMutex);
            if (mMqttQueue.empty())
            {
                break;
            }
            message = std::move(mMqttQueue.front());
            mMqttQueue.pop_front();
        }
        ApplyMqttMessageStateLocked(message, result);
    }
    return result;
}

void HostRuntime::ApplyMqttMessageStateLocked(const MqttCloudMessage & message, HostRuntimeMqttResult & result)
{
    HostRuntimeMqttStats & stats = result.stats;
    ++stats.eventsSeen;

    std::string parseError;
    const std::optional<duwi::JsonValue> parsed = duwi::JsonValue::Parse(message.plaintext, &parseError);
    if (!parsed.has_value() || !parsed->IsObject())
    {
        ++stats.malformed;
        result.warnings.push_back(std::string("MQTT ") + MqttCloudTopicName(message.topic) +
                                  " message is not a JSON object" +
                                  (parseError.empty() ? std::string() : ": " + parseError));
        return;
    }

    const duwi::JsonValue & command = *parsed;
    const std::string traceId         = JsonStringField(command, "traceId");
    const platform::ScopedTraceId traceScope(std::string("mqtt:") + traceId);
    const duwi::JsonValue * dataField = command.Find("data");
    if (dataField == nullptr || !dataField->IsObject())
    {
        ++stats.malformed;
        result.warnings.push_back(std::string("MQTT ") + MqttCloudTopicName(message.topic) + " command has no object data");
        return;
    }
    ++stats.commandsSeen;
    DXH_LOG_INFO("mqtt: command topic=%s traceId=%s", MqttCloudTopicName(message.topic), traceId.c_str());

    switch (message.topic)
    {
    case MqttCloudTopic::kSystemService:
        HandleMqttSystemCommandLocked(*dataField, traceId, result);
        break;
    case MqttCloudTopic::kTerminalProperty:
        HandleMqttTerminalPropertyLocked(*dataField, result);
        break;
    case MqttCloudTopic::kTerminalService:
        HandleMqttTerminalServiceLocked(*dataField, result);
        break;
    case MqttCloudTopic::kDeviceService:
        HandleMqttDeviceServiceLocked(*dataField, result);
        break;
    case MqttCloudTopic::kDeviceProperty:
        ++stats.ignored;
        result.warnings.push_back("MQTT DeviceProperty command ignored (no Go baseline handler)");
        break;
    }
}

bool HostRuntime::PublishMqttReplyLocked(duwi::DuwiMqttPublishChannel channel, const std::string & traceId,
                                         const std::string & type, const duwi::JsonValue & data,
                                         HostRuntimeMqttResult & result)
{
    if (mMqtt == nullptr)
    {
        ++result.stats.repliesFailed;
        result.warnings.push_back(std::string("MQTT ") + MqttPublishChannelName(channel) +
                                  " reply not published: MQTT service is disabled");
        return false;
    }
    const duwi::JsonValue command = MakeDuwiCommand(traceId, type, data);
    if (mMqtt->PublishCommand(channel, command))
    {
        ++result.stats.repliesPublished;
        return true;
    }
    ++result.stats.repliesFailed;
    result.warnings.push_back(std::string("MQTT ") + MqttPublishChannelName(channel) +
                              " reply failed: " + mMqtt->LastError());
    return false;
}

std::string HostRuntime::NewTraceIdLocked()
{
    std::uint8_t random[16] = {};
    std::string error;
    if (!platform::FillRandomBytes(random, sizeof(random), &error))
    {
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        ++mTraceCounter;
        return "trace-" + std::to_string(static_cast<long long>(ticks)) + "-" + std::to_string(mTraceCounter);
    }
    random[6] = static_cast<std::uint8_t>((random[6] & 0x0Fu) | 0x40u);
    random[8] = static_cast<std::uint8_t>((random[8] & 0x3Fu) | 0x80u);
    const std::string hex = duwi::HexEncode(random, sizeof(random));
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" + hex.substr(16, 4) + "-" +
        hex.substr(20, 12);
}

void HostRuntime::HandleMqttSystemCommandLocked(const duwi::JsonValue & data, const std::string & traceId,
                                                HostRuntimeMqttResult & result)
{
    HostRuntimeMqttStats & stats = result.stats;

    const auto publishSequenceReply = [&](const char * member, bool success, const std::string & replyTraceId) {
        duwi::JsonValue body = duwi::JsonValue::MakeObject();
        body.Set("sequence", mOptions.hostSequence);
        body.Set("resultCode", std::string(success ? kMqttResultSuccess : kMqttResultFail));
        duwi::JsonValue replyData = duwi::JsonValue::MakeObject();
        replyData.Set(member, body);
        PublishMqttReplyLocked(duwi::DuwiMqttPublishChannel::SystemService, replyTraceId, kMqttTypeSysReply, replyData,
                               result);
    };

    // Go iotCommandSystemCommandDealWith handles each present member
    // independently: terminal_unbind, terminal_clear, account_bind,
    // terminal_reboot and ota_upgrade.
    if (const duwi::JsonValue * unbind = FindJsonObject(data, "terminal_unbind"))
    {
        const std::string sequence = JsonStringField(*unbind, "sequence");
        const bool matches         = !sequence.empty() && sequence == mOptions.hostSequence;
        publishSequenceReply("terminal_unbind", matches, NewTraceIdLocked());
        ++stats.handled;
        if (matches)
        {
            result.terminalUnbindRequested = true;
        }
        else
        {
            result.warnings.push_back("MQTT system terminal_unbind sequence mismatch");
        }
    }

    if (const duwi::JsonValue * clear = FindJsonObject(data, "terminal_clear"))
    {
        const std::string sequence = JsonStringField(*clear, "sequence");
        const bool matches         = !sequence.empty() && sequence == mOptions.hostSequence;
        publishSequenceReply("terminal_clear", matches, NewTraceIdLocked());
        ++stats.handled;
        if (matches)
        {
            result.terminalUnbindRequested = true;
        }
        else
        {
            result.warnings.push_back("MQTT system terminal_clear sequence mismatch");
        }
    }

    const duwi::JsonValue * accountBind = data.Find("account_bind");
    if (accountBind != nullptr && !accountBind->IsNull())
    {
        // Go publishes ReportCloudNotifyEvent "report_host_info".
        ReportHostInfoLocked(result);
        ++stats.handled;
    }

    if (const duwi::JsonValue * reboot = FindJsonObject(data, "terminal_reboot"))
    {
        const std::string sequence = JsonStringField(*reboot, "sequence");
        const bool matches         = sequence == mOptions.hostSequence;
        publishSequenceReply("terminal_reboot", matches, NewTraceIdLocked());
        ++stats.handled;
        if (matches)
        {
            result.rebootRequested = true;
        }
        else
        {
            result.warnings.push_back("MQTT system terminal_reboot sequence mismatch");
        }
    }

    const duwi::JsonValue * otaField = data.Find("ota_upgrade");
    if (otaField != nullptr && otaField->IsArray())
    {
        const duwi::JsonValue::Array & items = otaField->Items();
        if (!items.empty() && items[0].IsObject())
        {
            const duwi::JsonValue & first = items[0];
            const duwi::JsonValue * seqs  = first.Find("sequence");
            bool hasFirstSequence         = false;
            std::string firstSequence;
            if (seqs != nullptr && seqs->IsArray() && seqs->Size() > 0 && seqs->Items()[0].IsString())
            {
                hasFirstSequence = true;
                firstSequence    = seqs->Items()[0].AsString();
            }
            if (hasFirstSequence)
            {
                const bool matches = firstSequence == mOptions.hostSequence;
                // Go replies with the incoming traceId (not a fresh uuid).
                publishSequenceReply("ota_upgrade", matches, traceId);
                ++stats.handled;
                if (matches)
                {
                    const std::string version = JsonStringField(first, "version");
                    const std::string url     = JsonStringField(first, "url");
                    result.otaUpgradeVersion  = version;
                    result.otaUpgradeUrl      = url;
                }
                else
                {
                    result.warnings.push_back("MQTT system ota_upgrade sequence mismatch");
                }
            }
            else
            {
                ++stats.ignored;
            }
        }
        else
        {
            ++stats.ignored;
        }
    }

    // Fields Go recognizes in SystemCommandData but does not act on in
    // iotCommandSystemCommandDealWith.
    if (data.Find("terminal_data_up") != nullptr || data.Find("terminal_search") != nullptr)
    {
        ++stats.ignored;
    }
}

void HostRuntime::HandleMqttTerminalPropertyLocked(const duwi::JsonValue & data, HostRuntimeMqttResult & result)
{
    HostRuntimeMqttStats & stats = result.stats;
    const std::string sequence   = JsonStringField(data, "sequence");
    if (sequence != mOptions.hostSequence)
    {
        ++stats.ignored;
        result.warnings.push_back("MQTT terminal property command ignored: sequence mismatch");
        return;
    }
    const duwi::JsonValue * property = FindJsonObject(data, "property");
    if (property == nullptr)
    {
        ++stats.ignored;
        return;
    }
    const duwi::JsonValue * modeField = property->Find("host_control_mode");
    if (modeField == nullptr || !modeField->IsString())
    {
        ++stats.ignored;
        return;
    }
    const std::string mode = modeField->AsString();
    if (mode != kMqttHostControlModeAuto && mode != kMqttHostControlModeLan)
    {
        ++stats.ignored;
        result.warnings.push_back("MQTT host_control_mode '" + mode + "' ignored (want auto|lan)");
        return;
    }
    mHostControlMode = mode;
    PersistHostControlModeLocked(mode, &result);

    duwi::JsonValue replyProperty = duwi::JsonValue::MakeObject();
    replyProperty.Set("host_control_mode", mode);
    duwi::JsonValue replyData = duwi::JsonValue::MakeObject();
    replyData.Set("sequence", mOptions.hostSequence);
    replyData.Set("property", replyProperty);
    PublishMqttReplyLocked(duwi::DuwiMqttPublishChannel::TerminalProperty, NewTraceIdLocked(), kMqttTypeTerminalHost,
                           replyData, result);
    ++stats.handled;
}

void HostRuntime::HandleMqttTerminalServiceLocked(const duwi::JsonValue & data, HostRuntimeMqttResult & result)
{
    HostRuntimeMqttStats & stats = result.stats;
    const std::string sequence   = JsonStringField(data, "sequence");
    if (sequence != mOptions.hostSequence)
    {
        ++stats.ignored;
        result.warnings.push_back("MQTT terminal service command ignored: sequence mismatch");
        return;
    }
    const duwi::JsonValue * service = FindJsonObject(data, "service");
    if (service == nullptr)
    {
        ++stats.ignored;
        return;
    }

    if (const duwi::JsonValue * deviceClear = FindJsonObject(*service, "device_clear"))
    {
        const duwi::JsonValue * routeField      = deviceClear->Find("route");
        const std::optional<std::int64_t> route = (routeField != nullptr && routeField->IsNumber()) ? routeField->TryInt64()
                                                                                                     : std::nullopt;
        if (route.has_value() && *route == 1)
        {
            duwi::JsonValue clearReply = duwi::JsonValue::MakeObject();
            clearReply.Set("route", static_cast<std::int64_t>(1));
            clearReply.Set("resultCode", std::string(kMqttResultSuccess));
            duwi::JsonValue serviceReply = duwi::JsonValue::MakeObject();
            serviceReply.Set("device_clear", clearReply);
            duwi::JsonValue replyData = duwi::JsonValue::MakeObject();
            replyData.Set("sequence", mOptions.hostSequence);
            replyData.Set("service", serviceReply);
            PublishMqttReplyLocked(duwi::DuwiMqttPublishChannel::TerminalService, NewTraceIdLocked(), kMqttTypeTerminalHost,
                                   replyData, result);
            ++stats.handled;
            result.deviceClearRequested = true;
        }
        else
        {
            ++stats.ignored;
            result.warnings.push_back("MQTT terminal service device_clear route is not 1");
        }
    }

    if (const duwi::JsonValue * queryInfo = FindJsonObject(*service, "query_info"))
    {
        const duwi::JsonValue * params = queryInfo->Find("params");
        if (params != nullptr && params->IsArray())
        {
            for (const duwi::JsonValue & param : params->Items())
            {
                if (!param.IsString() || param.AsString() != "use_storage_percent")
                {
                    continue;
                }
                const int percent = HostStorageUsedPercent();
                if (percent < 0)
                {
                    ++stats.ignored;
                    result.warnings.push_back("MQTT query_info: storage usage is unavailable");
                    continue;
                }
                duwi::JsonValue queryReply = duwi::JsonValue::MakeObject();
                queryReply.Set("use_storage_percent", static_cast<std::int64_t>(percent));
                queryReply.Set("resultCode", std::string(kMqttResultSuccess));
                duwi::JsonValue serviceReply = duwi::JsonValue::MakeObject();
                serviceReply.Set("query_info", queryReply);
                duwi::JsonValue replyData = duwi::JsonValue::MakeObject();
                replyData.Set("sequence", mOptions.hostSequence);
                replyData.Set("service", serviceReply);
                PublishMqttReplyLocked(duwi::DuwiMqttPublishChannel::TerminalService, NewTraceIdLocked(),
                                       kMqttTypeTerminalHost, replyData, result);
                ++stats.handled;
            }
        }
    }

    if (service->Find("device_group_cmd_down") != nullptr)
    {
        // Recognized in TerminalCommandService but not acted on by Go's
        // iotCommandTerminalServiceCommandDealWith.
        ++stats.ignored;
    }
}

void HostRuntime::HandleMqttDeviceServiceLocked(const duwi::JsonValue & data, HostRuntimeMqttResult & result)
{
    HostRuntimeMqttStats & stats = result.stats;
    const std::string sequence   = JsonStringField(data, "sequence");
    const duwi::JsonValue * routeField = data.Find("route");
    const std::optional<std::int64_t> route =
        (routeField != nullptr && routeField->IsNumber()) ? routeField->TryInt64() : std::nullopt;
    if (sequence != mOptions.hostSequence || !route.has_value() || *route != 1)
    {
        ++stats.ignored;
        result.warnings.push_back("MQTT device service command ignored: sequence/route mismatch");
        return;
    }
    const duwi::JsonValue * service = FindJsonObject(data, "service");
    if (service == nullptr)
    {
        ++stats.ignored;
        return;
    }
    const duwi::JsonValue * notice = service->Find("data_change_notice");
    if (notice == nullptr || notice->IsNull())
    {
        ++stats.ignored;
        return;
    }

    duwi::JsonValue noticeReply = duwi::JsonValue::MakeObject();
    noticeReply.Set("resultCode", std::string(kMqttResultSuccess));
    duwi::JsonValue serviceReply = duwi::JsonValue::MakeObject();
    serviceReply.Set("data_change_notice", noticeReply);
    duwi::JsonValue replyData = duwi::JsonValue::MakeObject();
    replyData.Set("sequence", mOptions.hostSequence);
    replyData.Set("route", static_cast<std::int64_t>(1));
    replyData.Set("service", serviceReply);
    PublishMqttReplyLocked(duwi::DuwiMqttPublishChannel::DeviceService, NewTraceIdLocked(), kMqttTypeDeviceProtocol,
                           replyData, result);
    ++stats.handled;
    // Go syncHapDeviceList() restarts the HAP service with a fresh device
    // list; HostBridge performs the Matter equivalent (SynchronizeOnce +
    // snapshot apply) when it sees resyncRequested.
    result.resyncRequested = true;
}

void HostRuntime::ReportHostInfoLocked(HostRuntimeMqttResult & result)
{
    std::string ip;
    std::string mac;
    CollectHostIpAndMac(ip, mac);

    duwi::JsonValue property = duwi::JsonValue::MakeObject();
    if (!mac.empty())
    {
        property.Set("mac", mac);
    }
    if (!mOptions.hostVersion.empty())
    {
        property.Set("version", mOptions.hostVersion);
    }
    property.Set("network_mode", std::string("wired"));
    const int percent = HostStorageUsedPercent();
    if (percent > 0)
    {
        property.Set("use_storage_percent", static_cast<std::int64_t>(percent));
    }
    if (!ip.empty())
    {
        property.Set("lan_ip", ip);
    }
    if (!mHostControlMode.empty())
    {
        property.Set("host_control_mode", mHostControlMode);
    }

    duwi::JsonValue data = duwi::JsonValue::MakeObject();
    data.Set("sequence", mOptions.hostSequence);
    data.Set("property", property);
    PublishMqttReplyLocked(duwi::DuwiMqttPublishChannel::TerminalProperty, NewTraceIdLocked(), kMqttTypeTerminalHost, data,
                           result);
}

std::string FormatHostTimestamp()
{
    const std::time_t now = std::time(nullptr);
    struct tm local{};
    if (localtime_r(&now, &local) == nullptr)
    {
        return std::string();
    }
    char buffer[32];
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &local) == 0)
    {
        return std::string();
    }
    return std::string(buffer);
}

void HostRuntime::LoadBindingLocked()
{
    if (mStore == nullptr || mOptions.hostSequence.empty())
    {
        return;
    }
    std::optional<StoredBinding> binding;
    const StateStoreStatus status = mStore->LoadBinding(mOptions.hostSequence, binding);
    if (!status.ok())
    {
        if (status.code != StateStoreErrorCode::kNotFound)
        {
            DXH_LOG_WARN("binding load failed for %s: %s", mOptions.hostSequence.c_str(), status.detail.c_str());
        }
        return;
    }
    if (!binding.has_value())
    {
        return;
    }
    if (binding->hostControlMode == kMqttHostControlModeAuto || binding->hostControlMode == kMqttHostControlModeLan)
    {
        mHostControlMode = binding->hostControlMode;
    }
    else
    {
        mHostControlMode = kMqttHostControlModeAuto;
    }
    if (!binding->lanSecretKey.empty())
    {
        std::lock_guard<std::mutex> lock(mBindingMutex);
        mPersistedLanSecretKey = binding->lanSecretKey;
    }
}

void HostRuntime::PersistBindingFromSessionLocked(const duwi::CloudSessionInfo & session)
{
    if (mStore == nullptr || mOptions.hostSequence.empty())
    {
        return;
    }
    std::optional<StoredBinding> loaded;
    (void) mStore->LoadBinding(mOptions.hostSequence, loaded);
    const std::string now = FormatHostTimestamp();
    StoredBinding binding;
    if (loaded.has_value())
    {
        binding = *loaded;
    }
    else
    {
        binding.createTime = now;
    }
    binding.hostSequence = mOptions.hostSequence;
    if (!mOptions.shortCode.empty())
    {
        binding.shortCode = mOptions.shortCode;
    }
    if (!session.houseNo.empty())
    {
        binding.houseNo = session.houseNo;
    }
    if (!session.lanSecretKey.empty())
    {
        binding.lanSecretKey = session.lanSecretKey;
    }
    binding.hostControlMode = mHostControlMode;
    if (binding.createTime.empty())
    {
        binding.createTime = now;
    }
    binding.updateTime = now;
    const StateStoreStatus status = mStore->SaveBinding(binding);
    if (!status.ok())
    {
        DXH_LOG_WARN("binding save failed for %s: %s", mOptions.hostSequence.c_str(), status.detail.c_str());
        return;
    }
    if (!binding.lanSecretKey.empty())
    {
        std::lock_guard<std::mutex> lock(mBindingMutex);
        mPersistedLanSecretKey = binding.lanSecretKey;
    }
}

void HostRuntime::PersistHostControlModeLocked(const std::string & mode, HostRuntimeMqttResult * result)
{
    if (mStore == nullptr || mOptions.hostSequence.empty())
    {
        return;
    }
    const StateStoreStatus status = mStore->UpdateBindingHostControlMode(mOptions.hostSequence, mode, FormatHostTimestamp());
    if (!status.ok())
    {
        DXH_LOG_WARN("binding host_control_mode update failed: %s", status.detail.c_str());
        if (result != nullptr)
        {
            result->warnings.push_back("binding host_control_mode persistence failed: " + status.detail);
        }
    }
}

HostRuntimeStatus HostRuntime::ClearHostEntities(bool clearBinding)
{
    if (mState != State::kReady)
    {
        return MakeError(HostRuntimeErrorCode::kNotInitialized, "HostRuntime::Initialize() has not completed");
    }
    if (mInProgress || mDispatching)
    {
        return MakeError(HostRuntimeErrorCode::kBusy, "HostRuntime is already running an operation");
    }
    mInProgress              = true;
    HostRuntimeStatus status = ClearHostEntitiesLocked(clearBinding);
    mInProgress              = false;
    return status;
}

HostRuntimeStatus HostRuntime::ClearHostEntitiesLocked(bool clearBinding)
{
    if (mStore == nullptr || mCatalog == nullptr)
    {
        return MakeError(HostRuntimeErrorCode::kInternalError, "HostRuntime is not initialized");
    }
    const StateStoreStatus storeStatus = mStore->ResetForFactoryReset();
    if (!storeStatus.ok())
    {
        return MakeError(HostRuntimeErrorCode::kPersistenceFailed,
                         "StateStore::ResetForFactoryReset failed: " + storeStatus.detail);
    }
    if (clearBinding)
    {
        const StateStoreStatus bindingStatus = mStore->DeleteAllBindings();
        if (!bindingStatus.ok())
        {
            return MakeError(HostRuntimeErrorCode::kPersistenceFailed,
                             "StateStore::DeleteAllBindings failed: " + bindingStatus.detail);
        }
    }
    mCatalog->ClearAll();
    mPending.clear();
    mDirty.clear();
    mDeleted.clear();
    mOutbox.clear();
    if (clearBinding)
    {
        mHostControlMode = kMqttHostControlModeAuto;
        std::lock_guard<std::mutex> lock(mBindingMutex);
        mPersistedLanSecretKey.clear();
    }
    return {};
}

void HostRuntime::SetNetworkNormal(bool normal)
{
    const bool previous = mNetworkNormal.exchange(normal);
    if (previous != normal)
    {
        DXH_LOG_INFO("network health changed: %s -> %s (host_control_mode=%s)", previous ? "normal" : "abnormal",
                     normal ? "normal" : "abnormal", mHostControlMode.c_str());
    }
}

void HostRuntime::StartNetworkMonitorLocked()
{
    if (!mOptions.networkProbe)
    {
        return;
    }
    mNetworkProbe = mOptions.networkProbe;
    {
        std::lock_guard<std::mutex> lock(mNetworkMutex);
        mNetworkStopRequested = false;
    }
    try
    {
        mNetworkThread = std::thread(&HostRuntime::NetworkMonitorLoop, this);
    }
    catch (...)
    {
        mNetworkProbe = nullptr;
        DXH_LOG_ERROR("could not start the network monitor thread");
    }
}

void HostRuntime::StopNetworkMonitorLocked()
{
    {
        std::lock_guard<std::mutex> lock(mNetworkMutex);
        mNetworkStopRequested = true;
    }
    mNetworkCv.notify_all();
    if (mNetworkThread.joinable())
    {
        mNetworkThread.join();
    }
    mNetworkProbe = nullptr;
}

void HostRuntime::NetworkMonitorLoop()
{
    for (;;)
    {
        bool result = false;
        try
        {
            result = mNetworkProbe ? mNetworkProbe() : false;
        }
        catch (...)
        {
            result = false;
        }
        SetNetworkNormal(result);
        std::chrono::milliseconds interval =
            result ? mOptions.networkProbeNormalInterval : mOptions.networkProbeAbnormalInterval;
        if (interval.count() <= 0)
        {
            interval = std::chrono::milliseconds(1000);
        }
        std::unique_lock<std::mutex> lock(mNetworkMutex);
        if (mNetworkCv.wait_for(lock, interval, [this] { return mNetworkStopRequested; }))
        {
            break;
        }
    }
}

HostCommandRoute HostRuntime::SelectCommandRouteLocked() const noexcept
{
    if (mHostControlMode == kMqttHostControlModeLan)
    {
        return HostCommandRoute::kLan;
    }
    if (mNetworkNormal.load())
    {
        return HostCommandRoute::kCloud;
    }
    return HostCommandRoute::kLan;
}

std::string LanDeviceCommandTypeForDeviceTypeNo(std::string_view sourceTypeNo)
{
    const std::size_t dash     = sourceTypeNo.find('-');
    const std::string prefix   = std::string(sourceTypeNo.substr(0, dash));
    if (prefix == "1")
    {
        return "device.power";
    }
    if (prefix == "3")
    {
        return "device.light";
    }
    if (prefix == "4")
    {
        return "device.curtain";
    }
    if (prefix == "5")
    {
        return "device.hvac";
    }
    if (prefix == "6")
    {
        return "device.switch_panel";
    }
    if (prefix == "7")
    {
        return "device.security_sensor";
    }
    if (prefix == "8")
    {
        return "device.video";
    }
    if (prefix == "9")
    {
        return "device.remote";
    }
    return std::string();
}

bool HostRuntime::PrepareLanCommandLocked(const model::EntityRecord & record, bool isGroup,
                                          const std::vector<duwi::JsonValue> & commands,
                                          std::vector<std::pair<std::string, duwi::JsonValue>> & targets, bool & ackRequested,
                                          std::string & detail)
{
    targets.clear();
    ackRequested = false;
    if (mLan == nullptr || !mLan->IsRunning())
    {
        detail = "LAN service is not running";
        return false;
    }
    if (commands.empty())
    {
        detail = "no commands to send";
        return false;
    }

    if (isGroup)
    {
        if (record.syncHostSequences.empty())
        {
            detail = "group has no syncHostSequences";
            return false;
        }
        duwi::JsonValue commandsArray = duwi::JsonValue::MakeArray();
        for (const duwi::JsonValue & command : commands)
        {
            (void) commandsArray.Push(command);
        }
        for (const std::string & hostSequence : record.syncHostSequences)
        {
            const auto it = mHostIpBySequence.find(hostSequence);
            if (it == mHostIpBySequence.end() || it->second.empty())
            {
                continue; // Go: "host is offline or hostIp is null" warning
            }
            duwi::JsonValue down = duwi::JsonValue::MakeObject();
            down.Set("group_no", record.sourceKey.objectNo);
            down.Set("property", commandsArray);
            duwi::JsonValue service = duwi::JsonValue::MakeObject();
            service.Set("device_group_cmd_down", down);
            duwi::JsonValue data = duwi::JsonValue::MakeObject();
            data.Set("sequence", hostSequence);
            data.Set("service", service);
            duwi::JsonValue payload = MakeDuwiCommand(NewTraceIdLocked(), kMqttTypeTerminalHost, data);
            targets.emplace_back(it->second, std::move(payload));
        }
        if (targets.empty())
        {
            detail = "no group host is online (no LAN address known)";
            return false;
        }
        // Go handleGroupCommand requests an ACK when property is present.
        ackRequested = true;
        return true;
    }

    const std::string deviceType = LanDeviceCommandTypeForDeviceTypeNo(record.sourceTypeNo);
    if (deviceType.empty())
    {
        detail = "unsupported deviceTypeNo '" + record.sourceTypeNo + "' for LAN command";
        return false;
    }
    const std::string hostSequence = record.hostSequence.empty() ? mOptions.hostSequence : record.hostSequence;
    const auto hostIt              = mHostIpBySequence.find(hostSequence);
    if (hostIt == mHostIpBySequence.end() || hostIt->second.empty())
    {
        detail = "host " + hostSequence + " is offline or hostIp is null";
        return false;
    }

    duwi::JsonValue property = duwi::JsonValue::MakeObject();
    duwi::JsonValue service  = duwi::JsonValue::MakeObject();
    for (const duwi::JsonValue & command : commands)
    {
        if (!command.IsObject())
        {
            continue;
        }
        const duwi::JsonValue * codeField  = command.Find("code");
        const duwi::JsonValue * valueField = command.Find("value");
        if (codeField == nullptr || !codeField->IsString())
        {
            continue;
        }
        const std::string code = codeField->AsString();
        const duwi::JsonValue value = (valueField != nullptr) ? *valueField : duwi::JsonValue();
        if (code == "remote_execute")
        {
            (void) service.Set(code, value);
        }
        else
        {
            (void) property.Set(code, value);
        }
    }
    if (property.Size() == 0 && service.Size() == 0)
    {
        detail = "no property/service command could be encoded";
        return false;
    }

    // Go lanDeviceOperate: TerminalSequence falls back to deviceNo when empty.
    const std::string terminalSequence =
        record.sourceKey.terminalSequence.empty() ? record.sourceKey.objectNo : record.sourceKey.terminalSequence;
    duwi::JsonValue data = duwi::JsonValue::MakeObject();
    data.Set("sequence", terminalSequence);
    data.Set("route", static_cast<std::int64_t>(record.sourceKey.routeNum));
    if (property.Size() > 0)
    {
        data.Set("property", property);
    }
    if (service.Size() > 0)
    {
        data.Set("service", service);
    }
    targets.emplace_back(hostIt->second, MakeDuwiCommand(NewTraceIdLocked(), deviceType, data));
    return true;
}

HostCommandStatus HostRuntime::SendLanPayloads(const std::vector<std::pair<std::string, duwi::JsonValue>> & targets,
                                               bool ackRequested, std::string & detail) const
{
    if (mLan == nullptr || !mLan->IsRunning())
    {
        detail = "LAN service is not running";
        return HostCommandStatus::kRejected;
    }
    if (targets.empty())
    {
        detail = "no LAN targets";
        return HostCommandStatus::kRejected;
    }
    std::size_t succeeded = 0;
    std::string firstError;
    for (const auto & target : targets)
    {
        const LanUdpTarget destination = LanUdpTarget::Unicast(target.first, kLanUdpPort);
        const LanUdpSendResult sent =
            ackRequested ? mLan->SendJsonWithAck(target.second, destination) : mLan->SendJson(target.second, destination, false);
        if (sent.ok)
        {
            ++succeeded;
            continue;
        }
        if (firstError.empty())
        {
            firstError = "host " + target.first + ": " + LanUdpSendErrorName(sent.error);
            if (!sent.detail.empty())
            {
                firstError += " (" + sent.detail + ")";
            }
        }
    }
    if (succeeded == targets.size())
    {
        return HostCommandStatus::kAccepted;
    }
    detail = firstError.empty() ? std::string("LAN send failed") : firstError;
    return succeeded == 0 ? HostCommandStatus::kRejected : HostCommandStatus::kIndeterminate;
}

std::string HostRuntime::NextCommandRequestIdLocked()
{
    const std::uint64_t sequence = mNextCommandSequence.fetch_add(1, std::memory_order_relaxed) + 1;
    std::string id               = "cmd-";
    if (mCatalog != nullptr)
    {
        id += mCatalog->HostEpoch();
        id += '-';
    }
    id += std::to_string(sequence);
    return id;
}

HostCommandResult HostRuntime::PrepareCommandLocked(const HostCommandRequest & request, std::string & objectNo, bool & isGroup,
                                                    HostCommandRoute route, model::EntityRecord & recordOut)
{
    HostCommandResult result;
    result.requestId = request.requestId.empty() ? NextCommandRequestIdLocked() : request.requestId;
    result.stableUid = request.stableUid;
    result.route     = route;
    objectNo         = std::string();
    isGroup          = false;
    recordOut        = model::EntityRecord{};

    if (mCatalog == nullptr)
    {
        result.status = HostCommandStatus::kNotInitialized;
        result.detail = "HostRuntime::Initialize() has not completed";
        return result;
    }

    const std::optional<model::EntityRecord> record = mCatalog->Find(request.stableUid);
    if (!record.has_value())
    {
        if (FindLocked(request.stableUid).has_value())
        {
            result.status = HostCommandStatus::kNotPublishable;
            result.detail = "entity is pending and has not been published to the catalog";
        }
        else
        {
            result.status = HostCommandStatus::kUnknownUid;
            result.detail = "no entity with this stableUid";
        }
        return result;
    }
    if (!record->present)
    {
        result.status = HostCommandStatus::kNotPresent;
        result.detail = "entity is present=false (tombstone)";
        return result;
    }
    if (record->profile == model::ProfileId::kUnknown || !model::IsStatePublishable(record->profile, record->state))
    {
        result.status = HostCommandStatus::kNotPublishable;
        result.detail = "entity state is not publishable";
        return result;
    }
    if (record->sourceKey.objectNo.empty())
    {
        result.status = HostCommandStatus::kRejected;
        result.detail = "entity has an empty sourceKey.objectNo";
        return result;
    }

    objectNo = record->sourceKey.objectNo;
    isGroup  = record->kind == model::EntityKind::kGroup;
    recordOut = *record;

    CommandBuildOptions buildOptions;
    buildOptions.remoteKeyForm = route == HostCommandRoute::kLan ? RemoteKeyForm::kRemoteExecute : RemoteKeyForm::kCustomKeyCode;
    CommandBuildResult<std::vector<duwi::JsonValue>> built;
    if (isGroup)
    {
        built = BuildGroupCommands(record->profile, request.command, buildOptions);
    }
    else
    {
        built = BuildDeviceCommands(record->profile, request.command, buildOptions);
    }
    if (!built.ok())
    {
        switch (built.error.code)
        {
        case CommandBuildErrorCode::kNone:
            result.status = HostCommandStatus::kRejected;
            break;
        case CommandBuildErrorCode::kUnknownProfile:
        case CommandBuildErrorCode::kUnsupportedProfile:
        case CommandBuildErrorCode::kUnsupportedAction:
            result.status = HostCommandStatus::kUnsupported;
            break;
        case CommandBuildErrorCode::kMissingField:
        case CommandBuildErrorCode::kOutOfRange:
        case CommandBuildErrorCode::kInvalidValue:
            result.status = HostCommandStatus::kRejected;
            break;
        }
        result.detail = "command builder: " + built.error.ToString();
        return result;
    }

    result.commands     = std::move(built.value);
    result.commandCount = result.commands.size();
    // status stays kNone: validated and ready to send.
    return result;
}

HostCommandResult HostRuntime::ExecuteCommand(const HostCommandRequest & request)
{
    HostCommandResult result;
    if (mState != State::kReady)
    {
        result.requestId = request.requestId.empty() ? NextCommandRequestIdLocked() : request.requestId;
        result.stableUid = request.stableUid;
        result.status    = HostCommandStatus::kNotInitialized;
        result.detail    = "HostRuntime::Initialize() has not completed";
        return result;
    }
    if (mInProgress || mDispatching || mDeliveringCommandCompletions)
    {
        result.requestId = request.requestId.empty() ? NextCommandRequestIdLocked() : request.requestId;
        result.stableUid = request.stableUid;
        result.status    = HostCommandStatus::kBusy;
        result.detail    = "HostRuntime is already running an operation";
        return result;
    }

    mInProgress = true;
    const HostCommandRoute route = SelectCommandRouteLocked();
    std::string objectNo;
    bool isGroup = false;
    model::EntityRecord record;
    result = PrepareCommandLocked(request, objectNo, isGroup, route, record);
    if (result.status == HostCommandStatus::kNone)
    {
        if (route == HostCommandRoute::kCloud)
        {
            const duwi::CloudResult<bool> cloud = isGroup ? mCloud->DeviceGroupBatchCommandOperate(objectNo, result.commands)
                                                          : mCloud->DeviceBatchCommandOperate(objectNo, result.commands);
            ApplyCommandCloudResult(result, cloud);
        }
        else
        {
            std::vector<std::pair<std::string, duwi::JsonValue>> targets;
            bool ackRequested = false;
            std::string detail;
            if (!PrepareLanCommandLocked(record, isGroup, result.commands, targets, ackRequested, detail))
            {
                result.status = HostCommandStatus::kRejected;
                result.detail = "LAN route: " + detail;
            }
            else
            {
                result.status = SendLanPayloads(targets, ackRequested, detail);
                if (result.status != HostCommandStatus::kAccepted)
                {
                    result.detail = "LAN route: " + detail;
                }
            }
        }
    }
    mInProgress = false;
    return result;
}

std::string HostRuntime::SubmitCommand(HostCommandRequest request, HostCommandCallback onComplete)
{
    if (mState != State::kReady || mInProgress || mDispatching || mDeliveringCommandCompletions)
    {
        return std::string();
    }

    mInProgress = true;
    const HostCommandRoute route = SelectCommandRouteLocked();
    std::string objectNo;
    bool isGroup = false;
    model::EntityRecord record;
    HostCommandResult prepared  = PrepareCommandLocked(request, objectNo, isGroup, route, record);
    const std::string requestId = prepared.requestId;

    if (prepared.status != HostCommandStatus::kNone)
    {
        // Validation / builder failures are delivered as completions too, on
        // the host thread via DrainCommandCompletions().
        {
            std::lock_guard<std::mutex> lock(mCommandMutex);
            CommandCompletion completion;
            completion.result   = std::move(prepared);
            completion.callback = std::move(onComplete);
            mCommandCompletions.push_back(std::move(completion));
        }
        mInProgress = false;
        return requestId;
    }

    CommandWork work;
    work.result   = std::move(prepared);
    work.isGroup  = isGroup;
    work.objectNo = std::move(objectNo);
    work.route    = route;
    work.callback = std::move(onComplete);
    if (route == HostCommandRoute::kLan)
    {
        std::string detail;
        if (!PrepareLanCommandLocked(record, isGroup, work.result.commands, work.lanTargets, work.lanAckRequested, detail))
        {
            work.result.status = HostCommandStatus::kRejected;
            work.result.detail = "LAN route: " + detail;
            std::lock_guard<std::mutex> lock(mCommandMutex);
            CommandCompletion completion;
            completion.result   = std::move(work.result);
            completion.callback = std::move(work.callback);
            mCommandCompletions.push_back(std::move(completion));
            mInProgress = false;
            return requestId;
        }
    }

    std::string workerStartError;
    {
        std::lock_guard<std::mutex> lock(mCommandMutex);
        if (!mCommandWorkerStarted)
        {
            try
            {
                mCommandWorkerStopRequested = false;
                mCommandWorker              = std::thread(&HostRuntime::CommandWorkerLoop, this);
                mCommandWorkerStarted       = true;
            } catch (const std::exception & error)
            {
                workerStartError = error.what();
            }
        }
        if (workerStartError.empty())
        {
            mCommandWorkQueue.push_back(std::move(work));
        }
    }

    if (!workerStartError.empty())
    {
        HostCommandResult failed = std::move(work.result);
        failed.status            = HostCommandStatus::kRejected;
        failed.detail            = "could not start the command worker: " + workerStartError;
        {
            std::lock_guard<std::mutex> lock(mCommandMutex);
            CommandCompletion completion;
            completion.result   = std::move(failed);
            completion.callback = std::move(work.callback);
            mCommandCompletions.push_back(std::move(completion));
        }
    }
    else
    {
        mCommandCondition.notify_one();
    }
    mInProgress = false;
    return requestId;
}

std::size_t HostRuntime::PendingCommandCount() const
{
    std::lock_guard<std::mutex> lock(mCommandMutex);
    return mCommandWorkQueue.size() + (mCommandWorkerBusy ? 1U : 0U) + mCommandCompletions.size();
}

std::size_t HostRuntime::DrainCommandCompletions()
{
    if (mDeliveringCommandCompletions || mInProgress || mDispatching)
    {
        return 0;
    }

    std::deque<CommandCompletion> completions;
    {
        std::lock_guard<std::mutex> lock(mCommandMutex);
        completions.swap(mCommandCompletions);
    }
    if (completions.empty())
    {
        return 0;
    }

    mInProgress                   = true;
    mDeliveringCommandCompletions = true;
    for (CommandCompletion & completion : completions)
    {
        if (completion.callback)
        {
            try
            {
                completion.callback(completion.result);
            } catch (...)
            {
                // A callback exception must not stop delivery of the rest.
            }
        }
    }
    mDeliveringCommandCompletions = false;
    mInProgress                   = false;
    return completions.size();
}

void HostRuntime::CommandWorkerLoop()
{
    for (;;)
    {
        CommandWork work;
        {
            std::unique_lock<std::mutex> lock(mCommandMutex);
            mCommandCondition.wait(lock, [this] { return mCommandWorkerStopRequested || !mCommandWorkQueue.empty(); });
            if (mCommandWorkQueue.empty())
            {
                if (mCommandWorkerStopRequested)
                {
                    break;
                }
                continue;
            }
            work = std::move(mCommandWorkQueue.front());
            mCommandWorkQueue.pop_front();
            mCommandWorkerBusy = true;
        }

        if (work.route == HostCommandRoute::kCloud)
        {
            bool cloudCallThrew = false;
            duwi::CloudResult<bool> cloud;
            try
            {
                if (work.isGroup)
                {
                    cloud = mCloud->DeviceGroupBatchCommandOperate(work.objectNo, work.result.commands);
                }
                else
                {
                    cloud = mCloud->DeviceBatchCommandOperate(work.objectNo, work.result.commands);
                }
            }
            catch (...)
            {
                cloudCallThrew = true;
            }

            if (cloudCallThrew)
            {
                work.result.status = HostCommandStatus::kIndeterminate;
                work.result.detail = "CloudApi batch command call threw an exception";
            }
            else
            {
                ApplyCommandCloudResult(work.result, cloud);
            }
        }
        else
        {
            try
            {
                std::string detail;
                work.result.status = SendLanPayloads(work.lanTargets, work.lanAckRequested, detail);
                if (work.result.status != HostCommandStatus::kAccepted)
                {
                    work.result.detail = "LAN route: " + detail;
                }
            }
            catch (...)
            {
                work.result.status = HostCommandStatus::kIndeterminate;
                work.result.detail = "LAN command send threw an exception";
            }
        }

        {
            std::lock_guard<std::mutex> lock(mCommandMutex);
            mCommandWorkerBusy = false;
            CommandCompletion completion;
            completion.result   = std::move(work.result);
            completion.callback = std::move(work.callback);
            mCommandCompletions.push_back(std::move(completion));
        }
    }
}

void HostRuntime::StopCommandWorkerLocked()
{
    {
        std::lock_guard<std::mutex> lock(mCommandMutex);
        mCommandWorkerStopRequested = true;
    }
    mCommandCondition.notify_all();
    if (mCommandWorker.joinable())
    {
        mCommandWorker.join();
    }
    {
        std::lock_guard<std::mutex> lock(mCommandMutex);
        mCommandWorkerStarted       = false;
        mCommandWorkerStopRequested = false;
        mCommandWorkerBusy          = false;
    }
}

HostRuntimeStatus HostRuntime::PersistDirtyLocked()
{
    if (mDirty.empty() && mDeleted.empty())
    {
        return {};
    }
    if (!mStore || !mStore->IsOpen())
    {
        return MakeError(HostRuntimeErrorCode::kNotInitialized, "StateStore is not open");
    }

    if (!mDirty.empty())
    {
        std::vector<model::EntityRecord> records;
        records.reserve(mDirty.size());
        for (const model::StableUid & uid : mDirty)
        {
            const std::optional<model::EntityRecord> record = FindLocked(uid);
            if (!record.has_value())
            {
                return MakeError(HostRuntimeErrorCode::kInternalError,
                                 "dirty entity " + model::ToUniqueId(uid) + " is not known");
            }
            records.push_back(*record);
        }

        const StateStoreStatus storeStatus = mStore->SaveEntities(records);
        if (!storeStatus.ok())
        {
            return MakeError(HostRuntimeErrorCode::kPersistenceFailed,
                             DescribeStoreStatus("StateStore::SaveEntities", storeStatus));
        }
    }
    if (!mDeleted.empty())
    {
        const std::vector<model::StableUid> deleted(mDeleted.begin(), mDeleted.end());
        const StateStoreStatus storeStatus = mStore->DeleteEntities(deleted);
        if (!storeStatus.ok())
        {
            return MakeError(HostRuntimeErrorCode::kPersistenceFailed,
                             DescribeStoreStatus("StateStore::DeleteEntities", storeStatus));
        }
    }
    mDirty.clear();
    mDeleted.clear();
    return {};
}

void HostRuntime::NoteUnsupportedTypeLocked(bool isGroup, const std::string & typeNo, const std::string & subTypeNo)
{
    const std::string key = (isGroup ? "group:" : "device:") + typeNo + "/" + subTypeNo;
    if (!mReportedUnsupportedTypes.insert(key).second)
    {
        return;
    }
    if (isGroup)
    {
        DXH_LOG_WARN("unsupported deviceGroupType '%s' skipped (no Matter profile); not published", typeNo.c_str());
    }
    else
    {
        DXH_LOG_WARN("unsupported deviceTypeNo '%s' subtype '%s' skipped (no Matter profile); not published",
                     typeNo.c_str(), subTypeNo.c_str());
    }
}

void HostRuntime::MarkAllStaleLocked(HostRuntimeSyncResult & result)
{
    if (mCatalog)
    {
        const CatalogSnapshot snapshot = mCatalog->Snapshot();
        for (const model::EntityRecord & record : snapshot.records)
        {
            if (record.availability == model::Availability::kStale)
            {
                continue;
            }
            if (mCatalog->SetAvailability(record.stableUid, model::Availability::kStale) == UpdateResult::kChanged)
            {
                mDirty.insert(record.stableUid);
            }
        }
    }
    for (model::EntityRecord & record : mPending)
    {
        if (record.availability == model::Availability::kStale)
        {
            continue;
        }
        record.availability = model::Availability::kStale;
        mDirty.insert(record.stableUid);
    }

    if (!mDirty.empty())
    {
        const HostRuntimeStatus persisted = PersistDirtyLocked();
        if (persisted.ok())
        {
            DispatchEvents();
        }
        else
        {
            AppendDetail(result.status, "stale marking not persisted: " + persisted.detail);
        }
    }
    if (mCatalog)
    {
        result.snapshotRevision = mCatalog->SnapshotRevision();
    }
}

HostRuntimeSyncResult HostRuntime::SynchronizeOnceLocked()
{
    HostRuntimeSyncResult result;
    result.snapshotRevision = mCatalog->SnapshotRevision();

    // Persist anything left dirty by an earlier failed write before the next
    // cloud round trip; never overwrite newer cloud data on top of a failed
    // batch.
    if (!mDirty.empty() || !mDeleted.empty())
    {
        const HostRuntimeStatus persisted = PersistDirtyLocked();
        if (!persisted.ok())
        {
            result.status           = persisted;
            result.snapshotRevision = mCatalog->SnapshotRevision();
            return result;
        }
        DispatchEvents();
    }

    // Apply anything queued by the RPS callback thread before taking the next
    // cloud snapshot (the RPS callback never mutates catalog state itself).
    if (PendingRpsEventCount() != 0)
    {
        const HostRuntimeRpsResult rpsDrained = DrainRpsEventsLocked();
        if (!rpsDrained.ok())
        {
            result.status           = rpsDrained.status;
            result.snapshotRevision = mCatalog->SnapshotRevision();
            return result;
        }
    }

    // Same for the LAN receive-thread queue (the callback never mutates state).
    if (PendingLanEventCount() != 0)
    {
        const HostRuntimeLanResult lanDrained = DrainLanEventsLocked();
        if (!lanDrained.ok())
        {
            result.status           = lanDrained.status;
            result.snapshotRevision = mCatalog->SnapshotRevision();
            return result;
        }
    }

    if (!mHasCloudSession)
    {
        const duwi::HostLoginResult login = mCloud->HostLogin();
        if (!login.ok())
        {
            result.status.code       = HostRuntimeErrorCode::kLoginFailed;
            result.status.cloudError = login.error;
            std::string detail       = "HostLogin: ";
            if (login.error.kind == duwi::CloudErrorKind::kNone)
            {
                detail += "outcome ";
                detail += std::to_string(static_cast<int>(login.outcome));
            }
            else
            {
                detail += login.error.ToString();
            }
            result.status.detail = std::move(detail);
            MarkAllStaleLocked(result);
            return result;
        }
        mHasCloudSession = true;
        PersistBindingFromSessionLocked(mCloud->SessionInfo());
    }

    // RPS starts only after a successful login; an ended client is retried by
    // a later SynchronizeOnce (there is no background retry in this phase).
    EnsureRpsStartedLocked();
    EnsureLanStartedLocked();

    const duwi::CloudResult<std::vector<duwi::Device>> deviceResult = mCloud->GetDevices(mOptions.routeNum);
    result.stats.devicesListed                                      = deviceResult.value.size();
    if (!deviceResult.ok())
    {
        result.status.code       = HostRuntimeErrorCode::kDevicesFetchFailed;
        result.status.cloudError = deviceResult.error;
        result.status.detail     = "GetDevices: " + deviceResult.error.ToString();
        if (deviceResult.error.kind == duwi::CloudErrorKind::kAuth || deviceResult.error.kind == duwi::CloudErrorKind::kNotReady)
        {
            mHasCloudSession = false;
        }
        MarkAllStaleLocked(result);
        return result;
    }

    const duwi::CloudResult<std::vector<duwi::DeviceGroup>> groupResult = mCloud->GetDeviceGroups(mOptions.routeNum);
    result.stats.groupsListed                                           = groupResult.value.size();
    if (!groupResult.ok())
    {
        result.status.code       = HostRuntimeErrorCode::kGroupsFetchFailed;
        result.status.cloudError = groupResult.error;
        result.status.detail     = "GetDeviceGroups: " + groupResult.error.ToString();
        if (groupResult.error.kind == duwi::CloudErrorKind::kAuth || groupResult.error.kind == duwi::CloudErrorKind::kNotReady)
        {
            mHasCloudSession = false;
        }
        MarkAllStaleLocked(result);
        return result;
    }

    // Map both lists (and filter devices) before touching any state.
    std::vector<MappedEntity> mapped;
    mapped.reserve(deviceResult.value.size() + groupResult.value.size());
    for (size_t index = 0; index < deviceResult.value.size(); ++index)
    {
        const duwi::Device & device = deviceResult.value[index];
        if (device.isUse != 1)
        {
            ++result.stats.devicesSkippedByIsUse;
            continue;
        }
        StateMapResult<MappedEntity> mappedDevice = MapDevice(device);
        if (!mappedDevice.ok())
        {
            if (mappedDevice.error.code == StateMapErrorCode::kUnknownDeviceType)
            {
                ++result.stats.devicesSkippedUnsupported;
                result.warnings.push_back("device[" + std::to_string(index) + "] '" + device.deviceNo + "': " +
                                          mappedDevice.error.ToString() + " (unsupported, skipped)");
                NoteUnsupportedTypeLocked(false, device.deviceTypeNo, device.deviceSubTypeNo);
                continue;
            }
            result.status.code = HostRuntimeErrorCode::kStateMappingFailed;
            result.status.detail =
                "device[" + std::to_string(index) + "] '" + device.deviceNo + "': " + mappedDevice.error.ToString();
            MarkAllStaleLocked(result);
            return result;
        }
        mapped.push_back(std::move(mappedDevice.value));
    }
    for (size_t index = 0; index < groupResult.value.size(); ++index)
    {
        StateMapResult<MappedEntity> mappedGroup = MapGroup(groupResult.value[index]);
        if (!mappedGroup.ok())
        {
            if (mappedGroup.error.code == StateMapErrorCode::kUnknownGroupType)
            {
                ++result.stats.groupsSkippedUnsupported;
                result.warnings.push_back("group[" + std::to_string(index) + "] '" +
                                          groupResult.value[index].deviceGroupNo + "': " +
                                          mappedGroup.error.ToString() + " (unsupported, skipped)");
                NoteUnsupportedTypeLocked(true, groupResult.value[index].deviceGroupType, "");
                continue;
            }
            result.status.code   = HostRuntimeErrorCode::kStateMappingFailed;
            result.status.detail = "group[" + std::to_string(index) + "] '" + groupResult.value[index].deviceGroupNo +
                "': " + mappedGroup.error.ToString();
            MarkAllStaleLocked(result);
            return result;
        }
        mapped.push_back(std::move(mappedGroup.value));
    }

    // Validate every source key before mutating anything.
    std::vector<model::SourceKey> seenSources;
    seenSources.reserve(mapped.size());
    for (const MappedEntity & entity : mapped)
    {
        if (entity.sourceKey.objectNo.empty())
        {
            result.status = MakeError(HostRuntimeErrorCode::kInvalidSourceKey,
                                      "cloud entity has an empty objectNo (" + DescribeSourceKey(entity.sourceKey) + ")");
            MarkAllStaleLocked(result);
            return result;
        }
        if (SourceListContains(seenSources, entity.sourceKey))
        {
            result.status = MakeError(HostRuntimeErrorCode::kDuplicateSourceKey,
                                      "duplicate source key in cloud snapshot: " + DescribeSourceKey(entity.sourceKey));
            MarkAllStaleLocked(result);
            return result;
        }
        seenSources.push_back(entity.sourceKey);
    }

    // Match existing identities (controller serial + route for LAN devices,
    // objectNo for virtual devices/groups) and allocate all new stableUids
    // before applying anything.
    std::vector<bool> isNew(mapped.size(), false);
    std::vector<model::StableUid> newUids(mapped.size());
    std::set<model::StableUid> reservedUids;
    for (const model::EntityRecord & record : mCatalog->Snapshot().records)
    {
        reservedUids.insert(record.stableUid);
    }
    for (const model::EntityRecord & record : mPending)
    {
        reservedUids.insert(record.stableUid);
    }
    for (size_t index = 0; index < mapped.size(); ++index)
    {
        const MappedEntity & entity                       = mapped[index];
        const std::optional<model::EntityRecord> existing = FindByIdentityLocked(entity.sourceKey);
        if (existing.has_value())
        {
            continue;
        }

        bool allocated = false;
        std::string problem;
        for (int attempt = 0; attempt < kMaxRandomAttempts; ++attempt)
        {
            std::optional<model::StableUid> candidate =
                mOptions.stableUidFactory ? mOptions.stableUidFactory() : platform::GenerateStableUid();
            if (!candidate.has_value())
            {
                problem = "random generator returned no value";
                continue;
            }
            if (IsZeroUid(*candidate))
            {
                problem = "random generator returned a zero stableUid";
                continue;
            }
            if (reservedUids.find(*candidate) != reservedUids.end())
            {
                problem = "random generator returned an already used stableUid";
                continue;
            }
            newUids[index] = *candidate;
            reservedUids.insert(*candidate);
            allocated = true;
            break;
        }
        if (!allocated)
        {
            result.status = MakeError(HostRuntimeErrorCode::kRandomFailed, "stableUid allocation failed: " + problem);
            MarkAllStaleLocked(result);
            return result;
        }
        isNew[index] = true;
    }

    auto catalogFailure = [&](const char * what, const model::StableUid & uid) {
        result.status = MakeError(HostRuntimeErrorCode::kCatalogRejected,
                                  std::string("EntityCatalog::") + what + " returned kUnknown for " + model::ToUniqueId(uid));
        MarkAllStaleLocked(result);
        return result;
    };

    HostRuntimeSyncStats & stats = result.stats;
    std::set<model::StableUid> keepCatalogUids;
    std::set<model::StableUid> keepPendingUids;
    for (size_t index = 0; index < mapped.size(); ++index)
    {
        const MappedEntity & entity = mapped[index];

        if (isNew[index])
        {
            model::EntityRecord record = RecordFromMapped(entity, newUids[index]);
            record.hostEpoch           = mCatalog->HostEpoch();
            record.revision            = 0;
            if (model::IsStatePublishable(record.profile, record.state))
            {
                if (!mCatalog->Add(record))
                {
                    result.status = MakeError(HostRuntimeErrorCode::kCatalogRejected,
                                              "EntityCatalog rejected new entity " + model::ToUniqueId(record.stableUid));
                    MarkAllStaleLocked(result);
                    return result;
                }
                mDirty.insert(record.stableUid);
                keepCatalogUids.insert(record.stableUid);
                ++stats.created;
            }
            else
            {
                // Pending: identity is reserved and persisted but the entity
                // is not exposed until its state becomes publishable.
                mPending.push_back(std::move(record));
                mDirty.insert(mPending.back().stableUid);
                keepPendingUids.insert(mPending.back().stableUid);
                ++stats.pendingCreated;
            }
            continue;
        }

        const std::optional<model::EntityRecord> catalogRecord = mCatalog->FindByIdentity(entity.sourceKey);
        if (catalogRecord.has_value())
        {
            const model::StableUid uid = catalogRecord->stableUid;
            keepCatalogUids.insert(uid);
            const bool sameProfile = catalogRecord->profile == entity.profile;
            bool changed           = false;
            auto markChanged       = [&]() {
                changed = true;
                mDirty.insert(uid);
            };

            // Basic information (name / identity metadata / routing) always
            // follows the cloud snapshot.  Profile and state are only updated
            // when the profile still matches; a changed device type does not
            // silently replace the existing entity.
            if (!(catalogRecord->sourceKey == entity.sourceKey))
            {
                const UpdateResult update = mCatalog->SetSourceKey(uid, entity.sourceKey);
                if (update == UpdateResult::kUnknown)
                {
                    return catalogFailure("SetSourceKey", uid);
                }
                if (update == UpdateResult::kChanged)
                {
                    markChanged();
                }
            }
            if (!entity.name.empty() && catalogRecord->name != entity.name)
            {
                const UpdateResult update = mCatalog->SetName(uid, entity.name);
                if (update == UpdateResult::kUnknown)
                {
                    return catalogFailure("SetName", uid);
                }
                if (update == UpdateResult::kChanged)
                {
                    markChanged();
                }
            }
            if (entity.online != model::OnlineState::kUnknown && catalogRecord->online != entity.online)
            {
                const UpdateResult update = mCatalog->SetOnline(uid, entity.online);
                if (update == UpdateResult::kUnknown)
                {
                    return catalogFailure("SetOnline", uid);
                }
                if (update == UpdateResult::kChanged)
                {
                    markChanged();
                }
            }
            if (sameProfile)
            {
                std::string sourceTypeNo    = entity.sourceTypeNo.empty() ? catalogRecord->sourceTypeNo : entity.sourceTypeNo;
                std::string sourceSubTypeNo = entity.sourceSubTypeNo.empty() ? catalogRecord->sourceSubTypeNo : entity.sourceSubTypeNo;
                std::string model           = entity.model.empty() ? catalogRecord->model : entity.model;
                std::string firmware        = entity.firmware.empty() ? catalogRecord->firmware : entity.firmware;
                const UpdateResult metaUpdate =
                    mCatalog->SetSourceMeta(uid, std::move(sourceTypeNo), std::move(sourceSubTypeNo), std::move(model),
                                            std::move(firmware));
                if (metaUpdate == UpdateResult::kUnknown)
                {
                    return catalogFailure("SetSourceMeta", uid);
                }
                if (metaUpdate == UpdateResult::kChanged)
                {
                    markChanged();
                }
                const UpdateResult stateUpdate = mCatalog->ApplyState(uid, entity.state);
                if (stateUpdate == UpdateResult::kUnknown)
                {
                    return catalogFailure("ApplyState", uid);
                }
                if (stateUpdate == UpdateResult::kChanged)
                {
                    markChanged();
                }
            }
            else
            {
                result.warnings.push_back("profile change ignored for " + DescribeSourceKey(entity.sourceKey) + ": keeping " +
                                          model::ProfileName(catalogRecord->profile) + " (cloud reports " +
                                          model::ProfileName(entity.profile) + ")");
            }
            if (catalogRecord->hostSequence != entity.hostSequence ||
                catalogRecord->syncHostSequences != entity.syncHostSequences)
            {
                const UpdateResult update =
                    mCatalog->SetRoutingMeta(uid, entity.hostSequence, entity.syncHostSequences);
                if (update == UpdateResult::kUnknown)
                {
                    return catalogFailure("SetRoutingMeta", uid);
                }
                if (update == UpdateResult::kChanged)
                {
                    markChanged();
                }
            }
            if (catalogRecord->availability != model::Availability::kFresh)
            {
                const UpdateResult update = mCatalog->SetAvailability(uid, model::Availability::kFresh);
                if (update == UpdateResult::kUnknown)
                {
                    return catalogFailure("SetAvailability", uid);
                }
                if (update == UpdateResult::kChanged)
                {
                    markChanged();
                }
            }
            if (!catalogRecord->present)
            {
                const UpdateResult update = mCatalog->SetPresent(uid, true);
                if (update == UpdateResult::kUnknown)
                {
                    return catalogFailure("SetPresent", uid);
                }
                if (update == UpdateResult::kChanged)
                {
                    markChanged();
                    ++stats.restored;
                }
            }

            if (changed)
            {
                ++stats.updated;
            }
            else
            {
                ++stats.unchanged;
            }
            continue;
        }

        const size_t pendingIndex = FindPendingIndexByIdentityLocked(entity.sourceKey);
        if (pendingIndex >= mPending.size())
        {
            result.status = MakeError(HostRuntimeErrorCode::kInternalError,
                                      "existing source disappeared during reconcile: " + DescribeSourceKey(entity.sourceKey));
            MarkAllStaleLocked(result);
            return result;
        }
        model::EntityRecord & pending = mPending[pendingIndex];
        const model::StableUid uid    = pending.stableUid;
        keepPendingUids.insert(uid);
        const bool sameProfile = pending.profile == entity.profile;
        bool pendingChanged    = false;
        if (!(pending.sourceKey == entity.sourceKey))
        {
            pending.sourceKey = entity.sourceKey;
            pendingChanged    = true;
        }
        if (!entity.name.empty() && pending.name != entity.name)
        {
            pending.name   = entity.name;
            pendingChanged = true;
        }
        if (entity.online != model::OnlineState::kUnknown && pending.online != entity.online)
        {
            pending.online = entity.online;
            pendingChanged = true;
        }
        if (sameProfile)
        {
            if (model::MergeState(pending.state, entity.state))
            {
                pendingChanged = true;
            }
            if (!entity.sourceTypeNo.empty() && pending.sourceTypeNo != entity.sourceTypeNo)
            {
                pending.sourceTypeNo = entity.sourceTypeNo;
                pendingChanged       = true;
            }
            if (!entity.sourceSubTypeNo.empty() && pending.sourceSubTypeNo != entity.sourceSubTypeNo)
            {
                pending.sourceSubTypeNo = entity.sourceSubTypeNo;
                pendingChanged          = true;
            }
        }
        else
        {
            result.warnings.push_back("profile change ignored for pending " + DescribeSourceKey(entity.sourceKey) + ": keeping " +
                                      model::ProfileName(pending.profile) + " (cloud reports " +
                                      model::ProfileName(entity.profile) + ")");
        }
        if (pending.hostSequence != entity.hostSequence || pending.syncHostSequences != entity.syncHostSequences)
        {
            pending.hostSequence      = entity.hostSequence;
            pending.syncHostSequences = entity.syncHostSequences;
            pendingChanged            = true;
        }
        if (pending.availability != model::Availability::kFresh)
        {
            pending.availability = model::Availability::kFresh;
            pendingChanged       = true;
        }
        if (!pending.present)
        {
            pending.present = true;
            pendingChanged  = true;
            ++stats.restored;
        }
        pending.hostEpoch = mCatalog->HostEpoch();
        pending.revision  = 0;

        if (sameProfile && model::IsStatePublishable(pending.profile, pending.state))
        {
            model::EntityRecord publication = pending;
            publication.present             = true;
            publication.hostEpoch.clear();
            publication.revision = 0;
            if (!mCatalog->Add(publication))
            {
                result.status = MakeError(HostRuntimeErrorCode::kCatalogRejected,
                                          "EntityCatalog rejected published pending entity " + model::ToUniqueId(uid));
                MarkAllStaleLocked(result);
                return result;
            }
            keepCatalogUids.insert(uid);
            mPending.erase(mPending.begin() + static_cast<std::ptrdiff_t>(pendingIndex));
            keepPendingUids.erase(uid);
            mDirty.insert(uid);
            ++stats.publishedPending;
        }
        else if (pendingChanged)
        {
            mDirty.insert(uid);
        }
    }

    // The synced list is authoritative: local catalog and pending rows that
    // are not part of this snapshot (including legacy present=false rows and
    // duplicates of a matched identity) are deleted from the local store.
    if (mCatalog)
    {
        const CatalogSnapshot afterApply = mCatalog->Snapshot();
        for (const model::EntityRecord & record : afterApply.records)
        {
            if (keepCatalogUids.find(record.stableUid) != keepCatalogUids.end())
            {
                continue;
            }
            if (!mCatalog->Remove(record.stableUid))
            {
                continue;
            }
            mDirty.erase(record.stableUid);
            mDeleted.insert(record.stableUid);
            ++stats.deleted;
        }
    }
    for (size_t index = 0; index < mPending.size();)
    {
        const model::StableUid uid = mPending[index].stableUid;
        if (keepPendingUids.find(uid) != keepPendingUids.end())
        {
            ++index;
            continue;
        }
        mDirty.erase(uid);
        mDeleted.insert(uid);
        mPending.erase(mPending.begin() + static_cast<std::ptrdiff_t>(index));
        ++stats.deleted;
    }
    stats.pendingTotal = mPending.size();

    result.snapshotRevision = mCatalog->SnapshotRevision();
    if (!mDirty.empty() || !mDeleted.empty())
    {
        const HostRuntimeStatus persisted = PersistDirtyLocked();
        if (!persisted.ok())
        {
            result.status = persisted;
            return result; // dirty/deleted retained, events not delivered until it succeeds
        }
    }
    DispatchEvents();

    result.snapshotRevision = mCatalog->SnapshotRevision();
    return result;
}

std::optional<model::EntityRecord> HostRuntime::FindPresentTargetByObjectNoLocked(const std::string & objectNo,
                                                                                  model::EntityKind kind, bool & ambiguous) const
{
    ambiguous = false;
    std::optional<model::EntityRecord> found;
    if (!mCatalog)
    {
        return found;
    }
    const CatalogSnapshot snapshot = mCatalog->Snapshot();
    for (const model::EntityRecord & record : snapshot.records)
    {
        if (record.kind != kind || !record.present || record.sourceKey.objectNo != objectNo)
        {
            continue;
        }
        if (found.has_value())
        {
            ambiguous = true;
            return std::nullopt;
        }
        found = record;
    }
    return found;
}

std::optional<model::EntityRecord> HostRuntime::FindLocked(const model::StableUid & uid) const
{
    if (mCatalog)
    {
        const std::optional<model::EntityRecord> found = mCatalog->Find(uid);
        if (found.has_value())
        {
            return found;
        }
    }
    for (const model::EntityRecord & record : mPending)
    {
        if (record.stableUid == uid)
        {
            return record;
        }
    }
    return std::nullopt;
}

std::optional<model::EntityRecord> HostRuntime::FindBySourceLocked(const model::SourceKey & sourceKey) const
{
    if (mCatalog)
    {
        const std::optional<model::EntityRecord> found = mCatalog->FindByIdentity(sourceKey);
        if (found.has_value())
        {
            return found;
        }
    }
    for (const model::EntityRecord & record : mPending)
    {
        if (model::SameEntityIdentity(record.sourceKey, sourceKey))
        {
            return record;
        }
    }
    return std::nullopt;
}

std::optional<model::EntityRecord> HostRuntime::FindByIdentityLocked(const model::SourceKey & sourceKey) const
{
    return FindBySourceLocked(sourceKey);
}

std::size_t HostRuntime::FindPendingIndexBySourceLocked(const model::SourceKey & sourceKey) const
{
    return FindPendingIndexByIdentityLocked(sourceKey);
}

std::size_t HostRuntime::FindPendingIndexByIdentityLocked(const model::SourceKey & sourceKey) const
{
    for (std::size_t index = 0; index < mPending.size(); ++index)
    {
        if (model::SameEntityIdentity(mPending[index].sourceKey, sourceKey))
        {
            return index;
        }
    }
    return mPending.size();
}

CatalogSnapshot HostRuntime::Snapshot() const
{
    if (!mCatalog)
    {
        return CatalogSnapshot{};
    }
    return mCatalog->Snapshot();
}

StateStoreStatus HostRuntime::LoadEndpointPublications(std::vector<StoredEndpointPublication> & out) const
{
    out.clear();
    if (mState != State::kReady || mStore == nullptr)
    {
        return MakeStoreError(StateStoreErrorCode::kNotOpen, "HostRuntime::Initialize() has not completed");
    }
    if (mInProgress || mDispatching || mDeliveringCommandCompletions)
    {
        return MakeStoreError(StateStoreErrorCode::kTransactionError,
                              "HostRuntime is busy; endpoint publication calls are not reentrant");
    }
    StateStoreStatus status = mStore->LoadEndpointPublications(out);
    if (!status.ok())
    {
        out.clear();
    }
    return status;
}

StateStoreStatus HostRuntime::SaveEndpointPublication(const StoredEndpointPublication & publication)
{
    if (mState != State::kReady || mStore == nullptr)
    {
        return MakeStoreError(StateStoreErrorCode::kNotOpen, "HostRuntime::Initialize() has not completed");
    }
    if (mInProgress || mDispatching || mDeliveringCommandCompletions)
    {
        return MakeStoreError(StateStoreErrorCode::kTransactionError,
                              "HostRuntime is busy; endpoint publication calls are not reentrant");
    }
    return mStore->SaveEndpointPublication(publication);
}

StateStoreStatus HostRuntime::SetEndpointPublicationActive(const model::StableUid & stableUid, bool active)
{
    if (mState != State::kReady || mStore == nullptr)
    {
        return MakeStoreError(StateStoreErrorCode::kNotOpen, "HostRuntime::Initialize() has not completed");
    }
    if (mInProgress || mDispatching || mDeliveringCommandCompletions)
    {
        return MakeStoreError(StateStoreErrorCode::kTransactionError,
                              "HostRuntime is busy; endpoint publication calls are not reentrant");
    }
    return mStore->SetEndpointPublicationActive(stableUid, active);
}

std::optional<model::EntityRecord> HostRuntime::Find(const model::StableUid & uid) const
{
    if (!mCatalog)
    {
        return std::nullopt;
    }
    return FindLocked(uid);
}

std::optional<model::EntityRecord> HostRuntime::FindBySource(const model::SourceKey & sourceKey) const
{
    if (!mCatalog)
    {
        return std::nullopt;
    }
    return FindBySourceLocked(sourceKey);
}

std::vector<model::EntityRecord> HostRuntime::PendingRecords() const
{
    std::vector<model::EntityRecord> records = mPending;
    std::sort(records.begin(), records.end(),
              [](const model::EntityRecord & left, const model::EntityRecord & right) { return left.stableUid < right.stableUid; });
    return records;
}

size_t HostRuntime::PendingCount() const noexcept
{
    return mPending.size();
}

std::string HostRuntime::HostEpoch() const
{
    if (!mCatalog)
    {
        return std::string();
    }
    return mCatalog->HostEpoch();
}

void HostRuntime::SetEventSink(EntityCatalog::EventSink sink)
{
    mUserSink = std::move(sink);
    if (mUserSink && !mDispatching)
    {
        DispatchEvents();
    }
}

void HostRuntime::DispatchEvents()
{
    if (mDispatching)
    {
        return;
    }
    mDispatching = true;
    while (!mOutbox.empty() && mUserSink)
    {
        // Keep a local copy alive: the callback may replace the sink slot.
        const EntityCatalog::EventSink sink               = mUserSink;
        std::shared_ptr<const model::EntityRecord> record = std::move(mOutbox.front());
        mOutbox.pop_front();
        sink(std::move(record));
    }
    mDispatching = false;
}

} // namespace dxh::host
