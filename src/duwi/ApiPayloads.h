/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * JSON request shapes for the two cloud batch-command endpoints, matching
 * the Go structs in src/internal/smarthome/apiservice/base.go:
 *
 *   CommandsOperate           houseNo, deviceNo, commands
 *   CommandDeviceGroupOperate houseNo, deviceGroupNo, commands
 *
 * `commands` entries are already-serialized JSON values (the Go type is
 * []map[string]interface{}); they are embedded verbatim. This module does
 * not implement a JSON parser.
 */

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace dxh::duwi {

inline constexpr std::string_view kDeviceBatchCommandOperatePath      = "/device/batchCommandOperate";
inline constexpr std::string_view kDeviceGroupBatchCommandOperatePath = "/deviceGroup/batchCommandOperate";

/// {"houseNo":...,"deviceNo":...,"commands":[...]} with Go struct field order.
std::string BuildDeviceBatchCommandOperateJson(std::string_view houseNo, std::string_view deviceNo,
                                               const std::vector<std::string> & commandsJson);

/// {"houseNo":...,"deviceGroupNo":...,"commands":[...]} with Go struct field order.
std::string BuildDeviceGroupBatchCommandOperateJson(std::string_view houseNo, std::string_view deviceGroupNo,
                                                    const std::vector<std::string> & commandsJson);

} // namespace dxh::duwi
