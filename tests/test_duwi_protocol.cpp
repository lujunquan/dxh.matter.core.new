/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-independent DUWI protocol primitives in
 * src/duwi: AES/MD5 crypto, HostLogin/API/RPS signatures, MQTT credentials
 * and topics, the LAN UDP frame codec and the batch-command JSON bodies.
 *
 * Golden vectors were generated with go1.27.5 from the actual Go baseline
 * implementation (dxh.homekit.core: udp_package.go, apiservice/module.go,
 * apiservice/account.go, rpsservice/module.go, cloud/module.go,
 * cloud/internal/{publish,subscribe}_handler.go, crypto.go) copied to a
 * throwaway /tmp Go module. No Go code/artefact and no production credential
 * is part of this repository; every key/secret below is a fake test value.
 *
 * CMake-free build (needs OpenSSL libcrypto + headers; Linux: libssl-dev):
 *
 *   macOS / Homebrew OpenSSL:
 *     c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *         tests/test_duwi_protocol.cpp \
 *         src/duwi/Crypto.cpp src/duwi/Json.cpp src/duwi/Signatures.cpp \
 *         src/duwi/Mqtt.cpp src/duwi/UdpPackage.cpp src/duwi/ApiPayloads.cpp \
 *         -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib -lcrypto \
 *         -o out/tests/dxh-duwi-protocol-tests
 *     out/tests/dxh-duwi-protocol-tests
 *
 *   Linux (OpenSSL in the default include/library path):
 *     c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
 *         tests/test_duwi_protocol.cpp \
 *         src/duwi/Crypto.cpp src/duwi/Json.cpp src/duwi/Signatures.cpp \
 *         src/duwi/Mqtt.cpp src/duwi/UdpPackage.cpp src/duwi/ApiPayloads.cpp \
 *         -lcrypto -o out/tests/dxh-duwi-protocol-tests
 *
 *   If OpenSSL lives elsewhere point -I/-L at its include and lib dirs (or
 *   use pkg-config --cflags --libs libcrypto).
 */

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "duwi/ApiPayloads.h"
#include "duwi/Crypto.h"
#include "duwi/Json.h"
#include "duwi/Mqtt.h"
#include "duwi/Signatures.h"
#include "duwi/UdpPackage.h"

namespace {

int gChecks   = 0;
int gFailures = 0;

void Check(bool condition, const char * expression, const char * file, int line)
{
    ++gChecks;
    if (!condition)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

void CheckEqStr(const std::string & actual, std::string_view expected, const char * what, const char * file, int line)
{
    ++gChecks;
    if (actual != expected)
    {
        ++gFailures;
        std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %s\n  expected: %s\n", file, line, what, actual.c_str(),
                     std::string(expected).c_str());
    }
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)
#define CHECK_EQ_STR(actual, expected) CheckEqStr((actual), (expected), #actual, __FILE__, __LINE__)

using namespace dxh::duwi;

constexpr char kHostSequence[] = "A1B2C3D4E5F6";
constexpr char kRandomCode[]   = "Ab3dE9xQ";
constexpr char kHostSecret[]   = "00112233445566778899aabbccddeeff"; // fake AES-128 key (hex)
constexpr char kTimestamp[]    = "1766500000123";

Bytes BytesOf(std::string_view text)
{
    return Bytes(text.begin(), text.end());
}

std::string StringOf(const Bytes & bytes)
{
    return std::string(bytes.begin(), bytes.end());
}

Bytes FromHex(std::string_view hex)
{
    const auto decoded = HexDecode(hex);
    return decoded ? *decoded : Bytes{};
}

void TestHexAndMd5()
{
    CHECK_EQ_STR(HexEncode(Bytes{}), "");
    CHECK_EQ_STR(HexEncode(BytesOf("hello")), "68656c6c6f");
    CHECK_EQ_STR(HexEncode(Bytes{ 0x00, 0xFF }, true), "00FF");
    CHECK_EQ_STR(HexEncode(std::array<std::uint8_t, 2>{ 0xAB, 0xCD }), "abcd");
    CHECK_EQ_STR(HexEncode(std::array<std::uint8_t, 2>{ 0xAB, 0xCD }, true), "ABCD");

    const auto decoded = HexDecode("00ffA5");
    CHECK(decoded.has_value());
    CHECK(decoded && *decoded == Bytes({ 0x00, 0xFF, 0xA5 }));
    const auto empty = HexDecode("");
    CHECK(empty.has_value() && empty->empty());
    CHECK(!HexDecode("0").has_value());
    CHECK(!HexDecode("zz").has_value());
    CHECK(!HexDecode("0g").has_value());
    CHECK(!HexDecode(" 00").has_value());
    CHECK(!HexDecode("00 ").has_value());

    CHECK_EQ_STR(Md5Hex(""), "d41d8cd98f00b204e9800998ecf8427e");
    CHECK_EQ_STR(Md5Hex("abc"), "900150983cd24fb0d6963f7d28e17f72");
    CHECK_EQ_STR(Md5HexUpper("abc"), "900150983CD24FB0D6963F7D28E17F72");
    CHECK_EQ_STR(HexEncode(Md5(BytesOf("abc"))), "900150983cd24fb0d6963f7d28e17f72");
    CHECK(Md5("abc") == Md5(BytesOf("abc")));
}

void TestHostLoginAuthCode()
{
    const std::string concat = std::string(kHostSequence) + kRandomCode + kHostSecret;
    const std::string auth   = HostLoginAuthCode(kHostSequence, kRandomCode, kHostSecret);

    // Go golden: strings.ToUpper(md5.MD5To32(hostSequence + randomCode + hostSecretKey)).
    CHECK_EQ_STR(auth, "0E8EE45EC5F23D18F3CFAD83922FB05C");
    CHECK_EQ_STR(auth, Md5HexUpper(concat));
    CHECK(auth.size() == 32);

    // AUTH case boundary: the wire authCode is UPPER-CASE hex; the plain MD5
    // string is lower-case and, for this vector, different.
    const std::string lower = Md5Hex(concat);
    CHECK(lower != auth);
    CHECK_EQ_STR(lower, "0e8ee45ec5f23d18f3cfad83922fb05c");
    bool allUpperHex = true;
    for (char c : auth)
    {
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')))
        {
            allUpperHex = false;
        }
    }
    CHECK(allUpperHex);
    bool hasNoLowerHex = true;
    for (char c : auth)
    {
        if (c >= 'a' && c <= 'f')
        {
            hasNoLowerHex = false;
        }
    }
    CHECK(hasNoLowerHex);

    // Input is case-sensitive: lower-casing inputs is NOT normalized.
    CHECK(HostLoginAuthCode(kHostSequence, "ab3de9xq", kHostSecret) != auth);
    CHECK(HostLoginAuthCode(kHostSequence, kRandomCode, "00112233445566778899AABBCCDDEEFF") != auth);

    // An empty randomCode is just concatenation, no separator is added.
    CHECK_EQ_STR(HostLoginAuthCode("seq", "", "key"), Md5HexUpper("seqkey"));
}

void TestApiRequestSign()
{
    const std::string secret = "api-fake-secret-001";

    // GET with three params: sorted by key (houseNo, routeNum, terminalSequence),
    // raw values joined with '=' and '&', then secret + timestamp.
    ApiSignParams params{
        { "terminalSequence", kHostSequence },
        { "routeNum", "1" },
        { "houseNo", "HOUSE-0001" },
    };
    auto sign = ApiRequestSign("GET", kTimestamp, params, "", secret);
    CHECK(sign.has_value());
    CHECK_EQ_STR(sign.value_or(""), "9dea5f05cb55a5320fa3e7842583f3a6");

    // Same map, different insertion order -> same sorted sign input.
    ApiSignParams reordered{
        { "houseNo", "HOUSE-0001" },
        { "terminalSequence", kHostSequence },
        { "routeNum", "1" },
    };
    CHECK(ApiRequestSign("GET", kTimestamp, reordered, "", secret) == sign);

    // GET without params and GET with an empty map are both MD5(secret+ts).
    const std::string noParams = ApiRequestSign("GET", kTimestamp, ApiSignParams{}, "", secret).value_or("missing");
    CHECK_EQ_STR(noParams, "3cb5926e868342a60699b8137aec3ea1");
    CHECK_EQ_STR(Md5Hex(secret + kTimestamp), noParams);

    // GET values are used verbatim (raw, not URL-encoded): "a b&c=d", "".
    ApiSignParams rawParams{ { "name", "a b&c=d" }, { "empty", "" } };
    const auto rawSign = ApiRequestSign("GET", kTimestamp, rawParams, "", secret);
    CHECK_EQ_STR(rawSign.value_or(""), "433fd220d91e4d0377c6c5f67e821720");
    CHECK_EQ_STR(Md5Hex("empty=&name=a b&c=d" + secret + kTimestamp), rawSign.value_or(""));

    // Byte-order key sort: uppercase 'A' (0x41) precedes lowercase 'a' (0x61).
    ApiSignParams caseParams{ { "a", "1" }, { "A", "2" } };
    const auto caseSign = ApiRequestSign("GET", kTimestamp, caseParams, "", secret);
    CHECK_EQ_STR(caseSign.value_or(""), "1803cd8c01c605f277c18162b6ab7088");

    // GET ignores the body (the Go function does not inspect body on GET).
    CHECK(ApiRequestSign("GET", kTimestamp, params, "ignored-body", secret) == sign);

    // POST: MD5(body + secret + timestamp) over the exact body bytes.
    const std::string body = "{\"houseNo\":\"HOUSE-0001\",\"deviceNo\":\"device-0001\",\"commands\":[{\"on\":\"value\"}]}";
    CHECK(body.size() == 77);
    const auto postSign = ApiRequestSign("POST", kTimestamp, ApiSignParams{}, body, secret);
    CHECK_EQ_STR(postSign.value_or(""), "afc251a83ee7a20087f97d81c9c042b7");
    CHECK_EQ_STR(Md5Hex(body + secret + kTimestamp), postSign.value_or(""));

    // Empty / missing POST body is replaced by the literal "{}".
    const auto emptyPost = ApiRequestSign("POST", kTimestamp, ApiSignParams{}, "", secret);
    CHECK_EQ_STR(emptyPost.value_or(""), "ae90d43b71967152cf6c3dc54a965826");
    CHECK_EQ_STR(Md5Hex("{}" + secret + kTimestamp), emptyPost.value_or(""));
    CHECK(ApiRequestSign("POST", kTimestamp, ApiSignParams{}, "{}", secret) == emptyPost);
    CHECK(emptyPost != std::optional<std::string>(Md5Hex(secret + kTimestamp)));

    // POST ignores params (they are only for GET).
    CHECK(ApiRequestSign("POST", kTimestamp, params, body, secret) == postSign);

    CHECK_EQ_STR(
        ApiRequestSign("PUT", kTimestamp, ApiSignParams{}, "{\"refreshToken\":\"fake-refresh-token\"}", secret).value_or(""),
        "f76338e5dc4402c5cdd85feb0768ea36");
    CHECK_EQ_STR(ApiRequestSign("DELETE", kTimestamp, ApiSignParams{}, "{\"deviceNo\":\"device-0001\"}", secret).value_or(""),
                 "501aad6fe5ff3b1466e9d3165ae6d6c0");

    // Sign is lower-case hex for the common API signature (unlike authCode).
    CHECK(postSign.has_value() && postSign->size() == 32);
    bool lowerCaseHex = true;
    for (char c : postSign.value_or(""))
    {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
        {
            lowerCaseHex = false;
        }
    }
    CHECK(lowerCaseHex);

    // Go only accepts the exact upper-case method literals.
    CHECK(!ApiRequestSign("get", kTimestamp, params, "", secret).has_value());
    CHECK(!ApiRequestSign("post", kTimestamp, params, body, secret).has_value());
    CHECK(!ApiRequestSign("PATCH", kTimestamp, params, "", secret).has_value());
    CHECK(!ApiRequestSign("", kTimestamp, params, "", secret).has_value());
    CHECK(!ApiRequestSign(" GET", kTimestamp, params, "", secret).has_value());
}

void TestRpsSignatures()
{
    const std::string clientId  = "3f4a0c1e-2b7d-4f4e-9a11-0123456789ab";
    const std::string rpsSecret = "rps-fake-secret-001";
    const std::string appKey    = "rps-fake-appkey";

    CHECK_EQ_STR(RpsLinkSign(clientId, rpsSecret, kTimestamp), "28c71b35e636f814550ef11024c787c5");
    CHECK_EQ_STR(Md5Hex(clientId + rpsSecret + kTimestamp), RpsLinkSign(clientId, rpsSecret, kTimestamp));

    const std::string link = RpsLinkMessage(clientId, appKey, kTimestamp, rpsSecret);
    CHECK_EQ_STR(link,
                 "LINK {\"clientID\":\"3f4a0c1e-2b7d-4f4e-9a11-0123456789ab\","
                 "\"appKey\":\"rps-fake-appkey\",\"time\":\"1766500000123\","
                 "\"sign\":\"28c71b35e636f814550ef11024c787c5\"}");

    // appKey is not part of the LINK sign input.
    const std::string otherAppKey = RpsLinkMessage(clientId, "different-appkey", kTimestamp, rpsSecret);
    CHECK(otherAppKey.find("\"sign\":\"28c71b35e636f814550ef11024c787c5\"") != std::string::npos);

    CHECK_EQ_STR(RpsBindMessage("fake-access-token-abc", "HOUSE-0001"),
                 "BIND {\"accessToken\":\"fake-access-token-abc\","
                 "\"houseNo\":\"HOUSE-0001\"}");
    CHECK_EQ_STR(std::string(kRpsCloseMessage), "CLOSE");
    CHECK_EQ_STR(std::string(kRpsKeepAliveMessage), "KEEPALIVE");

    // Go json.Marshal escaping (HTML escaping on by default): < > & quote
    // backslash tab and U+2028 all come out escaped.
    const std::string accessToken = "a<b>&\"c\\d\te";
    const std::string houseNo     = std::string("H") + "\xE2\x80\xA8" + "X";
    CHECK_EQ_STR(RpsBindMessage(accessToken, houseNo),
                 "BIND {\"accessToken\":\"a\\u003cb\\u003e\\u0026\\\"c\\\\d\\te\","
                 "\"houseNo\":\"H\\u2028X\"}");
    CHECK_EQ_STR(JsonQuote(accessToken), "\"a\\u003cb\\u003e\\u0026\\\"c\\\\d\\te\"");
    CHECK_EQ_STR(JsonQuote("say \"hi\"\n"), "\"say \\\"hi\\\"\\n\"");
}

void TestMqttCredentialsAndTopics()
{
    const std::string clientId = MqttClientId(kHostSequence, kTimestamp);
    CHECK_EQ_STR(clientId, "duwi_host_A1B2C3D4E5F6_1766500000123");
    CHECK_EQ_STR(MqttUsername(kHostSequence), "duwi_host_0_A1B2C3D4E5F6");

    const auto password = MqttPassword(clientId, kHostSecret);
    CHECK(password.has_value());
    CHECK_EQ_STR(password.value_or(""),
                 "C6807A6CEA70FEC0BDB8AB95EC63712C3C70A33AEAE9357353077D718F227CC1"
                 "AF5CC61B6C93BCEB28D4FD3869E9849D");

    // Password is UPPER-CASE hex of the AES-CBC/PKCS#7 ciphertext of clientId.
    bool passwordIsUpperHex = password.has_value() && !password->empty();
    for (char c : password.value_or(""))
    {
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')))
        {
            passwordIsUpperHex = false;
        }
    }
    CHECK(passwordIsUpperHex);
    const Bytes ciphertext = FromHex(password.value_or(""));
    Bytes decrypted;
    CHECK(DuwiAesDecrypt(ciphertext, kHostSecret, decrypted));
    CHECK_EQ_STR(StringOf(decrypted), clientId);

    // A new timestamp changes the clientId and therefore its password.
    const std::string otherClientId = MqttClientId(kHostSequence, "1766500000999");
    CHECK(otherClientId != clientId);
    CHECK(MqttPassword(otherClientId, kHostSecret) != password);

    // Bad hex key or wrong key length -> nullopt.
    CHECK(!MqttPassword(clientId, "zz").has_value());
    CHECK(!MqttPassword(clientId, "0011").has_value());

    const MqttTopics topics = BuildMqttTopics("MODEL-TEST", kHostSequence);
    CHECK_EQ_STR(topics.systemServicePublish, "sys/MODEL-TEST/A1B2C3D4E5F6/general/service/post");
    CHECK_EQ_STR(topics.terminalPropertyPublish, "terminal/MODEL-TEST/A1B2C3D4E5F6/thing/property/post");
    CHECK_EQ_STR(topics.terminalServicePublish, "terminal/MODEL-TEST/A1B2C3D4E5F6/thing/service/operate_reply");
    CHECK_EQ_STR(topics.terminalEventPublish, "terminal/MODEL-TEST/A1B2C3D4E5F6/thing/event/post");
    CHECK_EQ_STR(topics.devicePropertyPublish, "device/MODEL-TEST/A1B2C3D4E5F6/thing/property/post");
    CHECK_EQ_STR(topics.deviceServicePublish, "device/MODEL-TEST/A1B2C3D4E5F6/thing/service/operate_reply");
    CHECK_EQ_STR(topics.systemServiceSubscribe, "sys/MODEL-TEST/A1B2C3D4E5F6/general/service/send");
    CHECK_EQ_STR(topics.terminalPropertySubscribe, "terminal/MODEL-TEST/A1B2C3D4E5F6/thing/property/set");
    CHECK_EQ_STR(topics.terminalServiceSubscribe, "terminal/MODEL-TEST/A1B2C3D4E5F6/thing/service/operate");
    CHECK_EQ_STR(topics.devicePropertySubscribe, "device/MODEL-TEST/A1B2C3D4E5F6/thing/property/set");
    CHECK_EQ_STR(topics.deviceServiceSubscribe, "device/MODEL-TEST/A1B2C3D4E5F6/thing/service/operate");
}

struct AesVector
{
    const char * keyHex;
    const char * plainHex;
    const char * cipherHex;
};

void CheckAesVector(const AesVector & vector)
{
    const Bytes key            = FromHex(vector.keyHex);
    const Bytes plain          = FromHex(vector.plainHex);
    const Bytes expectedCipher = FromHex(vector.cipherHex);

    Bytes cipher;
    std::string error;
    CHECK(DuwiAesEncrypt(plain, vector.keyHex, cipher, &error));
    CHECK_EQ_STR(HexEncode(cipher), vector.cipherHex);
    CHECK(cipher == expectedCipher);

    Bytes roundTrip;
    CHECK(DuwiAesDecrypt(expectedCipher, vector.keyHex, roundTrip, &error));
    CHECK(roundTrip == plain);

    // The DUWI IV is MD5 of the decoded key bytes; the raw AES-CBC helper with
    // that IV must produce the same ciphertext.
    const auto digest = Md5(key);
    const Bytes iv(digest.begin(), digest.end());
    Bytes rawCipher;
    CHECK(AesCbcPkcs7Encrypt(plain, key, iv, rawCipher, &error));
    CHECK(rawCipher == expectedCipher);
}

void TestAesKnownVectors()
{
    // Go oracle vectors: keyHex, plaintext hex, ciphertext hex. The first
    // plaintext is "hello duwi"; the second is a small JSON payload.
    static const AesVector kAesVectors[] = {
        // AES-128 (16-byte key)
        { "00112233445566778899aabbccddeeff", "68656c6c6f2064757769", "9c95d62dc029d333b1edd5774e25c6bb" },
        { "00112233445566778899aabbccddeeff", "7b2274797065223a227379732e6f70222c2276657273696f6e223a22312e30227d",
          "56d74fa4ae89876890fb78d82dc0188a15b349d2ab44e99f07c421238b273f7c"
          "c3481a11be5fd8c54c3f731495534fd8" },
        { "00112233445566778899aabbccddeeff", "30313233343536373839616263646566",
          "c34e752339262e045055015c84d399469b2217a5050192836964c08a6eef0e46" },
        // AES-192 (24-byte key)
        { "00112233445566778899aabbccddeeff1021324354657687", "68656c6c6f2064757769", "15ea1aa8bd23f5be088324c59fb52bba" },
        { "00112233445566778899aabbccddeeff1021324354657687", "7b2274797065223a227379732e6f70222c2276657273696f6e223a22312e30227d",
          "7e502333bb01b5b71ee70a6a7fad11928270186bb076512aeefd0aaf7a544eb5"
          "469a1ffc45f0096023e4ab8339c4190e" },
        { "00112233445566778899aabbccddeeff1021324354657687", "30313233343536373839616263646566",
          "aa5b9cfe505a22b08e3e5c1bfff91f56f7ae700368fcb524c0b19efe1ab06cf6" },
        // AES-256 (32-byte key)
        { "00112233445566778899aabbccddeeff102132435465768798a9bacbdcedfe0f", "68656c6c6f2064757769",
          "43a1c580f3e0e86baa7fae3a2a62384e" },
        { "00112233445566778899aabbccddeeff102132435465768798a9bacbdcedfe0f",
          "7b2274797065223a227379732e6f70222c2276657273696f6e223a22312e30227d",
          "cf70ac0d2f739d415c61c8c1f00cc143a46ba3bb37fffcd1a8472344e736180e"
          "070556f747feab09712e938e95aa9f2b" },
        { "00112233445566778899aabbccddeeff102132435465768798a9bacbdcedfe0f", "30313233343536373839616263646566",
          "eb479d46afac4c402bc15c1ed8a5af4ef668ea6aab8c59568da225efc1d91c75" },
    };

    for (const AesVector & vector : kAesVectors)
    {
        CheckAesVector(vector);
    }

    // NIST SP 800-38A AES-128-CBC first block with PKCS#7 padding appended by
    // Go's crypto.AesEncrypt: key/IV/plaintext below are the published vector
    // values; the trailing block is PKCS#7 (0x10 * 16).
    const Bytes nistKey   = FromHex("2b7e151628aed2a6abf7158809cf4f3c");
    const Bytes nistIv    = FromHex("000102030405060708090a0b0c0d0e0f");
    const Bytes nistPlain = FromHex("6bc1bee22e409f96e93d7e117393172a");
    Bytes nistCipher;
    std::string error;
    CHECK(AesCbcPkcs7Encrypt(nistPlain, nistKey, nistIv, nistCipher, &error));
    CHECK_EQ_STR(HexEncode(nistCipher), "7649abac8119b246cee98e9b12e9197d8964e0b149c10b7b682e6e39aaeb731c");
}

void TestAesRoundTripsAndErrors()
{
    const std::vector<std::string> keys{
        "00112233445566778899aabbccddeeff",
        "00112233445566778899aabbccddeeff1021324354657687",
        "00112233445566778899aabbccddeeff102132435465768798a9bacbdcedfe0f",
    };
    const std::size_t sizes[] = { 0, 1, 15, 16, 17, 31, 32, 33, 63, 64, 100, 255, 256 };

    for (const std::string & key : keys)
    {
        for (std::size_t n : sizes)
        {
            Bytes plain(n);
            for (std::size_t i = 0; i < n; ++i)
            {
                plain[i] = static_cast<std::uint8_t>((i * 73u + 29u) & 0xFFu);
            }
            Bytes cipher;
            Bytes decrypted;
            std::string error;
            CHECK(DuwiAesEncrypt(plain, key, cipher, &error));
            CHECK(cipher.size() == (n / 16 + 1) * 16);
            CHECK(DuwiAesDecrypt(cipher, key, decrypted, &error));
            CHECK(decrypted == plain);
        }
    }

    const Bytes key   = FromHex(kHostSecret);
    const Bytes iv    = FromHex("000102030405060708090a0b0c0d0e0f");
    const Bytes plain = BytesOf("hello duwi");
    Bytes out;
    std::string error;

    CHECK(!AesCbcPkcs7Encrypt(plain, Bytes(15, 0), iv, out, &error));
    CHECK(!error.empty());
    CHECK(out.empty());
    CHECK(!AesCbcPkcs7Encrypt(plain, key, Bytes(15, 0), out, &error));
    CHECK(!AesCbcPkcs7Decrypt(Bytes(16, 0), key, Bytes(15, 0), out, &error));
    CHECK(!AesCbcPkcs7Decrypt(Bytes{}, key, iv, out, &error));
    CHECK(!AesCbcPkcs7Decrypt(Bytes(15, 0), key, iv, out, &error));
    CHECK(!AesCbcPkcs7Decrypt(Bytes(1, 0), key, iv, out, &error));

    // A corrupted ciphertext must be rejected (padding validation), not
    // silently decrypted like Go's unchecked pkcs7UnPadding would.
    Bytes corrupted  = FromHex("9c95d62dc029d333b1edd5774e25c6bb");
    corrupted.back() = static_cast<std::uint8_t>(corrupted.back() ^ 0xFF);
    error.clear();
    CHECK(!DuwiAesDecrypt(corrupted, kHostSecret, out, &error));
    CHECK(!error.empty());
    CHECK(out.empty());

    // Truncated ciphertext and invalid hex keys are errors too.
    const Bytes goodCipher = FromHex("9c95d62dc029d333b1edd5774e25c6bb");
    Bytes truncated(goodCipher.begin(), goodCipher.end() - 1);
    CHECK(!DuwiAesDecrypt(truncated, kHostSecret, out, &error));
    CHECK(!DuwiAesDecrypt(goodCipher, "zz", out, &error));
    CHECK(!DuwiAesDecrypt(goodCipher, "00112233", out, &error));
    CHECK(!DuwiAesEncrypt(plain, "zz", out, &error));

    // Uppercase hex key must produce the same result as the lowercase form.
    Bytes lowerCipher;
    Bytes upperCipher;
    CHECK(DuwiAesEncrypt(plain, "00112233445566778899aabbccddeeff", lowerCipher));
    CHECK(DuwiAesEncrypt(plain, "00112233445566778899AABBCCDDEEFF", upperCipher));
    CHECK(lowerCipher == upperCipher);
}

// Go NewUDPPackage("000102030405", []byte{1,2,3}, true), MessageID "A1B2".
constexpr char kUdpReqAckGolden[] = "FAAF01A1B200010203040503010203FBBF";

// Go NewUDPPackage("A1B2C3D4E5F6", payload300, false), MessageID "0F1E",
// payload[i] = byte(i % 251).
constexpr char kUdpReqNoAck300Golden[] =
    "FAAF120F1EA1B2C3D4E5F6012C000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F202122"
    "232425262728292A2B2C2D2E2F303132333435363738393A3B3C3D3E3F404142434445464748494A4B4C4D4E4F505152"
    "535455565758595A5B5C5D5E5F606162636465666768696A6B6C6D6E6F707172737475767778797A7B7C7D7E7F808182"
    "838485868788898A8B8C8D8E8F909192939495969798999A9B9C9D9E9FA0A1A2A3A4A5A6A7A8A9AAABACADAEAFB0B1B2"
    "B3B4B5B6B7B8B9BABBBCBDBEBFC0C1C2C3C4C5C6C7C8C9CACBCCCDCECFD0D1D2D3D4D5D6D7D8D9DADBDCDDDEDFE0E1E2"
    "E3E4E5E6E7E8E9EAEBECEDEEEFF0F1F2F3F4F5F6F7F8F9FA000102030405060708090A0B0C0D0E0F1011121314151617"
    "18191A1B1C1D1E1F202122232425262728292A2B2C2D2E2F30FBBF";

void TestUdpGoldenFrames()
{
    std::string error;

    UdpPackage request = MakeUdpPackage("000102030405", Bytes{ 0x01, 0x02, 0x03 }, true);
    request.messageId  = "A1B2";
    Bytes serialized;
    CHECK(SerializeUdpPackage(request, serialized, &error));
    CHECK_EQ_STR(HexEncode(serialized, true), kUdpReqAckGolden);

    UdpPackage parsed;
    CHECK(ParseUdpPackage(serialized, parsed, &error));
    CHECK(parsed.version == 0);
    CHECK(parsed.msgType == kUdpMsgTypeRequestAck);
    CHECK(parsed.reserved == 0);
    CHECK(parsed.payloadLenByteCount == 1);
    CHECK_EQ_STR(parsed.messageId, "A1B2");
    CHECK_EQ_STR(parsed.deviceId, "000102030405");
    CHECK(parsed.payload == Bytes({ 0x01, 0x02, 0x03 }));

    Bytes payload300(300);
    for (std::size_t i = 0; i < payload300.size(); ++i)
    {
        payload300[i] = static_cast<std::uint8_t>(i % 251);
    }
    UdpPackage noAck = MakeUdpPackage("A1B2C3D4E5F6", payload300, false);
    noAck.messageId  = "0F1E";
    CHECK(noAck.payloadLenByteCount == 2);
    CHECK(SerializeUdpPackage(noAck, serialized, &error));
    CHECK_EQ_STR(HexEncode(serialized, true), kUdpReqNoAck300Golden);
    CHECK(ParseUdpPackage(serialized, parsed, &error));
    CHECK(parsed.msgType == kUdpMsgTypeRequest);
    CHECK(parsed.payloadLenByteCount == 2);
    CHECK(parsed.payload == payload300);

    // Go NewUDPHeartPackage("FFFFFFFFFFFF") with MessageID "A1B2".
    UdpPackage heartbeat = MakeUdpHeartbeatPackage("FFFFFFFFFFFF");
    heartbeat.messageId  = "A1B2";
    CHECK(SerializeUdpPackage(heartbeat, serialized, &error));
    CHECK_EQ_STR(HexEncode(serialized, true), "FAAF00A1B2FFFFFFFFFFFFFBBF");
    CHECK(serialized.size() == kUdpMinFrameSize);
    CHECK(ParseUdpPackage(serialized, parsed, &error));
    CHECK(parsed.payload.empty());
    CHECK(parsed.msgType == 0);
    CHECK(parsed.payloadLenByteCount == 0);
    CHECK_EQ_STR(std::string(kUdpSendDeviceId), "FFFFFFFFFFFF");

    // Go NewUDPReplyPackage("A1B2C3D4E5F6", "A1B2").
    UdpPackage reply = MakeUdpReplyPackage("A1B2C3D4E5F6", "A1B2");
    CHECK(SerializeUdpPackage(reply, serialized, &error));
    CHECK_EQ_STR(HexEncode(serialized, true), "FAAF20A1B2A1B2C3D4E5F6FBBF");
    CHECK(ParseUdpPackage(serialized, parsed, &error));
    CHECK(parsed.msgType == kUdpMsgTypeReply);
    CHECK(parsed.payload.empty());
    CHECK_EQ_STR(parsed.messageId, "A1B2");

    // 3-byte length field: Go NewUDPPackage("001122334455", 65536-byte
    // payload, false), MessageID "FFFF". The Go oracle supplied the frame
    // length and MD5 (the full frame is not repeated here).
    Bytes bigPayload(65536);
    for (std::size_t i = 0; i < bigPayload.size(); ++i)
    {
        bigPayload[i] = static_cast<std::uint8_t>(i & 0xFF);
    }
    UdpPackage big = MakeUdpPackage("001122334455", bigPayload, false);
    big.messageId  = "FFFF";
    CHECK(big.payloadLenByteCount == 3);
    CHECK(SerializeUdpPackage(big, serialized, &error));
    CHECK(serialized.size() == 65552);
    CHECK_EQ_STR(HexEncode(serialized, true).substr(0, 28), "FAAF13FFFF001122334455010000");
    CHECK_EQ_STR(HexEncode(Md5(serialized)), "da31325589bdc98659a1aeb4d817952d");
    CHECK(ParseUdpPackage(serialized, parsed, &error));
    CHECK(parsed.payloadLenByteCount == 3);
    CHECK(parsed.payload == bigPayload);

    // The Go unit-test sample packet (udp_package_test.go):
    //   FA AF C2 12 AF 11 22 EF 44 55 2F 00 04 48 65 6C 6C FB BF
    // Note: the Go test comment says "Reserved=2" and payload "Hello", but
    // the bytes actually decode to reserved=0 and payload "Hell" (4 bytes).
    const Bytes sample = FromHex("FAAFC212AF1122EF44552F000448656C6CFBBF");
    CHECK(sample.size() == 19);
    CHECK(ParseUdpPackage(sample, parsed, &error));
    CHECK(parsed.version == 3);
    CHECK(parsed.msgType == 0);
    CHECK(parsed.reserved == 0);
    CHECK(parsed.payloadLenByteCount == 2);
    CHECK_EQ_STR(parsed.messageId, "12AF");
    CHECK_EQ_STR(parsed.deviceId, "1122EF44552F");
    CHECK_EQ_STR(StringOf(parsed.payload), "Hell");
    CHECK(parsed.payload.size() == 4);
}

void TestUdpRoundTripsAndWidths()
{
    CHECK(UdpPayloadLengthByteCount(0) == 0);
    CHECK(UdpPayloadLengthByteCount(1) == 1);
    CHECK(UdpPayloadLengthByteCount(0xFF) == 1);
    CHECK(UdpPayloadLengthByteCount(0x100) == 2);
    CHECK(UdpPayloadLengthByteCount(0xFFFF) == 2);
    CHECK(UdpPayloadLengthByteCount(0x10000) == 3);
    CHECK(UdpPayloadLengthByteCount(0xFFFFFF) == 3);
    CHECK(UdpPayloadLengthByteCount(0x1000000) == 0);

    const std::size_t sizes[] = { 0, 1, 2, 3, 15, 16, 254, 255, 256, 257, 300, 65535, 65536 };
    for (bool needAck : { true, false })
    {
        for (std::size_t n : sizes)
        {
            Bytes payload(n);
            for (std::size_t i = 0; i < n; ++i)
            {
                payload[i] = static_cast<std::uint8_t>((i * 131u + 17u) & 0xFFu);
            }
            UdpPackage package = MakeUdpPackage("010203040506", payload, needAck);
            package.messageId  = "0A1B";
            CHECK(package.payloadLenByteCount == UdpPayloadLengthByteCount(n));
            CHECK(package.msgType == (needAck ? kUdpMsgTypeRequestAck : kUdpMsgTypeRequest));

            Bytes frame;
            std::string error;
            CHECK(SerializeUdpPackage(package, frame, &error));
            CHECK(frame.size() == 13 + package.payloadLenByteCount + n);
            CHECK(frame[0] == 0xFA && frame[1] == 0xAF);
            CHECK(frame[2] == static_cast<std::uint8_t>((package.msgType << 4) | package.payloadLenByteCount));
            CHECK(frame[frame.size() - 2] == 0xFB && frame[frame.size() - 1] == 0xBF);

            UdpPackage parsed;
            CHECK(ParseUdpPackage(frame, parsed, &error));
            CHECK(parsed.version == 0);
            CHECK(parsed.reserved == 0);
            CHECK(parsed.msgType == package.msgType);
            CHECK(parsed.payloadLenByteCount == package.payloadLenByteCount);
            CHECK_EQ_STR(parsed.messageId, "0A1B");
            CHECK_EQ_STR(parsed.deviceId, "010203040506");
            CHECK(parsed.payload == payload);
        }
    }

    // Empty messageId is generated during serialization; the input object is
    // not mutated and the generated ID has Go's 4-hex-char shape.
    UdpPackage unnamed = MakeUdpPackage("010203040506", Bytes{ 7 }, false);
    CHECK(unnamed.messageId.empty());
    Bytes frame;
    CHECK(SerializeUdpPackage(unnamed, frame));
    CHECK(unnamed.messageId.empty());
    UdpPackage parsed;
    CHECK(ParseUdpPackage(frame, parsed));
    CHECK(parsed.messageId.size() == 4);
    CHECK(Md5(HexDecode(parsed.messageId).value_or(Bytes{})).size() == 16);

    for (int i = 0; i < 32; ++i)
    {
        const std::string id = GenerateUdpMessageId();
        const auto bytes     = HexDecode(id);
        CHECK(id.size() == 4);
        CHECK(bytes.has_value() && bytes->size() == 2);
        CHECK(bytes && (*bytes)[0] >= 0x10 && (*bytes)[1] >= 0x10);
    }

    // Serialization input validation: identifiers must be exactly 2/6 bytes,
    // and the cached length width must agree with the payload.
    UdpPackage bad          = MakeUdpPackage("010203040506", Bytes{ 1 }, false);
    bad.messageId           = "A1B2";
    bad.payloadLenByteCount = 2;
    Bytes out;
    std::string error;
    CHECK(!SerializeUdpPackage(bad, out, &error));
    CHECK(!error.empty());
    CHECK(out.empty());

    bad           = MakeUdpPackage("010203040506", Bytes{ 1 }, false);
    bad.messageId = "XYZ";
    CHECK(!SerializeUdpPackage(bad, out, &error));
    bad           = MakeUdpPackage("010203040506", Bytes{ 1 }, false);
    bad.messageId = "A1B2C3";
    CHECK(!SerializeUdpPackage(bad, out, &error));
    bad           = MakeUdpPackage("010203040506", Bytes{ 1 }, false);
    bad.messageId = "A1B2";
    bad.deviceId  = "00112233";
    CHECK(!SerializeUdpPackage(bad, out, &error));
    bad.deviceId = "00112233445566";
    CHECK(!SerializeUdpPackage(bad, out, &error));
    bad.deviceId = "00112233445G";
    CHECK(!SerializeUdpPackage(bad, out, &error));

    // 0x1000000 (one byte beyond the 3-byte field) must be refused.
    const Bytes tooBig(kUdpMaxPayloadLength + 1, 0);
    UdpPackage oversized = MakeUdpPackage("010203040506", tooBig, false);
    oversized.messageId  = "A1B2";
    CHECK(!SerializeUdpPackage(oversized, out, &error));
    CHECK(!error.empty());
}

void TestUdpMalformedFrames()
{
    const Bytes valid = FromHex(kUdpReqAckGolden);
    UdpPackage parsed;
    std::string error;

    CHECK(!ParseUdpPackage(Bytes{}, parsed, &error));
    CHECK_EQ_STR(error, "insufficient data length");

    Bytes shortFrame(valid.begin(), valid.begin() + 12);
    CHECK(!ParseUdpPackage(shortFrame, parsed, &error));
    CHECK_EQ_STR(error, "insufficient data length");

    Bytes badHeader = valid;
    badHeader[0]    = 0x00;
    CHECK(!ParseUdpPackage(badHeader, parsed, &error));
    CHECK(error.find("invalid Header") != std::string::npos);

    Bytes badFooter  = valid;
    badFooter.back() = 0x00;
    CHECK(!ParseUdpPackage(badFooter, parsed, &error));
    CHECK(error.find("invalid Footer") != std::string::npos);

    // PayloadLen says 4, but only 3 payload bytes (plus footer) are present.
    Bytes badLength = valid;
    badLength[11]   = 0x04;
    CHECK(!ParseUdpPackage(badLength, parsed, &error));
    CHECK(error.find("does not match the Payload length") != std::string::npos);

    // The length field claims 3 bytes but the frame ends before them.
    Bytes truncatedLength = valid;
    truncatedLength[2]    = 0x03;
    truncatedLength.resize(13);
    CHECK(!ParseUdpPackage(truncatedLength, parsed, &error));
    CHECK(error.find("insufficient to parse the Payload length field") != std::string::npos);

    // PayloadLenByteCount=0 with payload bytes present: parser takes the first
    // payload bytes as the footer and fails.
    Bytes noLength = valid;
    noLength[2]    = 0x00;
    CHECK(!ParseUdpPackage(noLength, parsed, &error));

    // Error paths reset the output object.
    CHECK(parsed.messageId.empty() && parsed.deviceId.empty() && parsed.payload.empty());

    // Like Go, bytes after the footer are ignored ("sticky packet" data).
    Bytes trailing = valid;
    trailing.insert(trailing.end(), { 0x00, 0x01, 0x02 });
    CHECK(ParseUdpPackage(trailing, parsed, &error));
    CHECK(parsed.payload == Bytes({ 0x01, 0x02, 0x03 }));

    // Go parity quirk: ResolveUDPPackage only checks the footer when at least
    // two bytes remain after the payload. This 13-byte frame (length-byte
    // count 1, length byte 0, no footer at all) is accepted by Go and by this
    // port; it is recorded here so the port's leniency is explicit.
    const Bytes noFooter = FromHex("FAAF01A1B20011223344550000");
    CHECK(noFooter.size() == 13);
    CHECK(ParseUdpPackage(noFooter, parsed, &error));
    CHECK(parsed.payload.empty());
    CHECK(parsed.payloadLenByteCount == 1);
    CHECK_EQ_STR(parsed.messageId, "A1B2");
    CHECK_EQ_STR(parsed.deviceId, "001122334455");
}

void TestApiPayloads()
{
    const std::vector<std::string> commands{
        "{\"brightness\":\"value\",\"on\":\"value\"}",
        "{\"power\":\"value\"}",
    };

    CHECK_EQ_STR(BuildDeviceBatchCommandOperateJson("HOUSE-0001", "device-0001", commands),
                 "{\"houseNo\":\"HOUSE-0001\",\"deviceNo\":\"device-0001\","
                 "\"commands\":[{\"brightness\":\"value\",\"on\":\"value\"},"
                 "{\"power\":\"value\"}]}");
    CHECK_EQ_STR(BuildDeviceGroupBatchCommandOperateJson("HOUSE-0001", "group-0001", commands),
                 "{\"houseNo\":\"HOUSE-0001\",\"deviceGroupNo\":\"group-0001\","
                 "\"commands\":[{\"brightness\":\"value\",\"on\":\"value\"},"
                 "{\"power\":\"value\"}]}");

    CHECK_EQ_STR(BuildDeviceBatchCommandOperateJson("house", "dev", {}),
                 "{\"houseNo\":\"house\",\"deviceNo\":\"dev\",\"commands\":[]}");
    CHECK_EQ_STR(BuildDeviceGroupBatchCommandOperateJson("house", "group", {}),
                 "{\"houseNo\":\"house\",\"deviceGroupNo\":\"group\",\"commands\":[]}");

    // Escaping in the request fields follows Go json.Marshal.
    CHECK_EQ_STR(BuildDeviceBatchCommandOperateJson("a\"b", "c\\d", {}),
                 "{\"houseNo\":\"a\\\"b\",\"deviceNo\":\"c\\\\d\",\"commands\":[]}");

    CHECK_EQ_STR(std::string(kDeviceBatchCommandOperatePath), "/device/batchCommandOperate");
    CHECK_EQ_STR(std::string(kDeviceGroupBatchCommandOperatePath), "/deviceGroup/batchCommandOperate");
}

} // namespace

int main()
{
    TestHexAndMd5();
    TestHostLoginAuthCode();
    TestApiRequestSign();
    TestRpsSignatures();
    TestMqttCredentialsAndTopics();
    TestAesKnownVectors();
    TestAesRoundTripsAndErrors();
    TestUdpGoldenFrames();
    TestUdpRoundTripsAndWidths();
    TestUdpMalformedFrames();
    TestApiPayloads();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
