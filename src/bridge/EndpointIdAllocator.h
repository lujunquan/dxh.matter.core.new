/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Persistent endpoint-id allocation policy for dynamic bridged endpoints.
 * This file is SDK-independent so the allocation invariants can be unit
 * tested without connectedhomeip.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>

#include "model/EntityTypes.h"

namespace dxh::bridge {

class EndpointIdAllocator
{
public:
    static constexpr uint16_t kFirstEndpointId  = 3;
    static constexpr uint16_t kLastEndpointId   = 0xFFFE;
    static constexpr size_t kDefaultMaxActive   = 255;

    enum class Error : uint8_t
    {
        kNone = 0,
        kCapacityExhausted,
        kIdSpaceExhausted,
        kInvalidUid,
    };

    struct AcquireResult
    {
        Error error = Error::kNone;
        uint16_t endpointId = 0;
        bool isNew = false;
    };

    enum class RestoreResult : uint8_t
    {
        kOk = 0,
        kInvalidId,
        kInvalidUid,
        kDuplicateId,
        kDuplicateUid,
        kCapacityExceeded,
    };

    explicit EndpointIdAllocator(size_t maxActive = kDefaultMaxActive, uint16_t first = kFirstEndpointId,
                                 uint16_t last = kLastEndpointId);

    /// Returns the existing id for `uid` (active or retired), or allocates a
    /// fresh monotonically increasing id. Reusing the id of a different
    /// stableUid is never allowed. When maxActive is reached, a new or
    /// retired uid is refused without changing its state.
    AcquireResult Acquire(const model::StableUid & uid);

    /// Retires an active entity. Its endpointId remains reserved for the same
    /// stableUid forever (until an explicit ResetForFactoryReset()).
    bool Release(const model::StableUid & uid);

    std::optional<uint16_t> Lookup(const model::StableUid & uid) const;
    bool IsActive(const model::StableUid & uid) const;

    size_t ActiveCount() const { return mActiveCount; }
    size_t AssignedCount() const { return mEntries.size(); }
    uint32_t NextEndpointId() const { return mNextEndpointId; }

    /// Used by DB migration/recovery to restore a persisted publication
    /// record. It never allows the same id to be assigned to another uid.
    RestoreResult Restore(const model::StableUid & uid, uint16_t endpointId, bool active);

    /// Destructive operation for explicit Matter factory reset only.
    void ResetForFactoryReset();

private:
    struct Entry
    {
        uint16_t endpointId = 0;
        bool active = false;
    };

    size_t mMaxActive = kDefaultMaxActive;
    uint16_t mFirstEndpointId = kFirstEndpointId;
    uint16_t mLastEndpointId = kLastEndpointId;
    uint32_t mNextEndpointId = kFirstEndpointId;
    size_t mActiveCount = 0;
    std::map<model::StableUid, Entry> mEntries;
    std::map<uint16_t, model::StableUid> mByEndpointId;
};

} // namespace dxh::bridge
