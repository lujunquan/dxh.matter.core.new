/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "BridgeNodeName.h"

#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/AttributeValueDecoder.h>
#include <app/ConcreteAttributePath.h>
#include <app/data-model-provider/OperationTypes.h>
#include <app/persistence/AttributePersistence.h>
#include <app/persistence/AttributePersistenceProviderInstance.h>
#include <app/persistence/String.h>
#include <clusters/BasicInformation/Attributes.h>
#include <data-model-providers/codegen/CodegenDataModelProvider.h>
#include <lib/core/DataModelTypes.h>
#include <lib/core/TLVReader.h>
#include <lib/core/TLVWriter.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/Span.h>
#include <lib/support/logging/CHIPLogging.h>

#include <string>

using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;

namespace dxh::bridge {

namespace {

constexpr char kBridgeNodeLabelPrefix[] = "DUWI Bridge ";

constexpr size_t kNodeLabelMaxLength = BasicInformation::Attributes::NodeLabel::TypeInfo::MaxLength();

bool StoredNodeLabelEmpty()
{
    AttributePersistenceProvider * persistenceProvider = GetAttributePersistenceProvider();
    VerifyOrReturnValue(persistenceProvider != nullptr, false);

    AttributePersistence persistence(*persistenceProvider);
    Storage::String<kNodeLabelMaxLength> storedLabel;
    const ConcreteAttributePath labelPath(kRootEndpointId, BasicInformation::Id, BasicInformation::Attributes::NodeLabel::Id);
    // A never-written label loads as "not found"; treat that as empty.
    return !persistence.LoadString(labelPath, storedLabel) || storedLabel.Content().empty();
}

} // namespace

std::string BuildBridgeDisplayName(std::string_view shortCode)
{
    if (shortCode.empty())
    {
        return {};
    }
    return std::string(kBridgeNodeLabelPrefix) + std::string(shortCode);
}

NodeLabelSeedResult SeedBridgeNodeLabel(std::string_view shortCode)
{
    if (shortCode.empty())
    {
        ChipLogProgress(AppServer, "Bridge NodeLabel not seeded: no host short code available");
        return NodeLabelSeedResult::kInvalidShortCode;
    }
    if (!StoredNodeLabelEmpty())
    {
        ChipLogProgress(AppServer, "Bridge NodeLabel already stored; keeping it (a controller-picked name wins)");
        return NodeLabelSeedResult::kKeptExisting;
    }

    // NodeLabel is char_string<32>.  "DUWI Bridge " plus the 8-char host
    // short code fits (HostConfig enforces "DUWI2020" + short code == 16
    // bytes); truncate defensively anyway.
    std::string nodeLabel = BuildBridgeDisplayName(shortCode);
    if (nodeLabel.size() > kNodeLabelMaxLength)
    {
        nodeLabel.resize(kNodeLabelMaxLength);
    }

    // Write through the data-model provider so the running BasicInformation
    // cluster updates its in-RAM value, persists it and notifies subscribers
    // - the same path a controller write takes.
    uint8_t tlvBuffer[kNodeLabelMaxLength + 4] = {};
    TLV::TLVWriter writer;
    writer.Init(tlvBuffer);
    VerifyOrReturnValue(writer.PutString(TLV::AnonymousTag(), CharSpan::fromCharString(nodeLabel.c_str())) == CHIP_NO_ERROR,
                        NodeLabelSeedResult::kFailed);
    VerifyOrReturnValue(writer.Finalize() == CHIP_NO_ERROR, NodeLabelSeedResult::kFailed);

    TLV::TLVReader reader;
    reader.Init(tlvBuffer, writer.GetLengthWritten());
    VerifyOrReturnValue(reader.Next() == CHIP_NO_ERROR, NodeLabelSeedResult::kFailed);

    const Access::SubjectDescriptor subject;
    AttributeValueDecoder decoder(reader, subject);
    const ConcreteDataAttributePath path(kRootEndpointId, BasicInformation::Id, BasicInformation::Attributes::NodeLabel::Id);
    DataModel::WriteAttributeRequest request(path, subject);
    const DataModel::ActionReturnStatus status = CodegenDataModelProvider::Instance().WriteAttribute(request, decoder);
    if (!status.IsSuccess())
    {
        ChipLogError(AppServer, "Bridge NodeLabel seed failed: %" CHIP_ERROR_FORMAT, status.GetUnderlyingError().Format());
        return NodeLabelSeedResult::kFailed;
    }
    ChipLogProgress(AppServer, "Bridge NodeLabel seeded: \"%s\"", nodeLabel.c_str());
    return NodeLabelSeedResult::kSeeded;
}

} // namespace dxh::bridge
