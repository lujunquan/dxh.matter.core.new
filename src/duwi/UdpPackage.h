/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * LAN UDP frame codec, ported from the Go baseline
 * src/internal/lan/internal/udp/udp_package.go.
 *
 * Wire layout (all fields big-endian / network order):
 *
 *   "FAAF"                         2-byte header
 *   special byte                   2-bit version | 2-bit msgType |
 *                                  2-bit reserved | 2-bit payloadLenByteCount
 *   MessageID                      2 bytes
 *   DeviceID                       6 bytes
 *   PayloadLen                     0..3 bytes, count from the special byte
 *   Payload                        PayloadLen bytes
 *   "FBBF"                         2-byte footer
 *
 * MessageID and DeviceID are represented as upper-case hex strings (4 and
 * 12 hex characters) to stay close to the Go struct and its callers.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "duwi/Crypto.h"

namespace dxh::duwi {

inline constexpr std::size_t kUdpHeaderSize             = 2;
inline constexpr std::size_t kUdpSpecialByteSize        = 1;
inline constexpr std::size_t kUdpMessageIdSize          = 2;
inline constexpr std::size_t kUdpDeviceIdSize           = 6;
inline constexpr std::size_t kUdpFooterSize             = 2;
inline constexpr std::size_t kUdpMinFrameSize           = 13;       // 2+1+2+6+2
inline constexpr std::size_t kUdpMaxPayloadLength       = 0xFFFFFF; // 3-byte length
inline constexpr std::size_t kUdpDatagramReadBufferSize = 1024;     // udp_service.go read buffer

/// Go's UDP_SEND_DEVICE_ID, used as DeviceID on host-sent frames.
inline constexpr char kUdpSendDeviceId[] = "FFFFFFFFFFFF";

/// MsgType values used by the baseline constructors.
inline constexpr std::uint8_t kUdpMsgTypeRequestAck = 0; // request, an ACK is expected
inline constexpr std::uint8_t kUdpMsgTypeRequest    = 1; // request, no ACK expected
inline constexpr std::uint8_t kUdpMsgTypeReply      = 2;

struct UdpPackage
{
    std::uint8_t version             = 0;
    std::uint8_t msgType             = 0;
    std::uint8_t reserved            = 0;
    std::uint8_t payloadLenByteCount = 0;

    /// 2 bytes as 4 hex characters (upper-case when produced by this module).
    /// An empty MessageID passed to SerializeUdpPackage means "generate one",
    /// mirroring Go's ToBytes behaviour.
    std::string messageId;

    /// 6 bytes as 12 hex characters.
    std::string deviceId;

    Bytes payload;
};

/// Number of length-field bytes a canonical frame uses for a payload of the
/// given size: 0 for an empty payload, 1..3 for 1..0xFFFFFF bytes. Returns 0
/// for sizes above 0xFFFFFF (such a payload cannot be encoded and
/// SerializeUdpPackage rejects it).
///
/// Note: Go's calcPayloadLenByteCount returns 1 for an empty payload, but
/// NewUDPPackage then writes no length field at all (a frame its own parser
/// rejects). This port returns 0 for an empty payload so make / serialize /
/// parse stay consistent. Non-empty payloads use the same width as Go.
std::uint8_t UdpPayloadLengthByteCount(std::size_t payloadLength);

/// Mirrors Go NewUDPPackage: version 0, msgType 0 when needAck else 1,
/// payloadLenByteCount computed from the payload, empty MessageID (it is
/// generated during SerializeUdpPackage), payload copied.
UdpPackage MakeUdpPackage(std::string_view deviceIdHex, const Bytes & payload, bool needAck);

/// Mirrors Go NewUDPHeartPackage: msgType 0, no length field, no payload.
UdpPackage MakeUdpHeartbeatPackage(std::string_view deviceIdHex);

/// Mirrors Go NewUDPReplyPackage: msgType 2, no length field, no payload.
UdpPackage MakeUdpReplyPackage(std::string_view deviceIdHex, std::string_view messageIdHex);

/// Random MessageID in the same shape as Go's udpPackageMessageId: four
/// upper-case hex characters where both bytes are in [0x10, 0xFF].
std::string GenerateUdpMessageId();

/// Serializes a canonical frame. Checks: payload <= 0xFFFFFF bytes,
/// payloadLenByteCount == UdpPayloadLengthByteCount(payload.size()),
/// deviceId is 12 hex characters, messageId (unless empty) is 4 hex
/// characters. An empty messageId is replaced by GenerateUdpMessageId() in
/// the output only (the input object is not modified).
/// Returns false and sets error on failure; out is cleared in that case.
bool SerializeUdpPackage(const UdpPackage & package, Bytes & out, std::string * error = nullptr);

/// Port of Go ResolveUDPPackage. On success fills out and returns true.
/// Error cases, in the same order as Go: fewer than 13 bytes, header not
/// "FAAF", length field bytes missing, payload+footer longer than the data,
/// footer not "FBBF". Like Go, bytes after the footer are ignored, and the
/// footer is only checked when two bytes remain at that position (so a frame
/// that ends exactly after its length field is accepted without a footer).
/// On failure out is reset and error (when given) receives a Go-like message.
bool ParseUdpPackage(const std::uint8_t * data, std::size_t size, UdpPackage & out, std::string * error = nullptr);

inline bool ParseUdpPackage(const Bytes & data, UdpPackage & out, std::string * error = nullptr)
{
    return ParseUdpPackage(data.data(), data.size(), out, error);
}

} // namespace dxh::duwi
