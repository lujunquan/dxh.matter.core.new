/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "bridge/EndpointPublicationJournal.h"

#include <utility>

namespace dxh::bridge {

void EndpointPublicationJournal::RecordActivated(const model::StableUid & stableUid, uint16_t endpointId)
{
    Record(EndpointPublicationChange{ stableUid, endpointId, true });
}

void EndpointPublicationJournal::RecordRetired(const model::StableUid & stableUid, uint16_t endpointId)
{
    Record(EndpointPublicationChange{ stableUid, endpointId, false });
}

void EndpointPublicationJournal::Record(EndpointPublicationChange change)
{
    mPending.push_back(change);
    if (mCallback)
    {
        // Copy: the callback may drain the pending list (invalidate the
        // reference) before it returns.
        const EndpointPublicationChange copy = change;
        mCallback(copy);
    }
}

std::vector<EndpointPublicationChange> EndpointPublicationJournal::TakePending()
{
    std::vector<EndpointPublicationChange> pending;
    pending.swap(mPending);
    return pending;
}

} // namespace dxh::bridge
