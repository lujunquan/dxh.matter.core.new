/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/Mqtt.h"

#include "duwi/Crypto.h"

namespace dxh::duwi {

std::string MqttClientId(std::string_view hostSequence, std::string_view unixMillis)
{
    std::string clientId = "duwi_host_";
    clientId.append(hostSequence);
    clientId.push_back('_');
    clientId.append(unixMillis);
    return clientId;
}

std::string MqttUsername(std::string_view hostSequence)
{
    std::string username = "duwi_host_0_";
    username.append(hostSequence);
    return username;
}

std::optional<std::string> MqttPassword(std::string_view clientId, std::string_view hostSecretKeyHex)
{
    const Bytes plaintext(clientId.begin(), clientId.end());
    Bytes ciphertext;
    if (!DuwiAesEncrypt(plaintext, hostSecretKeyHex, ciphertext, nullptr))
    {
        return std::nullopt;
    }
    return HexEncode(ciphertext, true);
}

MqttTopics BuildMqttTopics(std::string_view productModel, std::string_view hostSequence)
{
    std::string modelAndHost;
    modelAndHost.reserve(productModel.size() + hostSequence.size() + 1);
    modelAndHost.append(productModel);
    modelAndHost.push_back('/');
    modelAndHost.append(hostSequence);

    MqttTopics topics;
    topics.systemServicePublish      = "sys/" + modelAndHost + "/general/service/post";
    topics.terminalPropertyPublish   = "terminal/" + modelAndHost + "/thing/property/post";
    topics.terminalServicePublish    = "terminal/" + modelAndHost + "/thing/service/operate_reply";
    topics.terminalEventPublish      = "terminal/" + modelAndHost + "/thing/event/post";
    topics.devicePropertyPublish     = "device/" + modelAndHost + "/thing/property/post";
    topics.deviceServicePublish      = "device/" + modelAndHost + "/thing/service/operate_reply";
    topics.systemServiceSubscribe    = "sys/" + modelAndHost + "/general/service/send";
    topics.terminalPropertySubscribe = "terminal/" + modelAndHost + "/thing/property/set";
    topics.terminalServiceSubscribe  = "terminal/" + modelAndHost + "/thing/service/operate";
    topics.devicePropertySubscribe   = "device/" + modelAndHost + "/thing/property/set";
    topics.deviceServiceSubscribe    = "device/" + modelAndHost + "/thing/service/operate";
    return topics;
}

} // namespace dxh::duwi
