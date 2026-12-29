/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-independent change journal for the durable endpointId publication
 * (stableUid -> endpointId + active/tombstone). BridgeEndpointManager records
 * a change only after the Matter endpoint work has fully succeeded, so the
 * HostRuntime/StateStore can persist exactly the relation the allocator holds.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include "model/EntityTypes.h"

namespace dxh::bridge {

/// One endpointId publication transaction:
///   active == true  -> stableUid now owns endpointId and is exposed/active;
///   active == false -> the endpoint was retired, endpointId is a tombstone.
struct EndpointPublicationChange
{
    model::StableUid stableUid{};
    uint16_t endpointId = 0;
    bool active         = false;
};

/// Ordered buffer of publication changes. The pending list is a pull-style
/// export for integrators that persist in batches; an optional callback is
/// invoked synchronously (on the Matter thread) for each recorded change.
/// A callback is never invoked for a failed/rolled-back AddDevice attempt.
class EndpointPublicationJournal
{
public:
    using Callback = std::function<void(const EndpointPublicationChange &)>;

    void SetCallback(Callback callback) { mCallback = std::move(callback); }

    void RecordActivated(const model::StableUid & stableUid, uint16_t endpointId);
    void RecordRetired(const model::StableUid & stableUid, uint16_t endpointId);

    /// Returns and clears every pending change, in recording order.
    std::vector<EndpointPublicationChange> TakePending();
    size_t PendingCount() const { return mPending.size(); }

private:
    void Record(EndpointPublicationChange change);

    std::vector<EndpointPublicationChange> mPending;
    Callback mCallback;
};

} // namespace dxh::bridge
