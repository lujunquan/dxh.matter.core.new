/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Detached manifest for the single-binary OTA updater.
 *
 * The manifest is a small line-oriented text document (format "dxh-ota-v1"):
 *
 *   dxh-ota-v1
 *   version=1.4.0
 *   size=12345678
 *   sha256=<64 hex digits>
 *   signature=<128 hex digits>          (optional)
 *
 * `size` and `sha256` describe the executable image bytes.  They prove
 * integrity (the bytes are exactly the ones the manifest describes) but they
 * say nothing about who produced them.  `signature` is an Ed25519 signature
 * over the exact bytes returned by OtaManifestSigningBytes() (the same
 * document without the signature line).  A signature can only be checked
 * against a pinned public key supplied by the caller; without a key the
 * module reports "hash-only" and never claims the image is authentic.
 *
 * This file is SDK independent; the implementation uses OpenSSL libcrypto
 * (the same crypto stack connectedhomeip links) for SHA-256 and Ed25519.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace dxh::platform {

inline constexpr std::size_t kOtaSha256Bytes           = 32;
inline constexpr std::size_t kOtaEd25519SignatureBytes = 64;
inline constexpr std::size_t kOtaEd25519PublicKeyBytes = 32;
inline constexpr std::size_t kOtaMaxVersionLength      = 64;

/// Error classification shared by the manifest and installer code.  The
/// numeric values are not persisted anywhere; only the enum name is part of
/// the API contract.
enum class OtaError : std::uint8_t
{
    kNone = 0,
    kInvalidArgument,
    kInvalidManifest,
    kImageTooLarge,
    kSourceReadFailed,
    kImageTruncated,
    kImageTrailingData,
    kDigestMismatch,
    /// The trust policy requires a signature but no pinned public key was
    /// configured.  Fail closed: nothing was verified.
    kMissingPublicKey,
    /// A pinned key exists and signatures are required, but the manifest
    /// carries no signature.
    kSignatureMissing,
    /// A signature was present and the Ed25519 check failed.
    kSignatureInvalid,
    kCryptoError,
    kIoError,
    /// The on-disk OTA root does not have the expected shape (current link,
    /// release directory, ...).
    kInvalidLayout,
    kReleaseNotFound,
    kReleaseIncomplete,
    kReleaseIsBad,
    kReleaseAlreadyActive,
    kNoRollbackTarget,
};

struct OtaStatus
{
    OtaError code = OtaError::kNone;
    std::string detail;

    bool Ok() const noexcept { return code == OtaError::kNone; }
};

inline OtaStatus OtaOk()
{
    return {};
}

inline OtaStatus OtaFailure(OtaError code, std::string detail)
{
    OtaStatus status;
    status.code   = code;
    status.detail = std::move(detail);
    return status;
}

/// A parsed OTA manifest.  Field names match the manifest keys.
struct OtaManifest
{
    std::string version;
    std::uint64_t imageSize = 0;
    std::array<std::uint8_t, kOtaSha256Bytes> sha256{};
    bool hasSignature = false;
    std::array<std::uint8_t, kOtaEd25519SignatureBytes> signature{};
};

/// The pinned-key trust decision.  The default is fail closed:
/// `requireSignature == true` and no key, so VerifyOtaManifestSignature()
/// rejects every manifest until a key is provisioned.  Setting
/// `requireSignature = false` is an explicit decision to accept SHA-256
/// integrity only (no authenticity); it is recorded in the verification
/// result as `acceptedHashOnly`.
struct OtaTrustPolicy
{
    std::array<std::uint8_t, kOtaEd25519PublicKeyBytes> ed25519PublicKey{};
    bool hasPublicKey     = false;
    bool requireSignature = true;
};

struct OtaManifestVerification
{
    OtaStatus status;
    /// True only when an Ed25519 signature was actually verified against the
    /// pinned public key.  Never set for hash-only acceptance.
    bool signatureVerified = false;
    /// True when the policy explicitly allowed accepting the manifest without
    /// checking any signature (integrity only, not authenticity).
    bool acceptedHashOnly = false;

    bool Ok() const noexcept { return status.Ok(); }
};

/// Parses a "dxh-ota-v1" manifest.  Unknown keys, duplicate keys, missing
/// required fields and malformed values are rejected with kInvalidManifest.
/// Hex fields accept either case; all serialization is lower-case.
bool ParseOtaManifest(std::string_view text, OtaManifest * manifest, OtaStatus * status = nullptr);

/// Validity check for a manifest that was built programmatically (for
/// example after ParseOtaManifest() or by a test).  Checks the version
/// charset/length, non-zero image size and the signature flag (the fixed-size
/// arrays cannot have a wrong length).
bool ValidateOtaManifest(const OtaManifest & manifest, OtaStatus * status = nullptr);

/// Serializes the manifest in the canonical field order.  The result ends
/// with a newline and is stable regardless of how the manifest was built.
std::string SerializeOtaManifest(const OtaManifest & manifest);

/// The exact byte string an Ed25519 signature covers: the canonical document
/// up to (and excluding) the `signature=` line.  Domain separated by the
/// `dxh-ota-v1` first line.
std::string OtaManifestSigningBytes(const OtaManifest & manifest);

/// Applies the trust policy to a manifest:
///   * pinned key + signature  -> Ed25519 verify; valid => signatureVerified
///   * pinned key + no signature -> kSignatureMissing when required, else
///     accepted hash-only (explicit opt-out)
///   * no key + required -> kMissingPublicKey (fail closed)
///   * no key + not required -> accepted hash-only
/// A present signature is never claimed as verified without a pinned key.
OtaManifestVerification VerifyOtaManifestSignature(const OtaManifest & manifest, const OtaTrustPolicy & policy);

/// Raw Ed25519 verification helper (used by the policy code and by
/// known-answer tests).  Returns false for an invalid signature or a crypto
/// backend failure; it cannot distinguish the two.
bool OtaVerifyEd25519Signature(const std::array<std::uint8_t, kOtaEd25519PublicKeyBytes> & publicKey,
                               const std::array<std::uint8_t, kOtaEd25519SignatureBytes> & signature, std::string_view message);

/// One-shot SHA-256 over a contiguous buffer.
std::array<std::uint8_t, kOtaSha256Bytes> OtaSha256(const std::uint8_t * data, std::size_t size);

/// Reusable streaming SHA-256 for image hashing (same EVP implementation).
class OtaSha256Hasher
{
public:
    OtaSha256Hasher();
    ~OtaSha256Hasher();

    OtaSha256Hasher(const OtaSha256Hasher &)             = delete;
    OtaSha256Hasher & operator=(const OtaSha256Hasher &) = delete;

    /// Adds bytes.  Returns false only if the crypto backend fails.
    bool Update(const std::uint8_t * data, std::size_t size);
    /// Writes the digest.  The hasher must not be used afterwards except for
    /// destruction.
    bool Final(std::array<std::uint8_t, kOtaSha256Bytes> * digest);

private:
    struct Impl;
    Impl * mImpl = nullptr;
};

/// Lower-case hex encoding (manifest fields, release ids, diagnostics).
std::string OtaHexEncode(const std::uint8_t * data, std::size_t size);

} // namespace dxh::platform
