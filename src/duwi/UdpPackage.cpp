/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/UdpPackage.h"

#include <cstdio>
#include <random>
#include <utility>

namespace dxh::duwi {
namespace {

bool Fail(std::string * error, std::string message)
{
    if (error != nullptr)
    {
        *error = std::move(message);
    }
    return false;
}

std::uint8_t ComposeSpecialByte(std::uint8_t version, std::uint8_t msgType, std::uint8_t reserved, std::uint8_t payloadLenByteCount)
{
    return static_cast<std::uint8_t>(((version & 0x03) << 6) | ((msgType & 0x03) << 4) | ((reserved & 0x03) << 2) |
                                     (payloadLenByteCount & 0x03));
}

/// Normalizes valid hex to the upper-case form Go uses in parsed packets;
/// invalid input is returned unchanged so Serialize can report it.
std::string NormalizeHex(std::string_view value)
{
    const auto bytes = HexDecode(value);
    if (!bytes)
    {
        return std::string(value);
    }
    return HexEncode(*bytes, true);
}

} // namespace

std::uint8_t UdpPayloadLengthByteCount(std::size_t payloadLength)
{
    if (payloadLength == 0)
    {
        return 0;
    }
    if (payloadLength <= 0xFFu)
    {
        return 1;
    }
    if (payloadLength <= 0xFFFFu)
    {
        return 2;
    }
    if (payloadLength <= 0xFFFFFFu)
    {
        return 3;
    }
    return 0;
}

UdpPackage MakeUdpPackage(std::string_view deviceIdHex, const Bytes & payload, bool needAck)
{
    UdpPackage package;
    package.version             = 0;
    package.msgType             = needAck ? kUdpMsgTypeRequestAck : kUdpMsgTypeRequest;
    package.reserved            = 0;
    package.payloadLenByteCount = UdpPayloadLengthByteCount(payload.size());
    package.messageId.clear();
    package.deviceId = NormalizeHex(deviceIdHex);
    package.payload  = payload;
    return package;
}

UdpPackage MakeUdpHeartbeatPackage(std::string_view deviceIdHex)
{
    UdpPackage package = MakeUdpPackage(deviceIdHex, Bytes{}, false);
    package.msgType    = kUdpMsgTypeRequestAck;
    return package;
}

UdpPackage MakeUdpReplyPackage(std::string_view deviceIdHex, std::string_view messageIdHex)
{
    UdpPackage package = MakeUdpPackage(deviceIdHex, Bytes{}, false);
    package.msgType    = kUdpMsgTypeReply;
    package.messageId  = NormalizeHex(messageIdHex);
    return package;
}

std::string GenerateUdpMessageId()
{
    static thread_local std::mt19937 generator(std::random_device{}());
    std::uniform_int_distribution<int> distribution(16, 255);
    const int first  = distribution(generator);
    const int second = distribution(generator);
    char buffer[5]   = { 0, 0, 0, 0, 0 };
    std::snprintf(buffer, sizeof(buffer), "%02X%02X", first, second);
    return std::string(buffer, 4);
}

bool SerializeUdpPackage(const UdpPackage & package, Bytes & out, std::string * error)
{
    out.clear();

    if (package.payload.size() > kUdpMaxPayloadLength)
    {
        return Fail(error, "UDP payload exceeds the 3-byte length field (16777215 bytes)");
    }
    const std::uint8_t expectedCount = UdpPayloadLengthByteCount(package.payload.size());
    if (package.payloadLenByteCount != expectedCount)
    {
        return Fail(error, "payloadLenByteCount does not match the payload length");
    }

    std::string messageId = package.messageId;
    if (messageId.empty())
    {
        messageId = GenerateUdpMessageId();
    }
    const auto messageIdBytes = HexDecode(messageId);
    if (!messageIdBytes || messageIdBytes->size() != kUdpMessageIdSize)
    {
        return Fail(error, "UDP messageId must be 2 bytes of hex (4 hex characters)");
    }
    const auto deviceIdBytes = HexDecode(package.deviceId);
    if (!deviceIdBytes || deviceIdBytes->size() != kUdpDeviceIdSize)
    {
        return Fail(error, "UDP deviceId must be 6 bytes of hex (12 hex characters)");
    }

    out.reserve(kUdpHeaderSize + kUdpSpecialByteSize + kUdpMessageIdSize + kUdpDeviceIdSize + expectedCount +
                package.payload.size() + kUdpFooterSize);
    out.push_back(0xFA);
    out.push_back(0xAF);
    out.push_back(ComposeSpecialByte(package.version, package.msgType, package.reserved, package.payloadLenByteCount));
    out.insert(out.end(), messageIdBytes->begin(), messageIdBytes->end());
    out.insert(out.end(), deviceIdBytes->begin(), deviceIdBytes->end());

    const std::size_t length = package.payload.size();
    for (int i = static_cast<int>(expectedCount) - 1; i >= 0; --i)
    {
        out.push_back(static_cast<std::uint8_t>((length >> static_cast<unsigned>(i * 8)) & 0xFFu));
    }
    out.insert(out.end(), package.payload.begin(), package.payload.end());
    out.push_back(0xFB);
    out.push_back(0xBF);
    return true;
}

bool ParseUdpPackage(const std::uint8_t * data, std::size_t size, UdpPackage & out, std::string * error)
{
    out = UdpPackage{};
    if (data == nullptr && size != 0)
    {
        return Fail(error, "UDP data is null");
    }
    if (size < kUdpMinFrameSize)
    {
        return Fail(error, "insufficient data length");
    }
    if (data[0] != 0xFA || data[1] != 0xAF)
    {
        return Fail(error, "invalid Header: " + HexEncode(data, 2, true) + ", expectation: FAAF");
    }

    UdpPackage parsed;
    std::size_t index          = 2;
    const std::uint8_t special = data[index++];
    parsed.version             = static_cast<std::uint8_t>((special >> 6) & 0x03);
    parsed.msgType             = static_cast<std::uint8_t>((special >> 4) & 0x03);
    parsed.reserved            = static_cast<std::uint8_t>((special >> 2) & 0x03);
    parsed.payloadLenByteCount = static_cast<std::uint8_t>(special & 0x03);

    parsed.messageId = HexEncode(data + index, kUdpMessageIdSize, true);
    index += kUdpMessageIdSize;
    parsed.deviceId = HexEncode(data + index, kUdpDeviceIdSize, true);
    index += kUdpDeviceIdSize;

    const std::size_t payloadLengthBytes = parsed.payloadLenByteCount;
    if (size < index + payloadLengthBytes)
    {
        return Fail(error, "the data length is insufficient to parse the Payload length field");
    }
    std::size_t payloadLength = 0;
    for (std::size_t i = 0; i < payloadLengthBytes; ++i)
    {
        payloadLength = (payloadLength << 8) | data[index++];
    }

    if (payloadLength > 0)
    {
        if (size < index + payloadLength + kUdpFooterSize)
        {
            return Fail(error, "the data length does not match the Payload length");
        }
        parsed.payload.assign(data + index, data + index + payloadLength);
        index += payloadLength;
    }

    // Same laxity as Go's ResolveUDPPackage: only check the footer when two
    // bytes remain at the computed position, and ignore any trailing bytes.
    if (size >= index + kUdpFooterSize)
    {
        if (data[index] != 0xFB || data[index + 1] != 0xBF)
        {
            return Fail(error, "invalid Footer: " + HexEncode(data + index, 2, true) + ", expectation: FBBF");
        }
    }

    out = std::move(parsed);
    return true;
}

} // namespace dxh::duwi
