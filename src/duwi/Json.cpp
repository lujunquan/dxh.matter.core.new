/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/Json.h"

namespace dxh::duwi {

std::string JsonQuote(std::string_view value)
{
    static constexpr char kHexDigits[] = "0123456789abcdef";

    std::string out;
    out.reserve(value.size() + 2);
    out.push_back('"');

    for (std::size_t i = 0; i < value.size(); ++i)
    {
        const auto c = static_cast<unsigned char>(value[i]);
        switch (c)
        {
        case '"':
            out += "\\\"";
            continue;
        case '\\':
            out += "\\\\";
            continue;
        case '\b':
            out += "\\b";
            continue;
        case '\f':
            out += "\\f";
            continue;
        case '\n':
            out += "\\n";
            continue;
        case '\r':
            out += "\\r";
            continue;
        case '\t':
            out += "\\t";
            continue;
        default:
            break;
        }

        if (c < 0x20 || c == '<' || c == '>' || c == '&')
        {
            out += "\\u00";
            out.push_back(kHexDigits[(c >> 4) & 0x0F]);
            out.push_back(kHexDigits[c & 0x0F]);
            continue;
        }

        // U+2028 LINE SEPARATOR / U+2029 PARAGRAPH SEPARATOR are always
        // escaped by Go's encoding/json.
        if (c == 0xE2 && i + 2 < value.size())
        {
            const auto b1 = static_cast<unsigned char>(value[i + 1]);
            const auto b2 = static_cast<unsigned char>(value[i + 2]);
            if (b1 == 0x80 && (b2 == 0xA8 || b2 == 0xA9))
            {
                out += (b2 == 0xA8) ? "\\u2028" : "\\u2029";
                i += 2;
                continue;
            }
        }

        out.push_back(static_cast<char>(c));
    }

    out.push_back('"');
    return out;
}

} // namespace dxh::duwi
