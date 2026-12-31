/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Cloud OTA package download + ZIP extraction + OtaInstaller staging and
 * activation.  See OtaCloudUpdater.h for the contract.
 */

#include "platform/OtaCloudUpdater.h"

#include "platform/Log.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include <zlib.h>

namespace dxh::platform {

namespace {

constexpr std::uint32_t kZipLocalHeaderSignature   = 0x04034b50u;
constexpr std::uint32_t kZipCentralHeaderSignature = 0x02014b50u;
constexpr std::uint32_t kZipEocdSignature          = 0x06054b50u;

std::uint32_t ReadLE16(const std::string & data, std::size_t offset)
{
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset])) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset + 1])) << 8);
}

std::uint32_t ReadLE32(const std::string & data, std::size_t offset)
{
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset])) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset + 1])) << 8) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset + 2])) << 16) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset + 3])) << 24);
}

struct ZipEntry
{
    std::string name;
    std::uint16_t method         = 0;
    std::uint32_t crc32          = 0;
    std::uint32_t compressedSize = 0;
    std::uint32_t uncompressedSize = 0;
    std::uint32_t localHeaderOffset = 0;
};

std::string BaseName(std::string_view path)
{
    const std::size_t slash = path.find_last_of("/\\");
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

bool ParseZipEntries(const std::string & zip, std::vector<ZipEntry> & entries, std::string & error)
{
    entries.clear();
    if (zip.size() < 22)
    {
        error = "ZIP is too small";
        return false;
    }
    const std::size_t maxBack = std::min<std::size_t>(zip.size() - 22, 65535);
    std::size_t eocd         = std::string::npos;
    for (std::size_t step = 0; step <= maxBack; ++step)
    {
        const std::size_t pos = zip.size() - 22 - step;
        if (ReadLE32(zip, pos) == kZipEocdSignature)
        {
            eocd = pos;
            break;
        }
    }
    if (eocd == std::string::npos)
    {
        error = "ZIP end-of-central-directory record not found";
        return false;
    }
    const std::uint32_t diskNumber     = ReadLE16(zip, eocd + 4);
    const std::uint32_t cdDisk         = ReadLE16(zip, eocd + 6);
    const std::uint32_t diskEntries    = ReadLE16(zip, eocd + 8);
    const std::uint32_t totalEntries   = ReadLE16(zip, eocd + 10);
    const std::uint32_t cdSize         = ReadLE32(zip, eocd + 12);
    const std::uint32_t cdOffset       = ReadLE32(zip, eocd + 16);
    if (diskNumber != 0 || cdDisk != 0 || diskEntries != totalEntries)
    {
        error = "multi-disk ZIP archives are not supported";
        return false;
    }
    if (totalEntries == 0xFFFFu || cdSize == 0xFFFFFFFFu || cdOffset == 0xFFFFFFFFu)
    {
        error = "ZIP64 archives are not supported";
        return false;
    }
    if (totalEntries > 10000u || cdOffset > zip.size() || cdSize > zip.size() - cdOffset)
    {
        error = "ZIP central directory is out of bounds";
        return false;
    }
    std::size_t pos = cdOffset;
    const std::size_t cdEnd = cdOffset + cdSize;
    for (std::uint32_t index = 0; index < totalEntries; ++index)
    {
        if (pos + 46 > cdEnd || ReadLE32(zip, pos) != kZipCentralHeaderSignature)
        {
            error = "ZIP central directory entry is malformed";
            return false;
        }
        const std::uint32_t flags         = ReadLE16(zip, pos + 8);
        const std::uint32_t method        = ReadLE16(zip, pos + 10);
        const std::uint32_t crc           = ReadLE32(zip, pos + 16);
        const std::uint32_t compressed    = ReadLE32(zip, pos + 20);
        const std::uint32_t uncompressed  = ReadLE32(zip, pos + 24);
        const std::uint32_t nameLength    = ReadLE16(zip, pos + 28);
        const std::uint32_t extraLength   = ReadLE16(zip, pos + 30);
        const std::uint32_t commentLength = ReadLE16(zip, pos + 32);
        const std::uint32_t diskStart     = ReadLE16(zip, pos + 34);
        const std::uint32_t localOffset   = ReadLE32(zip, pos + 42);
        if ((flags & 1u) != 0u)
        {
            error = "encrypted ZIP entries are not supported";
            return false;
        }
        if (method != 0u && method != 8u)
        {
            error = "unsupported ZIP compression method " + std::to_string(method);
            return false;
        }
        if (compressed == 0xFFFFFFFFu || uncompressed == 0xFFFFFFFFu || localOffset == 0xFFFFFFFFu)
        {
            error = "ZIP64 entries are not supported";
            return false;
        }
        if (diskStart != 0u)
        {
            error = "multi-disk ZIP entries are not supported";
            return false;
        }
        if (pos + 46 + nameLength + extraLength + commentLength > cdEnd)
        {
            error = "ZIP central directory entry name is truncated";
            return false;
        }
        ZipEntry entry;
        entry.name               = zip.substr(pos + 46, nameLength);
        entry.method             = static_cast<std::uint16_t>(method);
        entry.crc32              = crc;
        entry.compressedSize     = compressed;
        entry.uncompressedSize   = uncompressed;
        entry.localHeaderOffset  = localOffset;
        entries.push_back(std::move(entry));
        pos += 46 + nameLength + extraLength + commentLength;
    }
    return true;
}

bool ExtractZipEntry(const std::string & zip, const ZipEntry & entry, std::size_t maxBytes, std::string & out,
                     std::string & error)
{
    out.clear();
    if (entry.uncompressedSize > maxBytes)
    {
        error = "ZIP entry '" + entry.name + "' exceeds the image size limit";
        return false;
    }
    if (entry.localHeaderOffset > zip.size() || zip.size() - entry.localHeaderOffset < 30 ||
        ReadLE32(zip, entry.localHeaderOffset) != kZipLocalHeaderSignature)
    {
        error = "ZIP local header for '" + entry.name + "' is malformed";
        return false;
    }
    const std::size_t nameLength  = ReadLE16(zip, entry.localHeaderOffset + 26);
    const std::size_t extraLength = ReadLE16(zip, entry.localHeaderOffset + 28);
    const std::size_t dataOffset  = static_cast<std::size_t>(entry.localHeaderOffset) + 30 + nameLength + extraLength;
    if (dataOffset > zip.size() || entry.compressedSize > zip.size() - dataOffset)
    {
        error = "ZIP entry '" + entry.name + "' data is truncated";
        return false;
    }
    const char * data = zip.data() + dataOffset;

    if (entry.method == 0u)
    {
        if (entry.compressedSize != entry.uncompressedSize)
        {
            error = "stored ZIP entry '" + entry.name + "' has inconsistent sizes";
            return false;
        }
        out.assign(data, entry.compressedSize);
    }
    else
    {
        if (entry.uncompressedSize == 0)
        {
            out.clear();
        }
        else
        {
            std::string decompressed;
            decompressed.resize(entry.uncompressedSize);
            z_stream stream{};
            if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
            {
                error = "zlib inflate initialization failed";
                return false;
            }
            stream.next_in   = reinterpret_cast<Bytef *>(const_cast<char *>(data));
            stream.avail_in  = static_cast<uInt>(entry.compressedSize);
            stream.next_out  = reinterpret_cast<Bytef *>(&decompressed[0]);
            stream.avail_out = static_cast<uInt>(decompressed.size());
            const int rc     = inflate(&stream, Z_FINISH);
            const uLong produced = stream.total_out;
            inflateEnd(&stream);
            if (rc != Z_STREAM_END || produced != entry.uncompressedSize)
            {
                error = "ZIP entry '" + entry.name + "' deflate stream is invalid";
                return false;
            }
            out = std::move(decompressed);
        }
    }

    uLong crc = crc32(0L, Z_NULL, 0);
    if (!out.empty())
    {
        crc = crc32(crc, reinterpret_cast<const Bytef *>(out.data()), static_cast<uInt>(out.size()));
    }
    if (static_cast<std::uint32_t>(crc) != entry.crc32)
    {
        error = "ZIP entry '" + entry.name + "' CRC mismatch";
        out.clear();
        return false;
    }
    return true;
}

} // namespace

duwi::HttpOptions OtaCloudDefaultHttpOptions()
{
    duwi::HttpOptions options;
    options.connectTimeout    = std::chrono::seconds(10);
    options.writeTimeout      = std::chrono::seconds(30);
    options.readTimeout       = std::chrono::seconds(60);
    options.totalTimeout      = std::chrono::seconds(180);
    options.maxResponseBodyBytes = kOtaCloudDefaultMaxPackageBytes;
    return options;
}

OtaCloudUpgradeResult DownloadAndInstallOtaPackage(const OtaCloudUpgradeOptions & options)
{
    OtaCloudUpgradeResult result;
    const auto report = [&options](int percent) {
        if (options.onProgress)
        {
            options.onProgress(percent);
        }
    };
    const auto fail = [&report](std::string message) {
        OtaCloudUpgradeResult failed;
        failed.ok       = false;
        failed.progress = -1;
        failed.error    = std::move(message);
        DXH_LOG_ERROR("ota: cloud upgrade failed: %s", failed.error.c_str());
        report(-1);
        return failed;
    };

    if (options.otaRoot.empty())
    {
        return fail("OTA root directory is not configured (DXH_OTA_ROOT)");
    }
    if (options.url.empty())
    {
        return fail("OTA package URL is empty");
    }
    if (options.version.empty())
    {
        return fail("OTA version is empty");
    }
    if (options.maxPackageBytes == 0)
    {
        return fail("OTA maxPackageBytes must be positive");
    }

    duwi::HttpOptions http = options.http;
    http.maxResponseBodyBytes = options.maxPackageBytes;
    duwi::HttpRequest request;
    request.method = "GET";
    request.url    = options.url;
    duwi::HttpResult response;
    if (options.transport)
    {
        response = options.transport(request);
    }
    else
    {
        duwi::HttpClient client(http);
        response = client.Send(request);
    }
    if (!response.ok())
    {
        return fail("OTA download failed: " + response.error.ToString());
    }
    if (response.response.statusCode != 200)
    {
        return fail("OTA download returned HTTP " + std::to_string(response.response.statusCode));
    }
    const std::string & body = response.response.body;
    if (body.empty())
    {
        return fail("OTA package is empty");
    }
    if (body.size() > options.maxPackageBytes)
    {
        return fail("OTA package exceeds maxPackageBytes");
    }
    report(10);

    OtaInstallerOptions installerOptions;
    installerOptions.imageName = options.imageName;
    installerOptions.trust     = options.trust;

    std::string imageBytes;
    std::optional<OtaManifest> manifest;
    const bool isZip = body.size() >= 4 && ReadLE32(body, 0) == kZipLocalHeaderSignature;
    if (isZip)
    {
        std::vector<ZipEntry> entries;
        std::string error;
        if (!ParseZipEntries(body, entries, error))
        {
            return fail("OTA package is not a usable ZIP: " + error);
        }
        const ZipEntry * imageEntry    = nullptr;
        const ZipEntry * manifestEntry = nullptr;
        for (const ZipEntry & entry : entries)
        {
            if (!entry.name.empty() && entry.name.back() == '/')
            {
                continue;
            }
            const std::string base = BaseName(entry.name);
            if (base == options.imageName && imageEntry == nullptr)
            {
                imageEntry = &entry;
            }
            else if (base == "manifest.txt" && manifestEntry == nullptr)
            {
                manifestEntry = &entry;
            }
        }
        if (imageEntry == nullptr)
        {
            return fail("OTA ZIP has no '" + options.imageName + "' entry");
        }
        if (!ExtractZipEntry(body, *imageEntry, installerOptions.maxImageBytes, imageBytes, error))
        {
            return fail("OTA ZIP extraction failed: " + error);
        }
        if (manifestEntry != nullptr)
        {
            std::string manifestText;
            if (!ExtractZipEntry(body, *manifestEntry, static_cast<std::size_t>(64) * 1024u, manifestText, error))
            {
                return fail("OTA manifest extraction failed: " + error);
            }
            OtaManifest parsed;
            OtaStatus status;
            if (!ParseOtaManifest(manifestText, &parsed, &status))
            {
                return fail("OTA manifest is invalid: " + status.detail);
            }
            if (parsed.version != options.version)
            {
                return fail("OTA manifest version '" + parsed.version + "' does not match requested version '" +
                            options.version + "'");
            }
            manifest = parsed;
        }
    }
    else
    {
        if (body.size() > installerOptions.maxImageBytes)
        {
            return fail("OTA image exceeds the image size limit");
        }
        imageBytes = body;
    }
    report(50);

    if (!manifest.has_value())
    {
        OtaManifest generated;
        generated.version    = options.version;
        generated.imageSize  = imageBytes.size();
        generated.sha256     = OtaSha256(reinterpret_cast<const std::uint8_t *>(imageBytes.data()), imageBytes.size());
        generated.hasSignature = false;
        OtaStatus status;
        if (!ValidateOtaManifest(generated, &status))
        {
            return fail("OTA manifest is invalid: " + status.detail);
        }
        manifest = generated;
    }

    OtaInstaller installer(options.otaRoot, installerOptions);
    std::size_t offset = 0;
    OtaImageReader reader = [&imageBytes, &offset](std::uint8_t * buffer, std::size_t capacity, std::size_t * bytesRead) {
        *bytesRead = 0;
        if (offset >= imageBytes.size() || capacity == 0)
        {
            return true;
        }
        const std::size_t chunk = std::min(capacity, imageBytes.size() - offset);
        std::memcpy(buffer, imageBytes.data() + offset, chunk);
        offset += chunk;
        *bytesRead = chunk;
        return true;
    };
    OtaStagedRelease staged;
    OtaStatus status;
    if (!installer.Stage(*manifest, reader, &staged, &status))
    {
        return fail("OTA stage failed: " + status.detail);
    }
    report(80);
    if (!installer.Activate(staged.releaseId, &status))
    {
        return fail("OTA activate failed: " + status.detail);
    }
    report(100);

    result.ok         = true;
    result.activated  = true;
    result.releaseId  = staged.releaseId;
    result.progress   = 100;
    DXH_LOG_INFO("ota: cloud upgrade staged and activated version=%s release=%s", options.version.c_str(),
                 result.releaseId.c_str());
    return result;
}

} // namespace dxh::platform
