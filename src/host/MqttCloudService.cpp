/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-free C++17 DUWI cloud MQTT service implementation; see
 * MqttCloudService.h for the contract and the dxh.homekit.core baseline.
 */

#include "host/MqttCloudService.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <utility>

#include "duwi/Crypto.h"
#include "platform/AppConfig.h"
#include "platform/HostConfig.h"
#include "platform/Log.h"

namespace dxh::host {

namespace {

constexpr std::uint8_t kMqttSubAckFailure = 0x80u;

std::string TrimWhitespace(std::string_view text)
{
    std::size_t begin = 0;
    std::size_t end   = text.size();
    const auto isSpace = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    while (begin < end && isSpace(text[begin]))
    {
        ++begin;
    }
    while (end > begin && isSpace(text[end - 1]))
    {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

bool ParsePortNumber(std::string_view text, std::uint16_t & port)
{
    if (text.empty() || text.size() > 5)
    {
        return false;
    }
    unsigned value = 0;
    for (const char ch : text)
    {
        if (ch < '0' || ch > '9')
        {
            return false;
        }
        value = value * 10u + static_cast<unsigned>(ch - '0');
    }
    if (value == 0u || value > 65535u)
    {
        return false;
    }
    port = static_cast<std::uint16_t>(value);
    return true;
}

bool LookupMqttCloudTopic(const duwi::MqttTopics & topics, std::string_view topicName, MqttCloudTopic & out)
{
    if (!topics.systemServiceSubscribe.empty() && topicName == topics.systemServiceSubscribe)
    {
        out = MqttCloudTopic::kSystemService;
        return true;
    }
    if (!topics.terminalPropertySubscribe.empty() && topicName == topics.terminalPropertySubscribe)
    {
        out = MqttCloudTopic::kTerminalProperty;
        return true;
    }
    if (!topics.terminalServiceSubscribe.empty() && topicName == topics.terminalServiceSubscribe)
    {
        out = MqttCloudTopic::kTerminalService;
        return true;
    }
    if (!topics.devicePropertySubscribe.empty() && topicName == topics.devicePropertySubscribe)
    {
        out = MqttCloudTopic::kDeviceProperty;
        return true;
    }
    if (!topics.deviceServiceSubscribe.empty() && topicName == topics.deviceServiceSubscribe)
    {
        out = MqttCloudTopic::kDeviceService;
        return true;
    }
    return false;
}

} // namespace

const char * MqttCloudTopicName(MqttCloudTopic topic) noexcept
{
    switch (topic)
    {
    case MqttCloudTopic::kSystemService:
        return "SystemService";
    case MqttCloudTopic::kTerminalProperty:
        return "TerminalProperty";
    case MqttCloudTopic::kTerminalService:
        return "TerminalService";
    case MqttCloudTopic::kDeviceProperty:
        return "DeviceProperty";
    case MqttCloudTopic::kDeviceService:
        return "DeviceService";
    }
    return "Unknown";
}

bool NormalizeMqttBroker(std::string_view host, int port, std::string & outHost, std::uint16_t & outPort, std::string * error)
{
    const auto fail = [error](std::string message) {
        if (error != nullptr)
        {
            *error = std::move(message);
        }
        return false;
    };

    std::string text = TrimWhitespace(host);
    if (text.empty())
    {
        return fail("MQTT broker host is empty");
    }

    const std::size_t schemePos = text.find("://");
    if (schemePos != std::string::npos)
    {
        std::string scheme = text.substr(0, schemePos);
        std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (scheme != "mqtt" && scheme != "tcp")
        {
            return fail("unsupported MQTT broker scheme '" + scheme + "' (plain mqtt:// or tcp:// only; no TLS)");
        }
        text = text.substr(schemePos + 3);
    }

    const std::size_t pathPos = text.find_first_of("/?#");
    if (pathPos != std::string::npos)
    {
        text = text.substr(0, pathPos);
    }
    text = TrimWhitespace(text);
    if (text.empty())
    {
        return fail("MQTT broker host is empty after the scheme");
    }

    std::string hostPart = text;
    std::optional<std::uint16_t> embeddedPort;
    if (text.front() == '[')
    {
        const std::size_t close = text.find(']');
        if (close == std::string::npos)
        {
            return fail("invalid bracketed MQTT broker host");
        }
        hostPart = text.substr(1, close - 1);
        if (close + 1 < text.size())
        {
            if (text[close + 1] != ':')
            {
                return fail("unexpected characters after bracketed MQTT broker host");
            }
            std::uint16_t parsed = 0;
            if (!ParsePortNumber(std::string_view(text).substr(close + 2), parsed))
            {
                return fail("invalid MQTT broker port");
            }
            embeddedPort = parsed;
        }
    }
    else
    {
        const std::size_t firstColon = text.find(':');
        if (firstColon != std::string::npos)
        {
            if (firstColon != text.rfind(':'))
            {
                return fail("invalid MQTT broker host (IPv6 addresses must be bracketed)");
            }
            hostPart = text.substr(0, firstColon);
            std::uint16_t parsed = 0;
            if (!ParsePortNumber(std::string_view(text).substr(firstColon + 1), parsed))
            {
                return fail("invalid MQTT broker port");
            }
            embeddedPort = parsed;
        }
    }

    if (hostPart.empty())
    {
        return fail("MQTT broker host is empty");
    }

    std::uint16_t finalPort = 0;
    if (embeddedPort.has_value())
    {
        finalPort = *embeddedPort;
    }
    else if (port <= 0 || port > 65535)
    {
        return fail("MQTT broker port must be 1..65535");
    }
    else
    {
        finalPort = static_cast<std::uint16_t>(port);
    }

    outHost = std::move(hostPart);
    outPort = finalPort;
    if (error != nullptr)
    {
        error->clear();
    }
    return true;
}

bool EncryptMqttPayload(std::string_view secretKeyHex, std::string_view plaintext, std::string & ciphertext,
                        std::string * error)
{
    ciphertext.clear();
    if (plaintext.empty())
    {
        if (error != nullptr)
        {
            *error = "the message is empty and cannot be encrypted";
        }
        return false;
    }
    const duwi::Bytes input(plaintext.begin(), plaintext.end());
    duwi::Bytes output;
    std::string cryptoError;
    if (!duwi::DuwiAesEncrypt(input, secretKeyHex, output, &cryptoError))
    {
        if (error != nullptr)
        {
            *error = cryptoError.empty() ? "AES encryption failed" : cryptoError;
        }
        return false;
    }
    ciphertext.assign(output.begin(), output.end());
    return true;
}

bool DecryptMqttPayload(std::string_view secretKeyHex, std::string_view ciphertext, std::string & plaintext,
                        std::string * error)
{
    plaintext.clear();
    if (ciphertext.empty())
    {
        if (error != nullptr)
        {
            *error = "the message is empty and cannot be parsed";
        }
        return false;
    }
    const duwi::Bytes input(ciphertext.begin(), ciphertext.end());
    duwi::Bytes output;
    std::string cryptoError;
    if (!duwi::DuwiAesDecrypt(input, secretKeyHex, output, &cryptoError))
    {
        if (error != nullptr)
        {
            *error = cryptoError.empty() ? "AES decryption failed" : cryptoError;
        }
        return false;
    }
    plaintext.assign(output.begin(), output.end());
    return true;
}

std::optional<MqttCloudServiceOptions> MakeMqttCloudServiceOptions(const platform::HostConfig & hostConfig,
                                                                   const platform::AppConfig & appConfig,
                                                                   std::string * error)
{
    if (!appConfig.duwiMqttBrokerConfig.has_value())
    {
        if (error != nullptr)
        {
            *error = "duwiMqttBrokerConfig section is absent";
        }
        return std::nullopt;
    }
    const platform::DuwiMqttBrokerConfig & broker = *appConfig.duwiMqttBrokerConfig;

    MqttCloudServiceOptions options;
    std::string normalizeError;
    if (!NormalizeMqttBroker(broker.host, broker.port, options.host, options.port, &normalizeError))
    {
        if (error != nullptr)
        {
            *error = normalizeError;
        }
        return std::nullopt;
    }
    if (hostConfig.hostSequence.empty())
    {
        if (error != nullptr)
        {
            *error = "HostConfig hostSequence is empty";
        }
        return std::nullopt;
    }
    if (hostConfig.secretKey.empty())
    {
        if (error != nullptr)
        {
            *error = "HostConfig secretKey is empty";
        }
        return std::nullopt;
    }
    if (hostConfig.productModel.empty())
    {
        if (error != nullptr)
        {
            *error = "HostConfig productModel is empty";
        }
        return std::nullopt;
    }

    options.hostSequence = hostConfig.hostSequence;
    options.secretKeyHex = hostConfig.secretKey;
    options.productModel = hostConfig.productModel;
    if (error != nullptr)
    {
        error->clear();
    }
    return options;
}

MqttCloudService::MqttCloudService(MqttCloudServiceOptions options) : mOptions(std::move(options))
{
    if (!mOptions.productModel.empty() && !mOptions.hostSequence.empty())
    {
        mTopics = duwi::BuildMqttTopics(mOptions.productModel, mOptions.hostSequence);
        const std::string * candidates[] = {
            &mTopics.systemServiceSubscribe,   &mTopics.terminalPropertySubscribe, &mTopics.terminalServiceSubscribe,
            &mTopics.devicePropertySubscribe,  &mTopics.deviceServiceSubscribe,
        };
        for (const std::string * topic : candidates)
        {
            if (!topic->empty())
            {
                mSubscribeTopics.push_back(*topic);
            }
        }
    }
}

MqttCloudService::~MqttCloudService()
{
    Stop();
}

bool MqttCloudService::Start()
{
    std::lock_guard<std::mutex> clientLock(mClientMutex);
    if (mRunning.load())
    {
        return true;
    }
    if (mOptions.host.empty() || mOptions.port == 0)
    {
        SetLastError("MQTT host/port is not configured");
        return false;
    }
    if (mOptions.hostSequence.empty() || mOptions.secretKeyHex.empty() || mOptions.productModel.empty())
    {
        SetLastError("MQTT DUWI credential mode needs hostSequence, secretKeyHex and productModel");
        return false;
    }

    duwi::MqttClientOptions clientOptions;
    clientOptions.host           = mOptions.host;
    clientOptions.port           = mOptions.port;
    clientOptions.hostSequence   = mOptions.hostSequence;
    clientOptions.secretKeyHex   = mOptions.secretKeyHex;
    clientOptions.productModel   = mOptions.productModel;
    clientOptions.autoReconnect  = mOptions.autoReconnect;
    clientOptions.reconnectMinDelay = mOptions.reconnectMinDelay;
    clientOptions.reconnectMaxDelay = mOptions.reconnectMaxDelay;

    duwi::MqttClientCallbacks callbacks;
    callbacks.onConnected    = [this]() { HandleConnected(); };
    callbacks.onDisconnected = [this](std::string_view reason) { HandleDisconnected(reason); };
    callbacks.onSubscribeAck = [this](std::string_view topic, std::uint8_t returnCode) { HandleSubscribeAck(topic, returnCode); };
    callbacks.onMessage      = [this](const duwi::MqttIncomingMessage & message) { HandleMessage(message); };

    mClient = std::make_unique<duwi::MqttClient>(std::move(clientOptions), std::move(callbacks));
    if (!mClient->Start())
    {
        const std::string errorText = mClient->LastError();
        mClient.reset();
        SetLastError("MQTT client start failed: " + errorText);
        DXH_LOG_ERROR("MQTT client start failed: %s", errorText.c_str());
        return false;
    }

    {
        std::lock_guard<std::mutex> stateLock(mStateMutex);
        mSubscribedSet.clear();
        mNextResubscribeAttempt = {};
    }
    mConnected.store(false);
    mSubscribed.store(false);
    mRunning.store(true);
    DXH_LOG_INFO("MQTT client started for broker %s:%u", mOptions.host.c_str(), static_cast<unsigned>(mOptions.port));
    return true;
}

void MqttCloudService::Stop()
{
    std::lock_guard<std::mutex> clientLock(mClientMutex);
    if (mClient != nullptr)
    {
        mClient->Stop();
        mClient.reset();
    }
    {
        std::lock_guard<std::mutex> stateLock(mStateMutex);
        mSubscribedSet.clear();
    }
    mRunning.store(false);
    mConnected.store(false);
    mSubscribed.store(false);
}

bool MqttCloudService::AllSubscribeTopicsAckedLocked() const
{
    if (mSubscribeTopics.empty())
    {
        return false;
    }
    for (const std::string & topic : mSubscribeTopics)
    {
        if (mSubscribedSet.find(topic) == mSubscribedSet.end())
        {
            return false;
        }
    }
    return true;
}

void MqttCloudService::HandleConnected()
{
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mSubscribedSet.clear();
        mNextResubscribeAttempt = {};
    }
    mConnected.store(true);
    mSubscribed.store(false);
    DXH_LOG_INFO("MQTT connected to %s:%u", mOptions.host.c_str(), static_cast<unsigned>(mOptions.port));
}

void MqttCloudService::HandleDisconnected(std::string_view reason)
{
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mSubscribedSet.clear();
    }
    mConnected.store(false);
    mSubscribed.store(false);
    const std::string reasonText(reason);
    DXH_LOG_WARN("MQTT disconnected from %s:%u: %s", mOptions.host.c_str(), static_cast<unsigned>(mOptions.port),
                 reasonText.c_str());
}

void MqttCloudService::HandleSubscribeAck(std::string_view topic, std::uint8_t returnCode)
{
    const std::string topicText(topic);
    bool allAcked = false;
    bool failed   = false;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        if (returnCode == kMqttSubAckFailure)
        {
            ++mStats.subscribeFailures;
            mNextResubscribeAttempt = std::chrono::steady_clock::now() + mOptions.subscribeRetryInterval;
            failed                  = true;
        }
        else
        {
            mSubscribedSet.insert(topicText);
            allAcked = AllSubscribeTopicsAckedLocked();
            mSubscribed.store(allAcked);
        }
    }
    if (failed)
    {
        DXH_LOG_ERROR("MQTT subscribe failed for topic %s (SUBACK 0x80)", topicText.c_str());
    }
    else if (allAcked)
    {
        DXH_LOG_INFO("MQTT subscribed to all %zu topics", mSubscribeTopics.size());
    }
    else
    {
        DXH_LOG_DEBUG("MQTT subscribed to topic %s (QoS %u)", topicText.c_str(), static_cast<unsigned>(returnCode));
    }
}

void MqttCloudService::HandleMessage(const duwi::MqttIncomingMessage & message)
{
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        ++mStats.received;
    }

    MqttCloudTopic topic = MqttCloudTopic::kSystemService;
    if (!LookupMqttCloudTopic(mTopics, message.topic, topic))
    {
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            ++mStats.unknownTopics;
        }
        DXH_LOG_WARN("MQTT PUBLISH on unexpected topic %s ignored", message.topic.c_str());
        return;
    }
    if (message.payload.empty())
    {
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            ++mStats.emptyPayloads;
        }
        DXH_LOG_ERROR("MQTT %s message is empty and cannot be parsed", MqttCloudTopicName(topic));
        return;
    }

    std::string plaintext;
    std::string error;
    if (!DecryptMqttPayload(mOptions.secretKeyHex, message.payload, plaintext, &error))
    {
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            ++mStats.decryptFailures;
        }
        DXH_LOG_ERROR("MQTT %s decryption failed: %s", MqttCloudTopicName(topic), error.c_str());
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        ++mStats.decrypted;
    }

    if (mOptions.onMessage)
    {
        MqttCloudMessage output;
        output.topic     = topic;
        output.topicName = message.topic;
        output.plaintext = std::move(plaintext);
        try
        {
            mOptions.onMessage(output);
        }
        catch (...)
        {
            DXH_LOG_ERROR("MQTT onMessage callback threw");
        }
    }
}

void MqttCloudService::Tick()
{
    std::lock_guard<std::mutex> clientLock(mClientMutex);
    if (mClient == nullptr || !mRunning.load() || !mConnected.load() || mSubscribed.load())
    {
        return;
    }
    {
        std::lock_guard<std::mutex> stateLock(mStateMutex);
        const auto now = std::chrono::steady_clock::now();
        if (now < mNextResubscribeAttempt)
        {
            return;
        }
        mNextResubscribeAttempt = now + mOptions.subscribeRetryInterval;
        ++mStats.resubscribeAttempts;
    }
    DXH_LOG_WARN("MQTT health check: subscription incomplete, retrying %zu topics", mSubscribeTopics.size());
    for (const std::string & topic : mSubscribeTopics)
    {
        if (!mClient->Subscribe(topic))
        {
            const std::string subscribeError = mClient->LastError();
            SetLastError("MQTT resubscribe failed for " + topic + ": " + subscribeError);
            DXH_LOG_ERROR("MQTT resubscribe failed for %s: %s", topic.c_str(), subscribeError.c_str());
        }
    }
}

bool MqttCloudService::PublishCommand(duwi::DuwiMqttPublishChannel channel, const duwi::JsonValue & command)
{
    return PublishCommandJson(channel, command.Serialize());
}

bool MqttCloudService::PublishCommandJson(duwi::DuwiMqttPublishChannel channel, std::string_view plaintextJson)
{
    std::string ciphertext;
    std::string error;
    if (!EncryptMqttPayload(mOptions.secretKeyHex, plaintextJson, ciphertext, &error))
    {
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            ++mStats.publishFailures;
        }
        SetLastError("MQTT publish encryption failed: " + error);
        DXH_LOG_ERROR("MQTT publish encryption failed: %s", error.c_str());
        return false;
    }

    std::lock_guard<std::mutex> clientLock(mClientMutex);
    if (mClient == nullptr)
    {
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            ++mStats.publishFailures;
        }
        SetLastError("MQTT client is not running");
        return false;
    }
    if (!mClient->PublishDuwi(channel, ciphertext))
    {
        const std::string clientError = mClient->LastError();
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            ++mStats.publishFailures;
        }
        SetLastError("MQTT publish failed: " + clientError);
        DXH_LOG_WARN("MQTT publish failed: %s", clientError.c_str());
        return false;
    }
    return true;
}

void MqttCloudService::SetLastError(const std::string & text)
{
    std::lock_guard<std::mutex> lock(mStateMutex);
    mLastError = text;
}

std::string MqttCloudService::LastError() const
{
    std::lock_guard<std::mutex> lock(mStateMutex);
    return mLastError;
}

MqttCloudServiceStats MqttCloudService::Stats() const
{
    std::lock_guard<std::mutex> lock(mStateMutex);
    return mStats;
}

} // namespace dxh::host
