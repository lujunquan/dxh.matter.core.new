/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "platform/OtaInstaller.h"

#include "platform/Log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace dxh::platform {
namespace {

namespace fs = std::filesystem;

constexpr char kReleasesDirectoryName[] = "releases";
constexpr char kStagingDirectoryName[]  = "staging";
constexpr char kCurrentLinkName[]       = "current";
constexpr char kPreviousLinkName[]      = "previous";
constexpr char kCompleteMarkerName[]    = ".complete";
constexpr char kHealthyMarkerName[]     = ".healthy";
constexpr char kTrialMarkerName[]       = ".trial";
constexpr char kBadMarkerName[]         = ".bad";
constexpr char kBootsFileName[]         = ".boots";
constexpr char kManifestFileName[]      = "manifest.txt";
constexpr char kStagePartSuffix[]       = ".part";
constexpr std::size_t kCopyBufferSize   = 64 * 1024;
constexpr std::size_t kMaxManifestSize  = 64 * 1024;
constexpr std::size_t kMaxReleaseIdSize = 96;

std::atomic<std::uint64_t> gTempSequence{ 0 };

OtaStatus IoFailure(const char * what, const fs::path & path, int errorNumber)
{
    return OtaFailure(OtaError::kIoError, std::string(what) + " '" + path.string() + "': " + std::strerror(errorNumber));
}

bool IsAllowedIdChar(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '+' ||
        c == '-';
}

class FileDescriptor
{
public:
    explicit FileDescriptor(int descriptor = -1) noexcept : mDescriptor(descriptor) {}
    ~FileDescriptor() { Reset(); }
    FileDescriptor(const FileDescriptor &)             = delete;
    FileDescriptor & operator=(const FileDescriptor &) = delete;

    int Get() const noexcept { return mDescriptor; }

    void Reset(int descriptor = -1) noexcept
    {
        if (mDescriptor >= 0)
        {
            ::close(mDescriptor);
        }
        mDescriptor = descriptor;
    }

private:
    int mDescriptor;
};

bool SyncDescriptor(int descriptor, const fs::path & path, OtaStatus & status)
{
    int rc;
    do
    {
        rc = ::fsync(descriptor);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0)
    {
        status = IoFailure("fsync failed for", path, errno);
        return false;
    }
    return true;
}

/// fsync a directory so a rename/create inside it is durable.  A filesystem
/// that does not support directory fsync (EINVAL/ENOTSUP/ENOSYS) is tolerated:
/// the file itself is still fsynced, only the directory entry ordering becomes
/// best effort.
bool SyncDirectory(const fs::path & directory, OtaStatus & status)
{
    FileDescriptor fd(::open(directory.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd.Get() < 0)
    {
        status = IoFailure("open directory failed for", directory, errno);
        return false;
    }
    int rc;
    do
    {
        rc = ::fsync(fd.Get());
    } while (rc != 0 && errno == EINTR);
    if (rc != 0)
    {
        const int error = errno;
        if (error == EINVAL || error == ENOTSUP || error == ENOSYS)
        {
            return true;
        }
        status = IoFailure("fsync directory failed for", directory, error);
        return false;
    }
    return true;
}

bool WriteAll(int descriptor, const std::uint8_t * data, std::size_t size, OtaStatus & status)
{
    std::size_t offset = 0;
    while (offset < size)
    {
        const std::size_t remaining = size - offset;
        const std::size_t chunk     = std::min(remaining, static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
        const ssize_t written       = ::write(descriptor, data + offset, chunk);
        if (written < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            status = OtaFailure(OtaError::kIoError, std::string("write failed: ") + std::strerror(errno));
            return false;
        }
        if (written == 0)
        {
            status = OtaFailure(OtaError::kIoError, "write returned zero bytes");
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

fs::path MakeTempPath(const fs::path & directory, const std::string & base)
{
    const std::uint64_t sequence = gTempSequence.fetch_add(1, std::memory_order_relaxed);
    std::string name             = ".tmp.";
    name += base;
    name += '.';
    name += std::to_string(static_cast<long long>(::getpid()));
    name += '.';
    name += std::to_string(sequence);
    return directory / name;
}

bool PathExists(const fs::path & path)
{
    std::error_code ec;
    const fs::file_status state = fs::symlink_status(path, ec);
    return !ec && fs::exists(state);
}

bool CreateMarker(const fs::path & path, OtaStatus & status)
{
    FileDescriptor fd(::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));
    if (fd.Get() < 0)
    {
        status = IoFailure("cannot create marker", path, errno);
        return false;
    }
    if (!SyncDescriptor(fd.Get(), path, status))
    {
        return false;
    }
    fd.Reset();
    return SyncDirectory(path.parent_path(), status);
}

bool RemoveMarker(const fs::path & path, OtaStatus & status)
{
    if (::unlink(path.c_str()) != 0)
    {
        const int error = errno;
        if (error != ENOENT)
        {
            status = IoFailure("cannot remove marker", path, error);
            return false;
        }
    }
    return SyncDirectory(path.parent_path(), status);
}

/// Atomically replaces `path` with `content` (temp file + fsync + rename +
/// directory fsync).  `path` is a small state file (manifest, boot counter).
bool WriteFileAtomic(const fs::path & path, std::string_view content, mode_t mode, OtaStatus & status)
{
    const fs::path temp = MakeTempPath(path.parent_path(), path.filename().string());
    FileDescriptor fd(::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode));
    if (fd.Get() < 0)
    {
        status = IoFailure("cannot create temporary file", temp, errno);
        return false;
    }
    const bool wrote = WriteAll(fd.Get(), reinterpret_cast<const std::uint8_t *>(content.data()), content.size(), status);
    if (!wrote || !SyncDescriptor(fd.Get(), temp, status))
    {
        fd.Reset();
        ::unlink(temp.c_str());
        return false;
    }
    fd.Reset();
    if (::rename(temp.c_str(), path.c_str()) != 0)
    {
        const int error = errno;
        ::unlink(temp.c_str());
        status = IoFailure("rename failed for", path, error);
        return false;
    }
    return SyncDirectory(path.parent_path(), status);
}

bool ReadFileLimited(const fs::path & path, std::size_t maxBytes, std::string * out, OtaStatus & status)
{
    FileDescriptor fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd.Get() < 0)
    {
        status = IoFailure("cannot open file", path, errno);
        return false;
    }
    std::string data;
    char buffer[4096];
    while (true)
    {
        const ssize_t got = ::read(fd.Get(), buffer, sizeof(buffer));
        if (got < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            status = IoFailure("cannot read file", path, errno);
            return false;
        }
        if (got == 0)
        {
            break;
        }
        const std::size_t chunk = static_cast<std::size_t>(got);
        if (data.size() + chunk > maxBytes)
        {
            status = OtaFailure(OtaError::kIoError, "file is larger than the allowed limit: '" + path.string() + "'");
            return false;
        }
        data.append(buffer, chunk);
    }
    *out = std::move(data);
    return true;
}

bool ClearDirectoryContents(const fs::path & directory, OtaStatus & status)
{
    std::error_code ec;
    fs::directory_iterator it(directory, ec);
    if (ec)
    {
        status = OtaFailure(OtaError::kIoError, "cannot read directory '" + directory.string() + "': " + ec.message());
        return false;
    }
    const fs::directory_iterator end;
    std::vector<fs::path> victims;
    while (it != end)
    {
        victims.push_back(it->path());
        it.increment(ec);
        if (ec)
        {
            status = OtaFailure(OtaError::kIoError, "cannot enumerate directory '" + directory.string() + "': " + ec.message());
            return false;
        }
    }
    for (const fs::path & victim : victims)
    {
        fs::remove_all(victim, ec);
        if (ec)
        {
            status = OtaFailure(OtaError::kIoError, "cannot remove '" + victim.string() + "': " + ec.message());
            return false;
        }
    }
    return SyncDirectory(directory, status);
}

struct ReleaseLink
{
    bool exists = false;
    bool valid  = false;
    std::string id;
};

ReleaseLink ReadReleaseLink(const fs::path & linkPath)
{
    ReleaseLink result;
    std::error_code ec;
    const fs::file_status state = fs::symlink_status(linkPath, ec);
    if (ec || state.type() == fs::file_type::not_found)
    {
        return result;
    }
    result.exists = true;
    if (!fs::is_symlink(state))
    {
        return result;
    }
    const fs::path target = fs::read_symlink(linkPath, ec);
    if (ec)
    {
        return result;
    }
    const std::string text          = target.generic_string();
    static constexpr char kPrefix[] = "releases/";
    const std::size_t prefixLength  = sizeof(kPrefix) - 1;
    if (text.size() <= prefixLength || text.compare(0, prefixLength, kPrefix) != 0)
    {
        return result;
    }
    const std::string id = text.substr(prefixLength);
    if (!IsValidOtaReleaseId(id) || id.find('/') != std::string::npos)
    {
        return result;
    }
    result.id    = id;
    result.valid = true;
    return result;
}

std::string ReleaseLinkTarget(const std::string & releaseId)
{
    return std::string("releases/") + releaseId;
}

/// Atomically replaces a release pointer symlink: symlink to a sibling temp
/// name, fsync, rename() over the pointer, fsync the directory.
bool ReplaceReleaseLink(const fs::path & root, const char * linkName, const std::string & target, OtaStatus & status)
{
    const fs::path link(root / linkName);
    const fs::path temp(root / (std::string(linkName) + ".tmp"));
    ::unlink(temp.c_str());
    if (::symlink(target.c_str(), temp.c_str()) != 0)
    {
        status = IoFailure("cannot create symlink", temp, errno);
        return false;
    }
    if (!SyncDirectory(root, status))
    {
        ::unlink(temp.c_str());
        return false;
    }
    if (::rename(temp.c_str(), link.c_str()) != 0)
    {
        const int error = errno;
        ::unlink(temp.c_str());
        status = IoFailure("cannot replace symlink", link, error);
        return false;
    }
    return SyncDirectory(root, status);
}

bool RemoveReleaseLink(const fs::path & root, const char * linkName, OtaStatus & status)
{
    const fs::path link(root / linkName);
    if (::unlink(link.c_str()) != 0)
    {
        const int error = errno;
        if (error != ENOENT)
        {
            status = IoFailure("cannot remove symlink", link, error);
            return false;
        }
    }
    return SyncDirectory(root, status);
}

bool ReleaseIdIsReferenced(const fs::path & root, const std::string & releaseId)
{
    const ReleaseLink current  = ReadReleaseLink(root / kCurrentLinkName);
    const ReleaseLink previous = ReadReleaseLink(root / kPreviousLinkName);
    return (current.valid && current.id == releaseId) || (previous.valid && previous.id == releaseId);
}

struct ReleaseInspection
{
    bool directory = false;
    bool complete  = false;
    bool image     = false;
    bool healthy   = false;
    bool trial     = false;
    bool bad       = false;
};

ReleaseInspection InspectRelease(const fs::path & releaseDir, const std::string & imageName)
{
    ReleaseInspection info;
    std::error_code ec;
    info.directory = fs::is_directory(releaseDir, ec);
    if (!info.directory)
    {
        return info;
    }
    ec.clear();
    info.complete = fs::exists(releaseDir / kCompleteMarkerName, ec);
    ec.clear();
    info.image = fs::is_regular_file(fs::symlink_status(releaseDir / imageName, ec));
    ec.clear();
    info.healthy = fs::exists(releaseDir / kHealthyMarkerName, ec);
    ec.clear();
    info.trial = fs::exists(releaseDir / kTrialMarkerName, ec);
    ec.clear();
    info.bad = fs::exists(releaseDir / kBadMarkerName, ec);
    return info;
}

bool EnsureLayout(const std::string & rootDirectory, OtaStatus & status)
{
    const fs::path root(rootDirectory);
    std::error_code ec;
    fs::create_directories(root, ec);
    if (ec)
    {
        status = OtaFailure(OtaError::kIoError, "cannot create OTA root '" + root.string() + "': " + ec.message());
        return false;
    }
    for (const char * name : { kReleasesDirectoryName, kStagingDirectoryName })
    {
        fs::create_directories(root / name, ec);
        if (ec)
        {
            status =
                OtaFailure(OtaError::kIoError, "cannot create OTA directory '" + (root / name).string() + "': " + ec.message());
            return false;
        }
    }
    return SyncDirectory(root, status);
}

bool ValidateOptions(const std::string & rootDirectory, const OtaInstallerOptions & options, OtaStatus & status)
{
    if (rootDirectory.empty())
    {
        status = OtaFailure(OtaError::kInvalidArgument, "OTA root directory is empty");
        return false;
    }
    if (options.maxImageBytes == 0)
    {
        status = OtaFailure(OtaError::kInvalidArgument, "OtaInstallerOptions.maxImageBytes must be greater than zero");
        return false;
    }
    if (options.maxTrialBoots < 0)
    {
        status = OtaFailure(OtaError::kInvalidArgument, "OtaInstallerOptions.maxTrialBoots must not be negative");
        return false;
    }
    const std::string & name = options.imageName;
    if (name.empty() || name == "." || name == ".." || name[0] == '.' || name.find('/') != std::string::npos ||
        name.find('\0') != std::string::npos)
    {
        status = OtaFailure(OtaError::kInvalidArgument, "OtaInstallerOptions.imageName must be a simple file name without a slash");
        return false;
    }
    return true;
}

int ReadTrialBootCount(const fs::path & releaseDir)
{
    FileDescriptor fd(::open((releaseDir / kBootsFileName).c_str(), O_RDONLY | O_CLOEXEC));
    if (fd.Get() < 0)
    {
        return 0;
    }
    char buffer[64];
    const ssize_t got = ::read(fd.Get(), buffer, sizeof(buffer));
    if (got <= 0)
    {
        return 0;
    }
    long value = 0;
    for (ssize_t i = 0; i < got; ++i)
    {
        const char c = buffer[i];
        if (c < '0' || c > '9')
        {
            break;
        }
        value = value * 10 + (c - '0');
        if (value > 1000000)
        {
            return 1000000;
        }
    }
    return static_cast<int>(value);
}

/// Checks the bytes on disk against the manifest again (activation re-reads
/// the image after Stage() verified it; this catches a modified/corrupted
/// release directory).
bool VerifyImageFile(const fs::path & imagePath, const OtaManifest & manifest, OtaStatus & status)
{
    FileDescriptor fd(::open(imagePath.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd.Get() < 0)
    {
        status = IoFailure("cannot open release image", imagePath, errno);
        return false;
    }
    OtaSha256Hasher hasher;
    std::uint8_t buffer[kCopyBufferSize];
    std::uint64_t total = 0;
    while (true)
    {
        const ssize_t got = ::read(fd.Get(), buffer, sizeof(buffer));
        if (got < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            status = IoFailure("cannot read release image", imagePath, errno);
            return false;
        }
        if (got == 0)
        {
            break;
        }
        const std::size_t chunk = static_cast<std::size_t>(got);
        total += chunk;
        if (total > manifest.imageSize)
        {
            status = OtaFailure(OtaError::kDigestMismatch,
                                "release image is larger than the manifest size: '" + imagePath.string() + "'");
            return false;
        }
        if (!hasher.Update(buffer, chunk))
        {
            status = OtaFailure(OtaError::kCryptoError, "SHA-256 update failed while verifying the release image");
            return false;
        }
    }
    if (total != manifest.imageSize)
    {
        status =
            OtaFailure(OtaError::kDigestMismatch, "release image size differs from the manifest: '" + imagePath.string() + "'");
        return false;
    }
    std::array<std::uint8_t, kOtaSha256Bytes> digest{};
    if (!hasher.Final(&digest) || digest != manifest.sha256)
    {
        status =
            OtaFailure(OtaError::kDigestMismatch, "release image SHA-256 differs from the manifest: '" + imagePath.string() + "'");
        return false;
    }
    return true;
}

bool SweepIncompleteReleases(const fs::path & releasesDir, const std::string & currentId, const std::string & previousId,
                             OtaStatus & status)
{
    std::error_code ec;
    fs::directory_iterator it(releasesDir, ec);
    if (ec)
    {
        status = OtaFailure(OtaError::kIoError, "cannot read releases directory '" + releasesDir.string() + "': " + ec.message());
        return false;
    }
    const fs::directory_iterator end;
    std::vector<fs::path> victims;
    while (it != end)
    {
        const fs::directory_entry entry = *it;
        it.increment(ec);
        if (ec)
        {
            status = OtaFailure(OtaError::kIoError,
                                "cannot enumerate releases directory '" + releasesDir.string() + "': " + ec.message());
            return false;
        }
        const std::string name = entry.path().filename().string();
        if (!currentId.empty() && name == currentId)
        {
            continue;
        }
        if (!previousId.empty() && name == previousId)
        {
            continue;
        }
        std::error_code statEc;
        const fs::file_status state = entry.symlink_status(statEc);
        if (statEc)
        {
            continue;
        }
        if (state.type() == fs::file_type::directory)
        {
            std::error_code existsEc;
            if (!fs::exists(entry.path() / kCompleteMarkerName, existsEc) || existsEc)
            {
                victims.push_back(entry.path());
            }
        }
        else if (state.type() == fs::file_type::regular || state.type() == fs::file_type::symlink)
        {
            // Stray file/symlink directly under releases/: not a release.
            victims.push_back(entry.path());
        }
    }
    for (const fs::path & victim : victims)
    {
        fs::remove_all(victim, ec);
        if (ec)
        {
            status = OtaFailure(OtaError::kIoError, "cannot remove '" + victim.string() + "': " + ec.message());
            return false;
        }
    }
    if (!victims.empty())
    {
        return SyncDirectory(releasesDir, status);
    }
    return true;
}

} // namespace

std::string MakeOtaReleaseId(const OtaManifest & manifest)
{
    return manifest.version + "-" + OtaHexEncode(manifest.sha256.data(), 8);
}

bool IsValidOtaReleaseId(std::string_view releaseId)
{
    if (releaseId.empty() || releaseId.size() > kMaxReleaseIdSize)
    {
        return false;
    }
    if (releaseId == "." || releaseId == "..")
    {
        return false;
    }
    for (const char c : releaseId)
    {
        if (!IsAllowedIdChar(static_cast<unsigned char>(c)))
        {
            return false;
        }
    }
    return true;
}

OtaInstaller::OtaInstaller(std::string rootDirectory, OtaInstallerOptions options) :
    mRootDirectory(std::move(rootDirectory)), mOptions(std::move(options))
{}

void OtaInstaller::SetFaultHookForTest(std::function<void(OtaFaultPoint)> hook)
{
    mFaultHook = std::move(hook);
}

void OtaInstaller::Fault(OtaFaultPoint point) const
{
    if (mFaultHook)
    {
        mFaultHook(point);
    }
}

std::string OtaInstaller::ReleaseDirectory(const std::string & releaseId) const
{
    return (fs::path(mRootDirectory) / kReleasesDirectoryName / releaseId).string();
}

std::string OtaInstaller::ImagePath(const std::string & releaseId) const
{
    return (fs::path(ReleaseDirectory(releaseId)) / mOptions.imageName).string();
}

std::optional<std::string> OtaInstaller::CurrentRelease() const
{
    const ReleaseLink link = ReadReleaseLink(fs::path(mRootDirectory) / kCurrentLinkName);
    if (!link.valid)
    {
        return std::nullopt;
    }
    return link.id;
}

std::optional<std::string> OtaInstaller::PreviousRelease() const
{
    const ReleaseLink link = ReadReleaseLink(fs::path(mRootDirectory) / kPreviousLinkName);
    if (!link.valid)
    {
        return std::nullopt;
    }
    return link.id;
}

bool OtaInstaller::Stage(const OtaManifest & manifest, const OtaImageReader & reader, OtaStagedRelease * stagedOut,
                         OtaStatus * statusOut)
{
    OtaStatus status;
    const auto finish = [&](bool ok) {
        if (statusOut != nullptr)
        {
            *statusOut = status;
        }
        return ok;

        if (ok) { DXH_LOG_INFO("ota: Stage succeeded"); } else { DXH_LOG_ERROR("ota: Stage failed (code=%u): %s", static_cast<unsigned>(status.code), status.detail.c_str()); }
    };

    if (!ValidateOptions(mRootDirectory, mOptions, status))
    {
        return finish(false);
    }
    if (!ValidateOtaManifest(manifest, &status))
    {
        return finish(false);
    }
    if (!reader)
    {
        status = OtaFailure(OtaError::kInvalidArgument, "Stage: image reader is empty");
        return finish(false);
    }
    if (manifest.imageSize > mOptions.maxImageBytes)
    {
        status = OtaFailure(OtaError::kImageTooLarge,
                            "manifest size " + std::to_string(manifest.imageSize) + " exceeds maxImageBytes " +
                                std::to_string(mOptions.maxImageBytes));
        return finish(false);
    }
    const OtaManifestVerification verification = VerifyOtaManifestSignature(manifest, mOptions.trust);
    if (!verification.Ok())
    {
        status = verification.status;
        return finish(false);
    }
    if (!EnsureLayout(mRootDirectory, status))
    {
        return finish(false);
    }

    const fs::path root(mRootDirectory);
    const fs::path releasesDir  = root / kReleasesDirectoryName;
    const fs::path stagingDir   = root / kStagingDirectoryName;
    const std::string releaseId = MakeOtaReleaseId(manifest);
    const fs::path releaseDir   = releasesDir / releaseId;
    const fs::path imagePath    = releaseDir / mOptions.imageName;

    const ReleaseInspection existing = InspectRelease(releaseDir, mOptions.imageName);
    if (existing.directory && existing.complete)
    {
        if (existing.bad)
        {
            status = OtaFailure(OtaError::kReleaseIsBad, "release '" + releaseId + "' was marked bad; refusing to re-stage it");
            return finish(false);
        }
        if (!existing.image)
        {
            status = OtaFailure(OtaError::kReleaseIncomplete, "release '" + releaseId + "' is complete but its image is missing");
            return finish(false);
        }
        std::string stored;
        if (!ReadFileLimited(releaseDir / kManifestFileName, kMaxManifestSize, &stored, status))
        {
            return finish(false);
        }
        if (stored != SerializeOtaManifest(manifest))
        {
            status = OtaFailure(OtaError::kInvalidLayout, "existing release '" + releaseId + "' has a different manifest");
            return finish(false);
        }
        if (stagedOut != nullptr)
        {
            stagedOut->releaseId         = releaseId;
            stagedOut->reused            = true;
            stagedOut->signatureVerified = verification.signatureVerified;
        }
        status = OtaOk();
        return finish(true);
    }

    if (PathExists(releaseDir))
    {
        if (ReleaseIdIsReferenced(root, releaseId))
        {
            status = OtaFailure(OtaError::kInvalidLayout, "release '" + releaseId + "' is referenced but not complete");
            return finish(false);
        }
        std::error_code removeEc;
        fs::remove_all(releaseDir, removeEc);
        if (removeEc)
        {
            status = OtaFailure(OtaError::kIoError,
                                "cannot remove incomplete release '" + releaseDir.string() + "': " + removeEc.message());
            return finish(false);
        }
    }

    // Open a private staging file on the same filesystem: opening here never
    // touches the current release or its running image.
    fs::path stagingPath;
    FileDescriptor stagingFile;
    for (int attempt = 0; attempt < 8 && stagingFile.Get() < 0; ++attempt)
    {
        stagingPath       = MakeTempPath(stagingDir, releaseId + kStagePartSuffix);
        const int created = ::open(stagingPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (created >= 0)
        {
            stagingFile.Reset(created);
            break;
        }
        if (errno != EEXIST)
        {
            status = IoFailure("cannot create staging file", stagingPath, errno);
            return finish(false);
        }
    }
    if (stagingFile.Get() < 0)
    {
        status = OtaFailure(OtaError::kIoError, "could not create a unique staging file in '" + stagingDir.string() + "'");
        return finish(false);
    }

    bool releaseCreated = false;
    // Ordinary failures clean up only what this call created.  A fault-injected
    // "power loss" is a process exit, so this lambda is never part of that path.
    const auto abort = [&](OtaError code, std::string detail) -> bool {
        stagingFile.Reset();
        std::error_code cleanupEc;
        if (releaseCreated)
        {
            fs::remove_all(releaseDir, cleanupEc);
        }
        if (!stagingPath.empty())
        {
            fs::remove(stagingPath, cleanupEc);
        }
        status = OtaFailure(code, std::move(detail));
        return finish(false);
    };

    OtaSha256Hasher hasher;
    std::uint8_t buffer[kCopyBufferSize];
    std::uint64_t total = 0;
    while (true)
    {
        std::size_t got = 0;
        if (!reader(buffer, sizeof(buffer), &got))
        {
            return abort(OtaError::kSourceReadFailed, "image reader reported a read error");
        }
        if (got > sizeof(buffer))
        {
            return abort(OtaError::kSourceReadFailed, "image reader returned more bytes than its buffer holds");
        }
        if (got == 0)
        {
            break;
        }
        if (got > manifest.imageSize - total)
        {
            return abort(OtaError::kImageTrailingData,
                         "image stream continues past the manifest size " + std::to_string(manifest.imageSize));
        }
        total += got;
        if (!hasher.Update(buffer, got))
        {
            return abort(OtaError::kCryptoError, "SHA-256 update failed while staging the image");
        }
        if (!WriteAll(stagingFile.Get(), buffer, got, status))
        {
            return abort(status.code, status.detail);
        }
    }
    if (total < manifest.imageSize)
    {
        return abort(OtaError::kImageTruncated,
                     "image stream ended after " + std::to_string(total) + " of " + std::to_string(manifest.imageSize) + " bytes");
    }
    if (!SyncDescriptor(stagingFile.Get(), stagingPath, status))
    {
        return abort(status.code, status.detail);
    }
    if (::fchmod(stagingFile.Get(), 0755) != 0)
    {
        return abort(OtaError::kIoError, "cannot mark the staged image executable: " + std::string(std::strerror(errno)));
    }
    stagingFile.Reset();
    Fault(OtaFaultPoint::kStageFileSynced);

    std::array<std::uint8_t, kOtaSha256Bytes> digest{};
    if (!hasher.Final(&digest))
    {
        return abort(OtaError::kCryptoError, "SHA-256 finalization failed while staging the image");
    }
    if (digest != manifest.sha256)
    {
        return abort(OtaError::kDigestMismatch,
                     "staged image SHA-256 " + OtaHexEncode(digest.data(), digest.size()) + " differs from the manifest");
    }

    std::error_code ec;
    if (fs::create_directory(releaseDir, ec) && !ec)
    {
        releaseCreated = true;
    }
    else
    {
        return abort(OtaError::kIoError, "cannot create release directory '" + releaseDir.string() + "': " + ec.message());
    }

    fs::rename(stagingPath, imagePath, ec);
    if (ec)
    {
        return abort(OtaError::kIoError, "cannot move the staged image into '" + imagePath.string() + "': " + ec.message());
    }
    if (!SyncDirectory(releaseDir, status) || !SyncDirectory(stagingDir, status))
    {
        return abort(status.code, status.detail);
    }
    Fault(OtaFaultPoint::kStageReleaseImagePlaced);

    if (!WriteFileAtomic(releaseDir / kManifestFileName, SerializeOtaManifest(manifest), 0644, status))
    {
        return abort(status.code, status.detail);
    }
    Fault(OtaFaultPoint::kStageReleaseManifestWritten);

    if (!CreateMarker(releaseDir / kCompleteMarkerName, status))
    {
        return abort(status.code, status.detail);
    }
    Fault(OtaFaultPoint::kStageReleaseCompleted);

    if (stagedOut != nullptr)
    {
        stagedOut->releaseId         = releaseId;
        stagedOut->reused            = false;
        stagedOut->signatureVerified = verification.signatureVerified;
    }
    status = OtaOk();
    return finish(true);
}

bool OtaInstaller::StageFile(const std::string & imagePath, const OtaManifest & manifest, OtaStagedRelease * stagedOut,
                             OtaStatus * statusOut)
{
    std::ifstream input(imagePath, std::ios::binary);
    if (!input)
    {
        if (statusOut != nullptr)
        {
            *statusOut = OtaFailure(OtaError::kSourceReadFailed, "cannot open image file '" + imagePath + "'");
        }
        return false;
    }
    const OtaImageReader reader = [&input](std::uint8_t * buffer, std::size_t capacity, std::size_t * bytesRead) {
        input.read(reinterpret_cast<char *>(buffer), static_cast<std::streamsize>(capacity));
        const std::streamsize got = input.gcount();
        if (got < 0)
        {
            *bytesRead = 0;
            return false;
        }
        *bytesRead = static_cast<std::size_t>(got);
        return !input.bad();
    };
    return Stage(manifest, reader, stagedOut, statusOut);
}

bool OtaInstaller::Activate(const std::string & releaseId, OtaStatus * statusOut)
{
    OtaStatus status;
    const auto finish = [&](bool ok) {
        if (statusOut != nullptr)
        {
            *statusOut = status;
        }
        return ok;

        if (ok) { DXH_LOG_INFO("ota: Activate succeeded"); } else { DXH_LOG_ERROR("ota: Activate failed (code=%u): %s", static_cast<unsigned>(status.code), status.detail.c_str()); }
    };

    if (!ValidateOptions(mRootDirectory, mOptions, status))
    {
        return finish(false);
    }
    if (!IsValidOtaReleaseId(releaseId))
    {
        status = OtaFailure(OtaError::kInvalidArgument, "invalid OTA release id");
        return finish(false);
    }
    if (!EnsureLayout(mRootDirectory, status))
    {
        return finish(false);
    }

    const fs::path root(mRootDirectory);
    const fs::path releaseDir    = root / kReleasesDirectoryName / releaseId;
    const fs::path imagePath     = releaseDir / mOptions.imageName;
    const ReleaseInspection info = InspectRelease(releaseDir, mOptions.imageName);
    if (!info.directory)
    {
        status = OtaFailure(OtaError::kReleaseNotFound, "release '" + releaseId + "' does not exist");
        return finish(false);
    }
    if (!info.complete || !info.image)
    {
        status = OtaFailure(OtaError::kReleaseIncomplete, "release '" + releaseId + "' is not complete");
        return finish(false);
    }
    if (info.bad)
    {
        status = OtaFailure(OtaError::kReleaseIsBad, "release '" + releaseId + "' was marked bad");
        return finish(false);
    }

    std::string manifestText;
    if (!ReadFileLimited(releaseDir / kManifestFileName, kMaxManifestSize, &manifestText, status))
    {
        return finish(false);
    }
    OtaManifest manifest;
    OtaStatus manifestStatus;
    if (!ParseOtaManifest(manifestText, &manifest, &manifestStatus))
    {
        status = OtaFailure(OtaError::kInvalidLayout, "release manifest is invalid: " + manifestStatus.detail);
        return finish(false);
    }
    if (MakeOtaReleaseId(manifest) != releaseId)
    {
        status = OtaFailure(OtaError::kInvalidLayout, "release id does not match its manifest");
        return finish(false);
    }
    const OtaManifestVerification verification = VerifyOtaManifestSignature(manifest, mOptions.trust);
    if (!verification.Ok())
    {
        status = verification.status;
        return finish(false);
    }
    if (!VerifyImageFile(imagePath, manifest, status))
    {
        return finish(false);
    }

    const ReleaseLink current  = ReadReleaseLink(root / kCurrentLinkName);
    const ReleaseLink previous = ReadReleaseLink(root / kPreviousLinkName);
    if (current.exists && !current.valid)
    {
        status = OtaFailure(OtaError::kInvalidLayout, "current symlink has an invalid target");
        return finish(false);
    }
    if (current.valid && current.id == releaseId)
    {
        status = OtaFailure(OtaError::kReleaseAlreadyActive, "release '" + releaseId + "' is already current");
        return finish(false);
    }

    if (current.valid)
    {
        if (!ReplaceReleaseLink(root, kPreviousLinkName, ReleaseLinkTarget(current.id), status))
        {
            return finish(false);
        }
        Fault(OtaFaultPoint::kActivatePreviousLinked);
    }
    else if (previous.exists)
    {
        // No current: a leftover previous pointer has no meaning.
        if (!RemoveReleaseLink(root, kPreviousLinkName, status))
        {
            return finish(false);
        }
    }

    // A new activation is a new trial: clear confirmation/boot state first.
    if (info.healthy && !RemoveMarker(releaseDir / kHealthyMarkerName, status))
    {
        return finish(false);
    }
    if (PathExists(releaseDir / kBootsFileName) && !RemoveMarker(releaseDir / kBootsFileName, status))
    {
        return finish(false);
    }
    if (!CreateMarker(releaseDir / kTrialMarkerName, status))
    {
        return finish(false);
    }
    Fault(OtaFaultPoint::kActivateTrialMarked);

    if (!ReplaceReleaseLink(root, kCurrentLinkName, ReleaseLinkTarget(releaseId), status))
    {
        return finish(false);
    }
    Fault(OtaFaultPoint::kActivateCurrentSwapped);
    status = OtaOk();
    return finish(true);
}

bool OtaInstaller::ConfirmHealthy(OtaStatus * statusOut)
{
    OtaStatus status;
    const auto finish = [&](bool ok) {
        if (statusOut != nullptr)
        {
            *statusOut = status;
        }
        return ok;

        if (ok) { DXH_LOG_INFO("ota: ConfirmHealthy succeeded"); } else { DXH_LOG_ERROR("ota: ConfirmHealthy failed (code=%u): %s", static_cast<unsigned>(status.code), status.detail.c_str()); }
    };

    if (!ValidateOptions(mRootDirectory, mOptions, status))
    {
        return finish(false);
    }
    if (!EnsureLayout(mRootDirectory, status))
    {
        return finish(false);
    }
    const fs::path root(mRootDirectory);
    const ReleaseLink current = ReadReleaseLink(root / kCurrentLinkName);
    if (!current.exists)
    {
        status = OtaFailure(OtaError::kReleaseNotFound, "no current OTA release is installed");
        return finish(false);
    }
    if (!current.valid)
    {
        status = OtaFailure(OtaError::kInvalidLayout, "current symlink has an invalid target");
        return finish(false);
    }
    const fs::path releaseDir    = root / kReleasesDirectoryName / current.id;
    const ReleaseInspection info = InspectRelease(releaseDir, mOptions.imageName);
    if (!info.directory)
    {
        status = OtaFailure(OtaError::kReleaseNotFound, "current release '" + current.id + "' does not exist");
        return finish(false);
    }
    if (!info.complete || !info.image)
    {
        status = OtaFailure(OtaError::kReleaseIncomplete, "current release '" + current.id + "' is not complete");
        return finish(false);
    }
    if (info.bad)
    {
        status = OtaFailure(OtaError::kReleaseIsBad, "current release '" + current.id + "' was marked bad");
        return finish(false);
    }

    if (!CreateMarker(releaseDir / kHealthyMarkerName, status))
    {
        return finish(false);
    }
    Fault(OtaFaultPoint::kConfirmHealthyMarked);
    if (!RemoveMarker(releaseDir / kTrialMarkerName, status) || !RemoveMarker(releaseDir / kBootsFileName, status))
    {
        return finish(false);
    }
    Fault(OtaFaultPoint::kConfirmTrialCleared);
    status = OtaOk();
    return finish(true);
}

bool OtaInstaller::Rollback(OtaStatus * statusOut)
{
    OtaStatus status;
    const auto finish = [&](bool ok) {
        if (statusOut != nullptr)
        {
            *statusOut = status;
        }
        return ok;

        if (ok) { DXH_LOG_INFO("ota: Rollback succeeded"); } else { DXH_LOG_ERROR("ota: Rollback failed (code=%u): %s", static_cast<unsigned>(status.code), status.detail.c_str()); }
    };

    if (!ValidateOptions(mRootDirectory, mOptions, status))
    {
        return finish(false);
    }
    if (!EnsureLayout(mRootDirectory, status))
    {
        return finish(false);
    }
    const fs::path root(mRootDirectory);
    const ReleaseLink current  = ReadReleaseLink(root / kCurrentLinkName);
    const ReleaseLink previous = ReadReleaseLink(root / kPreviousLinkName);
    if (!current.exists || !current.valid)
    {
        status = OtaFailure(OtaError::kReleaseNotFound, "no valid current OTA release is installed");
        return finish(false);
    }
    if (!previous.valid)
    {
        status = OtaFailure(OtaError::kNoRollbackTarget, "no previous OTA release is recorded");
        return finish(false);
    }
    if (previous.id == current.id)
    {
        status = OtaFailure(OtaError::kNoRollbackTarget, "previous points at the current release");
        return finish(false);
    }
    const fs::path previousDir           = root / kReleasesDirectoryName / previous.id;
    const ReleaseInspection previousInfo = InspectRelease(previousDir, mOptions.imageName);
    if (!previousInfo.directory)
    {
        status = OtaFailure(OtaError::kReleaseIncomplete, "previous release '" + previous.id + "' does not exist");
        return finish(false);
    }
    if (!previousInfo.complete || !previousInfo.image)
    {
        status = OtaFailure(OtaError::kReleaseIncomplete, "previous release '" + previous.id + "' is not complete");
        return finish(false);
    }
    if (previousInfo.bad)
    {
        status = OtaFailure(OtaError::kReleaseIsBad, "previous release '" + previous.id + "' was marked bad");
        return finish(false);
    }

    const fs::path currentDir = root / kReleasesDirectoryName / current.id;
    std::error_code ec;
    if (fs::is_directory(currentDir, ec))
    {
        if (!RemoveMarker(currentDir / kHealthyMarkerName, status) || !RemoveMarker(currentDir / kTrialMarkerName, status) ||
            !RemoveMarker(currentDir / kBootsFileName, status) || !CreateMarker(currentDir / kBadMarkerName, status))
        {
            return finish(false);
        }
        Fault(OtaFaultPoint::kRollbackBadMarked);
    }

    if (!ReplaceReleaseLink(root, kCurrentLinkName, ReleaseLinkTarget(previous.id), status))
    {
        return finish(false);
    }
    Fault(OtaFaultPoint::kRollbackCurrentSwapped);
    if (!RemoveReleaseLink(root, kPreviousLinkName, status))
    {
        return finish(false);
    }
    Fault(OtaFaultPoint::kRollbackPreviousRemoved);
    status = OtaOk();
    return finish(true);
}

OtaBootResult OtaInstaller::RecoverAtBoot()
{
    OtaBootResult result;
    OtaStatus status;
    const auto failed = [&](OtaStatus errorStatus) {
        result.action = OtaBootAction::kError;
        result.releaseId.clear();
        result.trialBootCount = 0;
        result.status         = std::move(errorStatus);
        DXH_LOG_ERROR("ota: boot recovery failed (code=%u): %s", static_cast<unsigned>(result.status.code),
                      result.status.detail.c_str());
        return result;
    };

    if (!ValidateOptions(mRootDirectory, mOptions, status))
    {
        return failed(status);
    }
    if (!EnsureLayout(mRootDirectory, status))
    {
        return failed(status);
    }

    const fs::path root(mRootDirectory);
    const fs::path releasesDir = root / kReleasesDirectoryName;
    const fs::path stagingDir  = root / kStagingDirectoryName;

    if (!ClearDirectoryContents(stagingDir, status))
    {
        return failed(status);
    }

    ReleaseLink current  = ReadReleaseLink(root / kCurrentLinkName);
    ReleaseLink previous = ReadReleaseLink(root / kPreviousLinkName);
    if (previous.exists && !previous.valid)
    {
        if (!RemoveReleaseLink(root, kPreviousLinkName, status))
        {
            return failed(status);
        }
        previous = ReleaseLink{};
    }
    if (current.valid && previous.valid && current.id == previous.id)
    {
        if (!RemoveReleaseLink(root, kPreviousLinkName, status))
        {
            return failed(status);
        }
        previous = ReleaseLink{};
    }

    if (!SweepIncompleteReleases(releasesDir, current.valid ? current.id : std::string(),
                                 previous.valid ? previous.id : std::string(), status))
    {
        return failed(status);
    }
    Fault(OtaFaultPoint::kBootCleanupDone);

    const auto releaseIsUsable = [&](const std::string & releaseId) {
        const ReleaseInspection info = InspectRelease(releasesDir / releaseId, mOptions.imageName);
        return info.directory && info.complete && info.image && !info.bad;
    };
    const auto restore = [&](const std::string & fallbackId, OtaBootAction action) {
        if (!ReplaceReleaseLink(root, kCurrentLinkName, ReleaseLinkTarget(fallbackId), status))
        {
            return failed(status);
        }
        if (previous.exists && !RemoveReleaseLink(root, kPreviousLinkName, status))
        {
            return failed(status);
        }
        Fault(OtaFaultPoint::kBootRestoreSwapped);
        result.action         = action;
        result.releaseId      = fallbackId;
        result.trialBootCount = 0;
        result.status         = OtaOk();
        return result;
    };

    if (!current.valid)
    {
        if (previous.valid && releaseIsUsable(previous.id))
        {
            return restore(previous.id, OtaBootAction::kRestored);
        }
        if (!current.exists && !previous.exists)
        {
            result.action = OtaBootAction::kNoRelease;
            result.status = OtaOk();
            return result;
        }
        return failed(OtaFailure(OtaError::kInvalidLayout,
                                 "current OTA symlink is missing or has an invalid target and no usable previous release exists"));
    }

    const fs::path currentDir    = releasesDir / current.id;
    const ReleaseInspection info = InspectRelease(currentDir, mOptions.imageName);
    const bool usable            = info.directory && info.complete && info.image && !info.bad;
    if (!usable)
    {
        if (previous.valid && previous.id != current.id && releaseIsUsable(previous.id))
        {
            return restore(previous.id, OtaBootAction::kRestored);
        }
        return failed(OtaFailure(OtaError::kInvalidLayout,
                                 "current release '" + current.id + "' is unusable and no usable previous release exists"));
    }

    if (info.healthy)
    {
        // Finish a crash window between writing .healthy and clearing the
        // trial state: healthy wins.
        if ((info.trial || PathExists(currentDir / kBootsFileName)) &&
            (!RemoveMarker(currentDir / kTrialMarkerName, status) || !RemoveMarker(currentDir / kBootsFileName, status)))
        {
            return failed(status);
        }
        result.action         = OtaBootAction::kBootConfirmed;
        result.releaseId      = current.id;
        result.trialBootCount = 0;
        result.status         = OtaOk();
        return result;
    }

    // Unconfirmed current: count this boot attempt before returning control.
    const int boots = ReadTrialBootCount(currentDir) + 1;
    if (!WriteFileAtomic(currentDir / kBootsFileName, std::to_string(boots) + "\n", 0644, status))
    {
        return failed(status);
    }
    Fault(OtaFaultPoint::kBootCountPersisted);
    result.trialBootCount = boots;

    if (boots > mOptions.maxTrialBoots)
    {
        if (!RemoveMarker(currentDir / kHealthyMarkerName, status) || !RemoveMarker(currentDir / kTrialMarkerName, status) ||
            !RemoveMarker(currentDir / kBootsFileName, status) || !CreateMarker(currentDir / kBadMarkerName, status))
        {
            return failed(status);
        }
        Fault(OtaFaultPoint::kRollbackBadMarked);

        if (!(previous.valid && previous.id != current.id && releaseIsUsable(previous.id)))
        {
            return failed(OtaFailure(OtaError::kNoRollbackTarget,
                                     "trial boot budget exhausted (" + std::to_string(boots) + " > " +
                                         std::to_string(mOptions.maxTrialBoots) + ") and no usable previous release exists"));
        }
        if (!ReplaceReleaseLink(root, kCurrentLinkName, ReleaseLinkTarget(previous.id), status))
        {
            return failed(status);
        }
        Fault(OtaFaultPoint::kRollbackCurrentSwapped);
        if (!RemoveReleaseLink(root, kPreviousLinkName, status))
        {
            return failed(status);
        }
        Fault(OtaFaultPoint::kRollbackPreviousRemoved);
        result.action         = OtaBootAction::kRolledBack;
        result.releaseId      = previous.id;
        result.trialBootCount = boots;
        result.status         = OtaOk();
        return result;
    }

    result.action         = OtaBootAction::kBootTrial;
    result.releaseId      = current.id;
    result.trialBootCount = boots;
    result.status         = OtaOk();
    return result;
}

} // namespace dxh::platform
