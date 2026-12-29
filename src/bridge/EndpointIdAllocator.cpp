/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "bridge/EndpointIdAllocator.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

namespace dxh::bridge {

namespace {

bool IsZeroUid(const model::StableUid & uid)
{
    return std::all_of(uid.begin(), uid.end(), [](const uint8_t value) { return value == 0; });
}

} // namespace

EndpointIdAllocator::EndpointIdAllocator(size_t maxActive, uint16_t first, uint16_t last) :
    mMaxActive(maxActive), mFirstEndpointId(first), mLastEndpointId(last), mNextEndpointId(first)
{
    if (maxActive == 0 || first > last || first == 0 || last == 0xFFFF)
    {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
        throw std::invalid_argument("invalid endpoint-id allocator bounds");
#else
        // The Matter target builds with -fno-exceptions. The bounds are
        // compile-time constants chosen by the caller; an invalid range is a
        // programming error, so fail deterministically.
        std::abort();
#endif
    }
}

EndpointIdAllocator::AcquireResult EndpointIdAllocator::Acquire(const model::StableUid & uid)
{
    if (IsZeroUid(uid))
    {
        return AcquireResult{ Error::kInvalidUid, 0, false };
    }

    const auto existing = mEntries.find(uid);
    if (existing != mEntries.end())
    {
        if (existing->second.active)
        {
            return AcquireResult{ Error::kNone, existing->second.endpointId, false };
        }
        if (mActiveCount >= mMaxActive)
        {
            return AcquireResult{ Error::kCapacityExhausted, existing->second.endpointId, false };
        }
        existing->second.active = true;
        ++mActiveCount;
        return AcquireResult{ Error::kNone, existing->second.endpointId, false };
    }

    if (mActiveCount >= mMaxActive)
    {
        return AcquireResult{ Error::kCapacityExhausted, 0, false };
    }
    if (mNextEndpointId > mLastEndpointId)
    {
        return AcquireResult{ Error::kIdSpaceExhausted, 0, false };
    }

    // Restore() rejects collisions; this loop is defensive for future
    // migration code that may prepopulate the map less carefully.
    while (mNextEndpointId <= mLastEndpointId && mByEndpointId.find(static_cast<uint16_t>(mNextEndpointId)) != mByEndpointId.end())
    {
        ++mNextEndpointId;
    }
    if (mNextEndpointId > mLastEndpointId)
    {
        return AcquireResult{ Error::kIdSpaceExhausted, 0, false };
    }

    const uint16_t endpointId = static_cast<uint16_t>(mNextEndpointId);
    ++mNextEndpointId;
    mEntries.emplace(uid, Entry{ endpointId, true });
    mByEndpointId.emplace(endpointId, uid);
    ++mActiveCount;
    return AcquireResult{ Error::kNone, endpointId, true };
}

bool EndpointIdAllocator::Release(const model::StableUid & uid)
{
    const auto existing = mEntries.find(uid);
    if (existing == mEntries.end() || !existing->second.active)
    {
        return false;
    }
    existing->second.active = false;
    --mActiveCount;
    return true;
}

std::optional<uint16_t> EndpointIdAllocator::Lookup(const model::StableUid & uid) const
{
    const auto existing = mEntries.find(uid);
    if (existing == mEntries.end())
    {
        return std::nullopt;
    }
    return existing->second.endpointId;
}

bool EndpointIdAllocator::IsActive(const model::StableUid & uid) const
{
    const auto existing = mEntries.find(uid);
    return existing != mEntries.end() && existing->second.active;
}

EndpointIdAllocator::RestoreResult EndpointIdAllocator::Restore(const model::StableUid & uid, uint16_t endpointId,
                                                               bool active)
{
    if (IsZeroUid(uid))
    {
        return RestoreResult::kInvalidUid;
    }
    if (endpointId < mFirstEndpointId || endpointId > mLastEndpointId || endpointId == 0xFFFF)
    {
        return RestoreResult::kInvalidId;
    }
    if (mEntries.find(uid) != mEntries.end())
    {
        return RestoreResult::kDuplicateUid;
    }
    if (mByEndpointId.find(endpointId) != mByEndpointId.end())
    {
        return RestoreResult::kDuplicateId;
    }
    if (active && mActiveCount >= mMaxActive)
    {
        return RestoreResult::kCapacityExceeded;
    }

    mEntries.emplace(uid, Entry{ endpointId, active });
    mByEndpointId.emplace(endpointId, uid);
    if (active)
    {
        ++mActiveCount;
    }
    if (static_cast<uint32_t>(endpointId) + 1 > mNextEndpointId)
    {
        mNextEndpointId = static_cast<uint32_t>(endpointId) + 1;
    }
    return RestoreResult::kOk;
}

void EndpointIdAllocator::ResetForFactoryReset()
{
    mEntries.clear();
    mByEndpointId.clear();
    mActiveCount = 0;
    mNextEndpointId = mFirstEndpointId;
}

} // namespace dxh::bridge
