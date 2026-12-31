/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Shared fixture for the HostRuntime phase suites: temp SQLite file, scripted
 * fake cloud transport and deterministic hostEpoch/stableUid queues.
 */

#pragma once

#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "duwi/CloudApi.h"
#include "duwi/HttpClient.h"
#include "duwi/Json.h"
#include "host/HostRuntime.h"
#include "model/EntityTypes.h"

namespace dxh_test {

// ---------------------------------------------------------------------------
// temporary SQLite file
// ---------------------------------------------------------------------------

struct TempFile
{
    std::string path;

    explicit TempFile(std::string pattern = "/tmp/dxh-host-runtime-XXXXXX")
    {
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        const int fd = mkstemp(buffer.data());
        if (fd < 0)
        {
            std::perror("mkstemp");
            std::abort();
        }
        ::close(fd);
        path.assign(buffer.data());
    }

    ~TempFile() { Remove(); }

    TempFile(const TempFile &)             = delete;
    TempFile & operator=(const TempFile &) = delete;

    void Remove()
    {
        if (path.empty())
        {
            return;
        }
        std::remove(path.c_str());
        std::remove((path + "-wal").c_str());
        std::remove((path + "-shm").c_str());
        std::remove((path + "-journal").c_str());
    }
};

// ---------------------------------------------------------------------------
// fake cloud transport: scripted JSON envelopes, keyed by request URL
// ---------------------------------------------------------------------------

inline constexpr const char * kHostSequence = "HOST-SEQ-1";
inline constexpr const char * kHostSecret   = "HOST-SECRET-1";
inline constexpr const char * kHouseNo      = "HOUSE-1";

struct FakeReply
{
    bool transportError = false;
    int httpStatus      = 200;
    std::string body;
};

struct FakeCloud
{
    FakeReply login;
    FakeReply devices;
    FakeReply groups;
    FakeReply deviceCommand;
    FakeReply groupCommand;

    int loginCalls         = 0;
    int deviceCalls        = 0;
    int groupCalls         = 0;
    int deviceCommandCalls = 0;
    int groupCommandCalls  = 0;
    std::vector<std::string> deviceCommandBodies;
    std::vector<std::string> groupCommandBodies;

    /// Optional per-request hook for the device batch endpoint (used to block
    /// a command worker while Stop() is tested).  The body was already saved.
    std::function<dxh::duwi::HttpResult(const dxh::duwi::HttpRequest &)> deviceCommandOverride;

    dxh::duwi::HttpResult Handle(const dxh::duwi::HttpRequest & request)
    {
        dxh::duwi::HttpResult result;
        FakeReply reply;
        if (request.url.find("/account/hostlogin") != std::string::npos)
        {
            ++loginCalls;
            reply = login;
        }
        else if (request.url.find("/homeAssistant/deviceInfos") != std::string::npos)
        {
            ++deviceCalls;
            reply = devices;
        }
        else if (request.url.find("/homeAssistant/deviceGroupInfos") != std::string::npos)
        {
            ++groupCalls;
            reply = groups;
        }
        else if (request.url.find("/deviceGroup/batchCommandOperate") != std::string::npos)
        {
            ++groupCommandCalls;
            groupCommandBodies.push_back(request.body);
            reply = groupCommand;
        }
        else if (request.url.find("/device/batchCommandOperate") != std::string::npos)
        {
            ++deviceCommandCalls;
            deviceCommandBodies.push_back(request.body);
            if (deviceCommandOverride)
            {
                return deviceCommandOverride(request);
            }
            reply = deviceCommand;
        }
        else
        {
            result.error.kind    = dxh::duwi::TransportErrorKind::InvalidArgument;
            result.error.message = "unexpected fake URL: " + request.url;
            return result;
        }

        if (reply.transportError)
        {
            result.error.kind    = dxh::duwi::TransportErrorKind::ConnectFailed;
            result.error.message = "fake transport failure";
            return result;
        }
        result.response.statusCode   = reply.httpStatus;
        result.response.reasonPhrase = "OK";
        result.response.body         = reply.body;
        return result;
    }
};

inline std::string CommandSuccessBody()
{
    return "{\"code\":\"10000\",\"message\":\"success\",\"data\":null}";
}

inline std::string LoginSuccessBodyWithKey(const std::string & lanSecretKey)
{
    using dxh::duwi::JsonQuote;
    return "{\"code\":\"10000\",\"message\":\"success\",\"data\":{"
           "\"accessToken\":\"ACCESS-TOKEN-1\","
           "\"accessTokenExpireTime\":\"2999-12-31 23:59:59\","
           "\"refreshToken\":\"REFRESH-TOKEN-1\","
           "\"refreshTokenExpireTime\":\"2999-12-31 23:59:59\","
           "\"hostSequence\":\"HOST-SEQ-1\","
           "\"houseNo\":\"HOUSE-1\","
           "\"lanSecretKey\":" +
        JsonQuote(lanSecretKey) + "}}";
}

inline std::string LoginSuccessBody()
{
    return LoginSuccessBodyWithKey("LAN-SECRET-1");
}

inline std::string ApiErrorBody(const char * code, const char * message)
{
    return "{\"code\":" + dxh::duwi::JsonQuote(code) + ",\"message\":" + dxh::duwi::JsonQuote(message) + ",\"data\":null}";
}

struct DeviceSpec
{
    std::string deviceNo         = "dev-1";
    std::string deviceName       = "Lamp One";
    std::string terminalSequence; // empty = virtual device (identity falls back to deviceNo)
    int routeNum                 = 0;
    std::string houseNo          = kHouseNo;
    int isUse                    = 1;
    bool isOnline                = true;
    std::string deviceTypeNo     = "1-001";
    std::string deviceSubTypeNo  = "1-001-001";
    std::string value            = "{\"switch\":\"on\"}";

    std::string ToJson() const
    {
        using dxh::duwi::JsonQuote;
        return "{\"deviceNo\":" + JsonQuote(deviceNo) + ",\"deviceName\":" + JsonQuote(deviceName) +
            ",\"terminalSequence\":" + JsonQuote(terminalSequence) + ",\"hostSequence\":" + JsonQuote(kHostSequence) +
            ",\"routeNum\":" + std::to_string(routeNum) + ",\"houseNo\":" + JsonQuote(houseNo) +
            ",\"roomNo\":\"ROOM-1\",\"isUse\":" + std::to_string(isUse) + ",\"isOnline\":" + (isOnline ? "true" : "false") +
            ",\"deviceTypeNo\":" + JsonQuote(deviceTypeNo) + ",\"deviceSubTypeNo\":" + JsonQuote(deviceSubTypeNo) +
            ",\"value\":" + value + "}";
    }
};

struct GroupSpec
{
    std::string deviceGroupNo   = "grp-1";
    std::string deviceGroupName = "Group One";
    std::string houseNo         = kHouseNo;
    std::string deviceGroupType = "Light";
    std::string value           = "{\"switch\":\"on\",\"light\":80,\"online\":true}";

    std::string ToJson() const
    {
        using dxh::duwi::JsonQuote;
        return "{\"deviceGroupNo\":" + JsonQuote(deviceGroupNo) + ",\"deviceGroupName\":" + JsonQuote(deviceGroupName) +
            ",\"houseNo\":" + JsonQuote(houseNo) +
            ",\"roomNo\":\"ROOM-1\",\"syncHostSequences\":[\"HOST-SEQ-1\"],"
            "\"deviceGroupType\":" +
            JsonQuote(deviceGroupType) + ",\"value\":" + value + "}";
    }
};

inline std::string DevicesBody(const std::vector<DeviceSpec> & devices)
{
    std::string body = "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"devices\":[";
    for (size_t index = 0; index < devices.size(); ++index)
    {
        if (index != 0)
        {
            body += ',';
        }
        body += devices[index].ToJson();
    }
    body += "]}}";
    return body;
}

inline std::string GroupsBody(const std::vector<GroupSpec> & groups)
{
    std::string body = "{\"code\":\"10000\",\"message\":\"success\",\"data\":{\"deviceGroups\":[";
    for (size_t index = 0; index < groups.size(); ++index)
    {
        if (index != 0)
        {
            body += ',';
        }
        body += groups[index].ToJson();
    }
    body += "]}}";
    return body;
}

inline dxh::model::SourceKey DeviceSource(const DeviceSpec & device)
{
    dxh::model::SourceKey key;
    key.kind             = dxh::model::EntityKind::kDevice;
    key.houseNo          = device.houseNo;
    key.terminalSequence = device.terminalSequence;
    key.routeNum         = static_cast<uint32_t>(device.routeNum);
    key.objectNo         = device.deviceNo;
    return key;
}

inline dxh::model::SourceKey GroupSource(const GroupSpec & group)
{
    dxh::model::SourceKey key;
    key.kind             = dxh::model::EntityKind::kGroup;
    key.houseNo          = group.houseNo;
    key.terminalSequence = std::string();
    key.routeNum         = 0;
    key.objectNo         = group.deviceGroupNo;
    return key;
}

// ---------------------------------------------------------------------------
// fixture: temp DB, scripted cloud, deterministic hostEpoch/stableUid queues
// ---------------------------------------------------------------------------

struct TestEnv
{
    TempFile db;
    FakeCloud cloud;
    std::deque<dxh::model::StableUid> uidPool;
    std::deque<std::string> epochs;
    bool networkNormal = true;

    explicit TestEnv(bool normalNetwork = true) : networkNormal(normalNetwork)
    {
        cloud.login.body         = LoginSuccessBody();
        cloud.devices.body       = DevicesBody({});
        cloud.groups.body        = GroupsBody({});
        cloud.deviceCommand.body = CommandSuccessBody();
        cloud.groupCommand.body  = CommandSuccessBody();
        for (int index = 0; index < 64; ++index)
        {
            dxh::model::StableUid uid{};
            uid[0]  = 0xA5;
            uid[15] = static_cast<uint8_t>(index + 1);
            uidPool.push_back(uid);
        }
        for (int index = 0; index < 16; ++index)
        {
            epochs.push_back("epoch-" + std::to_string(index + 1));
        }
    }

    std::optional<dxh::model::StableUid> NextStableUid()
    {
        if (uidPool.empty())
        {
            return std::nullopt;
        }
        const dxh::model::StableUid uid = uidPool.front();
        uidPool.pop_front();
        return uid;
    }

    std::optional<std::string> NextHostEpoch()
    {
        if (epochs.empty())
        {
            return std::nullopt;
        }
        std::string epoch = epochs.front();
        epochs.pop_front();
        return epoch;
    }

    dxh::host::HostRuntimeOptions Options()
    {
        dxh::host::HostRuntimeOptions options;
        options.stateStorePath      = db.path;
        options.cloud.baseUrl       = "http://fake.invalid/smarthome/v1";
        options.cloud.appKey        = "APP-KEY-1";
        options.cloud.appSecret     = "APP-SECRET-1";
        options.cloud.appVersion    = "1.0.0";
        options.cloud.clientVersion = "1.0.0";
        options.cloud.clientModel   = "test-model";
        options.cloud.hostSequence  = kHostSequence;
        options.cloud.hostSecretKey = kHostSecret;
        options.cloud.nowMillis     = []() -> std::int64_t { return 1700000000000LL; };
        options.cloud.randomCode    = []() { return std::string("Random12"); };
        options.networkNormal       = networkNormal; // auto mode routes commands to the cloud
        FakeCloud * fake            = &cloud;
        options.cloud.transport     = [fake](const dxh::duwi::HttpRequest & request) { return fake->Handle(request); };
        options.stableUidFactory    = [this]() { return NextStableUid(); };
        options.hostEpochFactory    = [this]() { return NextHostEpoch(); };
        return options;
    }

    std::unique_ptr<dxh::host::HostRuntime> MakeRuntime()
    {
        dxh::host::HostRuntimeOptions options = Options();
        return std::make_unique<dxh::host::HostRuntime>(std::move(options));
    }
};

} // namespace dxh_test

using namespace dxh_test;
