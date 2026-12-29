/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent DUWI protocol crypto primitives: hex, MD5 and
 * AES-CBC/PKCS#7 as used by the Go baseline (dxh.homekit.core).
 *
 * The implementation uses OpenSSL libcrypto EVP. OpenSSL headers are kept
 * private to Crypto.cpp; no connectedhomeip header is involved.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dxh::duwi {

using Bytes = std::vector<std::uint8_t>;

/// Lower-case (default) or upper-case hex encoding of a byte buffer.
std::string HexEncode(const std::uint8_t * data, std::size_t size, bool uppercase = false);

inline std::string HexEncode(const Bytes & bytes, bool uppercase = false)
{
    return HexEncode(bytes.data(), bytes.size(), uppercase);
}

template <std::size_t N>
inline std::string HexEncode(const std::array<std::uint8_t, N> & bytes, bool uppercase = false)
{
    return HexEncode(bytes.data(), N, uppercase);
}

/// Strict hex decoding. Accepts either case. Returns nullopt if the input has
/// an odd length or contains a character outside [0-9a-fA-F]. Empty input
/// decodes to an empty buffer (same as Go's hex.DecodeString).
std::optional<Bytes> HexDecode(std::string_view hex);

/// Raw 16-byte MD5 digest.
std::array<std::uint8_t, 16> Md5(const std::uint8_t * data, std::size_t size);

inline std::array<std::uint8_t, 16> Md5(std::string_view data)
{
    return Md5(reinterpret_cast<const std::uint8_t *>(data.data()), data.size());
}

inline std::array<std::uint8_t, 16> Md5(const Bytes & data)
{
    return Md5(data.data(), data.size());
}

/// 32-character lower-case hex MD5 (Go md5.MD5To32).
std::string Md5Hex(std::string_view data);

/// 32-character upper-case hex MD5 (Go strings.ToUpper(md5.MD5To32(...))).
std::string Md5HexUpper(std::string_view data);

inline std::string Md5Hex(const Bytes & data)
{
    return HexEncode(Md5(data));
}

inline std::string Md5HexUpper(const Bytes & data)
{
    return HexEncode(Md5(data), true);
}

/// AES-CBC with PKCS#7 padding (block size 16). The key must be 16, 24 or
/// 32 bytes; the IV must be 16 bytes. Matches Go crypto.AesEncrypt and
/// crypto.AesDecrypt byte for byte, except that invalid PKCS#7 padding is
/// rejected with an error instead of being sliced blindly (Go's
/// pkcs7UnPadding does not validate the pad bytes).
bool AesCbcPkcs7Encrypt(const Bytes & plaintext, const Bytes & key, const Bytes & iv, Bytes & out, std::string * error = nullptr);
bool AesCbcPkcs7Decrypt(const Bytes & ciphertext, const Bytes & key, const Bytes & iv, Bytes & out, std::string * error = nullptr);

/// DUWI's shared AES convention (LAN UDP payloads and cloud/MQTT payloads):
/// key = HexDecode(keyHex), IV = MD5(key bytes). The same convention derives
/// the MQTT password from the clientId (see Mqtt.h).
bool DuwiAesEncrypt(const Bytes & plaintext, std::string_view keyHex, Bytes & out, std::string * error = nullptr);
bool DuwiAesDecrypt(const Bytes & ciphertext, std::string_view keyHex, Bytes & out, std::string * error = nullptr);

} // namespace dxh::duwi
