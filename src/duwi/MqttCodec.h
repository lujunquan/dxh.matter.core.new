/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Pure MQTT 3.1.1 wire codec used by MqttClient: remaining-length varints,
 * incremental framing, CONNECT/SUBSCRIBE/PUBLISH encoders and CONNACK /
 * SUBACK / PUBLISH parsers.  No sockets, threads or OpenSSL are involved.
 *
 * The codec is deliberately strict: reserved packet types, invalid
 * fixed-header flags, non-minimal / over-long remaining lengths, oversized
 * packets, invalid topic names/filters and malformed bodies are rejected.
 *
 * Manual build/test command (macOS Homebrew OpenSSL; Linux drops the -I/-L):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -pthread \
 *       tests/test_mqtt_client.cpp src/duwi/MqttClient.cpp \
 *       src/duwi/MqttCodec.cpp src/duwi/Mqtt.cpp src/duwi/Crypto.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *       -lcrypto -o out/tests/dxh-mqtt-client-tests
 *   out/tests/dxh-mqtt-client-tests
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dxh::duwi {

/// Largest value an MQTT "remaining length" variable-length integer holds.
inline constexpr std::uint32_t kMqttMaxRemainingLength = 268435455U; // 2^28 - 1

/// Default cap for a complete inbound packet (fixed header + body), matching
/// the default MqttClientOptions::maxPacketBytes.
inline constexpr std::size_t kMqttDefaultMaxPacketBytes = 1024U * 1024U;

/// Largest MQTT UTF-8 encoded string (the length prefix is 16 bits).
inline constexpr std::size_t kMqttMaxStringBytes = 65535U;

enum class MqttPacketType : std::uint8_t
{
    Connect     = 1,
    ConnAck     = 2,
    Publish     = 3,
    PubAck      = 4,
    PubRec      = 5,
    PubRel      = 6,
    PubComp     = 7,
    Subscribe   = 8,
    SubAck      = 9,
    Unsubscribe = 10,
    UnsubAck    = 11,
    PingReq     = 12,
    PingResp    = 13,
    Disconnect  = 14,
};

/// One framed MQTT control packet.  |body| is a view into the decoder buffer
/// and is valid until the decoder is used again (Feed/Next/Clear).
struct MqttPacketView
{
    MqttPacketType type = MqttPacketType::ConnAck;
    std::uint8_t flags  = 0;
    std::string_view body;
};

/// Incremental MQTT 3.1.1 frame decoder: append received bytes with Feed()
/// and pull complete packets with Next().  A framing violation permanently
/// fails the decoder (failed()/error()) until Clear() is called.
///
/// The declared remaining length is checked against maxPacketBytes as soon
/// as the variable-length integer is complete, before the body is buffered,
/// so a hostile header cannot make the decoder wait for gigabytes of data.
class MqttPacketDecoder
{
public:
    explicit MqttPacketDecoder(std::size_t maxPacketBytes = kMqttDefaultMaxPacketBytes);

    MqttPacketDecoder(const MqttPacketDecoder &)            = delete;
    MqttPacketDecoder & operator=(const MqttPacketDecoder &) = delete;

    /// Appends received bytes.  Returns false when the decoder is already in
    /// the failed state (nothing is appended then).
    bool Feed(std::string_view bytes);

    /// Pops the next complete packet.  Returns false when more bytes are
    /// needed or the decoder has failed; check failed() / error() in the
    /// latter case.  On success |packet| refers to the decoder's buffer.
    bool Next(MqttPacketView & packet);

    bool failed() const noexcept { return mFailed; }
    const std::string & error() const noexcept { return mError; }
    std::size_t BufferedBytes() const noexcept { return mBuffer.size() - mPos; }

    /// Drops all buffered bytes and clears the failed state (reuse after a
    /// reconnect).
    void Clear();

private:
    bool Fail(std::string text);

    std::size_t mMaxPacketBytes;
    std::string mBuffer;
    std::size_t mPos = 0;
    bool mFailed     = false;
    std::string mError;
};

/// Appends |value| as a 1..4 byte MQTT remaining-length varint.  Returns
/// false (leaving |out| unchanged) when value > kMqttMaxRemainingLength.
bool AppendMqttRemainingLength(std::string & out, std::uint32_t value);

enum class MqttVarintStatus : std::uint8_t
{
    Ok,
    Incomplete,
    Malformed,
};

/// Decodes one remaining-length varint from the start of |bytes|.  Malformed
/// covers an over-long encoding (continuation in the 4th byte) and a
/// non-minimal encoding (a trailing zero group, forbidden by MQTT-1.5.5-1).
MqttVarintStatus MqttDecodeRemainingLength(std::string_view bytes, std::uint32_t & value, std::size_t & consumed);

/// MQTT 3.1.1 UTF-8 string rules used here: well-formed UTF-8 (no overlong
/// sequences), no U+0000 and no UTF-16 surrogate code points.  Control
/// characters are only a SHOULD NOT in the spec and are accepted.
bool MqttIsValidUtf8(std::string_view text);

/// Non-empty, at most 65535 bytes, valid MQTT UTF-8, no '+' or '#'.
bool MqttIsValidTopicName(std::string_view topic);

/// Non-empty, at most 65535 bytes, valid MQTT UTF-8 and legal '+' / '#'
/// wildcard placement ('#' only as the last character of a level, '+' only
/// as a whole level).
bool MqttIsValidTopicFilter(std::string_view filter);

struct MqttConnectParams
{
    std::string clientId;
    std::optional<std::string> username;
    std::optional<std::string> password;
    bool cleanSession           = true;
    std::uint16_t keepAliveSeconds = 20; // Go baseline: SetKeepAlive(20s)
};

/// Encodes a CONNECT with protocol name "MQTT", level 4 and no will fields.
/// Flags: username 0x80, password 0x40, cleanSession 0x02.  A password
/// without a username is rejected (MQTT-3.1.2-22).  On success |out| holds
/// exactly one complete packet; on failure |out| is left untouched.
bool EncodeMqttConnect(const MqttConnectParams & params, std::string & out, std::string * error = nullptr);

/// SUBSCRIBE (fixed-header flags 0x02) with one requested QoS (0) per filter.
/// packetId must be 1..65535 and at least one filter is required.
bool EncodeMqttSubscribe(std::uint16_t packetId, const std::vector<std::string_view> & topicFilters, std::string & out,
                         std::string * error = nullptr);

/// QoS 0 PUBLISH (DUP=0, RETAIN=0): topic name + payload.  Topics must not
/// contain wildcards; the payload is arbitrary binary up to the 28-bit
/// remaining-length limit.
bool EncodeMqttPublish(std::string_view topic, std::string_view payload, std::string & out,
                       std::string * error = nullptr);

/// PUBACK for an inbound QoS 1 PUBLISH (packetId must be non-zero).
bool EncodeMqttPubAck(std::uint16_t packetId, std::string & out, std::string * error = nullptr);

/// UNSUBSCRIBE (fixed-header flags 0x02), included for completeness.
bool EncodeMqttUnsubscribe(std::uint16_t packetId, const std::vector<std::string_view> & topicFilters,
                           std::string & out, std::string * error = nullptr);

bool EncodeMqttPingReq(std::string & out);
bool EncodeMqttDisconnect(std::string & out);

struct MqttConnAck
{
    bool sessionPresent  = false;
    std::uint8_t returnCode = 0; // 0 = accepted; 1..5 = refused
};

/// CONNACK body: exactly two bytes; reserved acknowledge-flag bits must be
/// zero, return code must be 0..5 and a non-zero return code must have
/// Session Present = 0 (MQTT-3.2.2-4).
bool ParseMqttConnAck(const MqttPacketView & packet, MqttConnAck & out, std::string * error = nullptr);

struct MqttSubAck
{
    std::uint16_t packetId = 0;
    std::vector<std::uint8_t> returnCodes; // 0x00, 0x01, 0x02 or 0x80
};

bool ParseMqttSubAck(const MqttPacketView & packet, MqttSubAck & out, std::string * error = nullptr);

struct MqttPublish
{
    std::string topic;
    std::string payload;
    std::uint8_t qos     = 0; // 0 or 1 (QoS 2 is rejected as unsupported)
    bool duplicate       = false;
    bool retain          = false;
    std::uint16_t packetId = 0; // non-zero only for QoS 1
};

/// Decodes an inbound PUBLISH.  QoS 0 and QoS 1 are supported (QoS 1 returns
/// its packet id so the caller can send PUBACK); QoS 2 is rejected.
bool ParseMqttPublish(const MqttPacketView & packet, MqttPublish & out, std::string * error = nullptr);

/// True when |packet| is a PINGRESP with an empty body; otherwise sets error.
bool IsMqttPingResp(const MqttPacketView & packet, std::string * error = nullptr);

} // namespace dxh::duwi
