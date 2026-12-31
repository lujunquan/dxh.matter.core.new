/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Factory-default name for the bridge node itself: EP0 BasicInformation
 * NodeLabel = "DUWI Bridge <host short code>".
 */

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace dxh::bridge {

/// "DUWI Bridge <short code>" - the name controllers show for the bridge
/// node: in commissioning discovery (DNS-SD "DN") and, after commissioning,
/// as the EP0 BasicInformation NodeLabel.  Empty when shortCode is empty.
std::string BuildBridgeDisplayName(std::string_view shortCode);

/// Outcome of SeedBridgeNodeLabel().
enum class NodeLabelSeedResult : uint8_t
{
    kSeeded,           ///< the label was empty and now holds "DUWI Bridge <short code>"
    kKeptExisting,     ///< a label is already stored; left untouched
    kInvalidShortCode, ///< empty short code: the naming rule needs one
    kFailed,           ///< TLV encoding or the data-model write failed
};

/// Matter thread only.  Must run after the Matter stack is up (Server::Init),
/// so the BasicInformation cluster and its attribute persistence provider
/// are available.
///
/// Controllers show the EP0 BasicInformation NodeLabel as the bridge's own
/// name; while it is empty they fall back to a generic placeholder (e.g.
/// "Matter Accessory").  The BasicInformation cluster loads NodeLabel from
/// attribute persistence at startup and rewrites it only when a controller
/// renames the bridge, so the factory default is stored only while no label
/// exists: a name the user picked always wins.
NodeLabelSeedResult SeedBridgeNodeLabel(std::string_view shortCode);

} // namespace dxh::bridge
