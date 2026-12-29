/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Owns the dynamic endpoints exposed to Matter and maps endpoint ids back to
 * bridged devices.
 */

#pragma once

#include <app/util/attribute-storage.h>
#include <lib/core/CHIPError.h>
#include <lib/core/DataModelTypes.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "BridgedDevice.h"
#include "EndpointIdAllocator.h"
#include "EndpointPublicationJournal.h"
#include "model/EntityTypes.h"

namespace dxh::bridge {

/// Owns dynamic endpoint slots and their endpointId publications. All methods
/// must be called on the Matter thread (the same thread as the attribute
/// storage / data model registries).
class BridgeEndpointManager
{
public:
    /// Number of dynamic endpoint slots: SDK slots 0..kMaxDevices-1. The fixed
    /// root/aggregator/placeholder endpoints (0/1/2) are not part of this
    /// budget; the v2 capacity target is 255 simultaneously active dynamic
    /// endpoints (devices and groups share the same slots).
    static constexpr size_t kMaxDevices = CHIP_DEVICE_CONFIG_DYNAMIC_ENDPOINT_COUNT;

    static_assert(kMaxDevices <= 255, "The v2 capacity target is 255 dynamic endpoints");
    static_assert(kMaxDevices <= std::numeric_limits<uint16_t>::max(), "SDK dynamic slots are uint16_t");
    /// One active endpointId per dynamic slot: the allocator's active budget
    /// must match the dynamic slot budget so capacity exhaustion is reported
    /// before an endpoint is created.
    static_assert(kMaxDevices == EndpointIdAllocator::kDefaultMaxActive,
                  "EndpointIdAllocator's active budget must equal the dynamic slot count");

    /// Fixed endpoint that acts as the parent (aggregator) of all bridged
    /// devices. It is defined in zap/dxh-bridge.zap.
    static constexpr chip::EndpointId kAggregatorEndpointId = 1;

    /// Why the most recent AddDevice() failed (kNone after a successful add).
    enum class AddDeviceError : uint8_t
    {
        kNone = 0,
        kNotInitialized,
        kInvalidStableUid,
        kDuplicateDevice,
        kNoFreeSlot,
        kCapacityExhausted,
        kEndpointIdSpaceExhausted,
        kEndpointIdConflict,
        kEndpointCreateFailed,
        kBridgedDeviceInfoRegistrationFailed,
    };

    static BridgeEndpointManager & Instance();

    /// Computes the dynamic endpoint range and disables the last fixed
    /// endpoint, which is the ZAP placeholder carrying the clusters used by
    /// dynamic endpoints. Must be called after Matter stack initialization.
    void Initialize();

    /// Adds a device as a dynamic endpoint.
    ///
    /// The endpointId comes from the persistent EndpointIdAllocator, keyed by
    /// the device's 32-hex UniqueID parsed as a StableUid (the FNV-derived
    /// MakeStableUniqueId value is used as today's identity; its algorithm and
    /// output are unchanged). The slot is the first free dynamic slot.
    ///
    /// Re-adding the same device instance is idempotent and returns its slot;
    /// a different object with the same UniqueID is rejected. On any failure
    /// every step is undone (slot, SDK endpoint, BDBI registration, DataVersion
    /// storage and the allocator's active flag). The endpointId stays reserved
    /// as a tombstone for this StableUid.
    ///
    /// @return the dynamic index (0-based) on success, -1 on failure. On
    ///         failure GetLastAddError() gives the visible reason.
    int AddDevice(BridgedDevice * device);

    /// Removes a device and its endpoint. The allocator keeps the endpointId
    /// as a tombstone for this StableUid: the same UID re-added later gets the
    /// same id, a different UID never will.
    /// @return the dynamic index that was freed, -1 if the device was unknown.
    int RemoveDevice(BridgedDevice * device);

    BridgedDevice * FindByEndpoint(chip::EndpointId endpoint) const;
    BridgedDevice * FindByPhysicalId(const std::string & physicalId) const;

    /// Reason of the most recent AddDevice() failure (kNone after success).
    AddDeviceError GetLastAddError() const { return mLastAddError; }

    /// Stable lowercase name for logs and host-visible capacity reasons
    /// (e.g. "capacity_exhausted", "endpoint_id_space_exhausted").
    static const char * AddDeviceErrorName(AddDeviceError error);

    // --- Persistent endpointId publication ---------------------------------

    /// Restores one persisted StableUid -> endpointId row (StateStore) into the
    /// allocator. Call for all persisted rows before devices are added. It
    /// creates no endpoint and emits no publication change. On any error the
    /// allocator is left unchanged (Restore() validates before mutating), so
    /// the caller can roll back/retry row by row.
    EndpointIdAllocator::RestoreResult RestoreEndpointPublication(const model::StableUid & stableUid, uint16_t endpointId,
                                                                  bool active);

    /// Read-only view of the allocator for diagnostics and integrators.
    const EndpointIdAllocator & GetEndpointIdAllocator() const { return mEndpointIdAllocator; }

    /// Destructive: drops every stableUid -> endpointId mapping (active and
    /// retired).  Matter thread only; call after all endpoints were removed
    /// (an empty HostRuntime snapshot) as part of terminal unbind /
    /// device_clear / explicit matter factory reset.
    void ResetEndpointIdAllocatorForFactoryReset() { mEndpointIdAllocator.ResetForFactoryReset(); }

    /// Invoked synchronously (Matter thread) when a successfully added
    /// endpoint becomes active, or a removed endpoint is retired. A failed
    /// AddDevice attempt emits nothing.
    void SetEndpointPublicationCallback(std::function<void(const EndpointPublicationChange &)> callback);

    /// Pull-style export of the same changes for integrators that persist in
    /// batches. Draining clears the pending list; a registered callback has
    /// already been invoked for each change. The pending list is retained
    /// until drained, so callback-only integrators should still drain it
    /// periodically.
    std::vector<EndpointPublicationChange> TakePendingEndpointPublicationChanges();

private:
    BridgeEndpointManager() = default;

    int FindFreeSlot() const;
    void ResetSlotData(size_t slot);
    bool ClearSdkEndpoint(uint16_t slot, chip::EndpointId endpointId);
    void RecordPublication(const model::StableUid & stableUid, uint16_t endpointId, bool active);

    BridgedDevice * mDevices[kMaxDevices]     = {};
    model::StableUid mStableUids[kMaxDevices] = {};
    /// Per-slot DataVersion storage. The SDK keeps the pointer returned by
    /// data() for the lifetime of the endpoint; the vector must therefore not
    /// reallocate while the endpoint exists. Its size equals the number of
    /// server clusters of the endpoint template (no hard-coded cluster cap).
    std::array<std::vector<chip::DataVersion>, kMaxDevices> mDataVersions;

    /// One active endpointId per dynamic slot, allocated persistently from
    /// 3..0xFFFE (the budget is tied to kMaxDevices by the static_assert above).
    EndpointIdAllocator mEndpointIdAllocator{ kMaxDevices, EndpointIdAllocator::kFirstEndpointId,
                                               EndpointIdAllocator::kLastEndpointId };
    EndpointPublicationJournal mPublicationJournal;

    chip::EndpointId mFirstDynamicEndpoint = chip::kInvalidEndpointId;
    AddDeviceError mLastAddError            = AddDeviceError::kNone;
};

} // namespace dxh::bridge
