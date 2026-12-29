/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-independent single-binary OTA module
 * (src/platform/OtaManifest.* and OtaInstaller.*):
 *
 *   - manifest parsing/serialization, SHA-256 known answers,
 *   - Ed25519 known answer + pinned-key trust policy (hash-only is explicit),
 *   - staging, digest/size validation, corrupt/truncated/oversized images,
 *   - atomic activation, running-binary inode preservation, trial confirm,
 *   - explicit rollback, boot-count auto rollback, damaged-current recovery,
 *   - interrupted installs: a forked child is killed with _exit() at every
 *     durable OtaFaultPoint (no destructors, no cleanup), then a fresh
 *     installer must recover to the last known good release.
 *
 * Build (OpenSSL discovery mirrors run_host_tests.sh):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *       tests/test_ota.cpp src/platform/OtaManifest.cpp src/platform/OtaInstaller.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib -lcrypto \
 *       -o out/tests/dxh-ota-tests && out/tests/dxh-ota-tests
 *
 * This does not touch connectedhomeip, does not test the launcher/systemd
 * unit, actual power-loss hardware, flash integrity or ARM behaviour.
 */

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include <openssl/evp.h>

#include "platform/OtaBootGate.h"
#include "platform/OtaInstaller.h"
#include "platform/OtaManifest.h"

namespace {

namespace fs = std::filesystem;
using namespace dxh::platform;

int gChecks   = 0;
int gFailures = 0;

void Check(bool condition, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!condition)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)

constexpr int kCrashExitCode = 86;

class TempRoot
{
public:
    TempRoot()
    {
        std::string pattern = (fs::temp_directory_path() / "dxh-ota-test-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        char * created = ::mkdtemp(buffer.data());
        if (created == nullptr)
        {
            std::perror("mkdtemp");
            std::abort();
        }
        mPath = created;
    }

    ~TempRoot()
    {
        std::error_code ec;
        fs::remove_all(mPath, ec);
    }

    TempRoot(const TempRoot &)             = delete;
    TempRoot & operator=(const TempRoot &) = delete;

    const std::string & Path() const { return mPath; }
    std::string Child(const std::string & relative) const { return (fs::path(mPath) / relative).string(); }

private:
    std::string mPath;
};

std::string ReadAll(const std::string & path)
{
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void WriteAllTo(const std::string & path, const std::string & content)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::vector<std::string> EntryNames(const std::string & directory)
{
    std::vector<std::string> names;
    std::error_code ec;
    fs::directory_iterator it(directory, ec);
    const fs::directory_iterator end;
    while (!ec && it != end)
    {
        names.push_back(it->path().filename().string());
        it.increment(ec);
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::string MakeImage(unsigned char seed, std::size_t size)
{
    std::string out(size, '\0');
    for (std::size_t i = 0; i < size; ++i)
    {
        out[i] = static_cast<char>((static_cast<unsigned int>(seed) * 31u + static_cast<unsigned int>(i) * 17u + (i >> 8)) & 0xFFu);
    }
    return out;
}

OtaManifest ManifestFor(const std::string & version, const std::string & bytes)
{
    OtaManifest manifest;
    manifest.version   = version;
    manifest.imageSize = bytes.size();
    manifest.sha256    = OtaSha256(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size());
    return manifest;
}

OtaInstallerOptions HashOnlyOptions()
{
    OtaInstallerOptions options;
    options.trust.requireSignature = false;
    return options;
}

/// In-memory image source that returns at most `capacity` bytes per call.
class MemoryReader
{
public:
    explicit MemoryReader(std::string data) : mData(std::move(data)) {}

    bool operator()(std::uint8_t * buffer, std::size_t capacity, std::size_t * bytesRead)
    {
        const std::size_t remaining = mData.size() - mOffset;
        const std::size_t take      = std::min(capacity, remaining);
        if (take > 0)
        {
            std::memcpy(buffer, mData.data() + mOffset, take);
        }
        mOffset += take;
        *bytesRead = take;
        return true;
    }

private:
    std::string mData;
    std::size_t mOffset = 0;
};

OtaImageReader ReaderFor(const std::string & data)
{
    return OtaImageReader(MemoryReader(data));
}

bool StageBytes(OtaInstaller & installer, const OtaManifest & manifest, const std::string & bytes, OtaStagedRelease * stagedOut,
                OtaStatus * statusOut = nullptr)
{
    return installer.Stage(manifest, ReaderFor(bytes), stagedOut, statusOut);
}

/// Stage + activate + first trial boot + ConfirmHealthy; asserts the whole
/// happy path and returns the release id (empty on failure).
std::string InstallConfirmed(OtaInstaller & installer, const std::string & version, const std::string & bytes)
{
    const OtaManifest manifest = ManifestFor(version, bytes);
    OtaStagedRelease staged;
    OtaStatus status;
    CHECK(StageBytes(installer, manifest, bytes, &staged, &status));
    CHECK(status.Ok());
    const std::string id = staged.releaseId;
    CHECK(!id.empty());
    if (id.empty())
    {
        return id;
    }
    CHECK(installer.Activate(id, &status));
    CHECK(status.Ok());
    const OtaBootResult boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootTrial);
    CHECK(boot.releaseId == id);
    CHECK(boot.status.Ok());
    CHECK(installer.ConfirmHealthy(&status));
    CHECK(status.Ok());
    const OtaBootResult after = installer.RecoverAtBoot();
    CHECK(after.action == OtaBootAction::kBootConfirmed);
    CHECK(after.releaseId == id);
    return id;
}

/// Forks a child, installs a fresh installer with a fault hook that _exit()s
/// when `faultPoint` is reached, and runs `action`.  A real power cut would
/// also skip destructors and buffered cleanup; _exit() reproduces that.
template <typename Action>
int ForkWithFault(const std::string & root, const OtaInstallerOptions & options, int faultPoint, Action action)
{
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0)
    {
        std::perror("fork");
        std::abort();
    }
    if (pid == 0)
    {
        OtaInstaller installer(root, options);
        if (faultPoint >= 0)
        {
            installer.SetFaultHookForTest([faultPoint](OtaFaultPoint point) {
                if (static_cast<int>(point) == faultPoint)
                {
                    ::_exit(kCrashExitCode);
                }
            });
        }
        action(installer);
        ::_exit(0);
    }
    int status = 0;
    pid_t waited;
    do
    {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0 || !WIFEXITED(status))
    {
        return -1;
    }
    return WEXITSTATUS(status);
}

int Nibble(char c)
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

std::vector<std::uint8_t> FromHex(std::string_view hex)
{
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
    {
        const int high = Nibble(hex[i]);
        const int low  = Nibble(hex[i + 1]);
        if (high < 0 || low < 0)
        {
            return {};
        }
        out.push_back(static_cast<std::uint8_t>((high << 4) | low));
    }
    return out;
}

template <std::size_t N>
std::array<std::uint8_t, N> ArrayFromHex(std::string_view hex)
{
    std::array<std::uint8_t, N> out{};
    const std::vector<std::uint8_t> bytes = FromHex(hex);
    if (bytes.size() == N)
    {
        std::copy(bytes.begin(), bytes.end(), out.begin());
    }
    return out;
}

struct Ed25519TestKey
{
    std::array<std::uint8_t, 32> seed{};
    std::array<std::uint8_t, 32> publicKey{};
};

bool DeriveTestKey(const std::array<std::uint8_t, 32> & seed, std::array<std::uint8_t, 32> * publicKey)
{
    EVP_PKEY * key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
    if (key == nullptr)
    {
        return false;
    }
    std::size_t length = publicKey->size();
    const int rc       = EVP_PKEY_get_raw_public_key(key, publicKey->data(), &length);
    EVP_PKEY_free(key);
    return rc == 1 && length == publicKey->size();
}

bool SignTestMessage(const std::array<std::uint8_t, 32> & seed, std::string_view message, std::array<std::uint8_t, 64> * signature)
{
    EVP_PKEY * key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
    if (key == nullptr)
    {
        return false;
    }
    EVP_MD_CTX * ctx = EVP_MD_CTX_new();
    bool ok          = false;
    if (ctx != nullptr && EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1)
    {
        std::size_t length = signature->size();
        ok                 = EVP_DigestSign(ctx, signature->data(), &length, reinterpret_cast<const std::uint8_t *>(message.data()),
                                            message.size()) == 1 &&
            length == signature->size();
    }
    if (ctx != nullptr)
    {
        EVP_MD_CTX_free(ctx);
    }
    EVP_PKEY_free(key);
    return ok;
}

Ed25519TestKey MakeTestKey(unsigned char base)
{
    Ed25519TestKey key;
    for (std::size_t i = 0; i < key.seed.size(); ++i)
    {
        key.seed[i] = static_cast<std::uint8_t>((base + i * 7u) & 0xFFu);
    }
    if (!DeriveTestKey(key.seed, &key.publicKey))
    {
        std::fprintf(stderr, "FATAL: cannot derive Ed25519 test key\n");
        std::abort();
    }
    return key;
}

OtaManifest SignedManifest(const Ed25519TestKey & key, const OtaManifest & manifest, std::uint8_t tweak = 0)
{
    OtaManifest signedManifest  = manifest;
    signedManifest.hasSignature = true;
    if (!SignTestMessage(key.seed, OtaManifestSigningBytes(manifest), &signedManifest.signature))
    {
        std::fprintf(stderr, "FATAL: cannot sign test manifest\n");
        std::abort();
    }
    if (tweak != 0)
    {
        signedManifest.signature[0] = static_cast<std::uint8_t>(signedManifest.signature[0] ^ tweak);
    }
    return signedManifest;
}

OtaTrustPolicy SignedPolicy(const Ed25519TestKey & key)
{
    OtaTrustPolicy policy;
    policy.hasPublicKey     = true;
    policy.ed25519PublicKey = key.publicKey;
    policy.requireSignature = true;
    return policy;
}

OtaInstallerOptions SignedOptions(const Ed25519TestKey & key)
{
    OtaInstallerOptions options;
    options.trust = SignedPolicy(key);
    return options;
}

// ---------------------------------------------------------------------------
// Manifest / crypto tests
// ---------------------------------------------------------------------------

void TestSha256KnownAnswers()
{
    const auto empty = OtaSha256(nullptr, 0);
    CHECK(OtaHexEncode(empty.data(), empty.size()) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string abc = "abc";
    const auto abcDigest  = OtaSha256(reinterpret_cast<const std::uint8_t *>(abc.data()), abc.size());
    CHECK(OtaHexEncode(abcDigest.data(), abcDigest.size()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const std::string twoBlocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const auto twoDigest        = OtaSha256(reinterpret_cast<const std::uint8_t *>(twoBlocks.data()), twoBlocks.size());
    CHECK(OtaHexEncode(twoDigest.data(), twoDigest.size()) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // Streaming in 1-byte chunks must equal the one-shot digest.
    OtaSha256Hasher hasher;
    for (const char c : twoBlocks)
    {
        CHECK(hasher.Update(reinterpret_cast<const std::uint8_t *>(&c), 1));
    }
    std::array<std::uint8_t, 32> streamed{};
    CHECK(hasher.Final(&streamed));
    CHECK(streamed == twoDigest);

    const std::array<std::uint8_t, 3> bytes{ 0x00, 0xAB, 0xFF };
    CHECK(OtaHexEncode(bytes.data(), bytes.size()) == "00abff");
}

void TestEd25519KnownAnswer()
{
    // RFC 8032 section 7.1 TEST 1: empty message.
    const auto publicKey = ArrayFromHex<32>("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
    const auto signature = ArrayFromHex<64>("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                                            "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    CHECK(OtaVerifyEd25519Signature(publicKey, signature, ""));

    auto tamperedSignature = signature;
    tamperedSignature[10] ^= 0x01;
    CHECK(!OtaVerifyEd25519Signature(publicKey, tamperedSignature, ""));
    CHECK(!OtaVerifyEd25519Signature(publicKey, signature, "x"));
    auto otherKey = publicKey;
    otherKey[0] ^= 0x01;
    CHECK(!OtaVerifyEd25519Signature(otherKey, signature, ""));
}

void TestManifestParseAndSerialize()
{
    const std::string bytes = MakeImage(3, 100);
    OtaManifest manifest    = ManifestFor("1.2.3", bytes);
    const std::string text  = SerializeOtaManifest(manifest);
    CHECK(text == "dxh-ota-v1\nversion=1.2.3\nsize=100\nsha256=" + OtaHexEncode(manifest.sha256.data(), 32) + "\n");

    OtaManifest parsed;
    OtaStatus status;
    CHECK(ParseOtaManifest(text, &parsed, &status));
    CHECK(status.Ok());
    CHECK(parsed.version == manifest.version);
    CHECK(parsed.imageSize == manifest.imageSize);
    CHECK(parsed.sha256 == manifest.sha256);
    CHECK(!parsed.hasSignature);
    CHECK(SerializeOtaManifest(parsed) == text);
    CHECK(OtaManifestSigningBytes(parsed) == text);

    // Uppercase hex is accepted and canonicalised to lower case.
    std::string upper           = text;
    const std::string lowerHash = OtaHexEncode(manifest.sha256.data(), 32);
    std::string upperHash       = lowerHash;
    for (char & c : upperHash)
    {
        if (c >= 'a' && c <= 'f')
        {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    upper.replace(upper.find(lowerHash), lowerHash.size(), upperHash);
    CHECK(ParseOtaManifest(upper, &parsed, &status));
    CHECK(OtaHexEncode(parsed.sha256.data(), 32) == lowerHash);
    CHECK(SerializeOtaManifest(parsed) == text);

    // A document without a trailing newline is still valid.
    std::string noTrailing = text;
    noTrailing.pop_back();
    CHECK(ParseOtaManifest(noTrailing, &parsed, &status));
    CHECK(SerializeOtaManifest(parsed) == text);

    // Signature line round-trips at the end of the document and is not part
    // of the signing bytes.
    manifest.hasSignature = true;
    manifest.signature.fill(0x5A);
    const std::string signedText = SerializeOtaManifest(manifest);
    CHECK(signedText.size() == text.size() + 10 + 128 + 1);
    CHECK(ParseOtaManifest(signedText, &parsed, &status));
    CHECK(parsed.hasSignature);
    CHECK(parsed.signature == manifest.signature);
    CHECK(OtaManifestSigningBytes(parsed) == text);

    const std::vector<std::string> badDocuments = {
        "",
        "dxh-ota-v2\nversion=1\nsize=1\nsha256=" + lowerHash + "\n",
        "version=1.2.3\nsize=100\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nsize=100\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=1.2.3\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=100\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=0\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=-1\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=abc\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=100\nsha256=" + lowerHash.substr(0, 63) + "\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=100\nsha256=" + lowerHash.substr(0, 63) + "z\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=100\nsha256=" + lowerHash + "\nunknown=1\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=100\nsha256=" + lowerHash + "\nversion=1.2.3\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=100\nsize=101\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=100\nsha256=" + lowerHash + "\nsignature=abcd\n",
        "dxh-ota-v1\nversion=../x\nsize=100\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=..\nsize=100\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=\nsize=100\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=a b\nsize=100\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\n\nversion=1.2.3\nsize=100\nsha256=" + lowerHash + "\n",
        "dxh-ota-v1\nversion=1.2.3\nsize=100\nsha256=" + lowerHash + "\n\n",
        "dxh-ota-v1\nno equals sign\n",
    };
    for (const std::string & bad : badDocuments)
    {
        OtaManifest badParsed;
        OtaStatus badStatus;
        CHECK(!ParseOtaManifest(bad, &badParsed, &badStatus));
        CHECK(badStatus.code == OtaError::kInvalidManifest);
    }

    OtaManifest invalid = ManifestFor("1.2.3", bytes);
    invalid.imageSize   = 0;
    CHECK(!ValidateOtaManifest(invalid, &status));
    invalid         = ManifestFor("1.2.3", bytes);
    invalid.version = std::string(65, 'a');
    CHECK(!ValidateOtaManifest(invalid, &status));
    invalid         = ManifestFor("1.2.3", bytes);
    invalid.version = "bad/version";
    CHECK(!ValidateOtaManifest(invalid, &status));
    CHECK(ValidateOtaManifest(ManifestFor("1.2.3", bytes), &status));

    CHECK(!ParseOtaManifest(text, nullptr, &status));
    CHECK(status.code == OtaError::kInvalidArgument);
}

void TestManifestTrustPolicy()
{
    const std::string bytes          = MakeImage(9, 1024);
    const OtaManifest manifest       = ManifestFor("2.0.0", bytes);
    const Ed25519TestKey key         = MakeTestKey(1);
    const Ed25519TestKey otherKey    = MakeTestKey(200);
    const OtaManifest signedManifest = SignedManifest(key, manifest);

    {
        const OtaManifestVerification verification = VerifyOtaManifestSignature(signedManifest, SignedPolicy(key));
        CHECK(verification.Ok());
        CHECK(verification.signatureVerified);
        CHECK(!verification.acceptedHashOnly);
    }
    {
        OtaManifest tampered                       = signedManifest;
        tampered.version                           = "2.0.1";
        const OtaManifestVerification verification = VerifyOtaManifestSignature(tampered, SignedPolicy(key));
        CHECK(!verification.Ok());
        CHECK(verification.status.code == OtaError::kSignatureInvalid);
        CHECK(!verification.signatureVerified);
    }
    {
        OtaManifest tampered = signedManifest;
        tampered.imageSize += 1;
        CHECK(VerifyOtaManifestSignature(tampered, SignedPolicy(key)).status.code == OtaError::kSignatureInvalid);
        tampered = signedManifest;
        tampered.sha256[0] ^= 0xFF;
        CHECK(VerifyOtaManifestSignature(tampered, SignedPolicy(key)).status.code == OtaError::kSignatureInvalid);
    }
    {
        OtaManifest tampered = signedManifest;
        tampered.signature[3] ^= 0x80;
        CHECK(VerifyOtaManifestSignature(tampered, SignedPolicy(key)).status.code == OtaError::kSignatureInvalid);
        CHECK(VerifyOtaManifestSignature(signedManifest, SignedPolicy(otherKey)).status.code == OtaError::kSignatureInvalid);
    }
    {
        // Required signature, signed manifest, but no pinned key: refuse.
        OtaTrustPolicy policy;
        const OtaManifestVerification verification = VerifyOtaManifestSignature(signedManifest, policy);
        CHECK(!verification.Ok());
        CHECK(verification.status.code == OtaError::kMissingPublicKey);
        CHECK(!verification.signatureVerified);
    }
    {
        // No key, explicit opt-out: accepted, but explicitly hash-only.
        OtaTrustPolicy policy;
        policy.requireSignature                    = false;
        const OtaManifestVerification verification = VerifyOtaManifestSignature(signedManifest, policy);
        CHECK(verification.Ok());
        CHECK(!verification.signatureVerified);
        CHECK(verification.acceptedHashOnly);
    }
    {
        OtaTrustPolicy policy;
        policy.requireSignature                    = false;
        const OtaManifestVerification verification = VerifyOtaManifestSignature(manifest, policy);
        CHECK(verification.Ok());
        CHECK(!verification.signatureVerified);
        CHECK(verification.acceptedHashOnly);
    }
    {
        // Pinned key + required signature + unsigned manifest: missing.
        const OtaManifestVerification verification = VerifyOtaManifestSignature(manifest, SignedPolicy(key));
        CHECK(verification.status.code == OtaError::kSignatureMissing);
    }
    {
        // Pinned key, but signatures not required: unsigned is accepted as
        // hash-only, and a valid signature is still reported as verified.
        OtaTrustPolicy policy;
        policy.hasPublicKey                          = true;
        policy.ed25519PublicKey                      = key.publicKey;
        policy.requireSignature                      = false;
        const OtaManifestVerification unsignedResult = VerifyOtaManifestSignature(manifest, policy);
        CHECK(unsignedResult.Ok());
        CHECK(!unsignedResult.signatureVerified);
        CHECK(unsignedResult.acceptedHashOnly);
        const OtaManifestVerification signedResult = VerifyOtaManifestSignature(signedManifest, policy);
        CHECK(signedResult.Ok());
        CHECK(signedResult.signatureVerified);
        CHECK(!signedResult.acceptedHashOnly);
    }
}

// ---------------------------------------------------------------------------
// Stage / activate / confirm / rollback
// ---------------------------------------------------------------------------

void TestStageActivateConfirmAndRunningBinary()
{
    TempRoot temp;
    const OtaInstallerOptions options = HashOnlyOptions();
    OtaInstaller installer(temp.Path(), options);

    const OtaBootResult fresh = installer.RecoverAtBoot();
    CHECK(fresh.action == OtaBootAction::kNoRelease);
    CHECK(fresh.status.Ok());
    CHECK(!installer.CurrentRelease().has_value());
    CHECK(!installer.PreviousRelease().has_value());
    CHECK(fs::is_directory(temp.Child("releases")));
    CHECK(fs::is_directory(temp.Child("staging")));
    CHECK(EntryNames(temp.Child("staging")).empty());

    const std::string image1      = MakeImage(1, 20000);
    const OtaManifest manifest1   = ManifestFor("1.0.0", image1);
    const std::string expectedId1 = "1.0.0-" + OtaHexEncode(manifest1.sha256.data(), 8);
    CHECK(MakeOtaReleaseId(manifest1) == expectedId1);
    CHECK(IsValidOtaReleaseId(expectedId1));
    CHECK(!IsValidOtaReleaseId("../x"));
    CHECK(!IsValidOtaReleaseId("a/b"));
    CHECK(!IsValidOtaReleaseId(""));
    CHECK(IsValidOtaReleaseId(std::string(96, 'a')));
    CHECK(!IsValidOtaReleaseId(std::string(97, 'a')));

    OtaStagedRelease staged;
    OtaStatus status;
    CHECK(StageBytes(installer, manifest1, image1, &staged, &status));
    CHECK(status.Ok());
    CHECK(staged.releaseId == expectedId1);
    CHECK(!staged.reused);
    CHECK(!staged.signatureVerified); // hash-only, explicitly not signed

    CHECK(installer.CurrentRelease().value_or("") == "");
    CHECK(fs::exists(temp.Child("releases/" + expectedId1 + "/.complete")));
    CHECK(fs::exists(temp.Child("releases/" + expectedId1 + "/manifest.txt")));
    CHECK(ReadAll(installer.ImagePath(expectedId1)) == image1);
    CHECK(ReadAll(installer.ImagePath(expectedId1)) == image1); // reread stable
    CHECK(ReadAll(temp.Child("releases/" + expectedId1 + "/manifest.txt")) == SerializeOtaManifest(manifest1));
    CHECK(EntryNames(temp.Child("staging")).empty());

    struct stat imageStat{};
    CHECK(::stat(installer.ImagePath(expectedId1).c_str(), &imageStat) == 0);
    CHECK((imageStat.st_mode & S_IXUSR) != 0);
    const ino_t inodeBefore       = imageStat.st_ino;
    const std::string bytesBefore = ReadAll(installer.ImagePath(expectedId1));

    // Re-staging an identical manifest is a no-op reuse, not a rewrite.
    OtaStagedRelease stagedAgain;
    CHECK(StageBytes(installer, manifest1, image1, &stagedAgain, &status));
    CHECK(status.Ok());
    CHECK(stagedAgain.reused);
    CHECK(stagedAgain.releaseId == expectedId1);
    CHECK(!stagedAgain.signatureVerified);
    CHECK(::stat(installer.ImagePath(expectedId1).c_str(), &imageStat) == 0);
    CHECK(imageStat.st_ino == inodeBefore);

    CHECK(installer.Activate(expectedId1, &status));
    CHECK(status.Ok());
    CHECK(installer.CurrentRelease().value_or("") == expectedId1);
    CHECK(!installer.PreviousRelease().has_value());
    CHECK(fs::exists(temp.Child("releases/" + expectedId1 + "/.trial")));
    CHECK(!fs::exists(temp.Child("releases/" + expectedId1 + "/.healthy")));
    CHECK(!fs::exists(temp.Child("releases/" + expectedId1 + "/.boots")));

    OtaBootResult boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootTrial);
    CHECK(boot.releaseId == expectedId1);
    CHECK(boot.trialBootCount == 1);
    CHECK(ReadAll(temp.Child("releases/" + expectedId1 + "/.boots")) == "1\n");

    CHECK(installer.ConfirmHealthy(&status));
    CHECK(status.Ok());
    CHECK(fs::exists(temp.Child("releases/" + expectedId1 + "/.healthy")));
    CHECK(!fs::exists(temp.Child("releases/" + expectedId1 + "/.trial")));
    CHECK(!fs::exists(temp.Child("releases/" + expectedId1 + "/.boots")));
    CHECK(installer.ConfirmHealthy(&status)); // idempotent
    CHECK(status.Ok());
    boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootConfirmed);
    CHECK(boot.releaseId == expectedId1);
    CHECK(boot.trialBootCount == 0);

    // Second version: activate must not rewrite the first (running) image.
    const std::string image2    = MakeImage(2, 30000);
    const OtaManifest manifest2 = ManifestFor("1.1.0", image2);
    const std::string id2       = InstallConfirmed(installer, "1.1.0", image2);
    CHECK(installer.CurrentRelease().value_or("") == id2);
    CHECK(installer.PreviousRelease().value_or("") == expectedId1);
    CHECK(::stat(installer.ImagePath(expectedId1).c_str(), &imageStat) == 0);
    CHECK(imageStat.st_ino == inodeBefore);
    CHECK(ReadAll(installer.ImagePath(expectedId1)) == bytesBefore);
    CHECK(ReadAll(installer.ImagePath(expectedId1)) == image1);
    CHECK(ReadAll(installer.ImagePath(id2)) == image2);
    CHECK(fs::exists(installer.ImagePath(id2)));
    CHECK(MakeOtaReleaseId(manifest2) == id2);
}

void TestStageRejectionsKeepCurrent()
{
    TempRoot temp;
    const OtaInstallerOptions options = HashOnlyOptions();
    OtaInstaller installer(temp.Path(), options);
    const std::string image1 = MakeImage(5, 4096);
    const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);

    const auto expectNoChanges = [&](const char * what) {
        CHECK(installer.CurrentRelease().value_or("") == id1);
        CHECK(EntryNames(temp.Child("staging")).empty());
        const OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kBootConfirmed);
        CHECK(boot.releaseId == id1);
        CHECK(EntryNames(temp.Child("releases")).size() == 1);
        (void) what;
    };

    const std::string image2    = MakeImage(6, 5000);
    const OtaManifest manifest2 = ManifestFor("2.0.0", image2);

    // One wrong byte -> digest mismatch.
    {
        std::string corrupted = image2;
        corrupted[100]        = static_cast<char>(corrupted[100] ^ 0x5A);
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(!StageBytes(installer, manifest2, corrupted, &staged, &status));
        CHECK(status.code == OtaError::kDigestMismatch);
        expectNoChanges("digest");
    }
    // Truncated stream.
    {
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(installer.Stage(manifest2, ReaderFor(image2.substr(0, image2.size() - 1)), &staged, &status) == false);
        CHECK(status.code == OtaError::kImageTruncated);
        expectNoChanges("truncated");
    }
    // One byte past the declared size.
    {
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(!installer.Stage(manifest2, ReaderFor(image2 + "x"), &staged, &status));
        CHECK(status.code == OtaError::kImageTrailingData);
        expectNoChanges("trailing");
    }
    {
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(!installer.Stage(manifest2, ReaderFor(""), &staged, &status));
        CHECK(status.code == OtaError::kImageTruncated);
        expectNoChanges("empty");
    }
    // Reader error mid-stream.
    {
        OtaStagedRelease staged;
        OtaStatus status;
        std::size_t calls            = 0;
        const OtaImageReader failing = [&calls](std::uint8_t *, std::size_t, std::size_t * got) {
            ++calls;
            *got = 0;
            return false;
        };
        CHECK(!installer.Stage(manifest2, failing, &staged, &status));
        CHECK(status.code == OtaError::kSourceReadFailed);
        CHECK(calls == 1);
        expectNoChanges("reader");
    }
    // Reader that reports more bytes than the buffer can hold.
    {
        OtaStagedRelease staged;
        OtaStatus status;
        const OtaImageReader lying = [](std::uint8_t *, std::size_t capacity, std::size_t * got) {
            *got = capacity + 1;
            return true;
        };
        CHECK(!installer.Stage(manifest2, lying, &staged, &status));
        CHECK(status.code == OtaError::kSourceReadFailed);
        expectNoChanges("overreport");
    }
    // Size limit is checked before the reader is touched.
    {
        OtaInstallerOptions tinyOptions = options;
        tinyOptions.maxImageBytes       = 1000;
        OtaInstaller tiny(temp.Child("tiny-root"), tinyOptions);
        OtaManifest tooBig = manifest2;
        OtaStagedRelease staged;
        OtaStatus status;
        bool called                 = false;
        const OtaImageReader reader = [&called](std::uint8_t *, std::size_t, std::size_t * got) {
            called = true;
            *got   = 0;
            return true;
        };
        CHECK(!tiny.Stage(tooBig, reader, &staged, &status));
        CHECK(status.code == OtaError::kImageTooLarge);
        CHECK(!called);
    }
    // Invalid manifests never touch the filesystem.
    {
        OtaStagedRelease staged;
        OtaStatus status;
        OtaManifest invalid = manifest2;
        invalid.version     = "../escape";
        CHECK(!StageBytes(installer, invalid, image2, &staged, &status));
        CHECK(status.code == OtaError::kInvalidManifest);
        invalid           = manifest2;
        invalid.imageSize = 0;
        CHECK(!StageBytes(installer, invalid, image2, &staged, &status));
        CHECK(status.code == OtaError::kInvalidManifest);
        CHECK(!fs::exists(temp.Child("releases/../escape")));
        expectNoChanges("invalid-manifest");
    }
    // Default policy (require signature, no pinned key) is fail closed.
    {
        OtaInstaller strict(temp.Path(), OtaInstallerOptions{});
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(!StageBytes(strict, manifest2, image2, &staged, &status));
        CHECK(status.code == OtaError::kMissingPublicKey);
        CHECK(EntryNames(temp.Child("staging")).empty());
        CHECK(strict.CurrentRelease().value_or("") == id1);
    }
    // Empty reader function and invalid options.
    {
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(!installer.Stage(manifest2, OtaImageReader{}, &staged, &status));
        CHECK(status.code == OtaError::kInvalidArgument);
        OtaInstallerOptions badOptions = options;
        badOptions.imageName           = "../dxh";
        OtaInstaller bad(temp.Child("bad-root"), badOptions);
        CHECK(!StageBytes(bad, manifest2, image2, &staged, &status));
        CHECK(status.code == OtaError::kInvalidArgument);
        OtaInstaller emptyRoot("", options);
        CHECK(!StageBytes(emptyRoot, manifest2, image2, &staged, &status));
        CHECK(status.code == OtaError::kInvalidArgument);
    }
    // StageFile happy path and missing file.
    {
        const std::string imagePath = temp.Child("outside-image.bin");
        WriteAllTo(imagePath, image2);
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(installer.StageFile(imagePath, manifest2, &staged, &status));
        CHECK(status.Ok());
        CHECK(staged.releaseId == MakeOtaReleaseId(manifest2));
        CHECK(installer.CurrentRelease().value_or("") == id1); // still not active
        OtaInstallerOptions movedOptions = options;
        movedOptions.maxImageBytes       = 1;
        OtaInstaller moved(temp.Child("moved-root"), movedOptions);
        CHECK(!moved.StageFile(imagePath, manifest2, &staged, &status));
        CHECK(status.code == OtaError::kImageTooLarge);
        OtaInstaller normal(temp.Path(), options);
        CHECK(!normal.StageFile(temp.Child("does-not-exist.bin"), manifest2, &staged, &status));
        CHECK(status.code == OtaError::kSourceReadFailed);
    }
}

void TestActivateRejections()
{
    TempRoot temp;
    const OtaInstallerOptions options = HashOnlyOptions();
    OtaInstaller installer(temp.Path(), options);
    OtaStatus status;

    CHECK(!installer.Activate("", &status));
    CHECK(status.code == OtaError::kInvalidArgument);
    CHECK(!installer.Activate("../x", &status));
    CHECK(status.code == OtaError::kInvalidArgument);
    CHECK(!installer.Activate("missing-id", &status));
    CHECK(status.code == OtaError::kReleaseNotFound);

    const std::string image1 = MakeImage(11, 2048);
    const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
    CHECK(installer.Activate(id1, &status) == false);
    CHECK(status.code == OtaError::kReleaseAlreadyActive);

    // Incomplete release directory.
    fs::create_directories(temp.Child("releases/broken"));
    WriteAllTo(temp.Child("releases/broken/dxh-matter-bridge"), "not-complete");
    CHECK(!installer.Activate("broken", &status));
    CHECK(status.code == OtaError::kReleaseIncomplete);
    CHECK(installer.CurrentRelease().value_or("") == id1);

    const std::string image2    = MakeImage(12, 3333);
    const OtaManifest manifest2 = ManifestFor("2.0.0", image2);
    OtaStagedRelease staged;
    CHECK(StageBytes(installer, manifest2, image2, &staged, &status));
    CHECK(status.Ok());
    const std::string id2 = staged.releaseId;

    // Tampered manifest.txt between Stage and Activate is rejected.
    const std::string manifestPath     = temp.Child("releases/" + id2 + "/manifest.txt");
    const std::string originalManifest = ReadAll(manifestPath);
    WriteAllTo(manifestPath, originalManifest + "extra=1\n");
    CHECK(!installer.Activate(id2, &status));
    CHECK(!status.Ok());
    CHECK(installer.CurrentRelease().value_or("") == id1);
    WriteAllTo(manifestPath, originalManifest);

    // Tampered image between Stage and Activate is rejected by the digest
    // re-check in Activate.
    const std::string imagePath     = installer.ImagePath(id2);
    const std::string originalImage = ReadAll(imagePath);
    std::string tamperedImage       = originalImage;
    tamperedImage[10]               = static_cast<char>(tamperedImage[10] ^ 0x01);
    WriteAllTo(imagePath, tamperedImage);
    CHECK(!installer.Activate(id2, &status));
    CHECK(status.code == OtaError::kDigestMismatch);
    CHECK(installer.CurrentRelease().value_or("") == id1);
    WriteAllTo(imagePath, originalImage);

    // Fail-closed default policy (no pinned key): activation is refused.
    OtaInstaller strict(temp.Path(), OtaInstallerOptions{});
    CHECK(!strict.Activate(id2, &status));
    CHECK(status.code == OtaError::kMissingPublicKey);
    CHECK(installer.CurrentRelease().value_or("") == id1);

    // A .bad release is never activated again.
    CHECK(installer.Activate(id2, &status));
    CHECK(installer.RecoverAtBoot().action == OtaBootAction::kBootTrial);
    CHECK(installer.Rollback(&status));
    CHECK(installer.CurrentRelease().value_or("") == id1);
    CHECK(fs::exists(temp.Child("releases/" + id2 + "/.bad")));
    CHECK(!installer.Activate(id2, &status));
    CHECK(status.code == OtaError::kReleaseIsBad);

    // Recovery sweeps the unreferenced broken directory again.
    CHECK(installer.RecoverAtBoot().action == OtaBootAction::kBootConfirmed);
    CHECK(!fs::exists(temp.Child("releases/broken")));
}

void TestTrialBootCountAndAutoRollback()
{
    TempRoot temp;
    OtaInstallerOptions options = HashOnlyOptions();
    options.maxTrialBoots       = 2;
    OtaInstaller installer(temp.Path(), options);
    const std::string image1 = MakeImage(21, 1024);
    const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);

    const std::string image2    = MakeImage(22, 2048);
    const OtaManifest manifest2 = ManifestFor("2.0.0", image2);
    OtaStagedRelease staged;
    OtaStatus status;
    CHECK(StageBytes(installer, manifest2, image2, &staged, &status));
    const std::string id2 = staged.releaseId;
    CHECK(installer.Activate(id2, &status));
    CHECK(status.Ok());

    OtaBootResult boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootTrial);
    CHECK(boot.trialBootCount == 1);
    CHECK(boot.releaseId == id2);
    boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootTrial);
    CHECK(boot.trialBootCount == 2);
    boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kRolledBack);
    CHECK(boot.releaseId == id1);
    CHECK(boot.trialBootCount == 3);
    CHECK(installer.CurrentRelease().value_or("") == id1);
    CHECK(!installer.PreviousRelease().has_value());
    CHECK(fs::exists(temp.Child("releases/" + id2 + "/.bad")));
    CHECK(!fs::exists(temp.Child("releases/" + id2 + "/.healthy")));
    CHECK(!fs::exists(temp.Child("releases/" + id2 + "/.trial")));
    CHECK(ReadAll(installer.ImagePath(id1)) == image1);

    boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootConfirmed);
    CHECK(boot.releaseId == id1);

    CHECK(!installer.Activate(id2, &status));
    CHECK(status.code == OtaError::kReleaseIsBad);
    OtaStagedRelease badStage;
    CHECK(!StageBytes(installer, manifest2, image2, &badStage, &status));
    CHECK(status.code == OtaError::kReleaseIsBad);

    // A new version still installs over the recovered release.
    const std::string id3 = InstallConfirmed(installer, "3.0.0", MakeImage(23, 512));
    CHECK(installer.CurrentRelease().value_or("") == id3);
    CHECK(installer.PreviousRelease().value_or("") == id1);

    // maxTrialBoots == 0 rolls back on the first unconfirmed boot.  Install
    // and confirm the baseline with the normal policy first (the option is
    // per-installer, the on-disk state is shared).
    TempRoot zeroTemp;
    OtaInstallerOptions zeroOptions = HashOnlyOptions();
    zeroOptions.maxTrialBoots       = 0;
    OtaInstaller zeroSetup(zeroTemp.Path(), HashOnlyOptions());
    const std::string z1 = InstallConfirmed(zeroSetup, "1.0.0", image1);
    CHECK(!z1.empty());
    OtaInstaller zero(zeroTemp.Path(), zeroOptions);
    OtaStagedRelease zs;
    CHECK(StageBytes(zero, ManifestFor("2.0.0", image2), image2, &zs, &status));
    CHECK(zero.Activate(zs.releaseId, &status));
    const OtaBootResult zboot = zero.RecoverAtBoot();
    CHECK(zboot.action == OtaBootAction::kRolledBack);
    CHECK(zboot.releaseId == z1);
    CHECK(zero.CurrentRelease().value_or("") == z1);
}

void TestExplicitRollback()
{
    TempRoot temp;
    const OtaInstallerOptions options = HashOnlyOptions();
    OtaInstaller installer(temp.Path(), options);
    const std::string image1 = MakeImage(31, 777);
    const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);

    OtaStatus status;
    CHECK(!installer.Rollback(&status));
    CHECK(status.code == OtaError::kNoRollbackTarget);

    const std::string image2 = MakeImage(32, 888);
    const std::string id2    = InstallConfirmed(installer, "2.0.0", image2);
    CHECK(installer.CurrentRelease().value_or("") == id2);
    CHECK(installer.PreviousRelease().value_or("") == id1);

    CHECK(installer.Rollback(&status));
    CHECK(status.Ok());
    CHECK(installer.CurrentRelease().value_or("") == id1);
    CHECK(!installer.PreviousRelease().has_value());
    CHECK(fs::exists(temp.Child("releases/" + id2 + "/.bad")));
    CHECK(!fs::exists(temp.Child("releases/" + id2 + "/.healthy")));
    CHECK(!fs::exists(temp.Child("releases/" + id2 + "/.trial")));
    CHECK(ReadAll(installer.ImagePath(id2)) == image2);

    OtaBootResult boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootConfirmed);
    CHECK(boot.releaseId == id1);
    CHECK(!installer.Rollback(&status));
    CHECK(status.code == OtaError::kNoRollbackTarget);
    CHECK(!installer.Activate(id2, &status));
    CHECK(status.code == OtaError::kReleaseIsBad);

    // Reinstall another version: rollback still works from a healthy release.
    const std::string id3 = InstallConfirmed(installer, "3.0.0", MakeImage(33, 999));
    CHECK(installer.CurrentRelease().value_or("") == id3);
    CHECK(installer.PreviousRelease().value_or("") == id1);
    CHECK(installer.Rollback(&status));
    CHECK(installer.CurrentRelease().value_or("") == id1);
    CHECK(fs::exists(temp.Child("releases/" + id3 + "/.bad")));
}

void TestRecoveryFromDamage()
{
    // Missing .complete on current -> previous restored.
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(41, 400);
        const std::string image2 = MakeImage(42, 500);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        const std::string id2    = InstallConfirmed(installer, "2.0.0", image2);
        CHECK(installer.CurrentRelease().value_or("") == id2);
        fs::remove(temp.Child("releases/" + id2 + "/.complete"));
        const OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kRestored);
        CHECK(boot.releaseId == id1);
        CHECK(installer.CurrentRelease().value_or("") == id1);
        const OtaBootResult after = installer.RecoverAtBoot();
        CHECK(after.action == OtaBootAction::kBootConfirmed);
        CHECK(after.releaseId == id1);
        CHECK(!fs::exists(temp.Child("releases/" + id2)));
        CHECK(ReadAll(installer.ImagePath(id1)) == image1);
    }
    // Missing image file on current -> previous restored.
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(43, 400);
        const std::string image2 = MakeImage(44, 500);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        const std::string id2    = InstallConfirmed(installer, "2.0.0", image2);
        fs::remove(installer.ImagePath(id2));
        const OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kRestored);
        CHECK(boot.releaseId == id1);
        CHECK(installer.CurrentRelease().value_or("") == id1);
    }
    // Dangling current symlink -> previous restored.
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(45, 400);
        const std::string image2 = MakeImage(46, 500);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        const std::string id2    = InstallConfirmed(installer, "2.0.0", image2);
        CHECK(installer.PreviousRelease().value_or("") == id1);
        fs::remove(temp.Child("current"));
        fs::create_symlink("releases/does-not-exist", temp.Child("current"));
        const OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kRestored);
        CHECK(boot.releaseId == id1);
        CHECK(installer.CurrentRelease().value_or("") == id1);
        CHECK(ReadAll(installer.ImagePath(id1)) == image1);
        (void) id2;
    }
    // Current marked .bad -> previous restored.
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(47, 400);
        const std::string image2 = MakeImage(48, 500);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        const std::string id2    = InstallConfirmed(installer, "2.0.0", image2);
        WriteAllTo(temp.Child("releases/" + id2 + "/.bad"), "");
        const OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kRestored);
        CHECK(boot.releaseId == id1);
        CHECK(installer.CurrentRelease().value_or("") == id1);
    }
    // No previous and a damaged current: error, nothing invented.
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(49, 400);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        fs::remove(temp.Child("releases/" + id1 + "/.complete"));
        const OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kError);
        CHECK(!boot.status.Ok());
        CHECK(installer.CurrentRelease().value_or("") == id1);
    }
    // No current but a healthy previous -> restored.
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(50, 400);
        const std::string image2 = MakeImage(51, 500);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        const std::string id2    = InstallConfirmed(installer, "2.0.0", image2);
        CHECK(installer.PreviousRelease().value_or("") == id1);
        fs::remove(temp.Child("current"));
        const OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kRestored);
        CHECK(boot.releaseId == id1);
        CHECK(installer.CurrentRelease().value_or("") == id1);
        (void) id2;
    }
}

void TestRecoveryCleanup()
{
    TempRoot temp;
    const OtaInstallerOptions options = HashOnlyOptions();
    OtaInstaller installer(temp.Path(), options);
    const std::string image1 = MakeImage(61, 1000);
    const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);

    // Simulate leftovers of interrupted staging/installs and a healthy-with-
    // stale-trial-markers crash window.
    WriteAllTo(temp.Child("staging/junk.part"), "garbage");
    fs::create_directories(temp.Child("staging/nested"));
    WriteAllTo(temp.Child("staging/nested/file"), "garbage");
    fs::create_directories(temp.Child("releases/incomplete-1"));
    WriteAllTo(temp.Child("releases/incomplete-1/dxh-matter-bridge"), "partial");
    fs::create_directories(temp.Child("releases/orphan-complete"));
    WriteAllTo(temp.Child("releases/orphan-complete/.complete"), "");
    WriteAllTo(temp.Child("releases/orphan-complete/dxh-matter-bridge"), "orphan");
    WriteAllTo(temp.Child("releases/" + id1 + "/.trial"), "");
    WriteAllTo(temp.Child("releases/" + id1 + "/.boots"), "7\n");
    WriteAllTo(temp.Child("current.tmp"), "junk");

    const OtaBootResult boot = installer.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootConfirmed);
    CHECK(boot.releaseId == id1);
    CHECK(EntryNames(temp.Child("staging")).empty());
    CHECK(!fs::exists(temp.Child("releases/incomplete-1")));
    CHECK(fs::exists(temp.Child("releases/orphan-complete"))); // complete orphans kept for audit
    CHECK(!fs::exists(temp.Child("releases/" + id1 + "/.trial")));
    CHECK(!fs::exists(temp.Child("releases/" + id1 + "/.boots")));
    CHECK(fs::exists(temp.Child("releases/" + id1 + "/.healthy")));
    CHECK(installer.CurrentRelease().value_or("") == id1);

    // RecoverAtBoot is repeatable and does not count boot attempts once healthy.
    const OtaBootResult again = installer.RecoverAtBoot();
    CHECK(again.action == OtaBootAction::kBootConfirmed);
    CHECK(!fs::exists(temp.Child("releases/" + id1 + "/.boots")));

    // Fresh root: no release, but layout is created.
    TempRoot fresh;
    OtaInstaller freshInstaller(fresh.Path(), options);
    const OtaBootResult freshBoot = freshInstaller.RecoverAtBoot();
    CHECK(freshBoot.action == OtaBootAction::kNoRelease);
    CHECK(EntryNames(fresh.Child("releases")).empty());
    CHECK(EntryNames(fresh.Child("staging")).empty());
    CHECK(!freshInstaller.ConfirmHealthy(nullptr));
    CHECK(!freshInstaller.Rollback(nullptr));
}

// ---------------------------------------------------------------------------
// Signature-policy tests through the installer
// ---------------------------------------------------------------------------

void TestInstallerSignaturePolicy()
{
    TempRoot temp;
    const Ed25519TestKey key         = MakeTestKey(7);
    const std::string image          = MakeImage(71, 5000);
    const OtaManifest manifest       = ManifestFor("4.0.0", image);
    const OtaManifest signedManifest = SignedManifest(key, manifest);

    OtaInstallerOptions signedOptions = SignedOptions(key);
    OtaInstaller installer(temp.Path(), signedOptions);
    OtaStagedRelease staged;
    OtaStatus status;
    CHECK(installer.Stage(signedManifest, ReaderFor(image), &staged, &status));
    CHECK(status.Ok());
    CHECK(staged.signatureVerified);
    CHECK(!staged.reused);
    CHECK(installer.Activate(staged.releaseId, &status));
    CHECK(status.Ok());
    CHECK(installer.RecoverAtBoot().action == OtaBootAction::kBootTrial);
    CHECK(installer.ConfirmHealthy(&status));
    CHECK(status.Ok());

    // Same image without a signature: strict policy must refuse to stage.
    {
        const std::string otherImage       = MakeImage(72, 5000);
        const OtaManifest unsignedManifest = ManifestFor("4.1.0", otherImage);
        OtaStagedRelease otherStaged;
        CHECK(!installer.Stage(unsignedManifest, ReaderFor(otherImage), &otherStaged, &status));
        CHECK(status.code == OtaError::kSignatureMissing);
        CHECK(installer.CurrentRelease().value_or("") == staged.releaseId);
    }
    // A flipped signature bit is rejected.
    {
        const std::string otherImage    = MakeImage(73, 5000);
        const OtaManifest otherManifest = ManifestFor("4.2.0", otherImage);
        const OtaManifest badSignature  = SignedManifest(key, otherManifest, 0x01);
        OtaStagedRelease otherStaged;
        CHECK(!installer.Stage(badSignature, ReaderFor(otherImage), &otherStaged, &status));
        CHECK(status.code == OtaError::kSignatureInvalid);
        CHECK(installer.CurrentRelease().value_or("") == staged.releaseId);
    }
    // Signed with a different key is rejected.
    {
        const Ed25519TestKey wrongKey   = MakeTestKey(99);
        const std::string otherImage    = MakeImage(74, 5000);
        const OtaManifest otherManifest = ManifestFor("4.3.0", otherImage);
        const OtaManifest wrongSig      = SignedManifest(wrongKey, otherManifest);
        OtaStagedRelease otherStaged;
        CHECK(!installer.Stage(wrongSig, ReaderFor(otherImage), &otherStaged, &status));
        CHECK(status.code == OtaError::kSignatureInvalid);
    }
    // Signed manifest accepted by an explicit hash-only policy is NOT reported
    // as signature-verified (no key was available to check it).
    {
        TempRoot hashOnlyTemp;
        OtaInstaller hashOnly(hashOnlyTemp.Path(), HashOnlyOptions());
        OtaStagedRelease stagedHashOnly;
        OtaStatus hashStatus;
        CHECK(hashOnly.Stage(signedManifest, ReaderFor(image), &stagedHashOnly, &hashStatus));
        CHECK(hashStatus.Ok());
        CHECK(!stagedHashOnly.signatureVerified);
        CHECK(hashOnly.Activate(stagedHashOnly.releaseId, &hashStatus));
    }
    // Default installer options fail closed without a key.
    {
        TempRoot strictTemp;
        OtaInstaller strict(strictTemp.Path(), OtaInstallerOptions{});
        OtaStagedRelease strictStaged;
        CHECK(!strict.Stage(signedManifest, ReaderFor(image), &strictStaged, &status));
        CHECK(status.code == OtaError::kMissingPublicKey);
        CHECK(!fs::exists(strictTemp.Child("releases/" + MakeOtaReleaseId(manifest))));
    }
    // A signed staged release cannot be activated through an installer with a
    // different pinned key.
    {
        const Ed25519TestKey otherKey = MakeTestKey(123);
        OtaInstaller otherInstaller(temp.Path(), SignedOptions(otherKey));
        CHECK(!otherInstaller.Activate(staged.releaseId, &status));
        CHECK(status.code == OtaError::kSignatureInvalid);
    }
}

// ---------------------------------------------------------------------------
// Power-loss fault injection
// ---------------------------------------------------------------------------

/// Installs v1, stages+activates v2 in a child that dies at `faultPoint`.
/// Recovers in a fresh installer and requires convergence to v1.  Returns
/// true when the fault point was reached.
bool RunInstallActivateFault(int faultPoint)
{
    TempRoot temp;
    const OtaInstallerOptions options = HashOnlyOptions();
    OtaInstaller installer(temp.Path(), options);
    const std::string image1 = MakeImage(81, 3000);
    const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);

    const std::string image2    = MakeImage(82, 4096);
    const OtaManifest manifest2 = ManifestFor("2.0.0", image2);
    const int exitCode          = ForkWithFault(temp.Path(), options, faultPoint, [&](OtaInstaller & child) {
        OtaStagedRelease staged;
        if (!child.Stage(manifest2, ReaderFor(image2), &staged, nullptr))
        {
            return;
        }
        child.Activate(staged.releaseId, nullptr);
    });
    if (exitCode == 0)
    {
        return false; // this point is not on the stage+activate path
    }
    CHECK(exitCode == kCrashExitCode);
    if (exitCode != kCrashExitCode)
    {
        return true;
    }

    OtaInstaller recovered(temp.Path(), options);
    OtaBootResult boot = recovered.RecoverAtBoot();
    CHECK(boot.action != OtaBootAction::kError);
    CHECK(boot.status.Ok());

    if (boot.action == OtaBootAction::kBootTrial)
    {
        // The candidate is now current but was never confirmed: the boot
        // budget must eventually roll back to v1.
        bool rolledBack = false;
        for (int i = 0; i < 8 && !rolledBack; ++i)
        {
            boot       = recovered.RecoverAtBoot();
            rolledBack = boot.action == OtaBootAction::kRolledBack;
        }
        CHECK(rolledBack);
    }
    CHECK(recovered.CurrentRelease().value_or("") == id1);
    const OtaBootResult finalBoot = recovered.RecoverAtBoot();
    CHECK(finalBoot.action == OtaBootAction::kBootConfirmed);
    CHECK(finalBoot.releaseId == id1);
    CHECK(EntryNames(temp.Child("staging")).empty());
    CHECK(ReadAll(recovered.ImagePath(id1)) == image1);
    return true;
}

void TestFaultInjectionStageActivate()
{
    int reached = 0;
    for (int point = 0; point < static_cast<int>(OtaFaultPoint::kCount); ++point)
    {
        if (RunInstallActivateFault(point))
        {
            ++reached;
        }
    }
    // The seven stage/activate points must all have been reached.
    CHECK(reached == 7);
}

void TestFaultInjectionConfirm()
{
    int reached = 0;
    for (int point = 0; point < static_cast<int>(OtaFaultPoint::kCount); ++point)
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1    = MakeImage(91, 1000);
        const std::string id1       = InstallConfirmed(installer, "1.0.0", image1);
        const std::string image2    = MakeImage(92, 2000);
        const OtaManifest manifest2 = ManifestFor("2.0.0", image2);
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(StageBytes(installer, manifest2, image2, &staged, &status));
        CHECK(installer.Activate(staged.releaseId, &status));
        CHECK(installer.RecoverAtBoot().action == OtaBootAction::kBootTrial); // boots=1

        const int exitCode =
            ForkWithFault(temp.Path(), options, point, [](OtaInstaller & child) { child.ConfirmHealthy(nullptr); });
        if (exitCode == 0)
        {
            continue;
        }
        CHECK(exitCode == kCrashExitCode);
        ++reached;
        OtaInstaller recovered(temp.Path(), options);
        const OtaBootResult boot = recovered.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kBootConfirmed);
        CHECK(boot.releaseId == staged.releaseId);
        CHECK(recovered.ConfirmHealthy(&status));
        CHECK(ReadAll(recovered.ImagePath(staged.releaseId)) == image2);
        CHECK(!fs::exists(recovered.ImagePath(staged.releaseId) + "_does_not_exist"));
        (void) id1;
    }
    CHECK(reached == 2);
    CHECK(OtaFaultPoint::kConfirmHealthyMarked != OtaFaultPoint::kConfirmTrialCleared);
}

void TestFaultInjectionRollback()
{
    int reached = 0;
    for (int point = 0; point < static_cast<int>(OtaFaultPoint::kCount); ++point)
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1    = MakeImage(101, 1000);
        const std::string id1       = InstallConfirmed(installer, "1.0.0", image1);
        const std::string image2    = MakeImage(102, 2000);
        const OtaManifest manifest2 = ManifestFor("2.0.0", image2);
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(StageBytes(installer, manifest2, image2, &staged, &status));
        CHECK(installer.Activate(staged.releaseId, &status));
        CHECK(installer.RecoverAtBoot().action == OtaBootAction::kBootTrial);

        const int exitCode = ForkWithFault(temp.Path(), options, point, [](OtaInstaller & child) { child.Rollback(nullptr); });
        if (exitCode == 0)
        {
            continue;
        }
        CHECK(exitCode == kCrashExitCode);
        ++reached;
        OtaInstaller recovered(temp.Path(), options);
        OtaBootResult boot = recovered.RecoverAtBoot();
        CHECK(boot.action != OtaBootAction::kError);
        if (boot.action == OtaBootAction::kBootTrial)
        {
            bool rolledBack = false;
            for (int i = 0; i < 8 && !rolledBack; ++i)
            {
                boot       = recovered.RecoverAtBoot();
                rolledBack = boot.action == OtaBootAction::kRolledBack || boot.action == OtaBootAction::kBootConfirmed;
            }
            CHECK(rolledBack);
        }
        CHECK(recovered.CurrentRelease().value_or("") == id1);
        const OtaBootResult finalBoot = recovered.RecoverAtBoot();
        CHECK(finalBoot.action == OtaBootAction::kBootConfirmed);
        CHECK(finalBoot.releaseId == id1);
        CHECK(ReadAll(recovered.ImagePath(id1)) == image1);
    }
    CHECK(reached == 3);
}

void TestFaultInjectionAutoRollback()
{
    int reachedCount    = 0;
    int reachedRollback = 0;
    for (int point = 0; point < static_cast<int>(OtaFaultPoint::kCount); ++point)
    {
        TempRoot temp;
        OtaInstallerOptions options = HashOnlyOptions();
        options.maxTrialBoots       = 1;
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(111, 1000);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        const std::string image2 = MakeImage(112, 2000);
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(StageBytes(installer, ManifestFor("2.0.0", image2), image2, &staged, &status));
        CHECK(installer.Activate(staged.releaseId, &status));

        // Child loops RecoverAtBoot() without confirming.  With maxTrialBoots=1
        // the first call counts boot #1 (trial), the second call counts #2 and
        // starts the rollback path.
        const int exitCode = ForkWithFault(temp.Path(), options, point, [](OtaInstaller & child) {
            for (int i = 0; i < 3; ++i)
            {
                child.RecoverAtBoot();
            }
        });
        if (exitCode == 0)
        {
            continue;
        }
        CHECK(exitCode == kCrashExitCode);
        ++reachedCount;
        OtaInstaller recovered(temp.Path(), options);
        OtaBootResult boot = recovered.RecoverAtBoot();
        bool converged     = boot.action == OtaBootAction::kBootConfirmed || boot.action == OtaBootAction::kRestored;
        bool rolledBack    = boot.action == OtaBootAction::kRolledBack;
        for (int i = 0; i < 8 && !converged && !rolledBack; ++i)
        {
            boot       = recovered.RecoverAtBoot();
            rolledBack = boot.action == OtaBootAction::kRolledBack;
            converged  = boot.action == OtaBootAction::kBootConfirmed || boot.action == OtaBootAction::kRestored;
            if (boot.action == OtaBootAction::kError)
            {
                break;
            }
        }
        CHECK(converged || rolledBack || boot.action == OtaBootAction::kBootConfirmed || boot.action == OtaBootAction::kBootTrial);
        if (rolledBack)
        {
            ++reachedRollback;
            CHECK(boot.releaseId == id1);
        }
        // After at most a few further boots (never confirming), v1 must be
        // current and confirmed.
        for (int i = 0; i < 8; ++i)
        {
            boot = recovered.RecoverAtBoot();
            if (boot.action == OtaBootAction::kBootConfirmed && boot.releaseId == id1)
            {
                break;
            }
        }
        CHECK(recovered.CurrentRelease().value_or("") == id1);
        CHECK(boot.action == OtaBootAction::kBootConfirmed);
        CHECK(ReadAll(recovered.ImagePath(id1)) == image1);
    }
    CHECK(reachedCount >= 4);
    CHECK(reachedRollback >= 2);
}

void TestFaultInjectionBootRestore()
{
    TempRoot temp;
    const OtaInstallerOptions options = HashOnlyOptions();
    OtaInstaller installer(temp.Path(), options);
    const std::string image1 = MakeImage(121, 1000);
    const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
    const std::string image2 = MakeImage(122, 2000);
    const std::string id2    = InstallConfirmed(installer, "2.0.0", image2);
    CHECK(installer.CurrentRelease().value_or("") == id2);
    fs::remove(temp.Child("releases/" + id2 + "/.complete"));

    const int exitCode = ForkWithFault(temp.Path(), options, static_cast<int>(OtaFaultPoint::kBootRestoreSwapped),
                                       [](OtaInstaller & child) { child.RecoverAtBoot(); });
    CHECK(exitCode == kCrashExitCode);

    OtaInstaller recovered(temp.Path(), options);
    const OtaBootResult boot = recovered.RecoverAtBoot();
    CHECK(boot.action == OtaBootAction::kBootConfirmed);
    CHECK(boot.releaseId == id1);
    CHECK(recovered.CurrentRelease().value_or("") == id1);
    CHECK(ReadAll(recovered.ImagePath(id1)) == image1);
}

void TestFailureEdges()
{
    // Manifest field order is not significant (canonical serialization is).
    {
        const std::string bytes     = MakeImage(131, 800);
        const OtaManifest manifest  = ManifestFor("1.2.3", bytes);
        const std::string hashHex   = OtaHexEncode(manifest.sha256.data(), manifest.sha256.size());
        const std::string reordered = "dxh-ota-v1\nsha256=" + hashHex + "\nversion=1.2.3\nsize=800\n";
        OtaManifest parsed;
        OtaStatus status;
        CHECK(ParseOtaManifest(reordered, &parsed, &status));
        CHECK(status.Ok());
        CHECK(SerializeOtaManifest(parsed) == SerializeOtaManifest(manifest));
    }

    // Trial budget exhausted without any previous release -> kError, current
    // is marked bad and is never silently invented back.
    {
        TempRoot temp;
        OtaInstallerOptions options = HashOnlyOptions();
        options.maxTrialBoots       = 1;
        OtaInstaller installer(temp.Path(), options);
        const std::string image1    = MakeImage(132, 800);
        const OtaManifest manifest1 = ManifestFor("1.0.0", image1);
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(StageBytes(installer, manifest1, image1, &staged, &status));
        CHECK(installer.Activate(staged.releaseId, &status));
        OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kBootTrial);
        CHECK(boot.trialBootCount == 1);
        boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kError);
        CHECK(boot.status.code == OtaError::kNoRollbackTarget);
        CHECK(fs::exists(temp.Child("releases/" + staged.releaseId + "/.bad")));
        CHECK(installer.CurrentRelease().value_or("") == staged.releaseId);
        CHECK(!installer.PreviousRelease().has_value());
        boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kError);
        CHECK(!installer.ConfirmHealthy(&status));
        CHECK(status.code == OtaError::kReleaseIsBad);
    }

    // Rollback refuses a bad previous release and leaves current in place.
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(133, 800);
        const std::string image2 = MakeImage(134, 900);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        const std::string id2    = InstallConfirmed(installer, "2.0.0", image2);
        WriteAllTo(temp.Child("releases/" + id1 + "/.bad"), "");
        OtaStatus status;
        CHECK(!installer.Rollback(&status));
        CHECK(status.code == OtaError::kReleaseIsBad);
        CHECK(installer.CurrentRelease().value_or("") == id2);
        CHECK(installer.PreviousRelease().value_or("") == id1);
    }

    // A corrupt .boots file is treated as zero and counted as boot #1.
    {
        TempRoot temp;
        const OtaInstallerOptions options = HashOnlyOptions();
        OtaInstaller installer(temp.Path(), options);
        const std::string image1 = MakeImage(135, 800);
        const std::string id1    = InstallConfirmed(installer, "1.0.0", image1);
        const std::string image2 = MakeImage(136, 900);
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(StageBytes(installer, ManifestFor("2.0.0", image2), image2, &staged, &status));
        CHECK(installer.Activate(staged.releaseId, &status));
        WriteAllTo(temp.Child("releases/" + staged.releaseId + "/.boots"), "garbage\n");
        const OtaBootResult boot = installer.RecoverAtBoot();
        CHECK(boot.action == OtaBootAction::kBootTrial);
        CHECK(boot.trialBootCount == 1);
        CHECK(installer.ConfirmHealthy(&status));
        CHECK(installer.RecoverAtBoot().action == OtaBootAction::kBootConfirmed);
        (void) id1;
    }
}

std::string EnvValue(const char * name)
{
    const char * value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
}

void RestoreEnv(const char * name, const std::string & saved)
{
    if (saved.empty())
    {
        ::unsetenv(name);
    }
    else
    {
        ::setenv(name, saved.c_str(), 1);
    }
}

void TestOtaBootGateEnvironment()
{
    const std::string savedRoot  = EnvValue("DXH_OTA_ROOT");
    const std::string savedDelay = EnvValue("DXH_OTA_CONFIRM_DELAY_SECONDS");

    ::unsetenv("DXH_OTA_ROOT");
    ::unsetenv("DXH_OTA_CONFIRM_DELAY_SECONDS");
    OtaBootGateOptions options = OtaBootGateOptionsFromEnvironment();
    CHECK(options.rootDirectory.empty());
    CHECK(options.trialConfirmDelay == std::chrono::seconds(30));

    ::setenv("DXH_OTA_ROOT", "/tmp/dxh-ota-gate-root", 1);
    ::setenv("DXH_OTA_CONFIRM_DELAY_SECONDS", "7", 1);
    options = OtaBootGateOptionsFromEnvironment();
    CHECK(options.rootDirectory == "/tmp/dxh-ota-gate-root");
    CHECK(options.trialConfirmDelay == std::chrono::seconds(7));

    ::setenv("DXH_OTA_CONFIRM_DELAY_SECONDS", "0", 1);
    options = OtaBootGateOptionsFromEnvironment();
    CHECK(options.trialConfirmDelay == std::chrono::milliseconds(0));

    ::setenv("DXH_OTA_CONFIRM_DELAY_SECONDS", "nonsense", 1);
    options = OtaBootGateOptionsFromEnvironment();
    CHECK(options.trialConfirmDelay == std::chrono::seconds(30));

    ::setenv("DXH_OTA_CONFIRM_DELAY_SECONDS", "86401", 1);
    options = OtaBootGateOptionsFromEnvironment();
    CHECK(options.trialConfirmDelay == std::chrono::seconds(30));

    ::unsetenv("DXH_OTA_ROOT");
    options = OtaBootGateOptionsFromEnvironment();
    CHECK(options.rootDirectory.empty());

    RestoreEnv("DXH_OTA_ROOT", savedRoot);
    RestoreEnv("DXH_OTA_CONFIRM_DELAY_SECONDS", savedDelay);
}

void TestOtaBootGateDisabled()
{
    OtaBootGateOptions options;
    OtaBootGate gate(options);
    const OtaBootGateResult & result = gate.Start();
    CHECK(!result.enabled);
    CHECK(result.action == OtaBootAction::kNoRelease);
    CHECK(result.releaseId.empty());
    CHECK(result.status.Ok());
    CHECK(!gate.ConfirmationPending());
    CHECK(!gate.RestartRequired());
    const auto now = std::chrono::steady_clock::now();
    CHECK(!gate.ReportHostHealthy(now));
    CHECK(gate.PollConfirmation(now) == OtaBootGate::PollOutcome::kNotDue);
    CHECK(gate.Start().action == OtaBootAction::kNoRelease); // idempotent
    CHECK(!gate.Result().enabled);
}

void TestOtaBootGateTrialConfirmation()
{
    TempRoot temp;
    const OtaInstallerOptions installerOptions = HashOnlyOptions();
    OtaInstaller setup(temp.Path(), installerOptions);
    const std::string image1    = MakeImage(141, 1024);
    const OtaManifest manifest1 = ManifestFor("1.0.0", image1);
    OtaStagedRelease staged;
    OtaStatus status;
    CHECK(StageBytes(setup, manifest1, image1, &staged, &status));
    CHECK(setup.Activate(staged.releaseId, &status));

    OtaBootGateOptions gateOptions;
    gateOptions.rootDirectory     = temp.Path();
    gateOptions.trialConfirmDelay = std::chrono::seconds(10);
    gateOptions.installer         = installerOptions;
    OtaBootGate gate(gateOptions);

    const OtaBootGateResult & started = gate.Start();
    CHECK(started.enabled);
    CHECK(started.action == OtaBootAction::kBootTrial);
    CHECK(started.releaseId == staged.releaseId);
    CHECK(started.trialBootCount == 1);
    CHECK(gate.ConfirmationPending());
    CHECK(!gate.RestartRequired());
    CHECK(ReadAll(temp.Child("releases/" + staged.releaseId + "/.boots")) == "1\n");

    // Start() is idempotent: it must not run RecoverAtBoot again.
    CHECK(gate.Start().action == OtaBootAction::kBootTrial);
    CHECK(ReadAll(temp.Child("releases/" + staged.releaseId + "/.boots")) == "1\n");

    const auto t0 = std::chrono::steady_clock::now();
    CHECK(gate.PollConfirmation(t0) == OtaBootGate::PollOutcome::kNotDue); // not healthy yet
    CHECK(gate.ReportHostHealthy(t0));
    CHECK(!gate.ReportHostHealthy(t0 + std::chrono::seconds(1))); // only once
    CHECK(gate.PollConfirmation(t0) == OtaBootGate::PollOutcome::kNotDue);
    CHECK(gate.PollConfirmation(t0 + std::chrono::seconds(9)) == OtaBootGate::PollOutcome::kNotDue);

    OtaStatus confirmStatus;
    CHECK(gate.PollConfirmation(t0 + std::chrono::seconds(10), &confirmStatus) == OtaBootGate::PollOutcome::kConfirmed);
    CHECK(confirmStatus.Ok());
    CHECK(gate.Result().action == OtaBootAction::kBootConfirmed);
    CHECK(gate.Result().trialBootCount == 0);
    CHECK(!gate.ConfirmationPending());
    CHECK(!gate.RestartRequired());
    CHECK(fs::exists(temp.Child("releases/" + staged.releaseId + "/.healthy")));
    CHECK(!fs::exists(temp.Child("releases/" + staged.releaseId + "/.trial")));
    CHECK(!fs::exists(temp.Child("releases/" + staged.releaseId + "/.boots")));
    CHECK(gate.PollConfirmation(t0 + std::chrono::seconds(30)) == OtaBootGate::PollOutcome::kNotDue);

    // Next boot sees the confirmed release.
    OtaBootGate nextBoot(gateOptions);
    CHECK(nextBoot.Start().action == OtaBootAction::kBootConfirmed);
    CHECK(nextBoot.Result().releaseId == staged.releaseId);
    CHECK(nextBoot.Result().trialBootCount == 0);

    // delay == 0: confirm on the first Poll after the health report.
    TempRoot tempZero;
    OtaInstaller zeroSetup(tempZero.Path(), installerOptions);
    OtaStagedRelease zeroStaged;
    CHECK(StageBytes(zeroSetup, manifest1, image1, &zeroStaged, &status));
    CHECK(zeroSetup.Activate(zeroStaged.releaseId, &status));
    OtaBootGateOptions zeroOptions;
    zeroOptions.rootDirectory     = tempZero.Path();
    zeroOptions.trialConfirmDelay = std::chrono::milliseconds(0);
    zeroOptions.installer         = installerOptions;
    OtaBootGate zeroGate(zeroOptions);
    CHECK(zeroGate.Start().action == OtaBootAction::kBootTrial);
    const auto z0 = std::chrono::steady_clock::now();
    CHECK(zeroGate.ReportHostHealthy(z0));
    CHECK(zeroGate.PollConfirmation(z0) == OtaBootGate::PollOutcome::kConfirmed);
    CHECK(zeroGate.Result().action == OtaBootAction::kBootConfirmed);
}

void TestOtaBootGateConfirmationFailure()
{
    TempRoot temp;
    const OtaInstallerOptions installerOptions = HashOnlyOptions();
    OtaInstaller setup(temp.Path(), installerOptions);
    const std::string image1 = MakeImage(142, 1024);
    OtaStagedRelease staged;
    OtaStatus status;
    CHECK(StageBytes(setup, ManifestFor("1.0.0", image1), image1, &staged, &status));
    CHECK(setup.Activate(staged.releaseId, &status));

    OtaBootGateOptions gateOptions;
    gateOptions.rootDirectory     = temp.Path();
    gateOptions.trialConfirmDelay = std::chrono::seconds(5);
    gateOptions.installer         = installerOptions;
    OtaBootGate gate(gateOptions);
    CHECK(gate.Start().action == OtaBootAction::kBootTrial);

    // Damage the candidate after the boot decision: ConfirmHealthy must fail.
    fs::remove(temp.Child("releases/" + staged.releaseId + "/.complete"));
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(gate.ReportHostHealthy(t0));
    OtaStatus confirmStatus;
    CHECK(gate.PollConfirmation(t0 + std::chrono::seconds(5), &confirmStatus) == OtaBootGate::PollOutcome::kConfirmationFailed);
    CHECK(confirmStatus.code == OtaError::kReleaseIncomplete);
    CHECK(gate.Result().action == OtaBootAction::kError);
    CHECK(!gate.Result().status.Ok());
    CHECK(!gate.ConfirmationPending());
    CHECK(!gate.RestartRequired());
    // No retries after the first failed confirmation attempt.
    CHECK(gate.PollConfirmation(t0 + std::chrono::seconds(600)) == OtaBootGate::PollOutcome::kNotDue);
    // .complete was not magically restored: a reboot will now see a broken current.
    CHECK(!fs::exists(temp.Child("releases/" + staged.releaseId + "/.complete")));
}

void TestOtaBootGateRestartStates()
{
    // Trial budget exhausted -> kRolledBack and RestartRequired.
    {
        TempRoot temp;
        const OtaInstallerOptions installerOptions = HashOnlyOptions();
        OtaInstaller setup(temp.Path(), installerOptions);
        const std::string image1 = MakeImage(143, 1024);
        const std::string image2 = MakeImage(144, 2048);
        InstallConfirmed(setup, "1.0.0", image1);
        OtaStagedRelease staged;
        OtaStatus status;
        CHECK(StageBytes(setup, ManifestFor("2.0.0", image2), image2, &staged, &status));
        CHECK(setup.Activate(staged.releaseId, &status));

        OtaInstallerOptions gateInstallerOptions = installerOptions;
        gateInstallerOptions.maxTrialBoots       = 1;
        OtaBootGateOptions gateOptions;
        gateOptions.rootDirectory     = temp.Path();
        gateOptions.trialConfirmDelay = std::chrono::seconds(10);
        gateOptions.installer         = gateInstallerOptions;

        OtaBootGate firstBoot(gateOptions);
        CHECK(firstBoot.Start().action == OtaBootAction::kBootTrial);
        CHECK(firstBoot.Result().trialBootCount == 1);

        OtaBootGate secondBoot(gateOptions);
        const OtaBootGateResult & rolled = secondBoot.Start();
        CHECK(rolled.action == OtaBootAction::kRolledBack);
        CHECK(rolled.releaseId != staged.releaseId);
        CHECK(secondBoot.RestartRequired());
        CHECK(!secondBoot.ConfirmationPending());
        CHECK(setup.CurrentRelease().value_or("") != staged.releaseId);

        OtaBootGate thirdBoot(gateOptions);
        CHECK(thirdBoot.Start().action == OtaBootAction::kBootConfirmed);
    }

    // Damaged current -> kRestored and RestartRequired.
    {
        TempRoot temp;
        const OtaInstallerOptions installerOptions = HashOnlyOptions();
        OtaInstaller setup(temp.Path(), installerOptions);
        const std::string id1 = InstallConfirmed(setup, "1.0.0", MakeImage(145, 1024));
        const std::string id2 = InstallConfirmed(setup, "2.0.0", MakeImage(146, 2048));
        CHECK(setup.CurrentRelease().value_or("") == id2);
        fs::remove(temp.Child("releases/" + id2 + "/.complete"));

        OtaBootGateOptions gateOptions;
        gateOptions.rootDirectory     = temp.Path();
        gateOptions.trialConfirmDelay = std::chrono::seconds(10);
        gateOptions.installer         = installerOptions;
        OtaBootGate gate(gateOptions);
        const OtaBootGateResult & restored = gate.Start();
        CHECK(restored.action == OtaBootAction::kRestored);
        CHECK(restored.releaseId == id1);
        CHECK(gate.RestartRequired());
        CHECK(!gate.ConfirmationPending());
        CHECK(setup.CurrentRelease().value_or("") == id1);
    }

    // No release yet -> kNoRelease (enabled), never RestartRequired.
    {
        TempRoot temp;
        OtaBootGateOptions gateOptions;
        gateOptions.rootDirectory = temp.Path();
        gateOptions.installer     = HashOnlyOptions();
        OtaBootGate gate(gateOptions);
        const OtaBootGateResult & none = gate.Start();
        CHECK(none.enabled);
        CHECK(none.action == OtaBootAction::kNoRelease);
        CHECK(none.status.Ok());
        CHECK(!gate.RestartRequired());
        CHECK(!gate.ConfirmationPending());
    }

    // A broken OTA root -> kError (log-and-continue), not a disabled gate.
    {
        TempRoot temp;
        const std::string rootFile = temp.Child("root-is-a-file");
        WriteAllTo(rootFile, "not a directory");
        OtaBootGateOptions gateOptions;
        gateOptions.rootDirectory = rootFile;
        gateOptions.installer     = HashOnlyOptions();
        OtaBootGate gate(gateOptions);
        const OtaBootGateResult & error = gate.Start();
        CHECK(error.enabled);
        CHECK(error.action == OtaBootAction::kError);
        CHECK(!error.status.Ok());
        CHECK(!gate.RestartRequired());
        CHECK(!gate.ConfirmationPending());
        // Stable names for logs/status.
        CHECK(std::string(OtaBootActionName(OtaBootAction::kBootTrial)) == "boot_trial");
        CHECK(std::string(OtaBootActionName(OtaBootAction::kRolledBack)) == "rolled_back");
        CHECK(std::string(OtaErrorName(OtaError::kIoError)) == "io_error");
        CHECK(std::string(OtaErrorName(OtaError::kNoRollbackTarget)) == "no_rollback_target");
        CHECK(std::string(OtaErrorName(OtaError::kNone)) == "none");
    }
}

} // namespace

int main()
{
    TestSha256KnownAnswers();
    TestEd25519KnownAnswer();
    TestManifestParseAndSerialize();
    TestManifestTrustPolicy();
    TestStageActivateConfirmAndRunningBinary();
    TestStageRejectionsKeepCurrent();
    TestActivateRejections();
    TestTrialBootCountAndAutoRollback();
    TestExplicitRollback();
    TestRecoveryFromDamage();
    TestRecoveryCleanup();
    TestInstallerSignaturePolicy();
    TestFaultInjectionStageActivate();
    TestFaultInjectionConfirm();
    TestFaultInjectionRollback();
    TestFaultInjectionAutoRollback();
    TestFaultInjectionBootRestore();
    TestFailureEdges();
    TestOtaBootGateEnvironment();
    TestOtaBootGateDisabled();
    TestOtaBootGateTrialConfirmation();
    TestOtaBootGateConfirmationFailure();
    TestOtaBootGateRestartStates();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
