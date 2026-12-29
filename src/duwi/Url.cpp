/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/Url.h"

#include <algorithm>
#include <cstring>

#include <arpa/inet.h>

namespace dxh::duwi {

namespace {

char LowerAscii(char c)
{
    if (c >= 'A' && c <= 'Z')
    {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

bool IsAsciiDigit(char c)
{
    return c >= '0' && c <= '9';
}

bool IsHexDigit(char c)
{
    return IsAsciiDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool IsUnreserved(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
           c == '~';
}

const char kHexDigits[] = "0123456789ABCDEF";

void AppendEscaped(std::string & out, unsigned char c)
{
    out.push_back('%');
    out.push_back(kHexDigits[c >> 4]);
    out.push_back(kHexDigits[c & 0x0F]);
}

bool ValidPercentEscapes(std::string_view text)
{
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] != '%')
        {
            continue;
        }
        if (i + 2 >= text.size() || !IsHexDigit(text[i + 1]) || !IsHexDigit(text[i + 2]))
        {
            return false;
        }
        i += 2;
    }
    return true;
}

} // namespace

std::string Url::HostHeader() const
{
    std::string out;
    if (host.find(':') != std::string::npos)
    {
        out.push_back('[');
        out += host;
        out.push_back(']');
    }
    else
    {
        out = host;
    }
    if (hasExplicitPort)
    {
        out.push_back(':');
        out += std::to_string(static_cast<unsigned>(port));
    }
    return out;
}

std::string Url::RequestTarget() const
{
    std::string out = path;
    if (hasQuery || !query.empty())
    {
        out.push_back('?');
        out += query;
    }
    return out;
}

std::optional<Url> ParseUrl(std::string_view text, std::string * error)
{
    auto fail = [error](std::string message) -> std::optional<Url> {
        if (error != nullptr)
        {
            *error = std::move(message);
        }
        return std::nullopt;
    };

    if (text.empty())
    {
        return fail("URL is empty");
    }
    for (char rawChar : text)
    {
        const auto c = static_cast<unsigned char>(rawChar);
        if (c <= 0x20 || c == 0x7F)
        {
            return fail("URL contains whitespace or a control character");
        }
    }

    const std::size_t schemeEnd = text.find("://");
    if (schemeEnd == std::string_view::npos)
    {
        return fail("URL is missing a scheme");
    }

    std::string scheme(text.substr(0, schemeEnd));
    for (char & c : scheme)
    {
        c = LowerAscii(c);
    }

    std::uint16_t defaultPort = 0;
    if (scheme == "http" || scheme == "ws")
    {
        defaultPort = 80;
    }
    else if (scheme == "https" || scheme == "wss")
    {
        defaultPort = 443;
    }
    else
    {
        return fail("unsupported URL scheme");
    }

    const std::string_view rest = text.substr(schemeEnd + 3);
    const std::size_t authorityEnd = rest.find_first_of("/?#");
    const std::string_view authority = rest.substr(0, authorityEnd);

    if (authority.empty())
    {
        return fail("URL is missing a host");
    }
    if (authority.find('@') != std::string_view::npos)
    {
        return fail("URL userinfo is not supported");
    }

    Url url;
    url.scheme = std::move(scheme);

    std::string_view afterHost;
    bool bracketed = false;
    if (authority.front() == '[')
    {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos)
        {
            return fail("unterminated IPv6 literal in URL");
        }
        url.host.assign(authority.substr(1, close - 1));
        afterHost = authority.substr(close + 1);
        bracketed = true;

        in6_addr parsed {};
        if (url.host.empty() || inet_pton(AF_INET6, url.host.c_str(), &parsed) != 1)
        {
            return fail("invalid IPv6 literal in URL");
        }
    }
    else
    {
        const std::size_t colon = authority.rfind(':');
        if (colon != std::string_view::npos)
        {
            if (authority.find(':') != colon)
            {
                return fail("IPv6 literals must be enclosed in []");
            }
            url.host.assign(authority.substr(0, colon));
            afterHost = authority.substr(colon);
        }
        else
        {
            url.host.assign(authority);
        }
    }

    if (url.host.empty())
    {
        return fail("URL is missing a host");
    }
    if (!bracketed)
    {
        if (url.host.find('[') != std::string::npos || url.host.find(']') != std::string::npos)
        {
            return fail("invalid character in URL host");
        }
    }

    if (!afterHost.empty())
    {
        if (afterHost.front() != ':')
        {
            return fail("unexpected characters after the URL host");
        }
        const std::string_view portText = afterHost.substr(1);
        if (portText.empty())
        {
            return fail("URL has an empty port");
        }
        unsigned value = 0;
        for (char c : portText)
        {
            if (!IsAsciiDigit(c))
            {
                return fail("invalid port in URL");
            }
            value = value * 10U + static_cast<unsigned>(c - '0');
            if (value > 65535U)
            {
                return fail("port in URL is out of range");
            }
        }
        if (value == 0)
        {
            return fail("port in URL must be between 1 and 65535");
        }
        // An explicit ":" with no numeric digits was rejected above.  Track
        // whether the port was explicit even if it equals the scheme default.
        url.port = static_cast<std::uint16_t>(value);
        url.hasExplicitPort = true;
    }
    else
    {
        url.port = defaultPort;
    }

    std::string_view tail = rest.substr(authorityEnd == std::string_view::npos ? rest.size() : authorityEnd);
    const std::size_t hash = tail.find('#');
    if (hash != std::string_view::npos)
    {
        tail = tail.substr(0, hash);
    }

    std::string_view pathPart = tail;
    bool hasQuery = false;
    const std::size_t question = tail.find('?');
    if (question != std::string_view::npos)
    {
        pathPart = tail.substr(0, question);
        url.query.assign(tail.substr(question + 1));
        hasQuery = true;
    }
    url.hasQuery = hasQuery;

    if (pathPart.empty())
    {
        url.path = "/";
    }
    else
    {
        if (pathPart.front() != '/')
        {
            return fail("URL path must start with '/'");
        }
        url.path.assign(pathPart);
    }

    if (!ValidPercentEscapes(url.path) || !ValidPercentEscapes(url.query))
    {
        return fail("invalid percent escape in URL");
    }

    return url;
}

std::string QueryEscape(std::string_view value)
{
    std::string out;
    out.reserve(value.size() + value.size() / 4);
    for (char rawChar : value)
    {
        const auto c = static_cast<unsigned char>(rawChar);
        if (IsUnreserved(c))
        {
            out.push_back(static_cast<char>(c));
        }
        else if (c == ' ')
        {
            out.push_back('+');
        }
        else
        {
            AppendEscaped(out, c);
        }
    }
    return out;
}

std::string PathEscape(std::string_view value)
{
    std::string out;
    out.reserve(value.size() + value.size() / 4);
    for (char rawChar : value)
    {
        const auto c = static_cast<unsigned char>(rawChar);
        if (IsUnreserved(c))
        {
            out.push_back(static_cast<char>(c));
        }
        else if (c == '$' || c == '&' || c == '+' || c == ':' || c == '=' || c == '@')
        {
            // Go's encodePathSegment mode leaves these reserved characters
            // unescaped; '/', ';', ',', '?' are escaped (handled below).
            out.push_back(static_cast<char>(c));
        }
        else
        {
            AppendEscaped(out, c);
        }
    }
    return out;
}

std::string EncodeQuery(std::vector<std::pair<std::string, std::string>> params)
{
    std::stable_sort(params.begin(), params.end(),
                     [](const std::pair<std::string, std::string> & a, const std::pair<std::string, std::string> & b) {
                         return a.first < b.first;
                     });
    std::string out;
    for (const auto & entry : params)
    {
        if (!out.empty())
        {
            out.push_back('&');
        }
        out += QueryEscape(entry.first);
        out.push_back('=');
        out += QueryEscape(entry.second);
    }
    return out;
}

} // namespace dxh::duwi
