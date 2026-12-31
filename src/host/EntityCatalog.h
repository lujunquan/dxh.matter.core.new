/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-owned entity state. This class is not thread-safe; in production it
 * is owned by the single HostRuntime event-loop thread. Events are emitted
 * only after a state mutation, carrying the new per-entity revision.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "model/EntityTypes.h"

namespace dxh::host {

enum class UpdateResult : uint8_t
{
    kUnknown = 0,
    kNoChange,
    kChanged,
    kConflict,
};

struct CatalogSnapshot
{
    std::string hostEpoch;
    uint64_t revision = 0;
    std::vector<model::EntityRecord> records;
};

class EntityCatalog
{
public:
    using EventSink = std::function<void(std::shared_ptr<const model::EntityRecord>)>;

    explicit EntityCatalog(std::string hostEpoch);

    const std::string & HostEpoch() const { return mHostEpoch; }
    void SetEventSink(EventSink sink) { mSink = std::move(sink); }

    /// First insertion of an entity. Fails for duplicate stableUid,
    /// duplicate source key, unknown profile, a zero stableUid or
    /// present=false. Revision is assigned by the catalog (starts at 1).
    bool Add(model::EntityRecord record);

    std::optional<model::EntityRecord> Find(const model::StableUid & uid) const;
    std::optional<model::EntityRecord> FindBySource(const model::SourceKey & sourceKey) const;
    /// Sync identity lookup (controller serial + route for devices with a
    /// serial, objectNo otherwise); see model::SameEntityIdentity().
    std::optional<model::EntityRecord> FindByIdentity(const model::SourceKey & sourceKey) const;

    /// Deletes one catalog entity (used when a synced entity disappears from
    /// the cloud snapshot).  Bumps the snapshot revision; emits no record
    /// event (consumers observe the absence in the next Snapshot()).
    bool Remove(const model::StableUid & uid);

    /// Deterministic (stableUid order) full view; includes present=false
    /// tombstones so a resynchronising consumer can retire endpoints.
    /// revision is the global snapshot revision and is >= every record
    /// revision included here.
    CatalogSnapshot Snapshot() const;
    uint64_t SnapshotRevision() const { return mSnapshotRevision; }
    size_t Size() const { return mEntities.size(); }

    /// Removes every entity (factory reset / unbind / device clear) and bumps
    /// the snapshot revision so a following empty Snapshot() is accepted by
    /// consumers as newer than the previous full view.  Emits no events.
    void ClearAll();

    /// Partial state update. Only fields present in the patch are applied.
    UpdateResult ApplyState(const model::StableUid & uid, const model::EntityState & patch);
    UpdateResult SetName(const model::StableUid & uid, std::string name);
    UpdateResult SetOnline(const model::StableUid & uid, model::OnlineState online);
    UpdateResult SetAvailability(const model::StableUid & uid, model::Availability availability);
    UpdateResult SetPresent(const model::StableUid & uid, bool present);
    UpdateResult SetRoutingMeta(const model::StableUid & uid, std::string hostSequence,
                                std::vector<std::string> syncHostSequences);
    UpdateResult SetSourceKey(const model::StableUid & uid, model::SourceKey sourceKey);
    UpdateResult SetSourceMeta(const model::StableUid & uid, std::string sourceTypeNo, std::string sourceSubTypeNo,
                               std::string model, std::string firmware);

private:
    void Publish(const model::EntityRecord & record);

    std::string mHostEpoch;
    EventSink mSink;
    std::map<model::StableUid, model::EntityRecord> mEntities;
    uint64_t mSnapshotRevision = 0;
};

} // namespace dxh::host
