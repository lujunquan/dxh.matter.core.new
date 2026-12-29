/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "platform/SecureRandom.h"

#include <algorithm>
#include <cstdint>
#include <openssl/err.h>
#include <openssl/rand.h>

#include "duwi/Crypto.h"

namespace dxh::platform {

namespace {

std::string LastOpenSslError()
{
    const unsigned long code = ERR_get_error();
    if (code == 0)
    {
        return "RAND_bytes failed";
    }
    char buffer[256];
    // OpenSSL declares the error code as unsigned long, BoringSSL as
    // uint32_t; this cast is valid for both.
    ERR_error_string_n(static_cast<uint32_t>(code), buffer, sizeof(buffer));
    return std::string(buffer);
}

} // namespace

bool FillRandomBytes(void * data, size_t size, std::string * error)
{
    if (size > 0 && data == nullptr)
    {
        if (error != nullptr)
        {
            *error = "null buffer for random data";
        }
        return false;
    }
    if (size == 0)
    {
        return true;
    }
    // OpenSSL declares the length as int, BoringSSL as size_t.
#if defined(OPENSSL_IS_BORINGSSL)
    const int randomResult = RAND_bytes(static_cast<unsigned char *>(data), size);
#else
    const int randomResult = RAND_bytes(static_cast<unsigned char *>(data), static_cast<int>(size));
#endif
    if (randomResult != 1)
    {
        if (error != nullptr)
        {
            *error = LastOpenSslError();
        }
        return false;
    }
    return true;
}

std::optional<model::StableUid> GenerateStableUid(std::string * error)
{
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        model::StableUid uid{};
        if (!FillRandomBytes(uid.data(), uid.size(), error))
        {
            return std::nullopt;
        }
        if (!std::all_of(uid.begin(), uid.end(), [](const uint8_t byte) { return byte == 0; }))
        {
            return uid;
        }
    }
    if (error != nullptr)
    {
        *error = "random generator repeatedly returned zero stableUid";
    }
    return std::nullopt;
}

std::optional<std::string> GenerateHostEpoch(std::string * error)
{
    model::StableUid bytes{};
    if (!FillRandomBytes(bytes.data(), bytes.size(), error))
    {
        return std::nullopt;
    }
    return duwi::HexEncode(bytes, true);
}

} // namespace dxh::platform
