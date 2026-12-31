/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Real 255-dynamic-endpoint integration harness for the DUWI Matter bridge.
 *
 * This is a host-side (macOS arm64) in-process test: it starts the real
 * connectedhomeip stack via ChipLinuxAppInit/ChipLinuxAppMainLoop, initializes
 * BridgeEndpointManager + MatterRuntime, and then drives 255 endpoints through
 * the same MatterRuntime::ApplySnapshot() -> BridgeEndpointManager::AddDevice()
 * -> emberAfSetDynamicEndpoint...() path the bridge uses.
 *
 * Attribute reads go through CodegenDataModelProvider (the code-driven data
 * model path), NOT through chip-tool or a controller session.  It is therefore
 * NOT a Gate 5 / controller / ARM acceptance result.
 *
 * Covered by this file:
 *   - 255 simultaneously active dynamic endpoints (DESIGN §4.4 CAP-01);
 *   - the 256th record is rejected by admission control without changing any
 *     existing state (allocator count / next id / PartsList unchanged);
 *   - root PartsList = aggregator + 255 dynamic = 256 entries, aggregator
 *     PartsList = 255 entries, no duplicates, no 0/2, all ids from the
 *     persistent allocator (CAP-02);
 *   - every one of the 255 endpoints: Descriptor DeviceTypeList readable,
 *     Descriptor PartsList readable, BDBI Reachable readable, BDBI UniqueID
 *     readable and equal to ToUniqueId(stableUid), EndpointUniqueID matches
 *     (CAP-04);
 *   - sampled per-profile state reads and sampled writes (Thermostat
 *     SystemMode + WindowCovering Mode) through the provider write path;
 *   - remove -> new uid gets the next monotonic id (>257, never the freed id);
 *     remove -> same uid re-added gets its original id (CAP-05);
 *   - a fresh process restores the StateStore publication rows (active + one
 *     active=false tombstone) and re-applies the snapshot: stableUid ->
 *     endpointId is identical, the tombstone uid still gets 258 when it is
 *     added later;
 *   - a mixed "heaviest supported" 255 profile set (wave5 final):
 *     55 kMultiParameterSensor (the heaviest template: 7 measurement clusters
 *     + Descriptor = 8 ember server clusters -> 9 ServerList entries with
 *     BDBI), 35 kDimmableColorTemperatureLight + 35 kColorLight (4-cluster
 *     color templates), 25 Thermostat, 15 CO2 sensor, 15+10 WindowCoveringTilt,
 *     10 Ventilation, 10 DimmableLight, 10 kOnOffGroup group records, 5 each
 *     of WindowCoveringBinary, RemoteSwitch, RemoteLight, RemoteWindow,
 *     OccupancySensor, TemperatureSensor and HumiditySensor.
 *
 * Not covered (still open): Linux ARM build/run, chip-tool / Apple Home /
 * Google controller acceptance, subscriptions/reports over a session, RSS /
 * heap / CPU / flash measurements, 24-72h soak, worst-case memory proof.
 *
 * Environment (set by tests/run_matter_capacity_integration.sh):
 *   DXH_CAPACITY_DB     path of the SQLite StateStore DB (same file for both
 *                       the "fresh" and the "restart" process)
 *   DXH_CAPACITY_PHASE  "fresh" (default) or "restart"
 */

#include <AppMain.h>

#include <access/SubjectDescriptor.h>
#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/AttributeEncodeState.h>
#include <app/AttributeValueEncoder.h>
#include <app/ConcreteAttributePath.h>
#include <app/MessageDef/AttributeDataIB.h>
#include <app/MessageDef/AttributePathIB.h>
#include <app/MessageDef/AttributeReportIB.h>
#include <app/MessageDef/AttributeReportIBs.h>
#include <app/MessageDef/ReportDataMessage.h>
#include <app/data-model-provider/OperationTypes.h>
#include <app/util/attribute-storage.h>
#include <data-model-providers/codegen/CodegenDataModelProvider.h>
#include <lib/core/CHIPError.h>
#include <lib/core/TLVReader.h>
#include <lib/core/TLVWriter.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/ReadOnlyBuffer.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/PlatformManager.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "bridge/BridgeEndpointManager.h"
#include "bridge/BridgeNodeName.h"
#include "bridge/BridgedAttributeAccess.h"
#include "bridge/BridgedDevice.h"
#include "bridge/EndpointIdAllocator.h"
#include "bridge/MatterRuntime.h"
#include "host/StateStore.h"
#include "model/DeviceTypes.h"
#include "model/EntityTypes.h"
#include "app/BridgeConfigurationManager.h"

using namespace chip;
using namespace chip::app;

namespace {

using dxh::model::ProfileId;
using dxh::model::StableUid;

int gChecks   = 0;
int gFailures = 0;
bool gScenarioDone = false;
std::string gDbPath;

void Check(bool condition, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!condition)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
        std::fflush(stderr);
    }
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)

__attribute__((format(printf, 1, 2))) void LogLine(const char * format, ...)
{
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::printf("\n");
    std::fflush(stdout);
}

// ---------------------------------------------------------------------------
// Synthetic entity dataset: 255 mixed, heaviest-first profiles.

struct MixEntry
{
    ProfileId profile;
    bool group;
    int count;
};

std::vector<MixEntry> BuildProfileMix()
{
    // wave5 final: kMultiParameterSensor is the heaviest endpoint template (7
    // measurement clusters + Descriptor = 8 ember server clusters, well past
    // the old 4-cluster static cap), so it gets the largest share of the mix.
    // The group kind (kOnOffGroup, C-10 FA group) and the wave5 kinds
    // (WindowCoveringBinary, RemoteSwitch/Light/Window) are included too.
    std::vector<MixEntry> mix = {
        { ProfileId::kMultiParameterSensor, false, 55 },
        { ProfileId::kDimmableColorTemperatureLight, false, 35 },
        { ProfileId::kColorLight, false, 35 },
        { ProfileId::kThermostat, false, 25 },
        { ProfileId::kCarbonDioxideSensor, false, 15 },
        { ProfileId::kWindowCoveringHorizontalTilt, false, 15 },
        { ProfileId::kWindowCoveringVerticalTilt, false, 10 },
        { ProfileId::kVentilation, false, 10 },
        { ProfileId::kDimmableLight, false, 10 },
        { ProfileId::kOnOffGroup, true, 10 },
        { ProfileId::kWindowCoveringBinary, false, 5 },
        { ProfileId::kRemoteSwitch, false, 5 },
        { ProfileId::kRemoteLight, false, 5 },
        { ProfileId::kRemoteWindow, false, 5 },
        { ProfileId::kOccupancySensor, false, 5 },
        { ProfileId::kTemperatureSensor, false, 5 },
        { ProfileId::kHumiditySensor, false, 5 },
    };

    int total = 0;
    for (const MixEntry & entry : mix)
    {
        total += entry.count;
        CHECK(dxh::bridge::DeviceKindForProfile(entry.profile).has_value());
    }
    CHECK(total == 255);
    return mix;
}

StableUid UidFor(uint32_t index)
{
    StableUid uid{};
    uid[0]  = 0xC8;
    uid[1]  = 0x5A;
    uid[14] = static_cast<uint8_t>((index >> 8) & 0xFF);
    uid[15] = static_cast<uint8_t>(index & 0xFF);
    return uid;
}

void FillStateForProfile(ProfileId profile, uint32_t index, dxh::model::EntityState & state)
{
    const bool on = (index % 2) == 0;
    switch (profile)
    {
    case ProfileId::kOnOffLight:
    case ProfileId::kSwitch:
    case ProfileId::kOutlet:
        state.onOff = on;
        break;
    case ProfileId::kDimmableLight:
        state.onOff             = true;
        state.brightnessPercent = 50;
        break;
    case ProfileId::kColorTemperatureOnlyLight:
        state.onOff                  = true;
        state.colorTemperatureKelvin = 2700;
        break;
    case ProfileId::kDimmableColorTemperatureLight:
        state.onOff                  = true;
        state.brightnessPercent      = 60;
        state.colorTemperatureKelvin = 3000;
        break;
    case ProfileId::kColorLight:
        state.onOff             = true;
        state.brightnessPercent = 70;
        state.color             = dxh::model::HsvColor{ 120, 50 };
        break;
    case ProfileId::kThermostat:
        state.hvacMode                = dxh::model::HvacMode::kAuto;
        state.targetTemperatureCentiC = 2200;
        state.temperatureCentiC       = 2150;
        break;
    case ProfileId::kHeater:
        state.hvacMode                = dxh::model::HvacMode::kHeat;
        state.targetTemperatureCentiC = 2000;
        state.temperatureCentiC       = 1900;
        break;
    case ProfileId::kVentilation:
        state.onOff             = true;
        state.ventilationMode   = dxh::model::VentilationMode::kAuto;
        break;
    case ProfileId::kTemperatureSensor:
        state.temperatureCentiC = 2100;
        break;
    case ProfileId::kHumiditySensor:
        state.humidityBasisPoints = 4000;
        break;
    case ProfileId::kLightSensor:
        state.illuminanceLux = 100.0;
        break;
    case ProfileId::kCarbonDioxideSensor:
        state.co2Ppm = 900.0;
        break;
    case ProfileId::kAirQualitySensor:
        state.airQuality = dxh::model::AirQualityLevel::kGood;
        break;
    case ProfileId::kOccupancySensor:
        state.occupied = true;
        break;
    case ProfileId::kMotionSensor:
        state.motionDetected = true;
        break;
    case ProfileId::kWindowCoveringPosition:
        state.liftPercent       = 40;
        state.targetLiftPercent = 40;
        state.windowMotion      = dxh::model::WindowMotion::kStopped;
        break;
    case ProfileId::kWindowCoveringHorizontalTilt:
        state.liftPercent       = 40;
        state.targetLiftPercent = 40;
        state.tiltDegrees       = 10;
        state.targetTiltDegrees = 10;
        state.windowMotion      = dxh::model::WindowMotion::kStopped;
        break;
    case ProfileId::kWindowCoveringVerticalTilt:
        state.liftPercent       = 40;
        state.targetLiftPercent = 40;
        state.tiltDegrees       = 20;
        state.targetTiltDegrees = 20;
        state.windowMotion      = dxh::model::WindowMotion::kStopped;
        break;
    case ProfileId::kOnOffGroup:
        state.onOff = on;
        break;
    case ProfileId::kMultiParameterSensor:
        // Worst case: every optional measurement cluster is populated.
        state.temperatureCentiC   = 2100;
        state.humidityBasisPoints = 4500;
        state.co2Ppm              = 900.0;
        state.tvocUgM3            = 150.0;
        state.pm25UgM3            = 12.0;
        state.pm10UgM3            = 20.0;
        state.airQuality          = dxh::model::AirQualityLevel::kGood;
        break;
    case ProfileId::kWindowCoveringBinary:
        state.windowMotion = dxh::model::WindowMotion::kStopped;
        break;
    default:
        break;
    }
}

dxh::model::EntityRecord MakeRecord(ProfileId profile, bool group, uint32_t index, uint64_t revision,
                                    const std::string & epoch)
{
    dxh::model::EntityRecord record;
    record.hostEpoch        = epoch;
    record.revision         = revision;
    record.stableUid        = UidFor(index);
    record.kind             = group ? dxh::model::EntityKind::kGroup : dxh::model::EntityKind::kDevice;
    record.sourceKey.kind   = record.kind;
    record.present          = true;
    record.name             = "CAP " + std::to_string(index);
    record.profile          = profile;
    record.profileRevision  = 1;
    record.online           = dxh::model::OnlineState::kOnline;
    record.availability     = dxh::model::Availability::kFresh;
    FillStateForProfile(profile, index, record.state);
    return record;
}

std::vector<dxh::model::EntityRecord> BuildInitialRecords(const std::string & epoch, uint64_t revision)
{
    std::vector<dxh::model::EntityRecord> records;
    records.reserve(255);
    uint32_t index = 0;
    for (const MixEntry & entry : BuildProfileMix())
    {
        for (int n = 0; n < entry.count; ++n)
        {
            records.push_back(MakeRecord(entry.profile, entry.group, index, revision, epoch));
            ++index;
        }
    }
    return records;
}

std::vector<dxh::model::EntityRecord> ActiveRecords(const std::vector<dxh::model::EntityRecord> & snapshot)
{
    std::vector<dxh::model::EntityRecord> active;
    for (const auto & record : snapshot)
    {
        if (record.present)
        {
            active.push_back(record);
        }
    }
    return active;
}

void LogProfileHistogram(const std::vector<dxh::model::EntityRecord> & records)
{
    std::map<std::string, int> counts;
    int groups = 0;
    for (const auto & record : records)
    {
        ++counts[dxh::model::ProfileName(record.profile)];
        if (record.kind == dxh::model::EntityKind::kGroup)
        {
            ++groups;
        }
    }
    std::printf("[capacity] profile mix (%zu records, %d group records):\n", records.size(), groups);
    for (const auto & item : counts)
    {
        std::printf("[capacity]   %-40s %d\n", item.first.c_str(), item.second);
    }
    std::fflush(stdout);
}

std::optional<chip::EndpointId> EndpointFor(const StableUid & uid)
{
    const auto id = dxh::bridge::BridgeEndpointManager::Instance().GetEndpointIdAllocator().Lookup(uid);
    if (!id.has_value())
    {
        return std::nullopt;
    }
    return static_cast<chip::EndpointId>(*id);
}

// ---------------------------------------------------------------------------
// Provider-level attribute read helper (mimics the SDK ReadTesting helper
// without linking SDK test-only targets).

constexpr size_t kReadBufferSize = 16 * 1024;

struct DecodedRead
{
    bool ok                  = false;
    chip::EndpointId endpoint = 0;
    chip::ClusterId cluster   = 0;
    chip::AttributeId attribute = 0;
    chip::DataVersion dataVersion = 0;
    std::vector<uint8_t> tlv;
    chip::TLV::TLVReader data;
};

bool DecodeReport(DecodedRead & out)
{
    chip::TLV::TLVReader top;
    top.Init(out.tlv.data(), out.tlv.size());
    if (top.Next() != CHIP_NO_ERROR || top.GetType() != chip::TLV::kTLVType_Structure)
    {
        return false;
    }
    chip::TLV::TLVType outer;
    if (top.EnterContainer(outer) != CHIP_NO_ERROR || top.Next() != CHIP_NO_ERROR ||
        top.GetType() != chip::TLV::kTLVType_Array)
    {
        return false;
    }
    chip::TLV::TLVType array;
    if (top.EnterContainer(array) != CHIP_NO_ERROR)
    {
        return false;
    }

    CHIP_ERROR err = CHIP_NO_ERROR;
    while ((err = top.Next()) == CHIP_NO_ERROR)
    {
        chip::TLV::TLVReader reportReader = top;
        chip::app::AttributeReportIB::Parser reportParser;
        if (reportParser.Init(reportReader) != CHIP_NO_ERROR)
        {
            return false;
        }

        chip::app::AttributeDataIB::Parser dataParser;
        if (reportParser.GetAttributeData(&dataParser) != CHIP_NO_ERROR)
        {
            continue; // attribute status report (not data): keep looking
        }

        chip::app::AttributePathIB::Parser pathParser;
        if (dataParser.GetPath(&pathParser) != CHIP_NO_ERROR)
        {
            return false;
        }
        chip::app::ConcreteDataAttributePath path;
        if (pathParser.GetConcreteAttributePath(path, chip::app::AttributePathIB::ValidateIdRanges::kNo) != CHIP_NO_ERROR)
        {
            return false;
        }

        chip::DataVersion version = 0;
        if (dataParser.GetDataVersion(&version) != CHIP_NO_ERROR)
        {
            return false;
        }
        chip::TLV::TLVReader dataReader;
        if (dataParser.GetData(&dataReader) != CHIP_NO_ERROR)
        {
            return false;
        }

        out.endpoint    = path.mEndpointId;
        out.cluster     = path.mClusterId;
        out.attribute   = path.mAttributeId;
        out.dataVersion = version;
        out.data        = dataReader; // points into out.tlv (already assigned)
        out.ok          = true;
        return true;
    }

    return false;
}

bool ReadAttribute(chip::EndpointId endpoint, chip::ClusterId cluster, chip::AttributeId attribute, DecodedRead & out)
{
    out      = DecodedRead{};
    out.tlv  = std::vector<uint8_t>();

    static uint8_t buffer[kReadBufferSize];

    chip::TLV::TLVWriter writer;
    writer.Init(buffer, sizeof(buffer));
    chip::TLV::TLVType outer;
    if (writer.StartContainer(chip::TLV::AnonymousTag(), chip::TLV::kTLVType_Structure, outer) != CHIP_NO_ERROR)
    {
        return false;
    }

    chip::app::AttributeReportIBs::Builder builder;
    if (builder.Init(&writer, static_cast<uint8_t>(chip::app::ReportDataMessage::Tag::kAttributeReportIBs)) != CHIP_NO_ERROR)
    {
        return false;
    }

    chip::Access::SubjectDescriptor subject;
    const chip::app::ConcreteAttributePath path(endpoint, cluster, attribute);
    chip::app::DataModel::ReadAttributeRequest request(path, subject);
    chip::app::AttributeValueEncoder encoder(builder, subject, path, 0, false);

    const chip::app::DataModel::ActionReturnStatus status =
        chip::app::CodegenDataModelProvider::Instance().ReadAttribute(request, encoder);
    if (!status.IsSuccess())
    {
        ChipLogError(DeviceLayer,
                     "capacity-harness: ReadAttribute(%u/%u/%u) failed: %" CHIP_ERROR_FORMAT, endpoint, cluster, attribute,
                     status.GetUnderlyingError().Format());
        return false;
    }

    builder.EndOfContainer();
    if (writer.EndContainer(outer) != CHIP_NO_ERROR || writer.Finalize() != CHIP_NO_ERROR)
    {
        return false;
    }
    out.tlv.assign(buffer, buffer + writer.GetLengthWritten());
    if (!DecodeReport(out))
    {
        return false;
    }
    return out.endpoint == endpoint && out.cluster == cluster && out.attribute == attribute;
}

bool DecodeBool(const DecodedRead & read, bool & value)
{
    chip::TLV::TLVReader reader = read.data;
    return reader.Get(value) == CHIP_NO_ERROR;
}

bool DecodeUint8(const DecodedRead & read, uint8_t & value)
{
    chip::TLV::TLVReader reader = read.data;
    return reader.Get(value) == CHIP_NO_ERROR;
}

bool DecodeUint16(const DecodedRead & read, uint16_t & value)
{
    chip::TLV::TLVReader reader = read.data;
    return reader.Get(value) == CHIP_NO_ERROR;
}

bool DecodeInt16(const DecodedRead & read, int16_t & value)
{
    chip::TLV::TLVReader reader = read.data;
    return reader.Get(value) == CHIP_NO_ERROR;
}

bool DecodeFloat(const DecodedRead & read, float & value)
{
    chip::TLV::TLVReader reader = read.data;
    return reader.Get(value) == CHIP_NO_ERROR;
}

bool DecodeString(const DecodedRead & read, std::string & value)
{
    chip::TLV::TLVReader reader = read.data;
    chip::CharSpan span;
    if (reader.Get(span) != CHIP_NO_ERROR)
    {
        return false;
    }
    value.assign(span.data(), span.size());
    return true;
}

bool DecodeUint16List(const DecodedRead & read, std::vector<uint16_t> & values)
{
    chip::TLV::TLVReader reader = read.data;
    if (reader.GetType() != chip::TLV::kTLVType_Array)
    {
        return false;
    }
    chip::TLV::TLVType array;
    if (reader.EnterContainer(array) != CHIP_NO_ERROR)
    {
        return false;
    }
    CHIP_ERROR err = CHIP_NO_ERROR;
    while ((err = reader.Next()) == CHIP_NO_ERROR)
    {
        uint16_t value = 0;
        if (reader.Get(value) != CHIP_NO_ERROR)
        {
            return false;
        }
        values.push_back(value);
    }
    if (err != CHIP_END_OF_TLV)
    {
        return false;
    }
    return reader.ExitContainer(array) == CHIP_NO_ERROR;
}

bool DecodeArrayCount(const DecodedRead & read, size_t & count)
{
    chip::TLV::TLVReader reader = read.data;
    if (reader.GetType() != chip::TLV::kTLVType_Array)
    {
        return false;
    }
    chip::TLV::TLVType array;
    if (reader.EnterContainer(array) != CHIP_NO_ERROR)
    {
        return false;
    }
    count = 0;
    CHIP_ERROR err = CHIP_NO_ERROR;
    while ((err = reader.Next()) == CHIP_NO_ERROR)
    {
        ++count;
    }
    if (err != CHIP_END_OF_TLV)
    {
        return false;
    }
    return reader.ExitContainer(array) == CHIP_NO_ERROR;
}

// ---------------------------------------------------------------------------
// Small typed read wrappers used by the sampled checks.

bool ReadBool(chip::EndpointId ep, chip::ClusterId cluster, chip::AttributeId attribute, bool & value)
{
    DecodedRead read;
    return ReadAttribute(ep, cluster, attribute, read) && DecodeBool(read, value);
}

bool ReadUint8(chip::EndpointId ep, chip::ClusterId cluster, chip::AttributeId attribute, uint8_t & value)
{
    DecodedRead read;
    return ReadAttribute(ep, cluster, attribute, read) && DecodeUint8(read, value);
}

bool ReadUint16(chip::EndpointId ep, chip::ClusterId cluster, chip::AttributeId attribute, uint16_t & value)
{
    DecodedRead read;
    return ReadAttribute(ep, cluster, attribute, read) && DecodeUint16(read, value);
}

bool ReadInt16(chip::EndpointId ep, chip::ClusterId cluster, chip::AttributeId attribute, int16_t & value)
{
    DecodedRead read;
    return ReadAttribute(ep, cluster, attribute, read) && DecodeInt16(read, value);
}

bool ReadFloat(chip::EndpointId ep, chip::ClusterId cluster, chip::AttributeId attribute, float & value)
{
    DecodedRead read;
    return ReadAttribute(ep, cluster, attribute, read) && DecodeFloat(read, value);
}

bool ReadNodeLabel(std::string & label)
{
    DecodedRead read;
    label.clear();
    return ReadAttribute(0, Clusters::BasicInformation::Id, Clusters::BasicInformation::Attributes::NodeLabel::Id, read) &&
        DecodeString(read, label);
}

// ---------------------------------------------------------------------------
// EP0 node name: factory default "DUWI Bridge <host short code>", seeded only
// while no NodeLabel is stored.

void CheckBridgeNodeLabelSeed()
{
    std::string label;

    // No stored label yet, and no short code: nothing is seeded.
    CHECK(ReadNodeLabel(label));
    CHECK(label.empty());
    CHECK(dxh::bridge::SeedBridgeNodeLabel("") == dxh::bridge::NodeLabelSeedResult::kInvalidShortCode);
    CHECK(ReadNodeLabel(label));
    CHECK(label.empty());

    // First seed wins: "DUWI Bridge " + the host short code.
    CHECK(dxh::bridge::SeedBridgeNodeLabel("57515651") == dxh::bridge::NodeLabelSeedResult::kSeeded);
    CHECK(ReadNodeLabel(label));
    CHECK(label == "DUWI Bridge 57515651");

    // A later seed, even with another code, never overwrites the stored name.
    CHECK(dxh::bridge::SeedBridgeNodeLabel("99999999") == dxh::bridge::NodeLabelSeedResult::kKeptExisting);
    CHECK(ReadNodeLabel(label));
    CHECK(label == "DUWI Bridge 57515651");
}

// Commissioning discovery name: the DNS-SD "DN" record controllers show in
// their accessory search list before commissioning.
void CheckCommissionableDeviceName()
{
    CHECK(dxh::bridge::BuildBridgeDisplayName("57515651") == "DUWI Bridge 57515651");
    CHECK(dxh::bridge::BuildBridgeDisplayName("").empty());

    // DN is not advertised before the install.
    CHECK(!DeviceLayer::ConfigurationMgr().IsCommissionableDeviceNameEnabled());

    dxh::platform::InstallCommissionableDeviceName(dxh::bridge::BuildBridgeDisplayName("57515651"));
    CHECK(DeviceLayer::ConfigurationMgr().IsCommissionableDeviceNameEnabled());
    char buffer[33] = {};
    CHECK(DeviceLayer::ConfigurationMgr().GetCommissionableDeviceName(buffer, sizeof(buffer)) == CHIP_NO_ERROR);
    CHECK(std::strcmp(buffer, "DUWI Bridge 57515651") == 0);

    // A buffer that cannot hold the name is rejected instead of truncated.
    char small[8] = {};
    CHECK(DeviceLayer::ConfigurationMgr().GetCommissionableDeviceName(small, sizeof(small)) == CHIP_ERROR_BUFFER_TOO_SMALL);

    // An empty name leaves DN disabled.
    dxh::platform::InstallCommissionableDeviceName("");
    CHECK(!DeviceLayer::ConfigurationMgr().IsCommissionableDeviceNameEnabled());
    CHECK(DeviceLayer::ConfigurationMgr().GetCommissionableDeviceName(buffer, sizeof(buffer)) == CHIP_ERROR_NOT_IMPLEMENTED);
}

// ---------------------------------------------------------------------------
// Endpoint universe / PartsList / Descriptor / BDBI checks.

struct ExpectedSet
{
    std::set<chip::EndpointId> ids;
    bool complete = true;
};

ExpectedSet ExpectedDynamicIds(const std::vector<dxh::model::EntityRecord> & activeRecords)
{
    ExpectedSet expected;
    for (const auto & record : activeRecords)
    {
        const auto id = EndpointFor(record.stableUid);
        if (!id.has_value())
        {
            expected.complete = false;
            continue;
        }
        expected.ids.insert(*id);
    }
    return expected;
}

void CheckEndpointUniverse(const std::vector<dxh::model::EntityRecord> & activeRecords, const char * label)
{
    auto & provider = chip::app::CodegenDataModelProvider::Instance();
    const ExpectedSet expected = ExpectedDynamicIds(activeRecords);
    CHECK(expected.complete);
    CHECK(expected.ids.size() == activeRecords.size());

    auto endpoints = provider.EndpointsIgnoreError();
    size_t total   = 0;
    std::set<chip::EndpointId> providerIds;
    for (const auto & entry : endpoints)
    {
        ++total;
        providerIds.insert(entry.id);
    }

    std::set<chip::EndpointId> wanted = expected.ids;
    wanted.insert(0);
    wanted.insert(1);

    CHECK(total == expected.ids.size() + 2);
    CHECK(providerIds == wanted);
    CHECK(providerIds.count(2) == 0);
    CHECK(providerIds.count(0) == 1);
    CHECK(providerIds.count(1) == 1);

    // The code-driven Descriptor reads EndpointUniqueID from
    // provider.EndpointUniqueID(); verify the endpoint's identity for all 255.
    size_t uniqueIdOk = 0;
    for (const auto & record : activeRecords)
    {
        const auto id = EndpointFor(record.stableUid);
        if (!id.has_value())
        {
            continue;
        }
        char buffer[33] = {};
        chip::MutableCharSpan span(buffer, sizeof(buffer) - 1);
        if (provider.EndpointUniqueID(*id, span) == CHIP_NO_ERROR &&
            std::string(span.data(), span.size()) == dxh::model::ToUniqueId(record.stableUid))
        {
            ++uniqueIdOk;
        }
    }
    CHECK(uniqueIdOk == activeRecords.size());

    ChipLogProgress(DeviceLayer, "capacity-harness [%s]: provider endpoints=%zu dynamic=%zu (expected %zu)", label, total,
                    expected.ids.size(), activeRecords.size());
}

void CheckPartsLists(const std::vector<dxh::model::EntityRecord> & activeRecords, const char * label)
{
    const ExpectedSet expected = ExpectedDynamicIds(activeRecords);
    CHECK(expected.complete);

    // --- root endpoint 0: aggregator 1 + all dynamic endpoints = 256 entries ---
    DecodedRead rootRead;
    CHECK(ReadAttribute(0, Clusters::Descriptor::Id, Clusters::Descriptor::Attributes::PartsList::Id, rootRead));
    CHECK(rootRead.cluster == Clusters::Descriptor::Id);
    std::vector<uint16_t> rootList;
    CHECK(rootRead.ok && DecodeUint16List(rootRead, rootList));
    std::set<uint16_t> rootSet(rootList.begin(), rootList.end());

    CHECK(rootList.size() == expected.ids.size() + 1);
    CHECK(rootSet.size() == rootList.size()); // no duplicate
    CHECK(rootSet.count(1) == 1);
    CHECK(rootSet.count(0) == 0);
    CHECK(rootSet.count(2) == 0);
    for (const uint16_t id : expected.ids)
    {
        CHECK(rootSet.count(id) == 1);
    }
    CHECK(rootSet.size() == expected.ids.size() + 1);

    // --- aggregator endpoint 1: exactly the 255 dynamic endpoints ---
    DecodedRead aggRead;
    CHECK(ReadAttribute(1, Clusters::Descriptor::Id, Clusters::Descriptor::Attributes::PartsList::Id, aggRead));
    std::vector<uint16_t> aggList;
    CHECK(aggRead.ok && DecodeUint16List(aggRead, aggList));
    std::set<uint16_t> aggSet(aggList.begin(), aggList.end());
    CHECK(aggList.size() == expected.ids.size());
    CHECK(aggSet.size() == aggList.size());
    CHECK(aggSet.count(0) == 0);
    CHECK(aggSet.count(2) == 0);
    for (const uint16_t id : expected.ids)
    {
        CHECK(aggSet.count(id) == 1);
    }

    // The root list is exactly {aggregator} union the aggregator list.
    std::set<uint16_t> unionSet = aggSet;
    unionSet.insert(1);
    CHECK(unionSet == rootSet);

    ChipLogProgress(DeviceLayer,
                    "capacity-harness [%s]: PartsList root=%zu entries (TLV %zu bytes), aggregator=%zu entries (TLV %zu "
                    "bytes)",
                    label, rootList.size(), rootRead.tlv.size(), aggList.size(), aggRead.tlv.size());

    // The full-capacity root list must not have been truncated at the old
    // 254-byte ember metadata limit: 255 dynamic ids + aggregator is ~512 raw bytes.
    if (expected.ids.size() == 255)
    {
        CHECK(rootRead.tlv.size() > 512);
        CHECK(aggRead.tlv.size() > 510);
    }
}

void CheckAllDescriptorAndBdbi(const std::vector<dxh::model::EntityRecord> & activeRecords, const char * label)
{
    size_t deviceTypeListOk = 0;
    size_t partsListOk      = 0;
    size_t reachableOk      = 0;
    size_t uniqueIdOk       = 0;
    size_t serverListOk     = 0;
    size_t serverClusterTotal = 0;
    size_t serverClusterMax   = 0;

    for (const auto & record : activeRecords)
    {
        const auto id = EndpointFor(record.stableUid);
        if (!id.has_value())
        {
            continue;
        }
        const chip::EndpointId ep = *id;
        DecodedRead read;

        // Descriptor DeviceTypeList: non-empty list of device type structs.
        if (ReadAttribute(ep, Clusters::Descriptor::Id, Clusters::Descriptor::Attributes::DeviceTypeList::Id, read))
        {
            size_t count = 0;
            if (DecodeArrayCount(read, count) && count >= 1)
            {
                ++deviceTypeListOk;
            }
        }

        // Descriptor PartsList: readable; a bridged leaf has an empty list.
        if (ReadAttribute(ep, Clusters::Descriptor::Id, Clusters::Descriptor::Attributes::PartsList::Id, read))
        {
            std::vector<uint16_t> parts;
            if (DecodeUint16List(read, parts) && parts.empty())
            {
                ++partsListOk;
            }
        }

        // Descriptor ServerList: readable, non-empty and contains Descriptor.
        if (ReadAttribute(ep, Clusters::Descriptor::Id, Clusters::Descriptor::Attributes::ServerList::Id, read))
        {
            std::vector<uint16_t> servers;
            if (DecodeUint16List(read, servers) && !servers.empty() &&
                std::find(servers.begin(), servers.end(), static_cast<uint16_t>(Clusters::Descriptor::Id)) != servers.end())
            {
                ++serverListOk;
                serverClusterTotal += servers.size();
                serverClusterMax = std::max(serverClusterMax, servers.size());
            }
        }

        // BDBI Reachable (code-driven cluster registered per endpoint in AddDevice).
        if (ReadAttribute(ep, Clusters::BridgedDeviceBasicInformation::Id,
                          Clusters::BridgedDeviceBasicInformation::Attributes::Reachable::Id, read))
        {
            bool reachable = false;
            if (DecodeBool(read, reachable))
            {
                CHECK(reachable); // all synthetic records are online+fresh
                ++reachableOk;
            }
        }

        // BDBI UniqueID equals the 32-hex StableUid encoding.
        if (ReadAttribute(ep, Clusters::BridgedDeviceBasicInformation::Id,
                          Clusters::BridgedDeviceBasicInformation::Attributes::UniqueID::Id, read))
        {
            std::string uniqueId;
            if (DecodeString(read, uniqueId) && uniqueId == dxh::model::ToUniqueId(record.stableUid))
            {
                ++uniqueIdOk;
            }
        }
    }

    CHECK(deviceTypeListOk == activeRecords.size());
    CHECK(partsListOk == activeRecords.size());
    CHECK(serverListOk == activeRecords.size());
    CHECK(reachableOk == activeRecords.size());
    CHECK(uniqueIdOk == activeRecords.size());

    ChipLogProgress(DeviceLayer,
                    "capacity-harness [%s]: read 255x Descriptor/BDBI: DeviceTypeList=%zu PartsList=%zu ServerList=%zu "
                    "BDBI.Reachable=%zu BDBI.UniqueID=%zu (of %zu); ServerList clusters total=%zu max=%zu per endpoint",
                    label, deviceTypeListOk, partsListOk, serverListOk, reachableOk, uniqueIdOk, activeRecords.size(),
                    serverClusterTotal, serverClusterMax);
}

void CheckSampledReads(const std::vector<dxh::model::EntityRecord> & activeRecords, const char * label)
{
    size_t sampled = 0;

    for (const auto & record : activeRecords)
    {
        const auto id = EndpointFor(record.stableUid);
        if (!id.has_value())
        {
            continue;
        }
        const chip::EndpointId ep = *id;
        ++sampled;

        switch (record.profile)
        {
        case ProfileId::kDimmableColorTemperatureLight: {
            bool on = false;
            uint8_t level = 0;
            uint16_t mireds = 0;
            CHECK(ReadBool(ep, Clusters::OnOff::Id, Clusters::OnOff::Attributes::OnOff::Id, on));
            CHECK(on == record.state.onOff.value_or(false));
            CHECK(ReadUint8(ep, Clusters::LevelControl::Id, Clusters::LevelControl::Attributes::CurrentLevel::Id, level));
            CHECK(ReadUint16(ep, Clusters::ColorControl::Id, Clusters::ColorControl::Attributes::ColorTemperatureMireds::Id,
                             mireds));
            CHECK(mireds > 0);
            break;
        }
        case ProfileId::kColorLight: {
            uint8_t hue = 0, saturation = 0;
            CHECK(ReadUint8(ep, Clusters::ColorControl::Id, Clusters::ColorControl::Attributes::CurrentHue::Id, hue));
            CHECK(ReadUint8(ep, Clusters::ColorControl::Id, Clusters::ColorControl::Attributes::CurrentSaturation::Id,
                            saturation));
            break;
        }
        case ProfileId::kThermostat:
        case ProfileId::kHeater: {
            int16_t local = 0;
            uint8_t mode = 0;
            CHECK(ReadInt16(ep, Clusters::Thermostat::Id, Clusters::Thermostat::Attributes::LocalTemperature::Id, local));
            CHECK(ReadUint8(ep, Clusters::Thermostat::Id, Clusters::Thermostat::Attributes::SystemMode::Id, mode));
            break;
        }
        case ProfileId::kCarbonDioxideSensor: {
            uint8_t airQuality = 0;
            CHECK(ReadUint8(ep, Clusters::AirQuality::Id, Clusters::AirQuality::Attributes::AirQuality::Id, airQuality));
            break;
        }
        case ProfileId::kWindowCoveringHorizontalTilt:
        case ProfileId::kWindowCoveringVerticalTilt: {
            uint16_t lift = 0;
            CHECK(ReadUint16(ep, Clusters::WindowCovering::Id,
                             Clusters::WindowCovering::Attributes::CurrentPositionLiftPercent100ths::Id, lift));
            break;
        }
        case ProfileId::kVentilation: {
            bool on = false;
            uint8_t mode = 0;
            CHECK(ReadBool(ep, Clusters::OnOff::Id, Clusters::OnOff::Attributes::OnOff::Id, on));
            CHECK(ReadUint8(ep, Clusters::FanControl::Id, Clusters::FanControl::Attributes::FanMode::Id, mode));
            break;
        }
        case ProfileId::kDimmableLight: {
            uint8_t level = 0;
            CHECK(ReadUint8(ep, Clusters::LevelControl::Id, Clusters::LevelControl::Attributes::CurrentLevel::Id, level));
            break;
        }
        case ProfileId::kOccupancySensor: {
            uint8_t occupancy = 0;
            CHECK(ReadUint8(ep, Clusters::OccupancySensing::Id, Clusters::OccupancySensing::Attributes::Occupancy::Id,
                            occupancy));
            break;
        }
        case ProfileId::kTemperatureSensor: {
            int16_t measured = 0;
            CHECK(ReadInt16(ep, Clusters::TemperatureMeasurement::Id,
                            Clusters::TemperatureMeasurement::Attributes::MeasuredValue::Id, measured));
            CHECK(measured == 2100);
            break;
        }
        case ProfileId::kHumiditySensor: {
            uint16_t measured = 0;
            CHECK(ReadUint16(ep, Clusters::RelativeHumidityMeasurement::Id,
                             Clusters::RelativeHumidityMeasurement::Attributes::MeasuredValue::Id, measured));
            break;
        }
        case ProfileId::kOnOffGroup: {
            bool on = false;
            CHECK(ReadBool(ep, Clusters::OnOff::Id, Clusters::OnOff::Attributes::OnOff::Id, on));
            break;
        }
        case ProfileId::kMultiParameterSensor: {
            int16_t temperature = 0;
            uint16_t humidity = 0;
            uint8_t airQuality = 0;
            float co2           = 0.0f;
            CHECK(ReadInt16(ep, Clusters::TemperatureMeasurement::Id,
                            Clusters::TemperatureMeasurement::Attributes::MeasuredValue::Id, temperature));
            CHECK(temperature == 2100);
            CHECK(ReadUint16(ep, Clusters::RelativeHumidityMeasurement::Id,
                             Clusters::RelativeHumidityMeasurement::Attributes::MeasuredValue::Id, humidity));
            CHECK(humidity == 4500);
            CHECK(ReadUint8(ep, Clusters::AirQuality::Id, Clusters::AirQuality::Attributes::AirQuality::Id, airQuality));
            CHECK(ReadFloat(ep, Clusters::CarbonDioxideConcentrationMeasurement::Id,
                            Clusters::CarbonDioxideConcentrationMeasurement::Attributes::MeasuredValue::Id, co2));
            break;
        }
        default:
            break;
        }
    }

    ChipLogProgress(DeviceLayer, "capacity-harness [%s]: sampled state reads across %zu endpoints", label, sampled);
}

// ---------------------------------------------------------------------------
// Sampled writes through the provider write path (no controller session).

std::vector<dxh::bridge::MatterRuntime::CommandRequest> gCommands;

void InstallCommandSink()
{
    gCommands.clear();
    dxh::bridge::MatterRuntime::Instance().SetCommandSink([](const dxh::bridge::MatterRuntime::CommandRequest & request) {
        gCommands.push_back(request);
        return true;
    });
}

bool WriteUint8Attribute(chip::EndpointId endpoint, chip::ClusterId cluster, chip::AttributeId attribute, uint8_t value)
{
    uint8_t buffer[64] = {};
    chip::TLV::TLVWriter writer;
    writer.Init(buffer, sizeof(buffer));
    if (writer.Put(chip::TLV::AnonymousTag(), value) != CHIP_NO_ERROR || writer.Finalize() != CHIP_NO_ERROR)
    {
        return false;
    }

    chip::TLV::TLVReader reader;
    reader.Init(buffer, writer.GetLengthWritten());
    if (reader.Next() != CHIP_NO_ERROR)
    {
        return false;
    }

    chip::Access::SubjectDescriptor subject;
    chip::app::AttributeValueDecoder decoder(reader, subject);
    const chip::app::ConcreteDataAttributePath path(endpoint, cluster, attribute);
    chip::app::DataModel::WriteAttributeRequest request(path, subject);
    const chip::app::DataModel::ActionReturnStatus status =
        chip::app::CodegenDataModelProvider::Instance().WriteAttribute(request, decoder);
    return status.IsSuccess();
}

void CheckSampledWrites(std::vector<dxh::model::EntityRecord> & records, const std::string & epoch)
{
    auto & runtime = dxh::bridge::MatterRuntime::Instance();
    InstallCommandSink();

    // --- 1) Thermostat SystemMode: provider write -> MatterRuntime -> CommandSink.
    {
        size_t thermostatIndex = records.size();
        for (size_t i = 0; i < records.size(); ++i)
        {
            if (records[i].profile == ProfileId::kThermostat)
            {
                thermostatIndex = i;
                break;
            }
        }
        CHECK(thermostatIndex < records.size());
        if (thermostatIndex < records.size())
        {
            auto & thermostat = records[thermostatIndex];
            const auto ep = EndpointFor(thermostat.stableUid);
            CHECK(ep.has_value());

            const uint8_t systemMode = static_cast<uint8_t>(Clusters::Thermostat::SystemModeEnum::kCool);
            CHECK(WriteUint8Attribute(*ep, Clusters::Thermostat::Id, Clusters::Thermostat::Attributes::SystemMode::Id,
                                      systemMode));

            CHECK(gCommands.size() == 1);
            if (!gCommands.empty())
            {
                CHECK(gCommands.back().stableUid == thermostat.stableUid);
                CHECK(gCommands.back().hvacMode.has_value());
                CHECK(gCommands.back().hvacMode.value_or(dxh::model::HvacMode::kOff) == dxh::model::HvacMode::kCool);
            }

            // State must arrive through the record path, not optimistically from the write.
            auto updated = thermostat;
            updated.revision += 1;
            updated.state.hvacMode = dxh::model::HvacMode::kCool;
            const auto stats = runtime.ApplyRecord(updated);
            CHECK(stats.updated == 1);

            uint8_t readBack = 0;
            CHECK(ReadUint8(*ep, Clusters::Thermostat::Id, Clusters::Thermostat::Attributes::SystemMode::Id, readBack));
            CHECK(readBack == systemMode);

            records[thermostatIndex] = updated;
        }
    }

    // --- 2) WindowCovering Mode (writable BITMAP8, external attribute path).
    {
        size_t coveringIndex = records.size();
        for (size_t i = 0; i < records.size(); ++i)
        {
            if (records[i].profile == ProfileId::kWindowCoveringVerticalTilt)
            {
                coveringIndex = i;
                break;
            }
        }
        CHECK(coveringIndex < records.size());
        if (coveringIndex < records.size())
        {
            auto & covering = records[coveringIndex];
            const auto ep = EndpointFor(covering.stableUid);
            CHECK(ep.has_value());

            const uint8_t newMode = 1;
            CHECK(WriteUint8Attribute(*ep, Clusters::WindowCovering::Id, Clusters::WindowCovering::Attributes::Mode::Id,
                                      newMode));
            uint8_t readBack = 0;
            CHECK(ReadUint8(*ep, Clusters::WindowCovering::Id, Clusters::WindowCovering::Attributes::Mode::Id, readBack));
            CHECK(readBack == newMode);
        }
    }

    // Clear the sink so the shutdown path cannot call into our main-thread vector.
    dxh::bridge::MatterRuntime::Instance().SetCommandSink(nullptr);
    ChipLogProgress(DeviceLayer, "capacity-harness: sampled writes (Thermostat SystemMode, WindowCovering Mode) OK");
}

// ---------------------------------------------------------------------------
// StateStore persistence helpers.

dxh::host::StoredEndpointPublication MakePublication(const dxh::model::EntityRecord & record, uint16_t endpointId,
                                                        bool active)
{
    dxh::host::StoredEndpointPublication publication;
    publication.stableUid             = record.stableUid;
    publication.endpointId            = endpointId;
    publication.uniqueId              = dxh::model::ToUniqueId(record.stableUid);
    publication.profile               = record.profile;
    publication.profileRevision       = record.profileRevision;
    publication.configurationVersion  = 1;
    publication.active                = active;
    return publication;
}

void SavePublications(const std::vector<dxh::model::EntityRecord> & activeRecords,
                      const dxh::model::EntityRecord & tombstoneRecord)
{
    dxh::host::StateStore store;
    const auto openStatus = store.Open(gDbPath);
    CHECK(openStatus.ok());
    if (!openStatus.ok())
    {
        return;
    }

    std::vector<dxh::host::StoredEndpointPublication> publications;
    for (const auto & record : activeRecords)
    {
        const auto id = EndpointFor(record.stableUid);
        CHECK(id.has_value());
        if (id.has_value())
        {
            publications.push_back(MakePublication(record, *id, true));
        }
    }
    const auto tombstoneId = EndpointFor(tombstoneRecord.stableUid);
    CHECK(tombstoneId.has_value());
    if (tombstoneId.has_value())
    {
        publications.push_back(MakePublication(tombstoneRecord, *tombstoneId, false));
    }

    const auto saveStatus = store.SaveEndpointPublications(publications);
    CHECK(saveStatus.ok());
    if (!saveStatus.ok())
    {
        std::fprintf(stderr, "capacity-harness: SaveEndpointPublications failed: %s\n", saveStatus.detail.c_str());
        return;
    }

    std::vector<dxh::host::StoredEndpointPublication> loaded;
    const auto loadStatus = store.LoadEndpointPublications(loaded);
    CHECK(loadStatus.ok());
    CHECK(loaded.size() == publications.size());
    LogLine("[capacity] persisted %zu endpoint publications to StateStore (active=%zu, tombstone=%zu)", publications.size(),
            activeRecords.size(), size_t(1));
}

// ---------------------------------------------------------------------------
// Fresh-process scenario: 255 endpoints, the 256th, delete/re-add, persist.

void RunFreshScenario()
{
    auto & manager   = dxh::bridge::BridgeEndpointManager::Instance();
    auto & runtime   = dxh::bridge::MatterRuntime::Instance();
    const auto & allocator = manager.GetEndpointIdAllocator();

    CheckBridgeNodeLabelSeed();
    CheckCommissionableDeviceName();

    const std::string epoch = "capacity-fresh-epoch";
    std::vector<dxh::model::EntityRecord> records = BuildInitialRecords(epoch, 1);
    CHECK(records.size() == 255);
    LogProfileHistogram(records);

    InstallCommandSink();

    LogLine("[capacity] fresh: applying snapshot with %zu records", records.size());
    auto stats = runtime.ApplySnapshot(epoch, 1, records);
    CHECK(stats.added == 255);
    CHECK(stats.failed == 0);
    CHECK(stats.unsupported == 0);
    CHECK(allocator.ActiveCount() == 255);
    CHECK(allocator.NextEndpointId() == 258);

    std::map<uint32_t, chip::EndpointId> initialIds;
    for (size_t i = 0; i < records.size(); ++i)
    {
        const auto id = EndpointFor(records[i].stableUid);
        CHECK(id.has_value());
        if (id.has_value())
        {
            CHECK(*id == static_cast<chip::EndpointId>(3 + i));
            initialIds[static_cast<uint32_t>(i)] = *id;
        }
    }

    // --- all 255 active: universe, PartsList, Descriptor/BDBI, sampled reads ---
    CheckEndpointUniverse(records, "fresh/255");
    CheckPartsLists(records, "fresh/255");
    CheckAllDescriptorAndBdbi(records, "fresh/255");
    CheckSampledReads(records, "fresh/255");

    // --- the 256th record is rejected without changing state ---
    const auto nextBeforeOverflow = allocator.NextEndpointId();
    auto overflowRecord           = MakeRecord(ProfileId::kDimmableColorTemperatureLight, false, 255, 1, epoch);
    std::vector<dxh::model::EntityRecord> overflowSnapshot = records;
    overflowSnapshot.push_back(overflowRecord);

    stats = runtime.ApplySnapshot(epoch, 2, overflowSnapshot);
    CHECK(stats.failed == 1);
    CHECK(stats.added == 0);
    CHECK(stats.unchanged == 255);
    CHECK(manager.GetLastAddError() == dxh::bridge::BridgeEndpointManager::AddDeviceError::kNoFreeSlot);
    CHECK(allocator.ActiveCount() == 255);
    CHECK(allocator.NextEndpointId() == nextBeforeOverflow);
    CHECK(allocator.Lookup(overflowRecord.stableUid) == std::nullopt);
    CHECK(!allocator.IsActive(overflowRecord.stableUid));

    // Nothing was broken by the rejection: same endpoint universe / PartsList,
    // and all 255 Descriptor + BDBI reads still succeed.
    CheckEndpointUniverse(records, "after-256th-reject");
    CheckPartsLists(records, "after-256th-reject");
    CheckAllDescriptorAndBdbi(records, "after-256th-reject");
    LogLine("[capacity] fresh: 256th rejected: reason=%s; state intact (active=%zu nextId=%u)",
            manager.AddDeviceErrorName(manager.GetLastAddError()), allocator.ActiveCount(), allocator.NextEndpointId());

    // --- remove one endpoint, then a NEW stableUid must get the next monotonic id ---
    constexpr size_t kRemoveIndex = 123;
    auto removalRecord            = records[kRemoveIndex];
    removalRecord.present         = false;
    removalRecord.revision        = 2;

    std::vector<dxh::model::EntityRecord> withoutRemoved = records;
    withoutRemoved[kRemoveIndex]                        = removalRecord;

    stats = runtime.ApplySnapshot(epoch, 3, withoutRemoved);
    CHECK(stats.removed == 1);
    CHECK(allocator.ActiveCount() == 254);
    CHECK(allocator.Lookup(records[kRemoveIndex].stableUid).value_or(0) == initialIds[static_cast<uint32_t>(kRemoveIndex)]);
    CHECK(!allocator.IsActive(records[kRemoveIndex].stableUid));

    auto extraRecord = MakeRecord(ProfileId::kDimmableColorTemperatureLight, false, 1000, 1, epoch);
    std::vector<dxh::model::EntityRecord> replaced = withoutRemoved;
    replaced.push_back(extraRecord);

    stats = runtime.ApplySnapshot(epoch, 4, replaced);
    CHECK(stats.added == 1);
    CHECK(stats.failed == 0);
    CHECK(allocator.ActiveCount() == 255);
    const auto extraId = EndpointFor(extraRecord.stableUid);
    CHECK(extraId.has_value());
    CHECK(extraId.value_or(0) == 258);
    LogLine("[capacity] fresh: after removing endpoint %u, new stableUid got endpointId %u (not reused)",
            initialIds[static_cast<uint32_t>(kRemoveIndex)], extraId.value_or(0));

    CheckPartsLists(ActiveRecords(replaced), "fresh/after-remove-add");

    // --- remove the new uid again, then re-add the old uid: original id comes back ---
    stats = runtime.ApplySnapshot(epoch, 5, withoutRemoved);
    CHECK(stats.removed == 1);
    CHECK(allocator.ActiveCount() == 254);
    CHECK(allocator.Lookup(extraRecord.stableUid).value_or(0) == 258);
    CHECK(!allocator.IsActive(extraRecord.stableUid));

    std::vector<dxh::model::EntityRecord> readded = records;
    readded[kRemoveIndex].revision               = 3; // newer than the removal record's revision 2

    stats = runtime.ApplySnapshot(epoch, 6, readded);
    CHECK(stats.added == 1);
    CHECK(stats.failed == 0);
    CHECK(allocator.ActiveCount() == 255);
    CHECK(allocator.Lookup(records[kRemoveIndex].stableUid).value_or(0) ==
          initialIds[static_cast<uint32_t>(kRemoveIndex)]);
    CHECK(allocator.IsActive(records[kRemoveIndex].stableUid));

    // Back to the original 255 ids 3..257.
    for (size_t i = 0; i < readded.size(); ++i)
    {
        CHECK(EndpointFor(readded[i].stableUid).value_or(0) == initialIds[static_cast<uint32_t>(i)]);
    }

    CheckEndpointUniverse(readded, "fresh/re-added");
    CheckPartsLists(readded, "fresh/re-added");

    // --- sampled writes on the now-full 255-endpoint system ---
    CheckSampledWrites(readded, epoch);

    // --- persist 255 active rows + the (retired) extra uid as a tombstone row ---
    // After the writes above, one record has revision 2 in `readded`; that is
    // still a valid current record for StateStore (it stores profile/uid only).
    SavePublications(readded, extraRecord);

    LogLine("[capacity] fresh scenario PASS (checks=%d failures=%d)", gChecks, gFailures);
}

// ---------------------------------------------------------------------------
// Restart scenario: new process, restore the StateStore rows, re-apply.

void RunRestartScenario()
{
    auto & manager   = dxh::bridge::BridgeEndpointManager::Instance();
    auto & runtime   = dxh::bridge::MatterRuntime::Instance();
    const auto & allocator = manager.GetEndpointIdAllocator();

    dxh::host::StateStore store;
    const auto openStatus = store.Open(gDbPath);
    CHECK(openStatus.ok());

    std::vector<dxh::host::StoredEndpointPublication> publications;
    const auto loadStatus = store.LoadEndpointPublications(publications);
    CHECK(loadStatus.ok());
    CHECK(publications.size() == 256);

    size_t activeRows   = 0;
    size_t inactiveRows = 0;
    for (const auto & publication : publications)
    {
        const auto result = manager.RestoreEndpointPublication(publication.stableUid, publication.endpointId,
                                                                publication.active);
        CHECK(result == dxh::bridge::EndpointIdAllocator::RestoreResult::kOk);
        if (publication.active)
        {
            ++activeRows;
        }
        else
        {
            ++inactiveRows;
        }
    }
    CHECK(activeRows == 255);
    CHECK(inactiveRows == 1);
    CHECK(allocator.ActiveCount() == 255);
    CHECK(allocator.AssignedCount() == 256);
    CHECK(allocator.NextEndpointId() == 259);
    LogLine("[capacity] restart: restored %zu publication rows (active=%zu, tombstone=%zu), nextEndpointId=%u",
            publications.size(), activeRows, inactiveRows, allocator.NextEndpointId());

    // The NodeLabel seeded by the fresh process is persisted in the KVS: a
    // new process keeps it and never re-seeds.
    {
        std::string label;
        CHECK(ReadNodeLabel(label));
        CHECK(label == "DUWI Bridge 57515651");
        CHECK(dxh::bridge::SeedBridgeNodeLabel("57515651") == dxh::bridge::NodeLabelSeedResult::kKeptExisting);
        CHECK(ReadNodeLabel(label));
        CHECK(label == "DUWI Bridge 57515651");
    }

    const std::string epoch = "capacity-restart-epoch"; // different hostEpoch must not shift ids
    std::vector<dxh::model::EntityRecord> records = BuildInitialRecords(epoch, 1);
    InstallCommandSink();

    const auto stats = runtime.ApplySnapshot(epoch, 1, records);
    CHECK(stats.added == 255);
    CHECK(stats.failed == 0);
    CHECK(allocator.ActiveCount() == 255);
    CHECK(allocator.NextEndpointId() == 259);

    // stableUid -> endpointId from the restored publication rows must not have shifted.
    size_t stableMatches = 0;
    for (const auto & publication : publications)
    {
        if (!publication.active)
        {
            continue;
        }
        if (allocator.Lookup(publication.stableUid).value_or(0) == publication.endpointId &&
            allocator.IsActive(publication.stableUid))
        {
            ++stableMatches;
        }
    }
    CHECK(stableMatches == 255);
    for (const auto & record : records)
    {
        const auto id = EndpointFor(record.stableUid);
        CHECK(id.has_value());
    }
    LogLine("[capacity] restart: %zu/255 restored stableUid -> endpointId relations matched after snapshot replay",
            stableMatches);

    CheckEndpointUniverse(records, "restart");
    CheckPartsLists(records, "restart");
    CheckAllDescriptorAndBdbi(records, "restart");

    // The restored active=false tombstone (endpointId 258) is still reserved.
    uint16_t tombstoneEndpoint = 0;
    StableUid tombstoneUid{};
    for (const auto & publication : publications)
    {
        if (!publication.active)
        {
            tombstoneEndpoint = publication.endpointId;
            tombstoneUid      = publication.stableUid;
        }
    }
    CHECK(tombstoneEndpoint == 258);
    CHECK(allocator.Lookup(tombstoneUid).value_or(0) == 258);
    CHECK(!allocator.IsActive(tombstoneUid));

    // Re-adding the tombstoned uid after removing another uid must give 258,
    // never the just-freed id of the removed uid.
    auto removalRecord     = records[0];
    removalRecord.present  = false;
    removalRecord.revision = 2;
    std::vector<dxh::model::EntityRecord> withoutZero = records;
    withoutZero[0]                                     = removalRecord;

    auto removalStats = runtime.ApplySnapshot(epoch, 2, withoutZero);
    CHECK(removalStats.removed == 1);
    CHECK(allocator.ActiveCount() == 254);

    auto resurrected = MakeRecord(ProfileId::kDimmableColorTemperatureLight, false, 1000, 1, epoch);
    CHECK(resurrected.stableUid == tombstoneUid);
    std::vector<dxh::model::EntityRecord> withTombstone = withoutZero;
    withTombstone.push_back(resurrected);

    const auto addStats = runtime.ApplySnapshot(epoch, 3, withTombstone);
    CHECK(addStats.added == 1);
    CHECK(addStats.failed == 0);
    CHECK(allocator.ActiveCount() == 255);
    CHECK(EndpointFor(tombstoneUid).value_or(0) == 258);

    LogLine("[capacity] restart scenario PASS (checks=%d failures=%d)", gChecks, gFailures);
}

// ---------------------------------------------------------------------------
// ApplicationInit / ApplicationShutdown / main.

void RunScenarioWork(intptr_t)
{
    const char * phase = std::getenv("DXH_CAPACITY_PHASE");
    const char * db    = std::getenv("DXH_CAPACITY_DB");
    if (db == nullptr || db[0] == '\0')
    {
        std::fprintf(stderr, "capacity-harness: DXH_CAPACITY_DB is not set\n");
        ++gFailures;
    }
    else
    {
        gDbPath = db;
        if (phase != nullptr && std::strcmp(phase, "restart") == 0)
        {
            RunRestartScenario();
        }
        else
        {
            RunFreshScenario();
        }
    }
    gScenarioDone = true;

    std::printf("\n[capacity] RESULT: checks=%d failures=%d phase=%s\n", gChecks, gFailures,
                (phase != nullptr && std::strcmp(phase, "restart") == 0) ? "restart" : "fresh");
    std::fflush(stdout);

    const CHIP_ERROR scheduleErr = chip::DeviceLayer::PlatformMgr().ScheduleWork(
        [](intptr_t) {
            const CHIP_ERROR stopErr = chip::DeviceLayer::PlatformMgr().StopEventLoopTask();
            (void) stopErr;
        },
        0);
    if (scheduleErr != CHIP_NO_ERROR)
    {
        std::fprintf(stderr, "capacity-harness: ScheduleWork(StopEventLoopTask) failed: %" CHIP_ERROR_FORMAT "\n",
                     scheduleErr.Format());
        ++gFailures;
    }
}

} // namespace

void ApplicationInit()
{
    ChipLogProgress(AppServer, "capacity-harness: ApplicationInit");
    dxh::bridge::BridgeEndpointManager::Instance().Initialize();
    dxh::bridge::MatterRuntime::Instance().Initialize();
    const CHIP_ERROR scheduleErr = chip::DeviceLayer::PlatformMgr().ScheduleWork(&RunScenarioWork, 0);
    if (scheduleErr != CHIP_NO_ERROR)
    {
        ChipLogError(AppServer, "capacity-harness: could not schedule the scenario: %" CHIP_ERROR_FORMAT, scheduleErr.Format());
        ++gFailures;
    }
}

void ApplicationShutdown()
{
    ChipLogProgress(AppServer, "capacity-harness: ApplicationShutdown");
    dxh::bridge::MatterRuntime::Instance().Shutdown();
}

int main(int argc, char * argv[])
{
    if (ChipLinuxAppInit(argc, argv) != 0)
    {
        return -1;
    }
    ChipLinuxAppMainLoop();
    return (gScenarioDone && gFailures == 0) ? 0 : 1;
}
