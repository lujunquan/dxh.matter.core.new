/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "platform/OtaManifest.h"

#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

#include <openssl/evp.h>

namespace dxh::platform {
namespace {

constexpr char kManifestMagic[] = "dxh-ota-v1";
/// A valid manifest is tiny; refuse absurd input before doing any work.
constexpr std::size_t kMaxManifestTextBytes = 64 * 1024;

bool IsAllowedVersionChar(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '+' ||
        c == '-';
}

bool IsValidVersion(std::string_view version)
{
    if (version.empty() || version.size() > kOtaMaxVersionLength)
    {
        return false;
    }
    if (version == "." || version == "..")
    {
        return false;
    }
    for (const char c : version)
    {
        if (!IsAllowedVersionChar(static_cast<unsigned char>(c)))
        {
            return false;
        }
    }
    return true;
}

int HexValue(char c)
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

bool DecodeHexExact(std::string_view text, std::uint8_t * out, std::size_t outSize)
{
    if (text.size() != outSize * 2)
    {
        return false;
    }
    for (std::size_t i = 0; i < outSize; ++i)
    {
        const int high = HexValue(text[i * 2]);
        const int low  = HexValue(text[i * 2 + 1]);
        if (high < 0 || low < 0)
        {
            return false;
        }
        out[i] = static_cast<std::uint8_t>((high << 4) | low);
    }
    return true;
}

bool ParseImageSize(std::string_view text, std::uint64_t * out)
{
    if (text.empty())
    {
        return false;
    }
    std::uint64_t value = 0;
    for (const char c : text)
    {
        if (c < '0' || c > '9')
        {
            return false;
        }
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
        {
            return false;
        }
        value = value * 10 + digit;
    }
    if (value == 0)
    {
        return false;
    }
    *out = value;
    return true;
}

bool Fail(OtaStatus * status, OtaError code, std::string detail)
{
    if (status != nullptr)
    {
        *status = OtaFailure(code, std::move(detail));
    }
    return false;
}

/// Owning wrapper for the OpenSSL objects used below.
template <typename T, void (*FreeFn)(T *)>
using EvpPtr = std::unique_ptr<T, decltype(FreeFn)>;

} // namespace

std::string OtaHexEncode(const std::uint8_t * data, std::size_t size)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(size * 2, '\0');
    for (std::size_t i = 0; i < size; ++i)
    {
        out[i * 2]     = kHex[(data[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[data[i] & 0x0F];
    }
    return out;
}

bool ValidateOtaManifest(const OtaManifest & manifest, OtaStatus * status)
{
    if (!IsValidVersion(manifest.version))
    {
        return Fail(status, OtaError::kInvalidManifest,
                    "manifest version must be 1.." + std::to_string(kOtaMaxVersionLength) +
                        " characters from [A-Za-z0-9._+-] and not '.' or '..'");
    }
    if (manifest.imageSize == 0)
    {
        return Fail(status, OtaError::kInvalidManifest, "manifest size must be greater than zero");
    }
    if (status != nullptr)
    {
        *status = OtaOk();
    }
    return true;
}

bool ParseOtaManifest(std::string_view text, OtaManifest * manifest, OtaStatus * status)
{
    if (manifest == nullptr)
    {
        return Fail(status, OtaError::kInvalidArgument, "ParseOtaManifest: manifest output pointer is null");
    }
    if (text.empty() || text.size() > kMaxManifestTextBytes)
    {
        return Fail(status, OtaError::kInvalidManifest, text.empty() ? "manifest is empty" : "manifest is unreasonably large");
    }

    OtaManifest parsed;
    bool sawMagic      = false;
    bool haveVersion   = false;
    bool haveSize      = false;
    bool haveSha256    = false;
    bool haveSignature = false;

    std::size_t pos = 0;
    while (pos < text.size())
    {
        const std::size_t newline   = text.find('\n', pos);
        const std::size_t lineEnd   = (newline == std::string_view::npos) ? text.size() : newline;
        const std::string_view line = text.substr(pos, lineEnd - pos);
        pos                         = (newline == std::string_view::npos) ? text.size() : newline + 1;

        if (!sawMagic)
        {
            if (line != kManifestMagic)
            {
                return Fail(status, OtaError::kInvalidManifest, "manifest does not start with the dxh-ota-v1 line");
            }
            sawMagic = true;
            continue;
        }
        if (line.empty())
        {
            return Fail(status, OtaError::kInvalidManifest, "manifest contains an empty line");
        }
        const std::size_t equal = line.find('=');
        if (equal == std::string_view::npos || equal == 0)
        {
            return Fail(status, OtaError::kInvalidManifest, "manifest line is not a key=value pair");
        }
        const std::string_view key   = line.substr(0, equal);
        const std::string_view value = line.substr(equal + 1);

        if (key == "version")
        {
            if (haveVersion)
            {
                return Fail(status, OtaError::kInvalidManifest, "duplicate manifest field 'version'");
            }
            if (value.empty() || value.size() > kOtaMaxVersionLength)
            {
                return Fail(status, OtaError::kInvalidManifest, "manifest 'version' has an invalid length");
            }
            parsed.version.assign(value.data(), value.size());
            haveVersion = true;
        }
        else if (key == "size")
        {
            if (haveSize)
            {
                return Fail(status, OtaError::kInvalidManifest, "duplicate manifest field 'size'");
            }
            if (!ParseImageSize(value, &parsed.imageSize))
            {
                return Fail(status, OtaError::kInvalidManifest, "manifest 'size' must be a positive decimal integer");
            }
            haveSize = true;
        }
        else if (key == "sha256")
        {
            if (haveSha256)
            {
                return Fail(status, OtaError::kInvalidManifest, "duplicate manifest field 'sha256'");
            }
            if (!DecodeHexExact(value, parsed.sha256.data(), parsed.sha256.size()))
            {
                return Fail(status, OtaError::kInvalidManifest, "manifest 'sha256' must be 64 hex digits");
            }
            haveSha256 = true;
        }
        else if (key == "signature")
        {
            if (haveSignature)
            {
                return Fail(status, OtaError::kInvalidManifest, "duplicate manifest field 'signature'");
            }
            if (!DecodeHexExact(value, parsed.signature.data(), parsed.signature.size()))
            {
                return Fail(status, OtaError::kInvalidManifest, "manifest 'signature' must be 128 hex digits");
            }
            parsed.hasSignature = true;
            haveSignature       = true;
        }
        else
        {
            return Fail(status, OtaError::kInvalidManifest, "unknown manifest field '" + std::string(key) + "'");
        }
    }

    if (!sawMagic)
    {
        return Fail(status, OtaError::kInvalidManifest, "manifest is empty");
    }
    if (!haveVersion || !haveSize || !haveSha256)
    {
        return Fail(status, OtaError::kInvalidManifest, "manifest is missing a required field (version, size or sha256)");
    }
    if (!ValidateOtaManifest(parsed, status))
    {
        return false;
    }
    *manifest = std::move(parsed);
    if (status != nullptr)
    {
        *status = OtaOk();
    }
    return true;
}

std::string OtaManifestSigningBytes(const OtaManifest & manifest)
{
    std::string out;
    out.reserve(128 + manifest.version.size());
    out += kManifestMagic;
    out += "\nversion=";
    out += manifest.version;
    out += "\nsize=";
    out += std::to_string(manifest.imageSize);
    out += "\nsha256=";
    out += OtaHexEncode(manifest.sha256.data(), manifest.sha256.size());
    out += '\n';
    return out;
}

std::string SerializeOtaManifest(const OtaManifest & manifest)
{
    std::string out = OtaManifestSigningBytes(manifest);
    if (manifest.hasSignature)
    {
        out += "signature=";
        out += OtaHexEncode(manifest.signature.data(), manifest.signature.size());
        out += '\n';
    }
    return out;
}

bool OtaVerifyEd25519Signature(const std::array<std::uint8_t, kOtaEd25519PublicKeyBytes> & publicKey,
                               const std::array<std::uint8_t, kOtaEd25519SignatureBytes> & signature, std::string_view message)
{
    if (publicKey.size() != kOtaEd25519PublicKeyBytes || signature.size() != kOtaEd25519SignatureBytes)
    {
        return false;
    }
    EvpPtr<EVP_PKEY, EVP_PKEY_free> key(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, publicKey.data(), publicKey.size()),
                                        EVP_PKEY_free);
    if (!key)
    {
        return false;
    }
    EvpPtr<EVP_MD_CTX, EVP_MD_CTX_free> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx)
    {
        return false;
    }
    if (EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) != 1)
    {
        return false;
    }
    static const std::uint8_t kEmpty = 0;
    const std::uint8_t * data        = message.empty() ? &kEmpty : reinterpret_cast<const std::uint8_t *>(message.data());
    return EVP_DigestVerify(ctx.get(), signature.data(), signature.size(), data, message.size()) == 1;
}

OtaManifestVerification VerifyOtaManifestSignature(const OtaManifest & manifest, const OtaTrustPolicy & policy)
{
    OtaManifestVerification result;
    if (!ValidateOtaManifest(manifest, &result.status))
    {
        return result;
    }

    if (policy.hasPublicKey)
    {
        if (manifest.hasSignature)
        {
            if (OtaVerifyEd25519Signature(policy.ed25519PublicKey, manifest.signature, OtaManifestSigningBytes(manifest)))
            {
                result.signatureVerified = true;
                return result;
            }
            result.status =
                OtaFailure(OtaError::kSignatureInvalid, "manifest Ed25519 signature did not verify against the pinned public key");
            return result;
        }
        if (policy.requireSignature)
        {
            result.status =
                OtaFailure(OtaError::kSignatureMissing, "trust policy requires a signed manifest but no signature is present");
            return result;
        }
        result.acceptedHashOnly = true;
        return result;
    }

    if (policy.requireSignature)
    {
        result.status = OtaFailure(OtaError::kMissingPublicKey,
                                   "trust policy requires a signature but no pinned Ed25519 public key is configured");
        return result;
    }
    // Explicit opt-out: SHA-256 integrity only.  Never reported as signed.
    result.acceptedHashOnly = true;
    return result;
}

struct OtaSha256Hasher::Impl
{
    EVP_MD_CTX * ctx = nullptr;
    bool failed      = false;
};

OtaSha256Hasher::OtaSha256Hasher()
{
    mImpl      = new Impl();
    mImpl->ctx = EVP_MD_CTX_new();
    if (mImpl->ctx == nullptr)
    {
        mImpl->failed = true;
        return;
    }
    if (EVP_DigestInit_ex(mImpl->ctx, EVP_sha256(), nullptr) != 1)
    {
        mImpl->failed = true;
    }
}

OtaSha256Hasher::~OtaSha256Hasher()
{
    if (mImpl != nullptr)
    {
        if (mImpl->ctx != nullptr)
        {
            EVP_MD_CTX_free(mImpl->ctx);
        }
        delete mImpl;
    }
}

bool OtaSha256Hasher::Update(const std::uint8_t * data, std::size_t size)
{
    if (mImpl == nullptr || mImpl->failed || mImpl->ctx == nullptr)
    {
        return false;
    }
    if (size == 0)
    {
        return true;
    }
    if (data == nullptr)
    {
        mImpl->failed = true;
        return false;
    }
    if (EVP_DigestUpdate(mImpl->ctx, data, size) != 1)
    {
        mImpl->failed = true;
        return false;
    }
    return true;
}

bool OtaSha256Hasher::Final(std::array<std::uint8_t, kOtaSha256Bytes> * digest)
{
    if (digest == nullptr || mImpl == nullptr || mImpl->failed || mImpl->ctx == nullptr)
    {
        return false;
    }
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(mImpl->ctx, digest->data(), &length) != 1 || length != digest->size())
    {
        mImpl->failed = true;
        return false;
    }
    return true;
}

std::array<std::uint8_t, kOtaSha256Bytes> OtaSha256(const std::uint8_t * data, std::size_t size)
{
    std::array<std::uint8_t, kOtaSha256Bytes> digest{};
    OtaSha256Hasher hasher;
    if (!hasher.Update(data, size) || !hasher.Final(&digest))
    {
        throw std::runtime_error("dxh::platform::OtaSha256: OpenSSL EVP SHA-256 failed");
    }
    return digest;
}

} // namespace dxh::platform
