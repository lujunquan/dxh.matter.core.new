/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Cryptographically strong randomness for stableUid and hostEpoch. The
 * implementation uses OpenSSL RAND_bytes; public headers stay SDK-free.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "model/EntityTypes.h"

namespace dxh::platform {

/// Fills `size` bytes from the OS CSPRNG. Returns false and fills `error` on
/// failure.
bool FillRandomBytes(void * data, size_t size, std::string * error = nullptr);

/// A non-zero 128-bit stableUid. Never derives identity from a user-visible
/// string; callers must persist this value once exposed.
std::optional<model::StableUid> GenerateStableUid(std::string * error = nullptr);

/// 32 uppercase hex characters for a new HostRuntime epoch.
std::optional<std::string> GenerateHostEpoch(std::string * error = nullptr);

} // namespace dxh::platform
