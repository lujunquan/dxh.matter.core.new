/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * MQTT connection credentials and topic names derived from the Go baseline
 * (src/internal/cloud/module.go, internal/publish_handler.go,
 * internal/subscribe_handler.go).
 */

#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace dxh::duwi {

/// "duwi_host_" + hostSequence + "_" + unixMillis (decimal Unix milliseconds).
std::string MqttClientId(std::string_view hostSequence, std::string_view unixMillis);

/// "duwi_host_0_" + hostSequence.
std::string MqttUsername(std::string_view hostSequence);

/// Password derivation from cloud/module.go generatePassword: AES-CBC/PKCS#7
/// encrypt the UTF-8 clientId with key = HexDecode(hostSecretKeyHex) and
/// IV = MD5(key), then return the ciphertext as UPPER-CASE hex.
/// Returns nullopt when hostSecretKeyHex is not valid hex / not a valid AES
/// key length.
std::optional<std::string> MqttPassword(std::string_view clientId, std::string_view hostSecretKeyHex);

/// Topic names for one host. Field names mirror the six publish topics and
/// five subscribe topics from the Go baseline.
struct MqttTopics
{
    std::string systemServicePublish;      // sys/{model}/{seq}/general/service/post
    std::string terminalPropertyPublish;   // terminal/.../thing/property/post
    std::string terminalServicePublish;    // terminal/.../thing/service/operate_reply
    std::string terminalEventPublish;      // terminal/.../thing/event/post
    std::string devicePropertyPublish;     // device/.../thing/property/post
    std::string deviceServicePublish;      // device/.../thing/service/operate_reply
    std::string systemServiceSubscribe;    // sys/{model}/{seq}/general/service/send
    std::string terminalPropertySubscribe; // terminal/.../thing/property/set
    std::string terminalServiceSubscribe;  // terminal/.../thing/service/operate
    std::string devicePropertySubscribe;   // device/.../thing/property/set
    std::string deviceServiceSubscribe;    // device/.../thing/service/operate
};

MqttTopics BuildMqttTopics(std::string_view productModel, std::string_view hostSequence);

} // namespace dxh::duwi
