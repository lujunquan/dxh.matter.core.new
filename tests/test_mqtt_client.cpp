/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-independent MQTT 3.1.1 client:
 *   - MqttCodec.*  : remaining-length varints, incremental framing, CONNECT /
 *                    SUBSCRIBE / PUBLISH encoding, CONNACK/SUBACK/PUBLISH
 *                    parsing, strict malformed-input rejection, long payloads;
 *   - MqttClient.* : loopback fake-arg broker (127.0.0.1, port 0,
 *                    std::thread) that parses the bytes the client sends:
 *                    CONNECT fields, the five DUWI subscribe topics / QoS 0,
 *                    raw inbound PUBLISH delivery (QoS 0 and QoS 1 + PUBACK),
 *                    outbound PUBLISH, PINGREQ/PINGRESP, Ping timeout,
 *                    disconnect and Stop() waking a blocked reader, reconnect
 *                    with freshly derived DUWI credentials, malformed-server-
 *                    packet handling and CONNACK refusal.
 *
 * No external network is used: the fake broker only listens on 127.0.0.1 and
 * is bound to an ephemeral port selected by the OS.  Every key / secret below
 * is a fake test value.
 *
 * Manual compile (macOS; Homebrew OpenSSL; Linux drops the -I/-L flags):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -pthread \
 *       tests/test_mqtt_client.cpp src/duwi/MqttClient.cpp \
 *       src/duwi/MqttCodec.cpp src/duwi/Mqtt.cpp src/duwi/Crypto.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *       -lcrypto -o out/tests/dxh-mqtt-client-tests
 *   out/tests/dxh-mqtt-client-tests
 *
 *   # Linux (libssl-dev installed in the default paths):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -pthread \
 *       tests/test_mqtt_client.cpp src/duwi/MqttClient.cpp \
 *       src/duwi/MqttCodec.cpp src/duwi/Mqtt.cpp src/duwi/Crypto.cpp \
 *       -lcrypto -o out/tests/dxh-mqtt-client-tests
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include "duwi/Crypto.h"
#include "duwi/Mqtt.h"
#include "duwi/MqttClient.h"
#include "duwi/MqttCodec.h"

namespace {

// ---------------------------------------------------------------------------
// check harness (thread-safe: fake-broker assertions also run on its thread)
// ---------------------------------------------------------------------------

std::atomic<int> gChecks{ 0 };
std::atomic<int> gFailures{ 0 };

void Check(bool condition, const char * expression, const char * file, int line)
{
    gChecks.fetch_add(1);
    if (!condition)
    {
        gFailures.fetch_add(1);
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
    }
}

void CheckEqStr(std::string_view actual, std::string_view expected, const char * expression, const char * file, int line)
{
    gChecks.fetch_add(1);
    if (actual == expected)
    {
        return;
    }
    gFailures.fetch_add(1);
    std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %s\n  expected: %s\n", file, line, expression,
                 std::string(actual).c_str(), std::string(expected).c_str());
}

void CheckEqInt(long long actual, long long expected, const char * expression, const char * file, int line)
{
    gChecks.fetch_add(1);
    if (actual == expected)
    {
        return;
    }
    gFailures.fetch_add(1);
    std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %lld\n  expected: %lld\n", file, line, expression, actual, expected);
}

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)
#define CHECK_EQ_STR(actual, expected) CheckEqStr((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)
#define CHECK_EQ_INT(actual, expected)                                                                                 \
    CheckEqInt(static_cast<long long>(actual), static_cast<long long>(expected), #actual " == " #expected, __FILE__,    \
               __LINE__)

using namespace dxh::duwi;

constexpr char kHostSequence[] = "A1B2C3D4E5F6";
constexpr char kHostSecret[]   = "00112233445566778899aabbccddeeff"; // fake AES-128 key (hex)
constexpr char kProductModel[] = "MODEL-TEST";

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

std::string Str16(std::string_view text)
{
    std::string out;
    out.push_back(static_cast<char>((text.size() >> 8) & 0xFFU));
    out.push_back(static_cast<char>(text.size() & 0xFFU));
    out.append(text.data(), text.size());
    return out;
}

std::string Frame(std::uint8_t firstByte, std::string_view body)
{
    std::string packet(1, static_cast<char>(firstByte));
    AppendMqttRemainingLength(packet, static_cast<std::uint32_t>(body.size()));
    packet.append(body.data(), body.size());
    return packet;
}

bool ReadU16At(std::string_view data, std::size_t & pos, std::uint16_t & out)
{
    if (data.size() - pos < 2)
    {
        return false;
    }
    out = static_cast<std::uint16_t>((static_cast<unsigned>(static_cast<std::uint8_t>(data[pos])) << 8) |
                                     static_cast<unsigned>(static_cast<std::uint8_t>(data[pos + 1])));
    pos += 2;
    return true;
}

bool ReadStringAt(std::string_view data, std::size_t & pos, std::string_view & out)
{
    std::uint16_t length = 0;
    if (!ReadU16At(data, pos, length) || data.size() - pos < length)
    {
        return false;
    }
    out = data.substr(pos, length);
    pos += length;
    return true;
}

MqttPacketView MakeView(MqttPacketType type, std::uint8_t flags, std::string_view body)
{
    MqttPacketView view;
    view.type  = type;
    view.flags = flags;
    view.body  = body;
    return view;
}

struct ParsedConnect
{
    std::string protocolName;
    std::uint8_t level         = 0;
    std::uint8_t flags         = 0;
    std::uint16_t keepAlive    = 0;
    std::string clientId;
    std::string username;
    std::string password;
    bool hasUsername = false;
    bool hasPassword = false;
    bool hasWill     = false;
    bool ok          = false;
};

ParsedConnect ParseConnectBody(std::string_view body)
{
    ParsedConnect out;
    std::size_t pos = 0;
    std::string_view protocol;
    if (!ReadStringAt(body, pos, protocol) || body.size() - pos < 4)
    {
        return out;
    }
    out.protocolName = std::string(protocol);
    out.level        = static_cast<std::uint8_t>(body[pos++]);
    out.flags        = static_cast<std::uint8_t>(body[pos++]);
    if (!ReadU16At(body, pos, out.keepAlive))
    {
        return out;
    }
    std::string_view clientId;
    if (!ReadStringAt(body, pos, clientId))
    {
        return out;
    }
    out.clientId = std::string(clientId);

    if ((out.flags & 0x04U) != 0U) // will flag
    {
        out.hasWill = true;
        std::string_view willTopic;
        std::string_view willMessage;
        if (!ReadStringAt(body, pos, willTopic) || !ReadStringAt(body, pos, willMessage))
        {
            return out;
        }
    }
    if ((out.flags & 0x80U) != 0U)
    {
        std::string_view username;
        if (!ReadStringAt(body, pos, username))
        {
            return out;
        }
        out.username    = std::string(username);
        out.hasUsername = true;
    }
    if ((out.flags & 0x40U) != 0U)
    {
        std::string_view password;
        if (!ReadStringAt(body, pos, password))
        {
            return out;
        }
        out.password    = std::string(password);
        out.hasPassword = true;
    }
    out.ok = pos == body.size();
    return out;
}

struct ParsedSubscribe
{
    std::uint16_t packetId = 0;
    std::vector<std::string> topics;
    std::vector<std::uint8_t> qos;
    bool ok = false;
};

ParsedSubscribe ParseSubscribeBody(std::string_view body)
{
    ParsedSubscribe out;
    std::size_t pos = 0;
    if (!ReadU16At(body, pos, out.packetId) || out.packetId == 0)
    {
        return out;
    }
    while (pos < body.size())
    {
        std::string_view topic;
        if (!ReadStringAt(body, pos, topic) || pos >= body.size())
        {
            return out;
        }
        const auto qos = static_cast<std::uint8_t>(body[pos++]);
        if ((qos & 0xFCU) != 0U)
        {
            return out;
        }
        out.topics.emplace_back(topic);
        out.qos.push_back(qos);
    }
    out.ok = !out.topics.empty();
    return out;
}

// ---------------------------------------------------------------------------
// MqttCodec tests
// ---------------------------------------------------------------------------

void TestRemainingLength()
{
    struct Case
    {
        std::uint32_t value;
        const char * encoded;
        std::size_t length;
    };
    static const Case kCases[] = {
        { 0U, "\x00", 1 },
        { 1U, "\x01", 1 },
        { 127U, "\x7F", 1 },
        { 128U, "\x80\x01", 2 },
        { 255U, "\xFF\x01", 2 },
        { 16383U, "\xFF\x7F", 2 },
        { 16384U, "\x80\x80\x01", 3 },
        { 2097151U, "\xFF\xFF\x7F", 3 },
        { 2097152U, "\x80\x80\x80\x01", 4 },
        { kMqttMaxRemainingLength, "\xFF\xFF\xFF\x7F", 4 },
    };

    int caseIndex = 0;
    for (const Case & item : kCases)
    {
        std::string encoded = "x";
        CHECK(AppendMqttRemainingLength(encoded, item.value));
        CHECK_EQ_STR(encoded, std::string("x") + std::string(item.encoded, item.length));

        std::uint32_t value = 42;
        std::size_t consumed = 0;
        CHECK(MqttDecodeRemainingLength(std::string(item.encoded, item.length), value, consumed) ==
              MqttVarintStatus::Ok);
        CHECK_EQ_INT(value, item.value);
        CHECK_EQ_INT(consumed, item.length);

        // Extra bytes after the varint are left for the caller.
        const std::string longer = std::string(item.encoded, item.length) + "\x55";
        CHECK(MqttDecodeRemainingLength(longer, value, consumed) == MqttVarintStatus::Ok);
        CHECK_EQ_INT(consumed, item.length);
        ++caseIndex;
    }
    CHECK_EQ_INT(caseIndex, 10);

    std::string untouched = "keep";
    CHECK(!AppendMqttRemainingLength(untouched, kMqttMaxRemainingLength + 1U));
    CHECK_EQ_STR(untouched, "keep");

    std::uint32_t value = 42;
    std::size_t consumed = 0;
    CHECK(MqttDecodeRemainingLength("", value, consumed) == MqttVarintStatus::Incomplete);
    CHECK(MqttDecodeRemainingLength(std::string_view("\x80", 1), value, consumed) == MqttVarintStatus::Incomplete);
    CHECK(MqttDecodeRemainingLength(std::string_view("\x80\x80", 2), value, consumed) == MqttVarintStatus::Incomplete);
    CHECK(MqttDecodeRemainingLength(std::string_view("\x80\x80\x80", 3), value, consumed) ==
          MqttVarintStatus::Incomplete);

    // Non-minimal encodings (a trailing zero group) and a continuation in the
    // 4th byte are malformed.
    CHECK(MqttDecodeRemainingLength(std::string_view("\x80\x00", 2), value, consumed) == MqttVarintStatus::Malformed);
    CHECK(MqttDecodeRemainingLength(std::string_view("\x81\x00", 2), value, consumed) == MqttVarintStatus::Malformed);
    CHECK(MqttDecodeRemainingLength(std::string_view("\x80\x80\x00", 3), value, consumed) ==
          MqttVarintStatus::Malformed);
    CHECK(MqttDecodeRemainingLength(std::string_view("\x80\x80\x80\x00", 4), value, consumed) ==
          MqttVarintStatus::Malformed);
    CHECK(MqttDecodeRemainingLength(std::string_view("\x80\x80\x80\x80\x00", 5), value, consumed) ==
          MqttVarintStatus::Malformed);
    CHECK(MqttDecodeRemainingLength(std::string_view("\xFF\xFF\xFF\xFF", 4), value, consumed) ==
          MqttVarintStatus::Malformed);
    CHECK_EQ_INT(value, 0);
}

void TestUtf8AndTopicValidation()
{
    CHECK(MqttIsValidUtf8("plain/topic"));
    CHECK(MqttIsValidUtf8("温度/\xE6\x88\xB7"));
    CHECK(MqttIsValidUtf8("\xF0\x9F\x98\x80")); // U+1F600
    CHECK(!MqttIsValidUtf8(std::string_view("a\0b", 3)));
    CHECK(!MqttIsValidUtf8(std::string_view("\x80", 1)));          // stray continuation
    CHECK(!MqttIsValidUtf8(std::string_view("\xC0\x80", 2)));      // overlong
    CHECK(!MqttIsValidUtf8(std::string_view("\xE0\x80\x80", 3)));  // overlong
    CHECK(!MqttIsValidUtf8(std::string_view("\xED\xA0\x80", 3)));  // UTF-16 surrogate
    CHECK(!MqttIsValidUtf8(std::string_view("\xE2\x82", 2)));      // truncated
    CHECK(!MqttIsValidUtf8(std::string_view("\xF4\x90\x80\x80", 4))); // > U+10FFFF

    CHECK(MqttIsValidTopicName("a"));
    CHECK(MqttIsValidTopicName("a/b"));
    CHECK(MqttIsValidTopicName("$SYS/broker/state"));
    CHECK(MqttIsValidTopicName("\xE6\xB8\xA9\xE5\xBA\xA6"));
    CHECK(!MqttIsValidTopicName(""));
    CHECK(!MqttIsValidTopicName("a/+"));
    CHECK(!MqttIsValidTopicName("a/#"));
    CHECK(!MqttIsValidTopicName("#"));
    CHECK(!MqttIsValidTopicName(std::string_view("a\0b", 3)));
    CHECK(!MqttIsValidTopicName(std::string_view("\xC0\x80", 2)));
    CHECK(MqttIsValidTopicName(std::string(65535, 'a')));
    CHECK(!MqttIsValidTopicName(std::string(65536, 'a')));

    CHECK(MqttIsValidTopicFilter("#"));
    CHECK(MqttIsValidTopicFilter("+"));
    CHECK(MqttIsValidTopicFilter("a/#"));
    CHECK(MqttIsValidTopicFilter("a/+/b"));
    CHECK(MqttIsValidTopicFilter("+/+"));
    CHECK(MqttIsValidTopicFilter("/"));
    CHECK(MqttIsValidTopicFilter("$SYS/#"));
    CHECK(MqttIsValidTopicFilter("sport/tennis/player1/#"));
    CHECK(!MqttIsValidTopicFilter(""));
    CHECK(!MqttIsValidTopicFilter("a/#/b"));
    CHECK(!MqttIsValidTopicFilter("a#"));
    CHECK(!MqttIsValidTopicFilter("a+"));
    CHECK(!MqttIsValidTopicFilter("a/+b"));
    CHECK(!MqttIsValidTopicFilter("a/b+"));
    CHECK(!MqttIsValidTopicFilter(std::string(65536, 'a')));
    CHECK(MqttIsValidTopicFilter(std::string(65535, 'a')));
}

void TestConnectEncoding()
{
    MqttConnectParams params;
    params.clientId         = "client-1";
    params.username         = "user";
    params.password         = "pass";
    params.keepAliveSeconds = 20;
    params.cleanSession     = true;

    std::string packet;
    CHECK(EncodeMqttConnect(params, packet));

    std::string expected("\x10\x20", 2);
    expected += std::string("\x00\x04MQTT", 6);
    expected += std::string("\x04\xC2\x00\x14", 4);
    expected += Str16("client-1");
    expected += Str16("user");
    expected += Str16("pass");
    CHECK_EQ_STR(packet, expected);

    MqttPacketDecoder decoder;
    CHECK(decoder.Feed(packet));
    MqttPacketView view;
    CHECK(decoder.Next(view));
    CHECK(view.type == MqttPacketType::Connect);
    CHECK_EQ_INT(view.flags, 0);
    ParsedConnect parsed = ParseConnectBody(view.body);
    CHECK(parsed.ok);
    CHECK_EQ_STR(parsed.protocolName, "MQTT");
    CHECK_EQ_INT(parsed.level, 4);
    CHECK_EQ_INT(parsed.flags, 0xC2);
    CHECK_EQ_INT(parsed.flags & 0x01, 0); // reserved bit 0
    CHECK_EQ_INT(parsed.flags & 0x04, 0); // no will
    CHECK_EQ_INT(parsed.flags & 0x08, 0);
    CHECK_EQ_INT(parsed.flags & 0x10, 0);
    CHECK_EQ_INT(parsed.flags & 0x20, 0);
    CHECK_EQ_INT(parsed.keepAlive, 20);
    CHECK_EQ_STR(parsed.clientId, "client-1");
    CHECK(parsed.hasUsername);
    CHECK(parsed.hasPassword);
    CHECK_EQ_STR(parsed.username, "user");
    CHECK_EQ_STR(parsed.password, "pass");
    CHECK(!parsed.hasWill);

    // No credentials: only CleanSession is set.
    {
        MqttConnectParams bare;
        bare.clientId = "bare";
        std::string encoded;
        CHECK(EncodeMqttConnect(bare, encoded));
        MqttPacketDecoder d;
        CHECK(d.Feed(encoded));
        MqttPacketView v;
        CHECK(d.Next(v));
        ParsedConnect p = ParseConnectBody(v.body);
        CHECK(p.ok);
        CHECK_EQ_INT(p.flags, 0x02);
        CHECK(!p.hasUsername);
        CHECK(!p.hasPassword);
        CHECK_EQ_STR(p.clientId, "bare");
        CHECK_EQ_INT(p.keepAlive, 20);
    }

    // Username only.
    {
        MqttConnectParams one;
        one.clientId = "one";
        one.username = "only-user";
        std::string encoded;
        CHECK(EncodeMqttConnect(one, encoded));
        MqttPacketDecoder d;
        CHECK(d.Feed(encoded));
        MqttPacketView v;
        CHECK(d.Next(v));
        ParsedConnect p = ParseConnectBody(v.body);
        CHECK(p.ok);
        CHECK_EQ_INT(p.flags, 0x82);
        CHECK(p.hasUsername);
        CHECK(!p.hasPassword);
    }

    // CleanSession = 0 keeps the username/password flags but clears 0x02.
    {
        MqttConnectParams noClean;
        noClean.clientId     = "no-clean";
        noClean.username     = "u";
        noClean.password     = "p";
        noClean.cleanSession = false;
        noClean.keepAliveSeconds = 0;
        std::string encoded;
        CHECK(EncodeMqttConnect(noClean, encoded));
        MqttPacketDecoder d;
        CHECK(d.Feed(encoded));
        MqttPacketView v;
        CHECK(d.Next(v));
        ParsedConnect p = ParseConnectBody(v.body);
        CHECK(p.ok);
        CHECK_EQ_INT(p.flags, 0xC0);
        CHECK_EQ_INT(p.keepAlive, 0);
    }

    // Empty client id is allowed only with CleanSession = 1.
    {
        MqttConnectParams empty;
        empty.clientId = "";
        std::string encoded;
        CHECK(EncodeMqttConnect(empty, encoded));
        MqttPacketDecoder d;
        CHECK(d.Feed(encoded));
        MqttPacketView v;
        CHECK(d.Next(v));
        ParsedConnect p = ParseConnectBody(v.body);
        CHECK(p.ok);
        CHECK_EQ_STR(p.clientId, "");
        empty.cleanSession = false;
        std::string rejected;
        std::string message;
        CHECK(!EncodeMqttConnect(empty, rejected, &message));
        CHECK(!message.empty());
    }

    // UTF-8 usernames / client ids pass through byte for byte.
    {
        MqttConnectParams unicode;
        unicode.clientId = "客户-1";
        unicode.username = "\xE7\x94\xA8\xE6\x88\xB7";
        unicode.password = "p\xC3\xA4ss";
        std::string encoded;
        CHECK(EncodeMqttConnect(unicode, encoded));
        MqttPacketDecoder d;
        CHECK(d.Feed(encoded));
        MqttPacketView v;
        CHECK(d.Next(v));
        ParsedConnect p = ParseConnectBody(v.body);
        CHECK(p.ok);
        CHECK_EQ_STR(p.clientId, "客户-1");
        CHECK_EQ_STR(p.username, "\xE7\x94\xA8\xE6\x88\xB7");
        CHECK_EQ_STR(p.password, "p\xC3\xA4ss");
    }

    // Rejections.
    {
        MqttConnectParams bad;
        bad.clientId = "x";
        bad.password = "pw-without-user";
        std::string out;
        std::string message;
        CHECK(!EncodeMqttConnect(bad, out, &message));
        CHECK(!message.empty());
    }
    {
        MqttConnectParams bad;
        bad.clientId = std::string("a\0b", 3);
        std::string out;
        std::string message;
        CHECK(!EncodeMqttConnect(bad, out, &message));
        CHECK(!message.empty());
    }
    {
        MqttConnectParams bad;
        bad.clientId = std::string(65536, 'a');
        std::string out;
        std::string message;
        CHECK(!EncodeMqttConnect(bad, out, &message));
    }
    {
        MqttConnectParams bad;
        bad.clientId = "x";
        bad.username = std::string(65536, 'u');
        std::string out;
        std::string message;
        CHECK(!EncodeMqttConnect(bad, out, &message));
    }
}

void TestSubscribeAndControlEncoding()
{
    const std::vector<std::string_view> filters = { "a/b", "c/+/d/#" };
    std::string packet;
    CHECK(EncodeMqttSubscribe(0x1234, filters, packet));

    MqttPacketDecoder decoder;
    CHECK(decoder.Feed(packet));
    MqttPacketView view;
    CHECK(decoder.Next(view));
    CHECK(view.type == MqttPacketType::Subscribe);
    CHECK_EQ_INT(view.flags, 0x02);
    ParsedSubscribe parsed = ParseSubscribeBody(view.body);
    CHECK(parsed.ok);
    CHECK_EQ_INT(parsed.packetId, 0x1234);
    CHECK_EQ_INT(parsed.topics.size(), 2);
    CHECK_EQ_STR(parsed.topics[0], "a/b");
    CHECK_EQ_STR(parsed.topics[1], "c/+/d/#");
    CHECK_EQ_INT(parsed.qos[0], 0);
    CHECK_EQ_INT(parsed.qos[1], 0);

    // The fixed header byte is 0x82 (SUBSCRIBE with flags 0x02).
    CHECK_EQ_INT(static_cast<std::uint8_t>(packet[0]), 0x82);

    std::string out;
    std::string message;
    CHECK(!EncodeMqttSubscribe(0, { "a" }, out, &message));
    CHECK(!message.empty());
    CHECK(!EncodeMqttSubscribe(1, {}, out, &message));
    CHECK(!EncodeMqttSubscribe(1, { "a/#/b" }, out, &message));
    CHECK(!EncodeMqttSubscribe(1, { "" }, out, &message));

    // PUBACK
    std::string ack;
    CHECK(EncodeMqttPubAck(0x1234, ack));
    CHECK_EQ_STR(ack, std::string("\x40\x02\x12\x34", 4));
    CHECK(!EncodeMqttPubAck(0, ack, &message));

    // PINGREQ / DISCONNECT are exactly two bytes.
    std::string ping;
    CHECK(EncodeMqttPingReq(ping));
    CHECK_EQ_STR(ping, std::string("\xC0\x00", 2));
    std::string disconnect;
    CHECK(EncodeMqttDisconnect(disconnect));
    CHECK_EQ_STR(disconnect, std::string("\xE0\x00", 2));

    // UNSUBSCRIBE (optional in the task, provided for completeness).
    std::string unsubscribe;
    CHECK(EncodeMqttUnsubscribe(9, { "a/b", "c" }, unsubscribe));
    CHECK_EQ_INT(static_cast<std::uint8_t>(unsubscribe[0]), 0xA2);
    {
        MqttPacketDecoder d;
        CHECK(d.Feed(unsubscribe));
        MqttPacketView v;
        CHECK(d.Next(v));
        CHECK(v.type == MqttPacketType::Unsubscribe);
        CHECK_EQ_INT(v.flags, 0x02);
        CHECK_EQ_INT(v.body.size(), 2 + 2 + 3 + 2 + 1);
        CHECK_EQ_INT(static_cast<std::uint8_t>(v.body[0]), 0);
        CHECK_EQ_INT(static_cast<std::uint8_t>(v.body[1]), 9);
    }
}

void TestPublishEncodingAndParsing()
{
    std::string packet;
    CHECK(EncodeMqttPublish("a/b", "hello", packet));
    CHECK_EQ_STR(packet, std::string("\x30\x0A\x00\x03" "a/b" "hello", 12));

    MqttPacketDecoder decoder;
    CHECK(decoder.Feed(packet));
    MqttPacketView view;
    CHECK(decoder.Next(view));
    CHECK(view.type == MqttPacketType::Publish);
    CHECK_EQ_INT(view.flags, 0);
    MqttPublish parsed;
    CHECK(ParseMqttPublish(view, parsed));
    CHECK_EQ_STR(parsed.topic, "a/b");
    CHECK_EQ_STR(parsed.payload, "hello");
    CHECK_EQ_INT(parsed.qos, 0);
    CHECK(!parsed.duplicate);
    CHECK(!parsed.retain);
    CHECK_EQ_INT(parsed.packetId, 0);

    // Binary payload with embedded NUL is preserved exactly.
    const std::string binary("p\0\x01\xFF-tail", 10);
    CHECK(EncodeMqttPublish("bin/topic", binary, packet));
    {
        MqttPacketDecoder d;
        CHECK(d.Feed(packet));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        CHECK(ParseMqttPublish(v, p));
        CHECK_EQ_STR(p.topic, "bin/topic");
        CHECK_EQ_STR(p.payload, binary);
    }

    // Empty payload is allowed (remaining length is exactly 2 + topic length).
    CHECK(EncodeMqttPublish("t", "", packet));
    {
        MqttPacketDecoder d;
        CHECK(d.Feed(packet));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        CHECK(ParseMqttPublish(v, p));
        CHECK(p.payload.empty());
        CHECK_EQ_STR(p.topic, "t");
    }

    // QoS 1 + RETAIN + DUP inbound packet: topic, packet id, payload.
    const std::string qos1Body = Str16("a/b") + std::string("\x12\x34", 2) + "payload";
    const std::string qos1      = Frame(0x3A, qos1Body); // PUBLISH, DUP=1, QoS=1, RETAIN=0
    {
        MqttPacketDecoder d;
        CHECK(d.Feed(qos1));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        CHECK(ParseMqttPublish(v, p));
        CHECK_EQ_INT(p.qos, 1);
        CHECK(p.duplicate);
        CHECK(!p.retain);
        CHECK_EQ_INT(p.packetId, 0x1234);
        CHECK_EQ_STR(p.topic, "a/b");
        CHECK_EQ_STR(p.payload, "payload");
    }
    // Retain flag without QoS / DUP.
    {
        const std::string body = Str16("retained") + "v";
        MqttPacketDecoder d;
        CHECK(d.Feed(Frame(0x31, body)));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        CHECK(ParseMqttPublish(v, p));
        CHECK(p.retain);
        CHECK_EQ_INT(p.qos, 0);
        CHECK(!p.duplicate);
    }
    // QoS 1 missing the packet id, and packet id 0.
    {
        MqttPacketDecoder d;
        CHECK(d.Feed(Frame(0x32, Str16("a/b"))));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        std::string message;
        CHECK(!ParseMqttPublish(v, p, &message));
        CHECK(!message.empty());
    }
    {
        MqttPacketDecoder d;
        CHECK(d.Feed(Frame(0x32, Str16("a/b") + std::string("\x00\x00", 2))));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        std::string message;
        CHECK(!ParseMqttPublish(v, p, &message));
    }
    // QoS 2 is a valid header shape but is rejected as unsupported by the parser.
    {
        MqttPacketDecoder d;
        CHECK(d.Feed(Frame(0x34, Str16("a/b") + std::string("\x00\x01", 2))));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        std::string message;
        CHECK(!ParseMqttPublish(v, p, &message));
        CHECK(message.find("QoS 2") != std::string::npos);
    }

    // Invalid topic names on the wire are rejected.
    {
        const std::string wildcard = Frame(0x30, Str16("a/+") + "x");
        MqttPacketDecoder d;
        CHECK(d.Feed(wildcard));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        std::string message;
        CHECK(!ParseMqttPublish(v, p, &message));
    }
    {
        const std::string emptyTopic = Frame(0x30, Str16("") + "x");
        MqttPacketDecoder d;
        CHECK(d.Feed(emptyTopic));
        MqttPacketView v;
        CHECK(d.Next(v));
        MqttPublish p;
        CHECK(!ParseMqttPublish(v, p));
    }
    {
        const std::string viewBody = std::string("\x00\x05" "ab", 4);
        MqttPacketView v = MakeView(MqttPacketType::Publish, 0, viewBody);
        MqttPublish p;
        CHECK(!ParseMqttPublish(v, p)); // topic length runs past the body
    }
    {
        // Invalid UTF-8 in the topic.
        const std::string viewBody = std::string("\x00\x02\xC0\x80x", 5);
        MqttPacketView v = MakeView(MqttPacketType::Publish, 0, viewBody);
        MqttPublish p;
        CHECK(!ParseMqttPublish(v, p));
    }

    // Outbound encoder rejects wildcard / empty topics.
    std::string out;
    std::string message;
    CHECK(!EncodeMqttPublish("a/+", "x", out, &message));
    CHECK(!EncodeMqttPublish("", "x", out, &message));
    CHECK(!EncodeMqttPublish("a/#", "x", out, &message));
    CHECK(!EncodeMqttPublish(std::string_view("a\0b", 3), "x", out, &message));
}

void TestConnAckSubAckParsing()
{
    MqttConnAck ack;
    std::string message;
    {
        const std::string viewBody = std::string("\x00\x00", 2);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 0, viewBody);
        CHECK(ParseMqttConnAck(v, ack, &message));
        CHECK(!ack.sessionPresent);
        CHECK_EQ_INT(ack.returnCode, 0);
    }
    {
        const std::string viewBody = std::string("\x01\x00", 2);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 0, viewBody);
        CHECK(ParseMqttConnAck(v, ack));
        CHECK(ack.sessionPresent);
        CHECK_EQ_INT(ack.returnCode, 0);
    }
    {
        const std::string viewBody = std::string("\x00\x05", 2);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 0, viewBody);
        CHECK(ParseMqttConnAck(v, ack));
        CHECK(!ack.sessionPresent);
        CHECK_EQ_INT(ack.returnCode, 5);
    }
    {
        const std::string viewBody = std::string("\x00", 1);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 0, viewBody);
        CHECK(!ParseMqttConnAck(v, ack, &message));
        CHECK(!message.empty());
    }
    {
        const std::string viewBody = std::string("\x00\x00\x00", 3);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 0, viewBody);
        CHECK(!ParseMqttConnAck(v, ack));
    }
    {
        const std::string viewBody = std::string("\x02\x00", 2);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 0, viewBody);
        CHECK(!ParseMqttConnAck(v, ack)); // reserved acknowledge bit
    }
    {
        const std::string viewBody = std::string("\x00\x06", 2);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 0, viewBody);
        CHECK(!ParseMqttConnAck(v, ack)); // reserved return code
    }
    {
        const std::string viewBody = std::string("\x01\x01", 2);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 0, viewBody);
        CHECK(!ParseMqttConnAck(v, ack)); // non-zero code with Session Present
    }
    {
        const std::string viewBody = std::string("\x00\x00", 2);
        MqttPacketView v = MakeView(MqttPacketType::ConnAck, 1, viewBody);
        CHECK(!ParseMqttConnAck(v, ack)); // fixed-header flags must be 0
    }
    {
        const std::string viewBody = std::string("\x00\x00", 2);
        MqttPacketView v = MakeView(MqttPacketType::Publish, 0, viewBody);
        CHECK(!ParseMqttConnAck(v, ack));
    }

    MqttSubAck subAck;
    {
        const std::string viewBody = std::string("\x00\x07\x00\x01\x02\x80", 6);
        MqttPacketView v = MakeView(MqttPacketType::SubAck, 0, viewBody);
        CHECK(ParseMqttSubAck(v, subAck, &message));
        CHECK_EQ_INT(subAck.packetId, 7);
        CHECK_EQ_INT(subAck.returnCodes.size(), 4);
        CHECK_EQ_INT(subAck.returnCodes[0], 0x00);
        CHECK_EQ_INT(subAck.returnCodes[1], 0x01);
        CHECK_EQ_INT(subAck.returnCodes[2], 0x02);
        CHECK_EQ_INT(subAck.returnCodes[3], 0x80);
    }
    {
        const std::string viewBody = std::string("\x00\x07\x03", 3);
        MqttPacketView v = MakeView(MqttPacketType::SubAck, 0, viewBody);
        CHECK(!ParseMqttSubAck(v, subAck)); // reserved return code
    }
    {
        const std::string viewBody = std::string("\x00\x00\x00", 3);
        MqttPacketView v = MakeView(MqttPacketType::SubAck, 0, viewBody);
        CHECK(!ParseMqttSubAck(v, subAck)); // packet id 0
    }
    {
        const std::string viewBody = std::string("\x00\x07", 2);
        MqttPacketView v = MakeView(MqttPacketType::SubAck, 0, viewBody);
        CHECK(!ParseMqttSubAck(v, subAck)); // no return codes
    }
    {
        const std::string viewBody = std::string("\x00", 1);
        MqttPacketView v = MakeView(MqttPacketType::SubAck, 0, viewBody);
        CHECK(!ParseMqttSubAck(v, subAck)); // shorter than the packet id
    }
    {
        const std::string viewBody = std::string("\x00\x07\x00", 3);
        MqttPacketView v = MakeView(MqttPacketType::SubAck, 2, viewBody);
        CHECK(!ParseMqttSubAck(v, subAck)); // fixed-header flags must be 0
    }

    {
        MqttPacketView v = MakeView(MqttPacketType::PingResp, 0, std::string_view());
        CHECK(IsMqttPingResp(v, &message));
        CHECK(message.empty());
    }
    {
        MqttPacketView v = MakeView(MqttPacketType::PingResp, 0, std::string_view("x", 1));
        CHECK(!IsMqttPingResp(v, &message));
    }
    {
        MqttPacketView v = MakeView(MqttPacketType::PingReq, 0, std::string_view());
        CHECK(!IsMqttPingResp(v, &message));
    }
}

void TestDecoderFraming()
{
    const std::string pingReq("\xC0\x00", 2);
    {
        MqttPacketDecoder decoder;
        CHECK(decoder.Feed(pingReq));
        MqttPacketView view;
        CHECK(decoder.Next(view));
        CHECK(view.type == MqttPacketType::PingReq);
        CHECK_EQ_INT(view.flags, 0);
        CHECK(view.body.empty());
        CHECK(!decoder.Next(view));
        CHECK(!decoder.failed());
        CHECK_EQ_INT(decoder.BufferedBytes(), 0);
    }
    {
        // Two packets in one Feed (coalesced).
        MqttPacketDecoder decoder;
        CHECK(decoder.Feed(pingReq + pingReq));
        MqttPacketView view;
        CHECK(decoder.Next(view));
        CHECK(view.type == MqttPacketType::PingReq);
        CHECK(decoder.Next(view));
        CHECK(view.type == MqttPacketType::PingReq);
        CHECK(!decoder.Next(view));
        CHECK(!decoder.failed());
    }
    {
        // Byte-by-byte delivery.
        MqttPacketDecoder decoder;
        MqttPacketView view;
        for (std::size_t i = 0; i + 1 < pingReq.size(); ++i)
        {
            CHECK(decoder.Feed(std::string_view(pingReq).substr(i, 1)));
            CHECK(!decoder.Next(view));
            CHECK(!decoder.failed());
        }
        CHECK(decoder.Feed(std::string_view(pingReq).substr(pingReq.size() - 1, 1)));
        CHECK(decoder.Next(view));
        CHECK(view.type == MqttPacketType::PingReq);
        CHECK(view.body.empty());
    }
    {
        // CONNACK + SUBACK + PUBLISH coalesced in one buffer, delivered in order.
        const std::string connack = Frame(0x20, std::string("\x00\x00", 2));
        const std::string suback  = Frame(0x90, std::string("\x00\x07\x00", 3));
        const std::string publish = Frame(0x30, Str16("a/b") + "hello");
        MqttPacketDecoder decoder;
        CHECK(decoder.Feed(connack + suback + publish));
        MqttPacketView view;
        CHECK(decoder.Next(view));
        CHECK(view.type == MqttPacketType::ConnAck);
        CHECK_EQ_INT(view.body.size(), 2);
        CHECK(decoder.Next(view));
        CHECK(view.type == MqttPacketType::SubAck);
        CHECK(decoder.Next(view));
        CHECK(view.type == MqttPacketType::Publish);
        MqttPublish parsed;
        CHECK(ParseMqttPublish(view, parsed));
        CHECK_EQ_STR(parsed.topic, "a/b");
        CHECK_EQ_STR(parsed.payload, "hello");
        CHECK(!decoder.Next(view));
        CHECK(!decoder.failed());
        CHECK_EQ_INT(decoder.BufferedBytes(), 0);
    }
    {
        // Partial CONNACK then the rest.
        MqttPacketDecoder decoder;
        MqttPacketView view;
        CHECK(decoder.Feed(std::string_view("\x20\x02\x00", 3)));
        CHECK(!decoder.Next(view));
        CHECK(!decoder.failed());
        CHECK_EQ_INT(decoder.BufferedBytes(), 3);
        CHECK(decoder.Feed(std::string_view("\x00", 1)));
        CHECK(decoder.Next(view));
        CHECK(view.type == MqttPacketType::ConnAck);
        CHECK_EQ_INT(view.body.size(), 2);
    }

    // Framing violations must fail the decoder permanently.
    const std::string malformed[] = {
        std::string("\x00\x00", 2),                      // packet type 0
        std::string("\xF0\x00", 2),                      // reserved type 15
        std::string("\xC1\x00", 2),                      // PINGREQ with fixed flags
        std::string("\x80\x03\x00\x01\x00", 5),          // SUBSCRIBE with flags 0
        std::string("\x60\x02\x00\x01", 4),              // PUBREL with flags 0
        std::string("\xC0\x80\x00", 3),                  // non-minimal remaining length
        std::string("\xC0\x80\x80\x80\x80\x00", 6),      // over-long remaining length
        std::string("\xC0\xFF\xFF\xFF\xFF", 5),          // continuation in the 4th byte
        std::string("\x3F\x00", 2),                      // PUBLISH QoS 3
        std::string("\x38\x02\x00\x01", 4),              // QoS 0 PUBLISH with DUP set
    };
    for (std::size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); ++i)
    {
        MqttPacketDecoder decoder;
        CHECK(decoder.Feed(malformed[i]));
        MqttPacketView view;
        CHECK(!decoder.Next(view));
        CHECK(decoder.failed());
        CHECK(!decoder.error().empty());
        CHECK(!decoder.Feed(pingReq)); // failed state is permanent
        decoder.Clear();
        CHECK(!decoder.failed());
        CHECK(decoder.Feed(pingReq));
        CHECK(decoder.Next(view));
    }
    {
        // A structurally valid QoS 1 PUBLISH frame with an empty body passes
        // the framer and is then rejected by the PUBLISH parser.
        MqttPacketDecoder decoder;
        CHECK(decoder.Feed(std::string_view("\x33\x00", 2)));
        MqttPacketView view;
        CHECK(decoder.Next(view));
        CHECK(!decoder.failed());
        MqttPublish invalid;
        CHECK(!ParseMqttPublish(view, invalid));
    }

    {
        // An oversized declared length is rejected before the body arrives.
        MqttPacketDecoder decoder(16);
        CHECK(decoder.Feed(std::string_view("\x30\x64", 2))); // remaining = 100
        MqttPacketView view;
        CHECK(!decoder.Next(view));
        CHECK(decoder.failed());
        CHECK(decoder.error().find("maxPacketBytes") != std::string::npos);
    }
    {
        // Exact size boundary: PINGREQ is two total bytes.
        MqttPacketDecoder exact(2);
        CHECK(exact.Feed(pingReq));
        MqttPacketView view;
        CHECK(exact.Next(view));
        MqttPacketDecoder tooSmall(1);
        CHECK(tooSmall.Feed(pingReq));
        CHECK(!tooSmall.Next(view));
        CHECK(tooSmall.failed());
    }
    {
        // Huge declared remaining length with only the header present.
        MqttPacketDecoder decoder;
        CHECK(decoder.Feed(std::string_view("\x30\xFF\xFF\xFF\x7F", 5)));
        MqttPacketView view;
        CHECK(!decoder.Next(view));
        CHECK(decoder.failed());
    }
}

void TestDecoderLongPayloads()
{
    const std::string topic = "device/MODEL-TEST/A1B2C3D4E5F6/thing/event/post";
    std::string payload(20000, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<char>((i * 131U + 7U) & 0xFFU);
    }

    std::string packet;
    CHECK(EncodeMqttPublish(topic, payload, packet));
    std::uint32_t remaining = 0;
    std::size_t consumed    = 0;
    CHECK(MqttDecodeRemainingLength(std::string_view(packet).substr(1), remaining, consumed) ==
          MqttVarintStatus::Ok);
    CHECK_EQ_INT(consumed, 3); // 20000+ bytes needs a 3-byte varint
    CHECK_EQ_INT(remaining, packet.size() - 1 - consumed);

    {
        MqttPacketDecoder decoder;
        CHECK(decoder.Feed(packet));
        MqttPacketView view;
        CHECK(decoder.Next(view));
        MqttPublish pub;
        CHECK(ParseMqttPublish(view, pub));
        CHECK_EQ_STR(pub.topic, topic);
        CHECK_EQ_INT(pub.payload.size(), payload.size());
        CHECK(pub.payload == payload);
        CHECK_EQ_INT(pub.qos, 0);
    }
    {
        // Same long packet delivered in two parts.
        MqttPacketDecoder decoder;
        MqttPacketView view;
        const std::string_view whole(packet);
        CHECK(decoder.Feed(whole.substr(0, 1000)));
        CHECK(!decoder.Next(view));
        CHECK(!decoder.failed());
        CHECK(decoder.Feed(whole.substr(1000)));
        CHECK(decoder.Next(view));
        MqttPublish pub;
        CHECK(ParseMqttPublish(view, pub));
        CHECK(pub.payload == payload);
    }

    // A >2 MiB payload needs the 4-byte remaining-length form.
    const std::string bigPayload(2097152, 'x');
    std::string bigPacket;
    CHECK(EncodeMqttPublish("t", bigPayload, bigPacket));
    CHECK(MqttDecodeRemainingLength(std::string_view(bigPacket).substr(1), remaining, consumed) ==
          MqttVarintStatus::Ok);
    CHECK_EQ_INT(consumed, 4);
    CHECK_EQ_INT(remaining, 2 + 1 + bigPayload.size());

    {
        // The default 1 MiB decoder cap rejects it before buffering the body.
        MqttPacketDecoder capped;
        CHECK(capped.Feed(std::string_view(bigPacket).substr(0, 5)));
        MqttPacketView view;
        CHECK(!capped.Next(view));
        CHECK(capped.failed());
    }
    {
        MqttPacketDecoder big(4 * 1024 * 1024);
        CHECK(big.Feed(bigPacket));
        MqttPacketView view;
        CHECK(big.Next(view));
        MqttPublish pub;
        CHECK(ParseMqttPublish(view, pub));
        CHECK_EQ_STR(pub.topic, "t");
        CHECK_EQ_INT(pub.payload.size(), bigPayload.size());
        CHECK(pub.payload == bigPayload);
    }
}

// ---------------------------------------------------------------------------
// loopback fake MQTT broker (127.0.0.1, OS-selected port, std::thread)
// ---------------------------------------------------------------------------

struct WirePacket
{
    std::uint8_t header = 0;
    std::string body;

    std::uint8_t type() const { return static_cast<std::uint8_t>(header >> 4); }
    std::uint8_t flags() const { return static_cast<std::uint8_t>(header & 0x0FU); }
};

void SetSocketNonBlocking(int fd)
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
    {
        (void) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

// A send() on a socket whose write side is gone raises SIGPIPE unless the
// socket carries SO_NOSIGPIPE (macOS) or the call passes MSG_NOSIGNAL
// (Linux).  The production MqttClient does both for its own sockets; the
// fake broker below needs the same so a main-thread DropConnection()/Stop()
// racing the broker thread's SUBACK/PINGRESP write cannot kill the test
// process with exit 141.
#ifdef MSG_NOSIGNAL
constexpr int kTestSendFlags = MSG_NOSIGNAL;
#else
constexpr int kTestSendFlags = 0;
#endif

void SetNoSigPipeForTest(int fd)
{
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    (void) ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#else
    (void) fd;
#endif
}

class TestBrokerConnection
{
public:
    explicit TestBrokerConnection(int fd) : m_fd(fd) { SetNoSigPipeForTest(fd); }
    ~TestBrokerConnection() { Close(); }

    TestBrokerConnection(const TestBrokerConnection &)            = delete;
    TestBrokerConnection & operator=(const TestBrokerConnection &) = delete;

    bool closed() const { return m_closed; }
    void Shutdown() { (void) ::shutdown(m_fd.load(), SHUT_RDWR); }
    void Close()
    {
        const int fd = m_fd.exchange(-1);
        if (fd >= 0)
        {
            ::close(fd);
        }
    }

    /// Reads one complete MQTT control packet.  |timeoutMs| bounds the total wait.
    bool ReadPacket(WirePacket & out, int timeoutMs)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;)
        {
            if (TryExtract(out))
            {
                return true;
            }
            if (m_closed)
            {
                return false;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                return false;
            }
            const int fd = m_fd.load();
            if (fd < 0)
            {
                m_closed = true;
                return false;
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int timeout = left < 1 ? 1 : static_cast<int>(left);
            pollfd p{};
            p.fd      = fd;
            p.events  = POLLIN;
            p.revents = 0;
            const int polled = ::poll(&p, 1, timeout);
            if (polled < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                m_closed = true;
                return false;
            }
            if (polled == 0)
            {
                continue;
            }
            char buffer[4096];
            const ssize_t received = ::recv(fd, buffer, sizeof(buffer), 0);
            if (received > 0)
            {
                m_buffer.append(buffer, static_cast<std::size_t>(received));
                continue;
            }
            if (received == 0)
            {
                m_closed = true;
                return false;
            }
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            {
                continue;
            }
            m_closed = true;
            return false;
        }
    }

    /// Thread-safe: the test thread may push a PUBLISH while the broker thread
    /// is still reading client packets.
    bool Write(std::string_view bytes)
    {
        std::lock_guard<std::mutex> lock(m_writeMutex);
        std::size_t offset = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (offset < bytes.size())
        {
            const int fd = m_fd.load();
            if (fd < 0)
            {
                return false;
            }
            const ssize_t sent = ::send(fd, bytes.data() + offset, bytes.size() - offset, kTestSendFlags);
            if (sent > 0)
            {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                if (errno != EAGAIN && errno != EWOULDBLOCK)
                {
                    return false;
                }
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                return false;
            }
            pollfd p{};
            p.fd      = fd;
            p.events  = POLLOUT;
            p.revents = 0;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int timeout = left < 1 ? 1 : static_cast<int>(left);
            const int polled = ::poll(&p, 1, timeout);
            if (polled < 0 && errno == EINTR)
            {
                continue;
            }
            if (polled <= 0)
            {
                return false;
            }
        }
        return true;
    }

    bool WriteConnAck(std::uint8_t returnCode = 0, bool sessionPresent = false)
    {
        std::string packet;
        packet.push_back(static_cast<char>(0x20));
        packet.push_back('\x02');
        packet.push_back(static_cast<char>(sessionPresent ? 1 : 0));
        packet.push_back(static_cast<char>(returnCode));
        return Write(packet);
    }

    bool WriteSubAck(std::uint16_t packetId, std::uint8_t code = 0, std::size_t count = 1)
    {
        std::string packet;
        packet.push_back(static_cast<char>(0x90));
        AppendMqttRemainingLength(packet, static_cast<std::uint32_t>(2 + count));
        packet.push_back(static_cast<char>((packetId >> 8) & 0xFFU));
        packet.push_back(static_cast<char>(packetId & 0xFFU));
        packet.append(count, static_cast<char>(code));
        return Write(packet);
    }

    bool WritePublish(std::string_view topic, std::string_view payload, std::uint8_t qos = 0,
                      std::uint16_t packetId = 0, bool retain = false, bool duplicate = false)
    {
        std::uint8_t header = 0x30;
        if (duplicate)
        {
            header = static_cast<std::uint8_t>(header | 0x08U);
        }
        header = static_cast<std::uint8_t>(header | (qos << 1));
        if (retain)
        {
            header = static_cast<std::uint8_t>(header | 0x01U);
        }
        std::string body = Str16(topic);
        if (qos > 0)
        {
            body.push_back(static_cast<char>((packetId >> 8) & 0xFFU));
            body.push_back(static_cast<char>(packetId & 0xFFU));
        }
        body.append(payload.data(), payload.size());
        std::string packet;
        packet.push_back(static_cast<char>(header));
        AppendMqttRemainingLength(packet, static_cast<std::uint32_t>(body.size()));
        packet += body;
        return Write(packet);
    }

private:
    bool TryExtract(WirePacket & out)
    {
        if (m_buffer.size() < 2)
        {
            return false;
        }
        std::uint32_t remaining = 0;
        std::uint32_t multiplier = 1;
        std::size_t index = 1;
        for (;;)
        {
            if (index >= m_buffer.size())
            {
                return false;
            }
            const auto byte = static_cast<std::uint8_t>(m_buffer[index]);
            remaining += (byte & 0x7FU) * multiplier;
            ++index;
            if ((byte & 0x80U) == 0U)
            {
                break;
            }
            if (index >= 5)
            {
                m_closed = true;
                return false;
            }
            multiplier *= 128U;
        }
        const std::size_t total = index + remaining;
        if (m_buffer.size() < total)
        {
            return false;
        }
        out.header = static_cast<std::uint8_t>(m_buffer[0]);
        out.body   = m_buffer.substr(index, remaining);
        m_buffer.erase(0, total);
        return true;
    }

    std::atomic<int> m_fd;
    std::string m_buffer;
    bool m_closed = false;
    std::mutex m_writeMutex;
};

struct BrokerConnectRecord
{
    ParsedConnect fields;
    std::uint8_t headerFlags = 0;
};

struct BrokerSubscribeRecord
{
    ParsedSubscribe parsed;
    std::uint8_t headerFlags = 0;
};

struct BrokerPublishRecord
{
    std::string topic;
    std::string payload;
    std::uint8_t qos      = 0;
    bool duplicate        = false;
    bool retain           = false;
    std::uint16_t packetId = 0;
    bool ok               = false;
};

bool ParsePublishBody(std::uint8_t flags, std::string_view body, BrokerPublishRecord & out)
{
    out.qos       = static_cast<std::uint8_t>((flags >> 1) & 0x03U);
    out.duplicate = (flags & 0x08U) != 0U;
    out.retain    = (flags & 0x01U) != 0U;
    std::size_t pos = 0;
    std::string_view topic;
    if (!ReadStringAt(body, pos, topic))
    {
        return false;
    }
    out.topic = std::string(topic);
    if (out.qos > 0)
    {
        if (!ReadU16At(body, pos, out.packetId))
        {
            return false;
        }
    }
    out.payload.assign(body.substr(pos));
    return true;
}

class FakeMqttBroker
{
public:
    FakeMqttBroker() = default;
    ~FakeMqttBroker() { Stop(); }

    FakeMqttBroker(const FakeMqttBroker &)            = delete;
    FakeMqttBroker & operator=(const FakeMqttBroker &) = delete;

    // Configuration: set before Start().
    bool sendConnAck             = true;
    std::uint8_t connAckReturnCode = 0;
    bool autoSubAck              = true;
    std::uint8_t subAckReturnCode = 0;
    bool autoPingResp            = true;

    bool Start()
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
        {
            return false;
        }
        const int enabled = 1;
        (void) ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));

        sockaddr_in address{};
        address.sin_family      = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port        = 0;
        if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
        {
            ::close(fd);
            return false;
        }
        if (::listen(fd, 16) != 0)
        {
            ::close(fd);
            return false;
        }
        sockaddr_in bound{};
        socklen_t length = sizeof(bound);
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&bound), &length) != 0)
        {
            ::close(fd);
            return false;
        }
        m_port      = ntohs(bound.sin_port);
        m_listenFd  = fd;
        m_stop.store(false);
        m_thread    = std::thread([this] { Run(); });
        return true;
    }

    void Stop()
    {
        m_stop.store(true);
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        if (m_listenFd >= 0)
        {
            ::close(m_listenFd);
            m_listenFd = -1;
        }
    }

    std::uint16_t Port() const { return m_port; }

    std::shared_ptr<TestBrokerConnection> Current()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return current;
    }

    void DropConnection()
    {
        std::shared_ptr<TestBrokerConnection> connection = Current();
        if (connection)
        {
            connection->Shutdown();
        }
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<BrokerConnectRecord> connects;
    std::vector<BrokerSubscribeRecord> subscribes;
    std::vector<BrokerPublishRecord> publishes;
    std::vector<std::uint16_t> pubacks;
    int pingRequests     = 0;
    int connectionCount  = 0;
    int disconnectCount  = 0;
    std::string protocolError;
    std::shared_ptr<TestBrokerConnection> current;

private:
    void Run()
    {
        while (!m_stop.load())
        {
            pollfd p{};
            p.fd      = m_listenFd;
            p.events  = POLLIN;
            p.revents = 0;
            const int polled = ::poll(&p, 1, 50);
            if (polled < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                break;
            }
            if (polled == 0)
            {
                continue;
            }
            const int fd = ::accept(m_listenFd, nullptr, nullptr);
            if (fd < 0)
            {
                if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED)
                {
                    continue;
                }
                break;
            }
            SetSocketNonBlocking(fd);
            std::shared_ptr<TestBrokerConnection> connection = std::make_shared<TestBrokerConnection>(fd);
            {
                std::lock_guard<std::mutex> lock(mutex);
                ++connectionCount;
                current = connection;
            }
            cv.notify_all();
            Serve(*connection);
            connection->Close();
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (current == connection)
                {
                    current.reset();
                }
            }
            cv.notify_all();
        }
    }

    void Serve(TestBrokerConnection & connection)
    {
        for (;;)
        {
            if (m_stop.load())
            {
                return;
            }
            WirePacket packet;
            if (!connection.ReadPacket(packet, 100))
            {
                if (connection.closed())
                {
                    return;
                }
                continue;
            }
            switch (packet.type())
            {
            case 1: { // CONNECT
                BrokerConnectRecord record;
                record.fields      = ParseConnectBody(packet.body);
                record.headerFlags = packet.flags();
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    connects.push_back(record);
                }
                cv.notify_all();
                if (sendConnAck && !connection.WriteConnAck(connAckReturnCode, false))
                {
                    return;
                }
                break;
            }
            case 8: { // SUBSCRIBE
                BrokerSubscribeRecord record;
                record.parsed      = ParseSubscribeBody(packet.body);
                record.headerFlags = packet.flags();
                const std::uint16_t packetId = record.parsed.packetId;
                const std::size_t count      = record.parsed.topics.size();
                const bool append            = record.parsed.ok;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    subscribes.push_back(record);
                }
                cv.notify_all();
                if (autoSubAck && append && !connection.WriteSubAck(packetId, subAckReturnCode, count))
                {
                    return;
                }
                break;
            }
            case 3: { // PUBLISH from the client
                BrokerPublishRecord record;
                record.ok = ParsePublishBody(packet.flags(), packet.body, record);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    publishes.push_back(record);
                }
                cv.notify_all();
                break;
            }
            case 4: { // PUBACK from the client (inbound QoS 1 acknowledgement)
                if (packet.body.size() == 2)
                {
                    const auto id = static_cast<std::uint16_t>(
                        (static_cast<unsigned>(static_cast<std::uint8_t>(packet.body[0])) << 8) |
                        static_cast<unsigned>(static_cast<std::uint8_t>(packet.body[1])));
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        pubacks.push_back(id);
                    }
                    cv.notify_all();
                }
                else
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    protocolError = "PUBACK with wrong body size";
                }
                break;
            }
            case 12: { // PINGREQ
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++pingRequests;
                }
                cv.notify_all();
                if (autoPingResp && !connection.Write(std::string_view("\xD0\x00", 2)))
                {
                    return;
                }
                break;
            }
            case 14: { // DISCONNECT
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++disconnectCount;
                }
                cv.notify_all();
                return;
            }
            default: {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    protocolError = "unexpected client packet type " + std::to_string(packet.type());
                }
                cv.notify_all();
                return;
            }
            }
        }
    }

    int m_listenFd      = -1;
    std::uint16_t m_port = 0;
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
};

// ---------------------------------------------------------------------------
// client callback capture and waits
// ---------------------------------------------------------------------------

struct ClientEvents
{
    std::mutex mutex;
    std::condition_variable cv;
    int connected    = 0;
    int disconnected = 0;
    std::vector<MqttIncomingMessage> messages;
    std::vector<std::pair<std::string, std::uint8_t>> subAcks;
    std::vector<std::string> reasons;
};

MqttClientCallbacks MakeCallbacks(ClientEvents & events)
{
    MqttClientCallbacks callbacks;
    callbacks.onConnected = [&events] {
        std::lock_guard<std::mutex> lock(events.mutex);
        ++events.connected;
        events.cv.notify_all();
    };
    callbacks.onDisconnected = [&events](std::string_view reason) {
        std::lock_guard<std::mutex> lock(events.mutex);
        ++events.disconnected;
        events.reasons.emplace_back(reason);
        events.cv.notify_all();
    };
    callbacks.onMessage = [&events](const MqttIncomingMessage & message) {
        std::lock_guard<std::mutex> lock(events.mutex);
        events.messages.push_back(message);
        events.cv.notify_all();
    };
    callbacks.onSubscribeAck = [&events](std::string_view topic, std::uint8_t returnCode) {
        std::lock_guard<std::mutex> lock(events.mutex);
        events.subAcks.emplace_back(std::string(topic), returnCode);
        events.cv.notify_all();
    };
    return callbacks;
}

template <typename Predicate>
bool WaitForClient(ClientEvents & events, int timeoutMs, Predicate predicate)
{
    std::unique_lock<std::mutex> lock(events.mutex);
    return events.cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), predicate);
}

template <typename Predicate>
bool WaitForBroker(FakeMqttBroker & broker, int timeoutMs, Predicate predicate)
{
    std::unique_lock<std::mutex> lock(broker.mutex);
    return broker.cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), predicate);
}

template <typename Predicate>
bool WaitUntil(int timeoutMs, Predicate predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;)
    {
        if (predicate())
        {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

std::int64_t WallClockMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

MqttClientOptions DuwiOptions(FakeMqttBroker & broker)
{
    MqttClientOptions options;
    options.host          = "127.0.0.1";
    options.port          = broker.Port();
    options.hostSequence  = kHostSequence;
    options.secretKeyHex  = kHostSecret;
    options.productModel  = kProductModel;
    options.connectTimeout = std::chrono::milliseconds(3000);
    options.writeTimeout   = std::chrono::milliseconds(2000);
    options.pingTimeout    = std::chrono::milliseconds(3000);
    options.autoReconnect  = false;
    return options;
}

MqttClientOptions ExplicitOptions(FakeMqttBroker & broker, const char * clientId)
{
    MqttClientOptions options;
    options.host           = "127.0.0.1";
    options.port           = broker.Port();
    options.clientId       = clientId;
    options.username       = "explicit-user";
    options.password       = "explicit-pass";
    options.connectTimeout = std::chrono::milliseconds(3000);
    options.writeTimeout   = std::chrono::milliseconds(2000);
    options.pingTimeout    = std::chrono::milliseconds(3000);
    options.autoReconnect  = false;
    options.keepAliveSeconds = 20;
    return options;
}

// ---------------------------------------------------------------------------
// MqttClient tests
// ---------------------------------------------------------------------------

void TestMqttClientDuwiEndToEnd()
{
    const MqttTopics topics = BuildMqttTopics(kProductModel, kHostSequence);
    FakeMqttBroker broker;
    const bool brokerStarted = broker.Start();
    CHECK(brokerStarted);
    if (!brokerStarted)
    {
        return;
    }

    ClientEvents events;
    MqttClientOptions options = DuwiOptions(broker);
    options.keepAliveSeconds  = 1;
    MqttClient client(options, MakeCallbacks(events));

    const std::int64_t beforeMs = WallClockMillis();
    CHECK(client.Start());
    CHECK(WaitForClient(events, 3000, [&] { return events.connected == 1; }));
    const std::int64_t afterMs = WallClockMillis();
    CHECK(client.IsConnected());
    CHECK(client.IsRunning());
    CHECK(WaitForBroker(broker, 3000, [&] { return broker.subscribes.size() == 5; }));
    CHECK(WaitForClient(events, 3000, [&] { return events.subAcks.size() == 5; }));

    BrokerConnectRecord connect;
    std::vector<BrokerSubscribeRecord> subs;
    {
        std::lock_guard<std::mutex> lock(broker.mutex);
        CHECK_EQ_INT(broker.connects.size(), 1);
        if (!broker.connects.empty())
        {
            connect = broker.connects[0];
        }
        subs = broker.subscribes;
    }

    CHECK_EQ_INT(connect.headerFlags, 0);
    CHECK(connect.fields.ok);
    CHECK_EQ_STR(connect.fields.protocolName, "MQTT");
    CHECK_EQ_INT(connect.fields.level, 4);
    CHECK_EQ_INT(connect.fields.flags, 0xC2);
    CHECK_EQ_INT(connect.fields.keepAlive, 1);
    CHECK(connect.fields.hasUsername);
    CHECK(connect.fields.hasPassword);
    CHECK(!connect.fields.hasWill);
    CHECK_EQ_STR(connect.fields.username, MqttUsername(kHostSequence));

    const std::string prefix = std::string("duwi_host_") + kHostSequence + "_";
    CHECK(connect.fields.clientId.compare(0, prefix.size(), prefix) == 0);
    const std::string stamp = connect.fields.clientId.substr(prefix.size());
    bool stampDigits = !stamp.empty();
    for (const char c : stamp)
    {
        stampDigits = stampDigits && c >= '0' && c <= '9';
    }
    CHECK(stampDigits);
    const long long parsedStamp = stampDigits ? std::strtoll(stamp.c_str(), nullptr, 10) : 0;
    CHECK(parsedStamp >= beforeMs - 2000 && parsedStamp <= afterMs + 2000);

    const std::optional<std::string> expectedPassword = MqttPassword(connect.fields.clientId, kHostSecret);
    CHECK(expectedPassword.has_value());
    CHECK_EQ_STR(connect.fields.password, expectedPassword.value_or(""));

    const std::string expectedTopics[] = {
        topics.systemServiceSubscribe,
        topics.terminalPropertySubscribe,
        topics.terminalServiceSubscribe,
        topics.devicePropertySubscribe,
        topics.deviceServiceSubscribe,
    };
    std::vector<std::uint16_t> subscribeIds;
    for (std::size_t i = 0; i < 5; ++i)
    {
        CHECK_EQ_INT(subs[i].headerFlags, 0x02);
        CHECK(subs[i].parsed.ok);
        CHECK_EQ_INT(subs[i].parsed.topics.size(), 1);
        CHECK_EQ_STR(subs[i].parsed.topics[0], expectedTopics[i]);
        CHECK_EQ_INT(subs[i].parsed.qos[0], 0);
        CHECK(subs[i].parsed.packetId != 0);
        subscribeIds.push_back(subs[i].parsed.packetId);
    }
    for (std::size_t i = 0; i < subscribeIds.size(); ++i)
    {
        for (std::size_t j = i + 1; j < subscribeIds.size(); ++j)
        {
            CHECK(subscribeIds[i] != subscribeIds[j]);
        }
    }
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.subAcks.size(), 5);
        for (std::size_t i = 0; i < events.subAcks.size() && i < 5; ++i)
        {
            CHECK_EQ_STR(events.subAcks[i].first, expectedTopics[i]);
            CHECK_EQ_INT(events.subAcks[i].second, 0);
        }
    }
    CHECK_EQ_STR(client.Topics().terminalPropertyPublish, topics.terminalPropertyPublish);
    CHECK_EQ_STR(client.Topics().deviceServiceSubscribe, topics.deviceServiceSubscribe);

    // ---- inbound PUBLISH (QoS 0) delivered verbatim --------------------------
    std::shared_ptr<TestBrokerConnection> connection = broker.Current();
    CHECK(connection != nullptr);
    if (connection)
    {
        const std::string inboundTopic = topics.terminalPropertySubscribe;
        const std::string inboundPayload("bin\0\x01\xFF-payload", 14);
        CHECK(connection->WritePublish(inboundTopic, inboundPayload));
        CHECK(WaitForClient(events, 3000, [&] { return events.messages.size() == 1; }));
        {
            std::lock_guard<std::mutex> lock(events.mutex);
            CHECK_EQ_INT(events.messages.size(), 1);
            if (!events.messages.empty())
            {
                CHECK_EQ_STR(events.messages[0].topic, inboundTopic);
                CHECK_EQ_STR(events.messages[0].payload, inboundPayload);
                CHECK_EQ_INT(events.messages[0].qos, 0);
                CHECK(!events.messages[0].duplicate);
                CHECK(!events.messages[0].retain);
            }
        }

        // ---- inbound QoS 1 PUBLISH: delivered + PUBACK with the same id -----
        CHECK(connection->WritePublish(topics.systemServiceSubscribe, "qos1-payload", 1, 0x1234, true, true));
        CHECK(WaitForClient(events, 3000, [&] { return events.messages.size() == 2; }));
        CHECK(WaitForBroker(broker, 3000, [&] { return broker.pubacks.size() == 1; }));
        {
            std::lock_guard<std::mutex> lock(events.mutex);
            CHECK_EQ_INT(events.messages.size(), 2);
            if (events.messages.size() == 2)
            {
                CHECK_EQ_STR(events.messages[1].topic, topics.systemServiceSubscribe);
                CHECK_EQ_STR(events.messages[1].payload, "qos1-payload");
                CHECK_EQ_INT(events.messages[1].qos, 1);
                CHECK(events.messages[1].duplicate);
                CHECK(events.messages[1].retain);
            }
        }
        {
            std::lock_guard<std::mutex> lock(broker.mutex);
            CHECK_EQ_INT(broker.pubacks.size(), 1);
            if (!broker.pubacks.empty())
            {
                CHECK_EQ_INT(broker.pubacks[0], 0x1234);
            }
        }

        // ---- outbound PUBLISH via the generic API -----------------------------
        CHECK(client.Publish(topics.terminalPropertyPublish, "client-payload"));
        CHECK(WaitForBroker(broker, 3000, [&] { return broker.publishes.size() == 1; }));
        {
            std::lock_guard<std::mutex> lock(broker.mutex);
            CHECK_EQ_INT(broker.publishes.size(), 1);
            if (!broker.publishes.empty())
            {
                CHECK(broker.publishes[0].ok);
                CHECK_EQ_STR(broker.publishes[0].topic, topics.terminalPropertyPublish);
                CHECK_EQ_STR(broker.publishes[0].payload, "client-payload");
                CHECK_EQ_INT(broker.publishes[0].qos, 0);
                CHECK(!broker.publishes[0].duplicate);
                CHECK(!broker.publishes[0].retain);
            }
        }

        // ---- all six DUWI publish channels map to the Go baseline topics -----
        struct ChannelCase
        {
            DuwiMqttPublishChannel channel;
            const std::string * topic;
            const char * body;
        };
        const ChannelCase channels[] = {
            { DuwiMqttPublishChannel::SystemService, &topics.systemServicePublish, "sys-body" },
            { DuwiMqttPublishChannel::TerminalProperty, &topics.terminalPropertyPublish, "tp-body" },
            { DuwiMqttPublishChannel::TerminalService, &topics.terminalServicePublish, "ts-body" },
            { DuwiMqttPublishChannel::TerminalEvent, &topics.terminalEventPublish, "te-body" },
            { DuwiMqttPublishChannel::DeviceProperty, &topics.devicePropertyPublish, "dp-body" },
            { DuwiMqttPublishChannel::DeviceService, &topics.deviceServicePublish, "ds-body" },
        };
        for (const ChannelCase & item : channels)
        {
            CHECK(client.PublishDuwi(item.channel, item.body));
        }
        CHECK(WaitForBroker(broker, 3000, [&] { return broker.publishes.size() == 7; }));
        {
            std::lock_guard<std::mutex> lock(broker.mutex);
            CHECK_EQ_INT(broker.publishes.size(), 7);
            for (std::size_t i = 0; i < 6 && i + 1 < broker.publishes.size(); ++i)
            {
                CHECK_EQ_STR(broker.publishes[i + 1].topic, *channels[i].topic);
                CHECK_EQ_STR(broker.publishes[i + 1].payload, channels[i].body);
                CHECK_EQ_INT(broker.publishes[i + 1].qos, 0);
            }
        }
        CHECK(client.PublishSystem("system-wrapper"));
        CHECK(WaitForBroker(broker, 3000, [&] { return broker.publishes.size() == 8; }));
        {
            std::lock_guard<std::mutex> lock(broker.mutex);
            CHECK_EQ_INT(broker.publishes.size(), 8);
            if (broker.publishes.size() == 8)
            {
                CHECK_EQ_STR(broker.publishes[7].topic, topics.systemServicePublish);
                CHECK_EQ_STR(broker.publishes[7].payload, "system-wrapper");
            }
        }

        // ---- invalid local requests are refused ------------------------------
        CHECK(!client.Publish("bad/#", "x"));
        CHECK(!client.Subscribe("bad/#/x"));

        // ---- Query: Subscribe from the test thread ---------------------------
        CHECK(client.Subscribe("custom/topic/+"));
        CHECK(WaitForBroker(broker, 3000, [&] { return broker.subscribes.size() == 6; }));
        CHECK(WaitForClient(events, 3000, [&] { return events.subAcks.size() == 6; }));
        {
            std::lock_guard<std::mutex> lock(broker.mutex);
            CHECK_EQ_INT(broker.subscribes.size(), 6);
            if (broker.subscribes.size() == 6)
            {
                const BrokerSubscribeRecord & extra = broker.subscribes[5];
                CHECK(extra.parsed.ok);
                CHECK_EQ_INT(extra.headerFlags, 0x02);
                CHECK_EQ_INT(extra.parsed.topics.size(), 1);
                CHECK_EQ_STR(extra.parsed.topics[0], "custom/topic/+");
                CHECK_EQ_INT(extra.parsed.qos[0], 0);
                CHECK(extra.parsed.packetId != 0);
                for (const std::uint16_t oldId : subscribeIds)
                {
                    CHECK(extra.parsed.packetId != oldId);
                }
            }
        }
        CHECK(WaitForClient(events, 3000, [&] { return events.subAcks.size() == 6; }));

        // ---- keepalive: PINGREQ then PINGRESP, twice --------------------------
        CHECK(WaitForBroker(broker, 4000, [&] { return broker.pingRequests >= 1; }));
        CHECK(WaitForBroker(broker, 4000, [&] { return broker.pingRequests >= 2; }));
        CHECK(client.IsConnected());
        {
            std::lock_guard<std::mutex> lock(broker.mutex);
            CHECK_EQ_STR(broker.protocolError, "");
        }
    }

    const auto stopStart = std::chrono::steady_clock::now();
    client.Stop();
    const auto stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stopStart)
                            .count();
    CHECK(stopMs < 2000);
    CHECK(!client.IsConnected());
    CHECK(!client.IsRunning());
    CHECK(WaitForBroker(broker, 2000, [&] { return broker.disconnectCount == 1; }));
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.connected, 1);
        CHECK_EQ_INT(events.disconnected, 1);
        CHECK(!events.reasons.empty());
        if (!events.reasons.empty())
        {
            CHECK_EQ_STR(events.reasons[0], "stopped by client");
        }
    }
    client.Stop();
    client.Stop(); // idempotent
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.disconnected, 1);
    }
    broker.Stop();
}

void TestMqttClientExplicitCredentialsAndStopWake()
{
    FakeMqttBroker broker;
    const bool brokerStarted = broker.Start();
    CHECK(brokerStarted);
    if (!brokerStarted)
    {
        return;
    }

    ClientEvents events;
    MqttClientOptions options = ExplicitOptions(broker, "explicit-client");
    options.keepAliveSeconds  = 60;
    MqttClient client(options, MakeCallbacks(events));

    CHECK(client.Start());
    CHECK(WaitForClient(events, 3000, [&] { return events.connected == 1; }));
    CHECK(WaitForBroker(broker, 3000, [&] { return broker.connects.size() == 1; }));

    BrokerConnectRecord connect;
    {
        std::lock_guard<std::mutex> lock(broker.mutex);
        if (!broker.connects.empty())
        {
            connect = broker.connects[0];
        }
    }
    CHECK(connect.fields.ok);
    CHECK_EQ_STR(connect.fields.protocolName, "MQTT");
    CHECK_EQ_INT(connect.fields.level, 4);
    CHECK_EQ_INT(connect.fields.flags, 0xC2);
    CHECK_EQ_INT(connect.fields.keepAlive, 60);
    CHECK_EQ_STR(connect.fields.clientId, "explicit-client");
    CHECK(connect.fields.hasUsername);
    CHECK(connect.fields.hasPassword);
    CHECK_EQ_STR(connect.fields.username, "explicit-user");
    CHECK_EQ_STR(connect.fields.password, "explicit-pass");

    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    {
        std::lock_guard<std::mutex> lock(broker.mutex);
        CHECK(broker.subscribes.empty()); // explicit credentials and no topics => no auto SUBSCRIBE
    }

    // The worker is now blocked in poll() with a 60 s keepalive.  Stop() must
    // wake it through the internal self-pipe, not wait for a poll timeout.
    const auto stopStart = std::chrono::steady_clock::now();
    client.Stop();
    const auto stopMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stopStart).count();
    CHECK(stopMs < 2000);
    CHECK(!client.IsConnected());
    CHECK(!client.IsRunning());
    CHECK(WaitForBroker(broker, 2000, [&] { return broker.disconnectCount == 1; }));
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.connected, 1);
        CHECK_EQ_INT(events.disconnected, 1);
        CHECK(!events.reasons.empty());
        if (!events.reasons.empty())
        {
            CHECK_EQ_STR(events.reasons[0], "stopped by client");
        }
    }

    // Stop() is idempotent and does not fire a second disconnect event.
    client.Stop();
    client.Stop();
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.disconnected, 1);
    }
    broker.Stop();
}

void TestMqttClientPingTimeout()
{
    FakeMqttBroker broker;
    broker.autoPingResp = false;
    const bool brokerStarted = broker.Start();
    CHECK(brokerStarted);
    if (!brokerStarted)
    {
        return;
    }

    ClientEvents events;
    MqttClientOptions options = ExplicitOptions(broker, "ping-timeout-client");
    options.keepAliveSeconds  = 1;
    options.pingTimeout       = std::chrono::milliseconds(300);
    MqttClient client(options, MakeCallbacks(events));

    CHECK(client.Start());
    CHECK(WaitForClient(events, 3000, [&] { return events.connected == 1; }));
    CHECK(WaitForBroker(broker, 4000, [&] { return broker.pingRequests >= 1; }));
    CHECK(WaitForClient(events, 4000, [&] { return events.disconnected == 1; }));
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.connected, 1);
        CHECK_EQ_INT(events.disconnected, 1);
        CHECK(!events.reasons.empty());
        if (!events.reasons.empty())
        {
            CHECK(events.reasons[0].find("PINGRESP") != std::string::npos);
        }
    }
    CHECK(!client.IsConnected());
    CHECK(WaitUntil(2000, [&] { return !client.IsRunning(); }));
    CHECK(client.LastError().find("PINGRESP") != std::string::npos);
    client.Stop();
    broker.Stop();
}

void TestMqttClientReconnectWithFreshCredentials()
{
    FakeMqttBroker broker;
    const bool brokerStarted = broker.Start();
    CHECK(brokerStarted);
    if (!brokerStarted)
    {
        return;
    }

    ClientEvents events;
    MqttClientOptions options = DuwiOptions(broker);
    options.autoReconnect      = true;
    options.reconnectMinDelay  = std::chrono::milliseconds(80);
    options.reconnectMaxDelay  = std::chrono::milliseconds(200);
    options.keepAliveSeconds   = 20;
    MqttClient client(options, MakeCallbacks(events));

    CHECK(client.Start());
    CHECK(WaitForClient(events, 3000, [&] { return events.connected == 1; }));
    CHECK(WaitForBroker(broker, 3000, [&] { return broker.subscribes.size() == 5; }));

    // Drop the TCP connection from the broker side: the worker must report
    // onDisconnected, wait the backoff and reconnect with fresh credentials.
    broker.DropConnection();
    CHECK(WaitForClient(events, 3000, [&] { return events.disconnected == 1; }));
    CHECK(WaitForClient(events, 5000, [&] { return events.connected == 2; }));
    CHECK(WaitForBroker(broker, 3000, [&] { return broker.connects.size() == 2; }));
    CHECK(WaitForBroker(broker, 3000, [&] { return broker.subscribes.size() == 10; }));

    BrokerConnectRecord first;
    BrokerConnectRecord second;
    {
        std::lock_guard<std::mutex> lock(broker.mutex);
        CHECK_EQ_INT(broker.connects.size(), 2);
        if (broker.connects.size() == 2)
        {
            first  = broker.connects[0];
            second = broker.connects[1];
        }
    }
    CHECK(first.fields.ok);
    CHECK(second.fields.ok);
    CHECK(first.fields.clientId != second.fields.clientId);
    CHECK_EQ_STR(first.fields.username, MqttUsername(kHostSequence));
    CHECK_EQ_STR(second.fields.username, MqttUsername(kHostSequence));
    CHECK_EQ_STR(first.fields.password, MqttPassword(first.fields.clientId, kHostSecret).value_or(""));
    CHECK_EQ_STR(second.fields.password, MqttPassword(second.fields.clientId, kHostSecret).value_or(""));

    const auto timestampOf = [](const std::string & clientId) -> long long {
        const std::size_t at = clientId.rfind('_');
        return at == std::string::npos ? -1 : std::strtoll(clientId.c_str() + at + 1, nullptr, 10);
    };
    CHECK(timestampOf(second.fields.clientId) > timestampOf(first.fields.clientId));

    CHECK(client.IsConnected());
    CHECK_EQ_INT(events.connected, 2);
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.disconnected, 1);
        CHECK(!events.reasons.empty());
        if (!events.reasons.empty())
        {
            CHECK(events.reasons[0].find("closed by broker") != std::string::npos);
        }
    }
    client.Stop();
    broker.Stop();
}

void TestMqttClientMalformedServerPacket()
{
    FakeMqttBroker broker;
    const bool brokerStarted = broker.Start();
    CHECK(brokerStarted);
    if (!brokerStarted)
    {
        return;
    }

    ClientEvents events;
    MqttClientOptions options = ExplicitOptions(broker, "malformed-client");
    MqttClient client(options, MakeCallbacks(events));

    CHECK(client.Start());
    CHECK(WaitForClient(events, 3000, [&] { return events.connected == 1; }));
    CHECK(WaitForBroker(broker, 3000, [&] { return broker.connects.size() == 1; }));
    std::shared_ptr<TestBrokerConnection> connection = broker.Current();
    CHECK(connection != nullptr);
    if (connection)
    {
        // PUBLISH first byte followed by a 4-byte remaining length with the
        // continuation bit still set in the last byte: malformed framing.
        CHECK(connection->Write(std::string_view("\x30\x80\x80\x80\x80\x01", 6)));
    }
    CHECK(WaitForClient(events, 3000, [&] { return events.disconnected == 1; }));
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.disconnected, 1);
        CHECK(!events.reasons.empty());
        if (!events.reasons.empty())
        {
            CHECK(events.reasons[0].find("remaining length") != std::string::npos);
        }
    }
    CHECK(!client.IsConnected());
    CHECK(WaitUntil(2000, [&] { return !client.IsRunning(); }));
    CHECK(!client.LastError().empty());
    client.Stop();
    broker.Stop();
}

void TestMqttClientConnAckRefused()
{
    FakeMqttBroker broker;
    broker.connAckReturnCode = 5; // not authorized
    const bool brokerStarted = broker.Start();
    CHECK(brokerStarted);
    if (!brokerStarted)
    {
        return;
    }

    ClientEvents events;
    MqttClientOptions options = ExplicitOptions(broker, "refused-client");
    MqttClient client(options, MakeCallbacks(events));

    CHECK(client.Start());
    CHECK(WaitUntil(4000, [&] { return !client.IsRunning(); }));
    CHECK(!client.IsConnected());
    CHECK(client.LastError().find("return code 5") != std::string::npos);
    {
        std::lock_guard<std::mutex> lock(events.mutex);
        CHECK_EQ_INT(events.connected, 0);
        CHECK_EQ_INT(events.disconnected, 0); // never established, so no disconnect event
    }
    {
        std::lock_guard<std::mutex> lock(broker.mutex);
        CHECK_EQ_INT(broker.connects.size(), 1);
    }
    client.Stop();
    broker.Stop();
}

void TestMqttClientOptionValidation()
{
    MqttClientCallbacks noCallbacks;
    {
        MqttClientOptions options;
        MqttClient client(options, noCallbacks);
        CHECK(!client.Start());
        CHECK(!client.LastError().empty());
        CHECK(!client.IsConnected());
        CHECK(!client.IsRunning());
        CHECK(!client.Publish("topic", "payload"));
        CHECK(!client.Subscribe("topic/#"));
    }
    {
        MqttClientOptions options;
        options.host     = "127.0.0.1";
        options.clientId = "c";
        options.password = "p"; // password without username
        MqttClient client(options, noCallbacks);
        CHECK(!client.Start());
    }
    {
        MqttClientOptions options;
        options.host         = "127.0.0.1";
        options.hostSequence = kHostSequence;
        options.secretKeyHex = "zz"; // not hex
        options.productModel = kProductModel;
        MqttClient client(options, noCallbacks);
        CHECK(!client.Start());
    }
    {
        MqttClientOptions options;
        options.host         = "127.0.0.1";
        options.hostSequence = kHostSequence;
        options.secretKeyHex = kHostSecret;
        // productModel and topics left empty => no DUWI subscribe topics
        MqttClient client(options, noCallbacks);
        CHECK(!client.Start());
    }
    {
        MqttClientOptions options;
        options.host           = "127.0.0.1";
        options.clientId       = "c";
        options.subscribeTopics.push_back("bad/#/x");
        MqttClient client(options, noCallbacks);
        CHECK(!client.Start());
    }
    {
        MqttClientOptions options;
        options.host              = "127.0.0.1";
        options.clientId          = "c";
        options.autoReconnect     = true;
        options.reconnectMinDelay = std::chrono::milliseconds(100);
        options.reconnectMaxDelay = std::chrono::milliseconds(50);
        MqttClient client(options, noCallbacks);
        CHECK(!client.Start());
    }
    {
        MqttClientOptions options;
        options.host     = "127.0.0.1";
        options.clientId = "c";
        options.port     = 0;
        MqttClient client(options, noCallbacks);
        CHECK(!client.Start());
    }
    {
        // Valid explicit configuration, nobody listening: the attempt fails
        // fast, the worker exits on its own (autoReconnect = false) and
        // LastError carries the reason.  127.0.0.1:1 is loopback only.
        MqttClientOptions options;
        options.host           = "127.0.0.1";
        options.port           = 1;
        options.clientId       = "c";
        options.autoReconnect  = false;
        options.connectTimeout = std::chrono::milliseconds(500);
        MqttClient client(options, noCallbacks);
        CHECK(client.Start());
        CHECK(WaitUntil(3000, [&] { return !client.IsRunning(); }));
        CHECK(!client.IsConnected());
        CHECK(!client.LastError().empty());
        client.Stop();
    }
}

void TestMqttBrokerWriteAfterOwnShutdownDoesNotKillTest()
{
    int sockets[2] = { -1, -1 };
    // Deliberately not counted through CHECK: the full-runner baseline is
    // 22352 checks, so this regression guard reports failure via abort()
    // (a non-zero exit for the runner) instead of adding to gChecks.
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0)
    {
        std::fprintf(stderr, "FAIL: socketpair for the SIGPIPE regression probe failed: %s\n", std::strerror(errno));
        std::abort();
    }

    // FakeMqttBroker::DropConnection() shuts the broker's accepted socket
    // down (SHUT_RDWR) while the broker thread may be inside WriteSubAck().
    // send() on that same fd returns EPIPE; without SO_NOSIGPIPE (macOS) or
    // MSG_NOSIGNAL (Linux) it also raises SIGPIPE and kills the process with
    // exit 141.  This is the deterministic reproduction of the flaky run.
    {
        TestBrokerConnection connection(sockets[0]);
        connection.Shutdown();
        if (connection.Write(std::string_view("x", 1)))
        {
            std::fprintf(stderr, "FAIL: Write after shutdown should fail with EPIPE\n");
            std::abort();
        }
    }
    ::close(sockets[1]);
}

} // namespace

int main()
{
    // Repo convention for host tests (test_net_transport, test_rps_client):
    // a stray write to a closed loopback peer must fail with EPIPE rather
    // than terminate the process with SIGPIPE.  The fake broker and the
    // MqttClient also set SO_NOSIGPIPE / MSG_NOSIGNAL per socket.
    std::signal(SIGPIPE, SIG_IGN);

    TestRemainingLength();
    TestUtf8AndTopicValidation();
    TestConnectEncoding();
    TestSubscribeAndControlEncoding();
    TestPublishEncodingAndParsing();
    TestConnAckSubAckParsing();
    TestDecoderFraming();
    TestDecoderLongPayloads();
    TestMqttClientOptionValidation();
    TestMqttBrokerWriteAfterOwnShutdownDoesNotKillTest();
    TestMqttClientDuwiEndToEnd();
    TestMqttClientExplicitCredentialsAndStopWake();
    TestMqttClientPingTimeout();
    TestMqttClientReconnectWithFreshCredentials();
    TestMqttClientMalformedServerPacket();
    TestMqttClientConnAckRefused();

    std::printf("%d checks, %d failure(s)\n", gChecks.load(), gFailures.load());
    return gFailures.load() == 0 ? 0 : 1;
}
