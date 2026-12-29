/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/ApiPayloads.h"

#include "duwi/Json.h"

namespace dxh::duwi {
namespace {

std::string BuildCommandsSuffix(const std::vector<std::string> & commandsJson)
{
    std::string suffix = ",\"commands\":[";
    for (std::size_t i = 0; i < commandsJson.size(); ++i)
    {
        if (i != 0)
        {
            suffix.push_back(',');
        }
        suffix += commandsJson[i];
    }
    suffix += "]}";
    return suffix;
}

} // namespace

std::string BuildDeviceBatchCommandOperateJson(std::string_view houseNo, std::string_view deviceNo,
                                               const std::vector<std::string> & commandsJson)
{
    std::string json = "{\"houseNo\":";
    json += JsonQuote(houseNo);
    json += ",\"deviceNo\":";
    json += JsonQuote(deviceNo);
    json += BuildCommandsSuffix(commandsJson);
    return json;
}

std::string BuildDeviceGroupBatchCommandOperateJson(std::string_view houseNo, std::string_view deviceGroupNo,
                                                    const std::vector<std::string> & commandsJson)
{
    std::string json = "{\"houseNo\":";
    json += JsonQuote(houseNo);
    json += ",\"deviceGroupNo\":";
    json += JsonQuote(deviceGroupNo);
    json += BuildCommandsSuffix(commandsJson);
    return json;
}

} // namespace dxh::duwi
