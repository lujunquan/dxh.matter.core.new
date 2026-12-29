/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/Crypto.h"

#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

#include <openssl/evp.h>

namespace dxh::duwi {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

bool Fail(std::string * error, std::string message)
{
    if (error != nullptr)
    {
        *error = std::move(message);
    }
    return false;
}

int HexNibble(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

struct EvpCtxDeleter
{
    void operator()(EVP_CIPHER_CTX * ctx) const noexcept { EVP_CIPHER_CTX_free(ctx); }
};

using EvpCtx = std::unique_ptr<EVP_CIPHER_CTX, EvpCtxDeleter>;

const EVP_CIPHER * CipherForKeySize(std::size_t keySize)
{
    switch (keySize)
    {
    case 16:
        return EVP_aes_128_cbc();
    case 24:
        return EVP_aes_192_cbc();
    case 32:
        return EVP_aes_256_cbc();
    default:
        return nullptr;
    }
}

} // namespace

std::string HexEncode(const std::uint8_t * data, std::size_t size, bool uppercase)
{
    std::string out(size * 2, '\0');
    const char * digits = uppercase ? "0123456789ABCDEF" : kHexDigits;
    for (std::size_t i = 0; i < size; ++i)
    {
        out[i * 2]     = digits[(data[i] >> 4) & 0x0F];
        out[i * 2 + 1] = digits[data[i] & 0x0F];
    }
    return out;
}

std::optional<Bytes> HexDecode(std::string_view hex)
{
    if (hex.size() % 2 != 0)
    {
        return std::nullopt;
    }
    Bytes out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2)
    {
        const int high = HexNibble(hex[i]);
        const int low  = HexNibble(hex[i + 1]);
        if (high < 0 || low < 0)
        {
            return std::nullopt;
        }
        out.push_back(static_cast<std::uint8_t>((high << 4) | low));
    }
    return out;
}

std::array<std::uint8_t, 16> Md5(const std::uint8_t * data, std::size_t size)
{
    std::array<std::uint8_t, 16> digest{};
    static const std::uint8_t kEmpty = 0;
    unsigned int digestLength        = 0;
    const std::uint8_t * input       = (size == 0) ? &kEmpty : data;
    if (EVP_Digest(input, size, digest.data(), &digestLength, EVP_md5(), nullptr) != 1 || digestLength != digest.size())
    {
        throw std::runtime_error("dxh::duwi::Md5: OpenSSL EVP_Digest failed");
    }
    return digest;
}

std::string Md5Hex(std::string_view data)
{
    return HexEncode(Md5(data));
}

std::string Md5HexUpper(std::string_view data)
{
    return HexEncode(Md5(data), true);
}

bool AesCbcPkcs7Encrypt(const Bytes & plaintext, const Bytes & key, const Bytes & iv, Bytes & out, std::string * error)
{
    out.clear();
    const EVP_CIPHER * cipher = CipherForKeySize(key.size());
    if (cipher == nullptr)
    {
        return Fail(error, "AES-CBC key must be 16, 24 or 32 bytes");
    }
    if (iv.size() != 16)
    {
        return Fail(error, "AES-CBC IV must be 16 bytes");
    }
    if (plaintext.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) - 16)
    {
        return Fail(error, "plaintext is too large for the AES-CBC EVP API");
    }

    // Go's pkcs7Padding always adds 1..16 bytes, including a full block when
    // the input length is a multiple of the CBC block size.
    const std::size_t padding = 16 - (plaintext.size() % 16);
    Bytes padded              = plaintext;
    padded.insert(padded.end(), padding, static_cast<std::uint8_t>(padding));

    EvpCtx ctx(EVP_CIPHER_CTX_new());
    if (!ctx)
    {
        return Fail(error, "EVP_CIPHER_CTX_new failed");
    }
    if (EVP_EncryptInit_ex(ctx.get(), cipher, nullptr, key.data(), iv.data()) != 1)
    {
        return Fail(error, "AES-CBC EVP_EncryptInit_ex failed");
    }
    if (EVP_CIPHER_CTX_set_padding(ctx.get(), 0) != 1)
    {
        return Fail(error, "AES-CBC disabling EVP padding failed");
    }

    Bytes buffer(padded.size() + 16);
    int written      = 0;
    int finalWritten = 0;
    if (EVP_EncryptUpdate(ctx.get(), buffer.data(), &written, padded.data(), static_cast<int>(padded.size())) != 1)
    {
        return Fail(error, "AES-CBC EVP_EncryptUpdate failed");
    }
    if (EVP_EncryptFinal_ex(ctx.get(), buffer.data() + written, &finalWritten) != 1)
    {
        return Fail(error, "AES-CBC EVP_EncryptFinal_ex failed");
    }
    buffer.resize(static_cast<std::size_t>(written) + static_cast<std::size_t>(finalWritten));
    out = std::move(buffer);
    return true;
}

bool AesCbcPkcs7Decrypt(const Bytes & ciphertext, const Bytes & key, const Bytes & iv, Bytes & out, std::string * error)
{
    out.clear();
    const EVP_CIPHER * cipher = CipherForKeySize(key.size());
    if (cipher == nullptr)
    {
        return Fail(error, "AES-CBC key must be 16, 24 or 32 bytes");
    }
    if (iv.size() != 16)
    {
        return Fail(error, "AES-CBC IV must be 16 bytes");
    }
    if (ciphertext.empty())
    {
        return Fail(error, "ciphertext is empty");
    }
    if (ciphertext.size() % 16 != 0)
    {
        return Fail(error, "ciphertext length is not a multiple of the AES block size");
    }
    if (ciphertext.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return Fail(error, "ciphertext is too large for the AES-CBC EVP API");
    }

    EvpCtx ctx(EVP_CIPHER_CTX_new());
    if (!ctx)
    {
        return Fail(error, "EVP_CIPHER_CTX_new failed");
    }
    if (EVP_DecryptInit_ex(ctx.get(), cipher, nullptr, key.data(), iv.data()) != 1)
    {
        return Fail(error, "AES-CBC EVP_DecryptInit_ex failed");
    }
    if (EVP_CIPHER_CTX_set_padding(ctx.get(), 0) != 1)
    {
        return Fail(error, "AES-CBC disabling EVP padding failed");
    }

    Bytes buffer(ciphertext.size());
    int written      = 0;
    int finalWritten = 0;
    if (EVP_DecryptUpdate(ctx.get(), buffer.data(), &written, ciphertext.data(), static_cast<int>(ciphertext.size())) != 1)
    {
        return Fail(error, "AES-CBC EVP_DecryptUpdate failed");
    }
    if (EVP_DecryptFinal_ex(ctx.get(), buffer.data() + written, &finalWritten) != 1)
    {
        return Fail(error, "AES-CBC EVP_DecryptFinal_ex failed");
    }
    buffer.resize(static_cast<std::size_t>(written) + static_cast<std::size_t>(finalWritten));

    // Validate PKCS#7 padding ourselves: Go's pkcs7UnPadding slices without
    // checking, which turns a corrupted ciphertext into silently truncated
    // plaintext instead of an error.
    if (buffer.empty())
    {
        return Fail(error, "decrypted data is empty (missing PKCS#7 padding)");
    }
    const std::size_t padding = buffer.back();
    if (padding == 0 || padding > 16 || padding > buffer.size())
    {
        return Fail(error, "invalid PKCS#7 padding");
    }
    for (std::size_t i = buffer.size() - padding; i < buffer.size(); ++i)
    {
        if (buffer[i] != padding)
        {
            return Fail(error, "invalid PKCS#7 padding");
        }
    }
    buffer.resize(buffer.size() - padding);
    out = std::move(buffer);
    return true;
}

bool DuwiAesEncrypt(const Bytes & plaintext, std::string_view keyHex, Bytes & out, std::string * error)
{
    auto key = HexDecode(keyHex);
    if (!key)
    {
        return Fail(error, "DUWI AES key is not a valid hex string");
    }
    const auto ivDigest = Md5(*key);
    const Bytes iv(ivDigest.begin(), ivDigest.end());
    return AesCbcPkcs7Encrypt(plaintext, *key, iv, out, error);
}

bool DuwiAesDecrypt(const Bytes & ciphertext, std::string_view keyHex, Bytes & out, std::string * error)
{
    auto key = HexDecode(keyHex);
    if (!key)
    {
        return Fail(error, "DUWI AES key is not a valid hex string");
    }
    const auto ivDigest = Md5(*key);
    const Bytes iv(ivDigest.begin(), ivDigest.end());
    return AesCbcPkcs7Decrypt(ciphertext, *key, iv, out, error);
}

} // namespace dxh::duwi
