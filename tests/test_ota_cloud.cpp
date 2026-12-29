/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the cloud OTA worker (src/platform/OtaCloudUpdater.*)
 * and the system reboot helper (src/platform/HostPower.*):
 *   - raw image fallback, stored/deflated ZIP packages, nested image entry
 *   - optional manifest.txt (version must match), synthesized hash-only
 *     manifest otherwise, OtaInstaller Stage + Activate into a temp root
 *   - HTTP status / empty body / package limit / missing entry / CRC /
 *     manifest version mismatch errors and -1 progress
 *   - HostPower reboot hook seam
 *
 * No external network is used: the HTTP transport is injected.  Needs OpenSSL
 * (libssl+libcrypto) and zlib (-lz).
 *
 * Build: see tests/run_host_tests.sh step 32 for the full source list.
 */

#include <zlib.h>

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "platform/HostPower.h"
#include "platform/OtaCloudUpdater.h"
#include "platform/OtaInstaller.h"
#include "platform/OtaManifest.h"

namespace {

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

namespace fs = std::filesystem;

using namespace dxh::platform;

class TempDir
{
public:
    TempDir()
    {
        mPath = fs::temp_directory_path() /
            ("dxh-ota-cloud-test-" + std::to_string(static_cast<long>(::getpid())) + "-" + std::to_string(counter++));
        std::error_code ec;
        fs::remove_all(mPath, ec);
        fs::create_directories(mPath, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(mPath, ec);
    }
    TempDir(const TempDir &)             = delete;
    TempDir & operator=(const TempDir &) = delete;
    const fs::path & Path() const { return mPath; }

private:
    static inline int counter = 0;
    fs::path mPath;
};

void AppendU16(std::string & out, std::uint16_t value)
{
    out.push_back(static_cast<char>(value & 0xFFu));
    out.push_back(static_cast<char>((value >> 8) & 0xFFu));
}

void AppendU32(std::string & out, std::uint32_t value)
{
    out.push_back(static_cast<char>(value & 0xFFu));
    out.push_back(static_cast<char>((value >> 8) & 0xFFu));
    out.push_back(static_cast<char>((value >> 16) & 0xFFu));
    out.push_back(static_cast<char>((value >> 24) & 0xFFu));
}

bool RawDeflate(const std::string & input, std::string & output)
{
    z_stream stream{};
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
    {
        return false;
    }
    output.resize(deflateBound(&stream, static_cast<uLong>(input.size())));
    stream.next_in   = reinterpret_cast<Bytef *>(const_cast<char *>(input.data()));
    stream.avail_in  = static_cast<uInt>(input.size());
    stream.next_out  = reinterpret_cast<Bytef *>(&output[0]);
    stream.avail_out = static_cast<uInt>(output.size());
    const int rc     = deflate(&stream, Z_FINISH);
    const uLong total = stream.total_out;
    deflateEnd(&stream);
    output.resize(total);
    return rc == Z_STREAM_END;
}

struct ZipSpec
{
    std::string name;
    std::string data;
    bool deflate = false;
};

std::string MakeZip(const std::vector<ZipSpec> & entries)
{
    std::string output;
    struct Central
    {
        std::string name;
        std::uint16_t method = 0;
        std::uint32_t crc = 0;
        std::uint32_t compressed = 0;
        std::uint32_t uncompressed = 0;
        std::uint32_t offset = 0;
    };
    std::vector<Central> central;
    for (const ZipSpec & spec : entries)
    {
        std::string stored = spec.data;
        std::uint16_t method = 0;
        if (spec.deflate)
        {
            CHECK(RawDeflate(spec.data, stored));
            method = 8;
        }
        const uLong crcValue = spec.data.empty()
            ? crc32(0L, Z_NULL, 0)
            : crc32(crc32(0L, Z_NULL, 0), reinterpret_cast<const Bytef *>(spec.data.data()),
                    static_cast<uInt>(spec.data.size()));
        Central c;
        c.name         = spec.name;
        c.method       = method;
        c.crc          = static_cast<std::uint32_t>(crcValue);
        c.compressed   = static_cast<std::uint32_t>(stored.size());
        c.uncompressed = static_cast<std::uint32_t>(spec.data.size());
        c.offset       = static_cast<std::uint32_t>(output.size());

        AppendU32(output, 0x04034b50u);
        AppendU16(output, 20);
        AppendU16(output, 0);
        AppendU16(output, method);
        AppendU16(output, 0);
        AppendU16(output, 0);
        AppendU32(output, c.crc);
        AppendU32(output, c.compressed);
        AppendU32(output, c.uncompressed);
        AppendU16(output, static_cast<std::uint16_t>(spec.name.size()));
        AppendU16(output, 0);
        output += spec.name;
        output += stored;
        central.push_back(std::move(c));
    }
    const std::uint32_t centralOffset = static_cast<std::uint32_t>(output.size());
    for (const Central & c : central)
    {
        AppendU32(output, 0x02014b50u);
        AppendU16(output, 20);
        AppendU16(output, 20);
        AppendU16(output, 0);
        AppendU16(output, c.method);
        AppendU16(output, 0);
        AppendU16(output, 0);
        AppendU32(output, c.crc);
        AppendU32(output, c.compressed);
        AppendU32(output, c.uncompressed);
        AppendU16(output, static_cast<std::uint16_t>(c.name.size()));
        AppendU16(output, 0);
        AppendU16(output, 0);
        AppendU16(output, 0);
        AppendU16(output, 0);
        AppendU32(output, 0);
        AppendU32(output, c.offset);
        output += c.name;
    }
    const std::uint32_t centralSize = static_cast<std::uint32_t>(output.size()) - centralOffset;
    AppendU32(output, 0x06054b50u);
    AppendU16(output, 0);
    AppendU16(output, 0);
    AppendU16(output, static_cast<std::uint16_t>(central.size()));
    AppendU16(output, static_cast<std::uint16_t>(central.size()));
    AppendU32(output, centralSize);
    AppendU32(output, centralOffset);
    AppendU16(output, 0);
    return output;
}

std::optional<std::string> ReadFile(const fs::path & path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

struct TransportCapture
{
    int calls = 0;
    std::string url;
};

OtaCloudUpgradeOptions MakeOptions(const TempDir & dir, std::string version, std::string body,
                                   TransportCapture * capture = nullptr, int status = 200)
{
    OtaCloudUpgradeOptions options;
    options.otaRoot = dir.Path().string();
    options.url     = "http://fake.invalid/ota.bin";
    options.version = std::move(version);
    options.transport = [body = std::move(body), capture, status](const dxh::duwi::HttpRequest & request) {
        if (capture != nullptr)
        {
            ++capture->calls;
            capture->url = request.url;
        }
        dxh::duwi::HttpResult result;
        result.response.statusCode   = status;
        result.response.reasonPhrase = "OK";
        result.response.body         = body;
        return result;
    };
    return options;
}

void TestRawImageFallback()
{
    TempDir dir;
    std::vector<int> progress;
    TransportCapture capture;
    OtaCloudUpgradeOptions options = MakeOptions(dir, "2.0.0", "RAW-IMAGE-BYTES", &capture);
    options.onProgress             = [&progress](int value) { progress.push_back(value); };
    const OtaCloudUpgradeResult result = DownloadAndInstallOtaPackage(options);
    CHECK(result.ok);
    CHECK(result.activated);
    CHECK(!result.releaseId.empty());
    CHECK(capture.calls == 1);
    CHECK(capture.url == "http://fake.invalid/ota.bin");
    CHECK(!progress.empty() && progress.front() == 10 && progress.back() == 100);

    OtaInstaller installer(dir.Path().string());
    CHECK(installer.CurrentRelease().has_value());
    if (installer.CurrentRelease().has_value())
    {
        CHECK(*installer.CurrentRelease() == result.releaseId);
        const fs::path releaseDir = fs::path(installer.ReleaseDirectory(result.releaseId));
        const std::optional<std::string> manifestText = ReadFile(releaseDir / "manifest.txt");
        CHECK(manifestText.has_value());
        if (manifestText.has_value())
        {
            CHECK(manifestText->find("version=2.0.0") != std::string::npos);
        }
        const std::optional<std::string> image = ReadFile(releaseDir / "dxh-matter-bridge");
        CHECK(image.has_value() && *image == "RAW-IMAGE-BYTES");
    }
}

void TestZipStoredAndDeflated()
{
    TempDir dir;
    const std::string image = "ZIP-IMAGE-PAYLOAD-1234";
    std::vector<ZipSpec> entries;
    entries.push_back({ "dxh-matter-core/dxh-matter-bridge", image, false });
    entries.push_back({ "dxh-matter-core/version", "3.1.0\n", false });
    OtaCloudUpgradeOptions options = MakeOptions(dir, "3.1.0", MakeZip(entries));
    const OtaCloudUpgradeResult result = DownloadAndInstallOtaPackage(options);
    CHECK(result.ok && result.activated);
    if (result.ok)
    {
        OtaInstaller installer(dir.Path().string());
        const fs::path releaseDir = fs::path(installer.ReleaseDirectory(result.releaseId));
        const std::optional<std::string> installed = ReadFile(releaseDir / "dxh-matter-bridge");
        CHECK(installed.has_value() && *installed == image);
    }

    TempDir deflateDir;
    OtaManifest manifest;
    manifest.version   = "3.2.0";
    manifest.imageSize = image.size();
    manifest.sha256    = OtaSha256(reinterpret_cast<const std::uint8_t *>(image.data()), image.size());
    std::string manifestText;
    {
        manifestText = SerializeOtaManifest(manifest);
    }
    std::vector<ZipSpec> deflated;
    deflated.push_back({ "dxh-matter-bridge", image, true });
    deflated.push_back({ "manifest.txt", manifestText, false });
    const OtaCloudUpgradeResult deflatedResult =
        DownloadAndInstallOtaPackage(MakeOptions(deflateDir, "3.2.0", MakeZip(deflated)));
    CHECK(deflatedResult.ok && deflatedResult.activated);
    if (deflatedResult.ok)
    {
        OtaInstaller installer(deflateDir.Path().string());
        const fs::path releaseDir = fs::path(installer.ReleaseDirectory(deflatedResult.releaseId));
        const std::optional<std::string> installed = ReadFile(releaseDir / "dxh-matter-bridge");
        CHECK(installed.has_value() && *installed == image);
    }
}

void TestFailures()
{
    // Missing image entry in a valid ZIP.
    {
        TempDir dir;
        std::vector<ZipSpec> entries;
        entries.push_back({ "other.bin", "data", false });
        std::vector<int> progress;
        OtaCloudUpgradeOptions options = MakeOptions(dir, "1.0.0", MakeZip(entries));
        options.onProgress = [&progress](int value) { progress.push_back(value); };
        const OtaCloudUpgradeResult result = DownloadAndInstallOtaPackage(options);
        CHECK(!result.ok);
        CHECK(result.error.find("dxh-matter-bridge") != std::string::npos);
        CHECK(!progress.empty() && progress.back() == -1);
    }
    // Manifest version mismatch.
    {
        TempDir dir;
        OtaManifest manifest;
        manifest.version   = "9.9.9";
        manifest.imageSize = 4;
        manifest.sha256    = OtaSha256(reinterpret_cast<const std::uint8_t *>("DATA"), 4);
        std::vector<ZipSpec> entries;
        entries.push_back({ "dxh-matter-bridge", "DATA", false });
        entries.push_back({ "manifest.txt", SerializeOtaManifest(manifest), false });
        const OtaCloudUpgradeResult result = DownloadAndInstallOtaPackage(MakeOptions(dir, "1.0.0", MakeZip(entries)));
        CHECK(!result.ok);
        CHECK(result.error.find("does not match") != std::string::npos);
    }
    // HTTP error / empty body / size limit / missing root.
    {
        TempDir dir;
        const OtaCloudUpgradeResult httpError = DownloadAndInstallOtaPackage(MakeOptions(dir, "1.0.0", "body", nullptr, 500));
        CHECK(!httpError.ok);
        CHECK(httpError.error.find("HTTP 500") != std::string::npos);
        const OtaCloudUpgradeResult emptyBody = DownloadAndInstallOtaPackage(MakeOptions(dir, "1.0.0", ""));
        CHECK(!emptyBody.ok);
        CHECK(!dir.Path().string().empty());

        OtaCloudUpgradeOptions noRoot = MakeOptions(dir, "1.0.0", "RAW");
        noRoot.otaRoot.clear();
        TransportCapture capture;
        noRoot.transport = [&capture](const dxh::duwi::HttpRequest &) {
            ++capture.calls;
            return dxh::duwi::HttpResult{};
        };
        const OtaCloudUpgradeResult missingRoot = DownloadAndInstallOtaPackage(noRoot);
        CHECK(!missingRoot.ok);
        CHECK(missingRoot.error.find("DXH_OTA_ROOT") != std::string::npos);
        CHECK(capture.calls == 0);

        OtaCloudUpgradeOptions limited = MakeOptions(dir, "1.0.0", "TOO-LARGE-BODY");
        limited.maxPackageBytes        = 4;
        const OtaCloudUpgradeResult tooLarge = DownloadAndInstallOtaPackage(limited);
        CHECK(!tooLarge.ok);
    }
    // Stored ZIP CRC mismatch.
    {
        TempDir dir;
        std::vector<ZipSpec> entries;
        entries.push_back({ "dxh-matter-bridge", "GOODDATA", false });
        std::string zip = MakeZip(entries);
        const std::size_t position = zip.find("GOODDATA");
        CHECK(position != std::string::npos);
        if (position != std::string::npos)
        {
            zip[position] = 'X';
        }
        const OtaCloudUpgradeResult result = DownloadAndInstallOtaPackage(MakeOptions(dir, "1.0.0", zip));
        CHECK(!result.ok);
        CHECK(result.error.find("CRC") != std::string::npos);
    }
}

void TestHostPowerHook()
{
    SetSystemRebootHookForTest([]() -> HostPowerStatus { return HostPowerStatus{ true, std::string() }; });
    HostPowerStatus status = RequestSystemReboot();
    CHECK(status.ok);
    SetSystemRebootHookForTest([]() -> HostPowerStatus { return HostPowerStatus{ false, "injected failure" }; });
    status = RequestSystemReboot();
    CHECK(!status.ok && status.detail == "injected failure");
    SetSystemRebootHookForTest({});
}

} // namespace

int main()
{
    TestRawImageFallback();
    TestZipStoredAndDeflated();
    TestFailures();
    TestHostPowerHook();

    std::printf("OTA cloud updater tests: %d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
