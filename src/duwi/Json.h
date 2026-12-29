/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Tiny JSON string quoting helper for the few protocol messages src/duwi
 * builds itself (RPS LINK/BIND, batch command bodies). Deliberately not a
 * JSON parser.
 */

#pragma once

#include <string>
#include <string_view>

namespace dxh::duwi {

/// Returns a JSON string literal, quotes included. Escaping mirrors Go's
/// encoding/json with HTML escaping enabled (json.Marshal default): quote,
/// backslash, control characters, '<', '>', '&' and U+2028/U+2029 are
/// escaped. Input is assumed to be valid UTF-8.
std::string JsonQuote(std::string_view value);

} // namespace dxh::duwi
