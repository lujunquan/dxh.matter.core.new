/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/MqttCodec.h"

#include <utility>

namespace dxh::duwi {

namespace {

void SetError(std::string * error, std::string text)
{
    if (error != nullptr)
    {
        *error = std::move(text);
    }
}

bool ReadU16(std::string_view data, std::size_t & pos, std::uint16_t & out)
{
    if (data.size() - pos < 2)
    {
        return false;
    }
    out = static_cast<std::uint16_t>((static_cast<unsigned>(static_cast<std::uint8_t>(data[pos])) << 8) |
                                     static_cast<unsigned>(static_cast<std::uint8_t>(data[pos + 1])));
    pos += 2;
    return true;
}

bool ReadMqttString(std::string_view data, std::size_t & pos, std::string_view & out)
{
    std::uint16_t length = 0;
    if (!ReadU16(data, pos, length) || data.size() - pos < length)
    {
        return false;
    }
    out = data.substr(pos, length);
    pos += length;
    return true;
}

void AppendU16(std::string & out, std::uint16_t value)
{
    out.push_back(static_cast<char>((value >> 8) & 0xFFU));
    out.push_back(static_cast<char>(value & 0xFFU));
}

void AppendMqttString(std::string & out, std::string_view value)
{
    AppendU16(out, static_cast<std::uint16_t>(value.size()));
    out.append(value.data(), value.size());
}

/// Fixed-header flag rules from MQTT 3.1.1 section 2.2.2.  PUBLISH is the
/// only type whose flags carry meaning; DUP=1 with QoS 0 and QoS 3 are
/// protocol errors rather than valid variations.
bool FixedHeaderFlagsValid(std::uint8_t rawType, std::uint8_t flags, std::string & why)
{
    switch (static_cast<MqttPacketType>(rawType))
    {
    case MqttPacketType::Publish: {
        const std::uint8_t qos = static_cast<std::uint8_t>((flags >> 1) & 0x03U);
        if (qos == 3U)
        {
            why = "PUBLISH uses the reserved QoS 3";
            return false;
        }
        if (qos == 0U && (flags & 0x08U) != 0U)
        {
            why = "PUBLISH QoS 0 has DUP set";
            return false;
        }
        return true;
    }
    case MqttPacketType::PubRel:
    case MqttPacketType::Subscribe:
    case MqttPacketType::Unsubscribe:
        if (flags != 0x02U)
        {
            why = "invalid fixed-header flags for packet type " + std::to_string(rawType);
            return false;
        }
        return true;
    default:
        if (flags != 0U)
        {
            why = "invalid fixed-header flags for packet type " + std::to_string(rawType);
            return false;
        }
        return true;
    }
}

} // namespace

bool AppendMqttRemainingLength(std::string & out, std::uint32_t value)
{
    if (value > kMqttMaxRemainingLength)
    {
        return false;
    }
    // The encoded value is collected locally so an invalid call does not
    // leave a partial varint in the caller's buffer.
    char encoded[4];
    std::size_t count = 0;
    do
    {
        std::uint8_t digit = static_cast<std::uint8_t>(value % 128U);
        value /= 128U;
        if (value > 0U)
        {
            digit = static_cast<std::uint8_t>(digit | 0x80U);
        }
        encoded[count++] = static_cast<char>(digit);
    } while (value > 0U);
    out.append(encoded, count);
    return true;
}

MqttVarintStatus MqttDecodeRemainingLength(std::string_view bytes, std::uint32_t & value, std::size_t & consumed)
{
    value    = 0;
    consumed = 0;

    std::uint32_t multiplier = 1;
    for (std::size_t i = 0; i < 4; ++i)
    {
        if (i >= bytes.size())
        {
            value = 0;
            return MqttVarintStatus::Incomplete;
        }
        const auto byte = static_cast<std::uint8_t>(bytes[i]);
        value += static_cast<std::uint32_t>(byte & 0x7FU) * multiplier;
        if ((byte & 0x80U) == 0U)
        {
            if (i > 0 && (byte & 0x7FU) == 0U)
            {
                // MQTT-1.5.5-1 requires the shortest encoding: a trailing
                // zero group means the value fit in fewer bytes.
                value = 0;
                return MqttVarintStatus::Malformed;
            }
            consumed = i + 1;
            return MqttVarintStatus::Ok;
        }
        if (i == 3)
        {
            value = 0;
            return MqttVarintStatus::Malformed;
        }
        multiplier *= 128U;
    }
    value = 0;
    return MqttVarintStatus::Malformed;
}

bool MqttIsValidUtf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size())
    {
        const auto lead = static_cast<std::uint8_t>(text[i]);
        if (lead == 0U)
        {
            return false;
        }
        if (lead < 0x80U)
        {
            ++i;
            continue;
        }

        std::size_t extra = 0;
        std::uint32_t codePoint = 0;
        if ((lead & 0xE0U) == 0xC0U)
        {
            extra     = 1;
            codePoint = static_cast<std::uint32_t>(lead & 0x1FU);
            if (codePoint < 2U)
            {
                return false; // overlong (C0/C1 never valid as lead bytes)
            }
        }
        else if ((lead & 0xF0U) == 0xE0U)
        {
            extra     = 2;
            codePoint = static_cast<std::uint32_t>(lead & 0x0FU);
        }
        else if ((lead & 0xF8U) == 0xF0U)
        {
            extra     = 3;
            codePoint = static_cast<std::uint32_t>(lead & 0x07U);
        }
        else
        {
            return false;
        }

        if (text.size() - i <= extra)
        {
            return false;
        }
        for (std::size_t k = 1; k <= extra; ++k)
        {
            const auto next = static_cast<std::uint8_t>(text[i + k]);
            if ((next & 0xC0U) != 0x80U)
            {
                return false;
            }
            codePoint = (codePoint << 6) | static_cast<std::uint32_t>(next & 0x3FU);
        }

        if (extra == 2 && codePoint < 0x800U)
        {
            return false;
        }
        if (extra == 3 && codePoint < 0x10000U)
        {
            return false;
        }
        if (codePoint > 0x10FFFFU || (codePoint >= 0xD800U && codePoint <= 0xDFFFU))
        {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

bool MqttIsValidTopicName(std::string_view topic)
{
    if (topic.empty() || topic.size() > kMqttMaxStringBytes)
    {
        return false;
    }
    if (topic.find('+') != std::string_view::npos || topic.find('#') != std::string_view::npos)
    {
        return false;
    }
    return MqttIsValidUtf8(topic);
}

bool MqttIsValidTopicFilter(std::string_view filter)
{
    if (filter.empty() || filter.size() > kMqttMaxStringBytes)
    {
        return false;
    }
    if (!MqttIsValidUtf8(filter))
    {
        return false;
    }
    for (std::size_t i = 0; i < filter.size(); ++i)
    {
        const char c = filter[i];
        if (c == '#')
        {
            // A '#' must occupy the last level: last character and at the
            // start of a level (alone or right after '/').
            if (i + 1 != filter.size())
            {
                return false;
            }
            if (i > 0 && filter[i - 1] != '/')
            {
                return false;
            }
        }
        else if (c == '+')
        {
            // A '+' must occupy an entire level.
            if (i > 0 && filter[i - 1] != '/')
            {
                return false;
            }
            if (i + 1 < filter.size() && filter[i + 1] != '/')
            {
                return false;
            }
        }
    }
    return true;
}

MqttPacketDecoder::MqttPacketDecoder(std::size_t maxPacketBytes) : mMaxPacketBytes(maxPacketBytes) {}

bool MqttPacketDecoder::Fail(std::string text)
{
    mFailed = true;
    mError  = std::move(text);
    return false;
}

void MqttPacketDecoder::Clear()
{
    mBuffer.clear();
    mPos    = 0;
    mFailed = false;
    mError.clear();
}

bool MqttPacketDecoder::Feed(std::string_view bytes)
{
    if (mFailed)
    {
        return false;
    }
    if (mPos > 0)
    {
        // Compact already-consumed bytes so a long-lived decoder does not
        // grow without bound.  Views returned by the previous Next() call
        // become invalid here, as documented.
        mBuffer.erase(0, mPos);
        mPos = 0;
    }
    mBuffer.append(bytes.data(), bytes.size());
    return true;
}

bool MqttPacketDecoder::Next(MqttPacketView & packet)
{
    if (mFailed)
    {
        return false;
    }
    const std::size_t available = mBuffer.size() - mPos;
    if (available == 0)
    {
        return false;
    }

    const auto first   = static_cast<std::uint8_t>(mBuffer[mPos]);
    const auto rawType = static_cast<std::uint8_t>(first >> 4);
    const auto flags   = static_cast<std::uint8_t>(first & 0x0FU);
    if (rawType == 0U || rawType > 14U)
    {
        return Fail("invalid MQTT packet type " + std::to_string(rawType));
    }
    std::string why;
    if (!FixedHeaderFlagsValid(rawType, flags, why))
    {
        return Fail(why);
    }

    std::uint32_t remaining = 0;
    std::size_t lengthBytes = 0;
    const std::string_view tail(mBuffer.data() + mPos + 1, available - 1);
    const MqttVarintStatus status = MqttDecodeRemainingLength(tail, remaining, lengthBytes);
    if (status == MqttVarintStatus::Incomplete)
    {
        return false;
    }
    if (status == MqttVarintStatus::Malformed)
    {
        return Fail("malformed MQTT remaining length");
    }

    const std::size_t total = 1 + lengthBytes + static_cast<std::size_t>(remaining);
    if (total > mMaxPacketBytes)
    {
        return Fail("MQTT packet of " + std::to_string(total) + " bytes exceeds maxPacketBytes (" +
                    std::to_string(mMaxPacketBytes) + ")");
    }
    if (available < total)
    {
        return false;
    }

    packet.type  = static_cast<MqttPacketType>(rawType);
    packet.flags = flags;
    packet.body  = std::string_view(mBuffer.data() + mPos + 1 + lengthBytes, remaining);
    mPos += total;
    return true;
}

bool EncodeMqttConnect(const MqttConnectParams & params, std::string & out, std::string * error)
{
    SetError(error, {});
    if (params.clientId.size() > kMqttMaxStringBytes)
    {
        SetError(error, "clientId exceeds 65535 bytes");
        return false;
    }
    if (!MqttIsValidUtf8(params.clientId))
    {
        SetError(error, "clientId is not valid MQTT UTF-8");
        return false;
    }
    if (params.clientId.empty() && !params.cleanSession)
    {
        SetError(error, "an empty clientId requires CleanSession=1");
        return false;
    }
    if (params.username.has_value())
    {
        if (params.username->size() > kMqttMaxStringBytes || !MqttIsValidUtf8(*params.username))
        {
            SetError(error, "username is empty, too long or not valid MQTT UTF-8");
            return false;
        }
    }
    if (params.password.has_value())
    {
        if (!params.username.has_value())
        {
            SetError(error, "a password requires a username (MQTT-3.1.2-22)");
            return false;
        }
        if (params.password->size() > kMqttMaxStringBytes)
        {
            SetError(error, "password exceeds 65535 bytes");
            return false;
        }
    }

    std::string body;
    body.reserve(10 + params.clientId.size() + (params.username ? params.username->size() + 2 : 0) +
                 (params.password ? params.password->size() + 2 : 0));
    AppendMqttString(body, "MQTT");
    body.push_back('\x04'); // protocol level 4 = MQTT 3.1.1
    std::uint8_t flags = 0;
    if (params.cleanSession)
    {
        flags = static_cast<std::uint8_t>(flags | 0x02U);
    }
    if (params.username.has_value())
    {
        flags = static_cast<std::uint8_t>(flags | 0x80U);
    }
    if (params.password.has_value())
    {
        flags = static_cast<std::uint8_t>(flags | 0x40U);
    }
    body.push_back(static_cast<char>(flags));
    AppendU16(body, params.keepAliveSeconds);
    AppendMqttString(body, params.clientId);
    if (params.username.has_value())
    {
        AppendMqttString(body, *params.username);
    }
    if (params.password.has_value())
    {
        AppendMqttString(body, *params.password);
    }

    std::string packet;
    packet.reserve(body.size() + 5);
    packet.push_back('\x10');
    (void) AppendMqttRemainingLength(packet, static_cast<std::uint32_t>(body.size()));
    packet += body;
    out = std::move(packet);
    return true;
}

bool EncodeMqttSubscribe(std::uint16_t packetId, const std::vector<std::string_view> & topicFilters, std::string & out,
                         std::string * error)
{
    SetError(error, {});
    if (packetId == 0)
    {
        SetError(error, "SUBSCRIBE packet identifier must be non-zero");
        return false;
    }
    if (topicFilters.empty())
    {
        SetError(error, "SUBSCRIBE requires at least one topic filter");
        return false;
    }

    std::string body;
    AppendU16(body, packetId);
    for (const std::string_view filter : topicFilters)
    {
        if (!MqttIsValidTopicFilter(filter))
        {
            SetError(error, "invalid SUBSCRIBE topic filter");
            return false;
        }
        AppendMqttString(body, filter);
        body.push_back('\x00'); // requested QoS 0
    }
    if (body.size() > kMqttMaxRemainingLength)
    {
        SetError(error, "SUBSCRIBE body exceeds the MQTT remaining-length limit");
        return false;
    }

    std::string packet;
    packet.reserve(body.size() + 5);
    packet.push_back(static_cast<char>(0x82)); // SUBSCRIBE, fixed flags 0x02
    (void) AppendMqttRemainingLength(packet, static_cast<std::uint32_t>(body.size()));
    packet += body;
    out = std::move(packet);
    return true;
}

bool EncodeMqttUnsubscribe(std::uint16_t packetId, const std::vector<std::string_view> & topicFilters, std::string & out,
                           std::string * error)
{
    SetError(error, {});
    if (packetId == 0)
    {
        SetError(error, "UNSUBSCRIBE packet identifier must be non-zero");
        return false;
    }
    if (topicFilters.empty())
    {
        SetError(error, "UNSUBSCRIBE requires at least one topic filter");
        return false;
    }

    std::string body;
    AppendU16(body, packetId);
    for (const std::string_view filter : topicFilters)
    {
        if (!MqttIsValidTopicFilter(filter))
        {
            SetError(error, "invalid UNSUBSCRIBE topic filter");
            return false;
        }
        AppendMqttString(body, filter);
    }
    if (body.size() > kMqttMaxRemainingLength)
    {
        SetError(error, "UNSUBSCRIBE body exceeds the MQTT remaining-length limit");
        return false;
    }

    std::string packet;
    packet.reserve(body.size() + 5);
    packet.push_back(static_cast<char>(0xA2)); // UNSUBSCRIBE, fixed flags 0x02
    (void) AppendMqttRemainingLength(packet, static_cast<std::uint32_t>(body.size()));
    packet += body;
    out = std::move(packet);
    return true;
}

bool EncodeMqttPublish(std::string_view topic, std::string_view payload, std::string & out, std::string * error)
{
    SetError(error, {});
    if (!MqttIsValidTopicName(topic))
    {
        SetError(error, "invalid PUBLISH topic name");
        return false;
    }
    const std::uint64_t remaining = 2U + static_cast<std::uint64_t>(topic.size()) + payload.size();
    if (remaining > kMqttMaxRemainingLength)
    {
        SetError(error, "PUBLISH payload exceeds the MQTT remaining-length limit");
        return false;
    }

    std::string packet;
    packet.reserve(static_cast<std::size_t>(remaining) + 5);
    packet.push_back('\x30'); // PUBLISH, QoS 0, DUP=0, RETAIN=0
    (void) AppendMqttRemainingLength(packet, static_cast<std::uint32_t>(remaining));
    AppendMqttString(packet, topic);
    packet.append(payload.data(), payload.size());
    out = std::move(packet);
    return true;
}

bool EncodeMqttPubAck(std::uint16_t packetId, std::string & out, std::string * error)
{
    SetError(error, {});
    if (packetId == 0)
    {
        SetError(error, "PUBACK packet identifier must be non-zero");
        return false;
    }
    std::string packet;
    packet.reserve(4);
    packet.push_back('\x40');
    packet.push_back('\x02');
    AppendU16(packet, packetId);
    out = std::move(packet);
    return true;
}

bool EncodeMqttPingReq(std::string & out)
{
    out.assign("\xC0\x00", 2);
    return true;
}

bool EncodeMqttDisconnect(std::string & out)
{
    out.assign("\xE0\x00", 2);
    return true;
}

bool ParseMqttConnAck(const MqttPacketView & packet, MqttConnAck & out, std::string * error)
{
    SetError(error, {});
    out = MqttConnAck{};
    if (packet.type != MqttPacketType::ConnAck)
    {
        SetError(error, "packet is not CONNACK");
        return false;
    }
    if (packet.flags != 0)
    {
        SetError(error, "CONNACK has non-zero fixed-header flags");
        return false;
    }
    if (packet.body.size() != 2)
    {
        SetError(error, "CONNACK remaining length must be 2");
        return false;
    }
    const auto ackFlags = static_cast<std::uint8_t>(packet.body[0]);
    const auto code     = static_cast<std::uint8_t>(packet.body[1]);
    if ((ackFlags & 0xFEU) != 0U)
    {
        SetError(error, "CONNACK has reserved acknowledge-flag bits set");
        return false;
    }
    if (code > 5U)
    {
        SetError(error, "CONNACK has a reserved return code");
        return false;
    }
    if (code != 0U && (ackFlags & 0x01U) != 0U)
    {
        SetError(error, "CONNACK with a non-zero return code has Session Present set");
        return false;
    }
    out.sessionPresent = (ackFlags & 0x01U) != 0U;
    out.returnCode     = code;
    return true;
}

bool ParseMqttSubAck(const MqttPacketView & packet, MqttSubAck & out, std::string * error)
{
    SetError(error, {});
    out = MqttSubAck{};
    if (packet.type != MqttPacketType::SubAck)
    {
        SetError(error, "packet is not SUBACK");
        return false;
    }
    if (packet.flags != 0)
    {
        SetError(error, "SUBACK has non-zero fixed-header flags");
        return false;
    }
    std::size_t pos = 0;
    std::uint16_t packetId = 0;
    if (!ReadU16(packet.body, pos, packetId))
    {
        SetError(error, "SUBACK is shorter than its packet identifier");
        return false;
    }
    if (packetId == 0)
    {
        SetError(error, "SUBACK packet identifier must be non-zero");
        return false;
    }
    if (packet.body.size() - pos == 0)
    {
        SetError(error, "SUBACK has no return codes");
        return false;
    }

    MqttSubAck result;
    result.packetId = packetId;
    for (; pos < packet.body.size(); ++pos)
    {
        const auto code = static_cast<std::uint8_t>(packet.body[pos]);
        if (code != 0x00U && code != 0x01U && code != 0x02U && code != 0x80U)
        {
            SetError(error, "SUBACK has a reserved return code");
            return false;
        }
        result.returnCodes.push_back(code);
    }
    out = std::move(result);
    return true;
}

bool ParseMqttPublish(const MqttPacketView & packet, MqttPublish & out, std::string * error)
{
    SetError(error, {});
    out = MqttPublish{};
    if (packet.type != MqttPacketType::Publish)
    {
        SetError(error, "packet is not PUBLISH");
        return false;
    }
    const auto qos = static_cast<std::uint8_t>((packet.flags >> 1) & 0x03U);
    const bool duplicate = (packet.flags & 0x08U) != 0U;
    const bool retain    = (packet.flags & 0x01U) != 0U;
    if (qos == 3U)
    {
        SetError(error, "PUBLISH uses the reserved QoS 3");
        return false;
    }
    if (qos == 0U && duplicate)
    {
        SetError(error, "PUBLISH QoS 0 has DUP set");
        return false;
    }

    std::size_t pos = 0;
    std::string_view topicView;
    if (!ReadMqttString(packet.body, pos, topicView))
    {
        SetError(error, "PUBLISH topic does not fit in the packet body");
        return false;
    }
    if (!MqttIsValidTopicName(topicView))
    {
        SetError(error, "PUBLISH topic name is empty, too long, contains a wildcard or is not valid MQTT UTF-8");
        return false;
    }

    MqttPublish result;
    result.qos       = qos;
    result.duplicate = duplicate;
    result.retain    = retain;
    if (qos == 1U)
    {
        std::uint16_t packetId = 0;
        if (!ReadU16(packet.body, pos, packetId) || packetId == 0)
        {
            SetError(error, "QoS 1 PUBLISH is missing a non-zero packet identifier");
            return false;
        }
        result.packetId = packetId;
    }
    else if (qos == 2U)
    {
        SetError(error, "QoS 2 PUBLISH is not supported");
        return false;
    }

    result.topic   = std::string(topicView);
    result.payload = std::string(packet.body.substr(pos));
    out            = std::move(result);
    return true;
}

bool IsMqttPingResp(const MqttPacketView & packet, std::string * error)
{
    SetError(error, {});
    if (packet.type != MqttPacketType::PingResp)
    {
        SetError(error, "packet is not PINGRESP");
        return false;
    }
    if (!packet.body.empty())
    {
        SetError(error, "PINGRESP has a non-empty body");
        return false;
    }
    return true;
}

} // namespace dxh::duwi