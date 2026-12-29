/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/Signatures.h"

#include "duwi/Crypto.h"
#include "duwi/Json.h"

namespace dxh::duwi {

std::string HostLoginAuthCode(std::string_view hostSequence, std::string_view randomCode, std::string_view hostSecretKey)
{
    std::string input;
    input.reserve(hostSequence.size() + randomCode.size() + hostSecretKey.size());
    input.append(hostSequence);
    input.append(randomCode);
    input.append(hostSecretKey);
    return Md5HexUpper(input);
}

std::optional<std::string> ApiRequestSign(std::string_view requestType, std::string_view timestamp, const ApiSignParams & params,
                                          std::string_view body, std::string_view appSecret)
{
    if (requestType == "GET")
    {
        std::string signInput;
        for (auto it = params.begin(); it != params.end(); ++it)
        {
            if (it != params.begin())
            {
                signInput.push_back('&');
            }
            signInput.append(it->first);
            signInput.push_back('=');
            signInput.append(it->second);
        }
        signInput.append(appSecret);
        signInput.append(timestamp);
        return Md5Hex(signInput);
    }

    if (requestType == "POST" || requestType == "PUT" || requestType == "DELETE")
    {
        std::string signInput;
        if (body.empty())
        {
            // Go's baseline substitutes "{}" for a nil or zero-length body.
            signInput = "{}";
        }
        else
        {
            signInput.assign(body);
        }
        signInput.append(appSecret);
        signInput.append(timestamp);
        return Md5Hex(signInput);
    }

    return std::nullopt;
}

std::string RpsLinkSign(std::string_view clientId, std::string_view rpsSecretKey, std::string_view timeMs)
{
    std::string input;
    input.reserve(clientId.size() + rpsSecretKey.size() + timeMs.size());
    input.append(clientId);
    input.append(rpsSecretKey);
    input.append(timeMs);
    return Md5Hex(input);
}

std::string RpsLinkMessage(std::string_view clientId, std::string_view appKey, std::string_view timeMs,
                           std::string_view rpsSecretKey)
{
    const std::string sign = RpsLinkSign(clientId, rpsSecretKey, timeMs);

    std::string message = "LINK {";
    message += "\"clientID\":";
    message += JsonQuote(clientId);
    message += ",\"appKey\":";
    message += JsonQuote(appKey);
    message += ",\"time\":";
    message += JsonQuote(timeMs);
    message += ",\"sign\":";
    message += JsonQuote(sign);
    message += '}';
    return message;
}

std::string RpsBindMessage(std::string_view accessToken, std::string_view houseNo)
{
    std::string message = "BIND {\"accessToken\":";
    message += JsonQuote(accessToken);
    message += ",\"houseNo\":";
    message += JsonQuote(houseNo);
    message += '}';
    return message;
}

} // namespace dxh::duwi
