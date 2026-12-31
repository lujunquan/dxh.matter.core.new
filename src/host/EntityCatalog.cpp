/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "host/EntityCatalog.h"

#include <algorithm>
#include <utility>

#include "model/ProfileValidation.h"

namespace dxh::host {

namespace {

bool IsZeroUid(const model::StableUid & uid)
{
    return std::all_of(uid.begin(), uid.end(), [](const uint8_t value) { return value == 0; });
}

} // namespace

EntityCatalog::EntityCatalog(std::string hostEpoch) : mHostEpoch(std::move(hostEpoch))
{
}

bool EntityCatalog::Add(model::EntityRecord record)
{
    if (mHostEpoch.empty() || record.profile == model::ProfileId::kUnknown || !record.present ||
        IsZeroUid(record.stableUid) || !model::IsStatePublishable(record.profile, record.state))
    {
        return false;
    }
    if (mEntities.find(record.stableUid) != mEntities.end())
    {
        return false;
    }
    for (const auto & entry : mEntities)
    {
        if (model::SameEntityIdentity(entry.second.sourceKey, record.sourceKey))
        {
            return false;
        }
    }

    record.hostEpoch  = mHostEpoch;
    record.revision   = 1;
    mEntities.emplace(record.stableUid, record);
    Publish(record);
    return true;
}

std::optional<model::EntityRecord> EntityCatalog::Find(const model::StableUid & uid) const
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<model::EntityRecord> EntityCatalog::FindByIdentity(const model::SourceKey & sourceKey) const
{
    for (const auto & entry : mEntities)
    {
        if (model::SameEntityIdentity(entry.second.sourceKey, sourceKey))
        {
            return entry.second;
        }
    }
    return std::nullopt;
}

std::optional<model::EntityRecord> EntityCatalog::FindBySource(const model::SourceKey & sourceKey) const
{
    for (const auto & entry : mEntities)
    {
        if (entry.second.sourceKey == sourceKey)
        {
            return entry.second;
        }
    }
    return std::nullopt;
}

bool EntityCatalog::Remove(const model::StableUid & uid)
{
    if (mEntities.erase(uid) == 0)
    {
        return false;
    }
    ++mSnapshotRevision;
    return true;
}

CatalogSnapshot EntityCatalog::Snapshot() const
{
    CatalogSnapshot result;
    result.hostEpoch = mHostEpoch;
    result.revision = mSnapshotRevision;
    result.records.reserve(mEntities.size());
    for (const auto & entry : mEntities)
    {
        result.records.push_back(entry.second);
    }
    return result;
}

void EntityCatalog::Publish(const model::EntityRecord & record)
{
    ++mSnapshotRevision;
    if (mSink)
    {
        mSink(std::make_shared<model::EntityRecord>(record));
    }
}

UpdateResult EntityCatalog::ApplyState(const model::StableUid & uid, const model::EntityState & patch)
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return UpdateResult::kUnknown;
    }
    if (!model::MergeState(it->second.state, patch))
    {
        return UpdateResult::kNoChange;
    }
    ++it->second.revision;
    Publish(it->second);
    return UpdateResult::kChanged;
}

UpdateResult EntityCatalog::SetName(const model::StableUid & uid, std::string name)
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return UpdateResult::kUnknown;
    }
    if (it->second.name == name)
    {
        return UpdateResult::kNoChange;
    }
    it->second.name = std::move(name);
    ++it->second.revision;
    Publish(it->second);
    return UpdateResult::kChanged;
}

UpdateResult EntityCatalog::SetOnline(const model::StableUid & uid, model::OnlineState online)
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return UpdateResult::kUnknown;
    }
    if (it->second.online == online)
    {
        return UpdateResult::kNoChange;
    }
    it->second.online = online;
    ++it->second.revision;
    Publish(it->second);
    return UpdateResult::kChanged;
}

UpdateResult EntityCatalog::SetAvailability(const model::StableUid & uid, model::Availability availability)
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return UpdateResult::kUnknown;
    }
    if (it->second.availability == availability)
    {
        return UpdateResult::kNoChange;
    }
    it->second.availability = availability;
    ++it->second.revision;
    Publish(it->second);
    return UpdateResult::kChanged;
}

UpdateResult EntityCatalog::SetPresent(const model::StableUid & uid, bool present)
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return UpdateResult::kUnknown;
    }
    if (it->second.present == present)
    {
        return UpdateResult::kNoChange;
    }
    it->second.present = present;
    ++it->second.revision;
    Publish(it->second);
    return UpdateResult::kChanged;
}

UpdateResult EntityCatalog::SetRoutingMeta(const model::StableUid & uid, std::string hostSequence,
                                           std::vector<std::string> syncHostSequences)
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return UpdateResult::kUnknown;
    }
    if (it->second.hostSequence == hostSequence && it->second.syncHostSequences == syncHostSequences)
    {
        return UpdateResult::kNoChange;
    }
    it->second.hostSequence       = std::move(hostSequence);
    it->second.syncHostSequences  = std::move(syncHostSequences);
    ++it->second.revision;
    Publish(it->second);
    return UpdateResult::kChanged;
}

UpdateResult EntityCatalog::SetSourceKey(const model::StableUid & uid, model::SourceKey sourceKey)
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return UpdateResult::kUnknown;
    }
    if (it->second.sourceKey == sourceKey)
    {
        return UpdateResult::kNoChange;
    }
    it->second.sourceKey = std::move(sourceKey);
    ++it->second.revision;
    Publish(it->second);
    return UpdateResult::kChanged;
}

UpdateResult EntityCatalog::SetSourceMeta(const model::StableUid & uid, std::string sourceTypeNo, std::string sourceSubTypeNo,
                                          std::string model, std::string firmware)
{
    const auto it = mEntities.find(uid);
    if (it == mEntities.end())
    {
        return UpdateResult::kUnknown;
    }
    if (it->second.sourceTypeNo == sourceTypeNo && it->second.sourceSubTypeNo == sourceSubTypeNo &&
        it->second.model == model && it->second.firmware == firmware)
    {
        return UpdateResult::kNoChange;
    }
    it->second.sourceTypeNo    = std::move(sourceTypeNo);
    it->second.sourceSubTypeNo = std::move(sourceSubTypeNo);
    it->second.model           = std::move(model);
    it->second.firmware        = std::move(firmware);
    ++it->second.revision;
    Publish(it->second);
    return UpdateResult::kChanged;
}

void EntityCatalog::ClearAll()
{
    mEntities.clear();
    ++mSnapshotRevision;
}

} // namespace dxh::host
