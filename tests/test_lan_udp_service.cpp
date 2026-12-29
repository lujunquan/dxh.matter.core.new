/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the SDK-independent DUWI LAN UDP transport service
 * (src/host/LanUdpService.*).
 *
 * Only 127.0.0.1 (and, in one optional probe, a 239.x multicast group on the
 * local interfaces) is used; no external network is contacted.  Every key
 * below is a fake test value.
 *
 * Covered:
 *   - Go constants/defaults (239.0.0.188, 54283, FFFFFFFFFFFF), MsgType values
 *     and the copyable LanUdpEvent contract;
 *   - Start/Stop/restart, BoundPort, idempotent Stop, destructor stop, start
 *     validation errors (bindAddress, sendDeviceId, multicastAddress,
 *     multicastInterface);
 *   - SendJson -> wire frame: header/special byte version/msgType/reserved,
 *     DeviceID, MessageID, payloadLenByteCount, ciphertext ==
 *     DuwiAesEncrypt(JsonValue::Serialize()), decrypt -> the JSON value;
 *     requestAck -> MsgType 0; custom sendDeviceId;
 *   - unicast loopback receive: source IP/port, MessageID, DeviceID, msgType,
 *     raw payload bytes, decrypted plaintext bytes, parsed JsonValue,
 *     ackRequested / heartbeat flags, stats;
 *   - (msgType 0 payload request -> SendAck(event) -> sender gets MsgType 2,
 *     empty payload, same MessageID, heartbeat=true; no key needed);
 *   - SendHeartbeat (MsgType 0, empty payload); empty-payload events work with
 *     no key; msgType 2 + empty payload is heartbeat;
 *   - missing key drops non-empty payloads (framesMissingKey), key provider
 *     (per-frame, overrides static key, exception == no key);
 *   - wrong key / non-hex key: dropped and counted; no event, no crash;
 *   - default is strict Go (plaintext JSON goes through AES and is dropped);
 *     acceptPlaintextJson=true accepts plaintext JSON without a key and still
 *     decrypts ciphertext; ciphertext-without-key is still dropped;
 *   - malformed datagrams (empty, short, bad header, bad length field, payload
 *     length mismatch, bad footer) are ignored and counted; a decrypt success
 *     followed by invalid JSON is counted; the service still works afterwards;
 *   - SendJsonWithAck: matching ACK resolves; any parsed frame with the same
 *     source IP + MessageID resolves (Go's ack map rule); wrong MessageID does
 *     not; retransmits at retryInterval up to maxAttempts and returns
 *     kAckTimeout after timeout; 4 sends == Go's 0/300/600/900 ms pattern;
 *   - Stop() wakes a blocked SendJsonWithAck (kStopped); Stop() from the event
 *     sink does not self-join and a later Start() works;
 *   - send error observability: not running, invalid target, empty key,
 *     invalid key (detail does not leak the key), invalid ack options,
 *     encode failure, oversized datagram -> kSocketError;
 *   - optional multicast join/send loopback probe (prints SKIP when the
 *     environment cannot join/deliver; never counted as a failure).
 *
 * Manual compile (macOS, Homebrew OpenSSL; Linux drops the -I/-L/-rpath flags;
 * -lcrypto is the only external library, -pthread is required):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -pthread \
 *       tests/test_lan_udp_service.cpp src/host/LanUdpService.cpp \
 *       src/duwi/UdpPackage.cpp src/duwi/Crypto.cpp src/duwi/JsonValue.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/openssl/lib -lcrypto \
 *       -o out/tests/dxh-lan-udp-service-tests
 *   out/tests/dxh-lan-udp-service-tests
 *
 *   # Linux (libssl-dev in the default paths):
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -pthread \
 *       tests/test_lan_udp_service.cpp src/host/LanUdpService.cpp \
 *       src/duwi/UdpPackage.cpp src/duwi/Crypto.cpp src/duwi/JsonValue.cpp \
 *       -lcrypto -o out/tests/dxh-lan-udp-service-tests
 *   out/tests/dxh-lan-udp-service-tests
 */

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include "duwi/Crypto.h"
#include "duwi/JsonValue.h"
#include "duwi/UdpPackage.h"
#include "host/LanUdpService.h"

namespace {

// ---------------------------------------------------------------------------
// check harness (thread-safe: receive-thread callbacks also report checks)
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
    std::fprintf(stderr, "FAIL %s:%d: %s\n  actual:   %s\n  expected: %s\n", file, line, expression, std::string(actual).c_str(),
                 std::string(expected).c_str());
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
#define CHECK_EQ_INT(actual, expected)                                                                                             \
    CheckEqInt(static_cast<long long>(actual), static_cast<long long>(expected), #actual " == " #expected, __FILE__, __LINE__)

using namespace dxh::host;

using dxh::duwi::Bytes;
using dxh::duwi::JsonValue;
using dxh::duwi::UdpPackage;

constexpr char kKeyHex[]            = "00112233445566778899aabbccddeeff"; // fake AES-128 key (hex)
constexpr char kOtherKeyHex[]       = "ffeeddccbbaa99887766554433221100"; // fake, different key
constexpr char kPlaintextTestJson[] = R"({"type":"sys.op","version":"1.0","data":{"payload":true}})";

std::chrono::milliseconds Ms(long long value)
{
    return std::chrono::milliseconds(value);
}

Bytes BytesFromText(std::string_view text)
{
    return Bytes(text.begin(), text.end());
}

std::string TextFromBytes(const Bytes & bytes)
{
    return std::string(bytes.begin(), bytes.end());
}

/// Fake-key AES encrypt as the service does (key=hexDecode, IV=MD5(key)).
Bytes EncryptText(std::string_view text, std::string_view keyHex)
{
    Bytes cipher;
    std::string error;
    const bool ok = dxh::duwi::DuwiAesEncrypt(BytesFromText(text), keyHex, cipher, &error);
    CHECK(ok);
    if (!ok)
    {
        std::fprintf(stderr, "EncryptText failed: %s\n", error.c_str());
    }
    return cipher;
}

Bytes SerializeChecked(const UdpPackage & package)
{
    Bytes out;
    std::string error;
    const bool ok = dxh::duwi::SerializeUdpPackage(package, out, &error);
    CHECK(ok);
    if (!ok)
    {
        std::fprintf(stderr, "SerializeUdpPackage failed: %s\n", error.c_str());
    }
    return out;
}

bool IsUpperHex4(std::string_view text)
{
    if (text.size() != 4)
    {
        return false;
    }
    for (const char c : text)
    {
        const bool digit = c >= '0' && c <= '9';
        const bool upper = c >= 'A' && c <= 'F';
        if (!digit && !upper)
        {
            return false;
        }
    }
    return true;
}

template <typename Predicate>
bool WaitFor(Predicate && predicate, std::chrono::milliseconds timeout = Ms(2000))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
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
        std::this_thread::sleep_for(Ms(2));
    }
}

/// Thread-safe inbox of copied LanUdpEvent values plus a condition variable.
class EventLog
{
public:
    LanUdpEventSink Sink()
    {
        return [this](const LanUdpEvent & event) { Push(event); };
    }

    void Push(const LanUdpEvent & event)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mEvents.push_back(event);
        mCv.notify_all();
    }

    bool WaitForSize(std::size_t size, std::chrono::milliseconds timeout = Ms(2000))
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [this, size] { return mEvents.size() >= size; });
    }

    std::vector<LanUdpEvent> Snapshot() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mEvents;
    }

    std::size_t Size() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mEvents.size();
    }

    void Clear()
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mEvents.clear();
    }

private:
    mutable std::mutex mMutex;
    std::condition_variable mCv;
    std::vector<LanUdpEvent> mEvents;
};

/// Plain UDP socket bound to 127.0.0.1:ephemeral for raw frame exchanges.
class RawUdpSocket
{
public:
    RawUdpSocket()
    {
        mFd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (mFd < 0)
        {
            return;
        }
        sockaddr_in address{};
        address.sin_family      = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port        = 0;
        if (::bind(mFd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0)
        {
            return;
        }
        sockaddr_in actual{};
        socklen_t actualLength = sizeof(actual);
        if (::getsockname(mFd, reinterpret_cast<sockaddr *>(&actual), &actualLength) == 0)
        {
            mPort = ntohs(actual.sin_port);
        }
    }

    ~RawUdpSocket()
    {
        if (mFd >= 0)
        {
            ::close(mFd);
        }
    }

    RawUdpSocket(const RawUdpSocket &)             = delete;
    RawUdpSocket & operator=(const RawUdpSocket &) = delete;

    bool Valid() const { return mFd >= 0 && mPort != 0; }
    std::uint16_t Port() const { return mPort; }

    bool SendTo(const Bytes & data, std::string_view address, std::uint16_t port) const
    {
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        destination.sin_port   = htons(port);
        const std::string addressCopy(address);
        if (::inet_pton(AF_INET, addressCopy.c_str(), &destination.sin_addr) != 1)
        {
            return false;
        }
        const std::uint8_t dummy = 0;
        const void * payload     = data.empty() ? static_cast<const void *>(&dummy) : static_cast<const void *>(data.data());
        const ssize_t sent =
            ::sendto(mFd, payload, data.size(), 0, reinterpret_cast<const sockaddr *>(&destination), sizeof(destination));
        return sent >= 0 && static_cast<std::size_t>(sent) == data.size();
    }

    bool Receive(Bytes & out, std::chrono::milliseconds timeout)
    {
        out.clear();
        pollfd descriptor{};
        descriptor.fd     = mFd;
        descriptor.events = POLLIN;
        const int ready   = ::poll(&descriptor, 1, static_cast<int>(timeout.count()));
        if (ready <= 0)
        {
            return false;
        }
        std::uint8_t buffer[4096];
        sockaddr_in from{};
        socklen_t fromLength   = sizeof(from);
        const ssize_t received = ::recvfrom(mFd, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr *>(&from), &fromLength);
        if (received < 0)
        {
            return false;
        }
        out.assign(buffer, buffer + received);
        return true;
    }

private:
    int mFd             = -1;
    std::uint16_t mPort = 0;
};

std::uint16_t ReserveFreeLoopbackUdpPort()
{
    RawUdpSocket probe;
    return probe.Port();
}

/// Loopback-only service options: no multicast join, no key, ephemeral port.
/// Multicast sending is disabled (empty group address) unless a test sets it.
LanUdpServiceOptions LoopbackOptions()
{
    LanUdpServiceOptions options;
    options.bindAddress        = "127.0.0.1";
    options.bindPort           = 0;
    options.joinMulticastGroup = false;
    options.multicastAddress.clear();
    options.lanSecretKey = kKeyHex;
    return options;
}

// ---------------------------------------------------------------------------
// 1. constants / defaults / event type
// ---------------------------------------------------------------------------

static_assert(std::is_copy_constructible<LanUdpEvent>::value, "LanUdpEvent must be copy constructible");
static_assert(std::is_copy_assignable<LanUdpEvent>::value, "LanUdpEvent must be copy assignable");
static_assert(std::is_default_constructible<LanUdpEvent>::value, "LanUdpEvent must be default constructible");

void TestConstantsAndDefaults()
{
    CHECK_EQ_STR(kLanUdpMulticastAddress, "239.0.0.188");
    CHECK_EQ_INT(kLanUdpPort, 54283);
    CHECK_EQ_STR(kLanUdpSendDeviceId, "FFFFFFFFFFFF");
    CHECK_EQ_STR(dxh::duwi::kUdpSendDeviceId, "FFFFFFFFFFFF");
    CHECK_EQ_INT(kLanUdpDatagramSize, 1024);

    CHECK_EQ_INT(static_cast<int>(LanUdpMessageType::kRequestAck), dxh::duwi::kUdpMsgTypeRequestAck);
    CHECK_EQ_INT(static_cast<int>(LanUdpMessageType::kRequest), dxh::duwi::kUdpMsgTypeRequest);
    CHECK_EQ_INT(static_cast<int>(LanUdpMessageType::kReply), dxh::duwi::kUdpMsgTypeReply);
    CHECK_EQ_STR(LanUdpMessageTypeName(LanUdpMessageType::kRequestAck), "request-ack");
    CHECK_EQ_STR(LanUdpMessageTypeName(LanUdpMessageType::kRequest), "request");
    CHECK_EQ_STR(LanUdpMessageTypeName(LanUdpMessageType::kReply), "reply");
    CHECK_EQ_INT(dxh::duwi::kUdpMsgTypeRequestAck, 0);
    CHECK_EQ_INT(dxh::duwi::kUdpMsgTypeRequest, 1);
    CHECK_EQ_INT(dxh::duwi::kUdpMsgTypeReply, 2);

    for (int value = 0; value <= 9; ++value)
    {
        const auto error = static_cast<LanUdpSendError>(value);
        CHECK(std::strcmp(LanUdpSendErrorName(error), "unknown") != 0);
    }
    CHECK_EQ_STR(LanUdpSendErrorName(LanUdpSendError::kNone), "none");
    CHECK_EQ_STR(LanUdpSendErrorName(LanUdpSendError::kAckTimeout), "ack-timeout");
    CHECK_EQ_STR(LanUdpSendErrorName(LanUdpSendError::kSocketError), "socket-error");

    const UdpPackage requestAck = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, Bytes{ 1, 2, 3 }, true);
    CHECK_EQ_INT(requestAck.msgType, static_cast<int>(LanUdpMessageType::kRequestAck));
    const UdpPackage request = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, Bytes{ 1, 2, 3 }, false);
    CHECK_EQ_INT(request.msgType, static_cast<int>(LanUdpMessageType::kRequest));
    const UdpPackage reply = dxh::duwi::MakeUdpReplyPackage(kLanUdpSendDeviceId, "A1B2");
    CHECK_EQ_INT(reply.msgType, static_cast<int>(LanUdpMessageType::kReply));
    const UdpPackage heartbeat = dxh::duwi::MakeUdpHeartbeatPackage(kLanUdpSendDeviceId);
    CHECK_EQ_INT(heartbeat.msgType, static_cast<int>(LanUdpMessageType::kRequestAck));
    CHECK(heartbeat.payload.empty());

    const LanUdpServiceOptions defaults;
    CHECK_EQ_STR(defaults.multicastAddress, "239.0.0.188");
    CHECK_EQ_INT(defaults.bindPort, 54283);
    CHECK_EQ_STR(defaults.bindAddress, "0.0.0.0");
    CHECK(defaults.joinMulticastGroup);
    CHECK_EQ_STR(defaults.sendDeviceId, "FFFFFFFFFFFF");
    CHECK(defaults.lanSecretKey.empty());
    CHECK(!defaults.acceptPlaintextJson);
    CHECK(!defaults.onEvent);
    CHECK_EQ_INT(defaults.receiveBufferSize, 1024);
    CHECK_EQ_INT(defaults.multicastTtl, 1);
    CHECK(defaults.multicastLoopback);

    const LanUdpAckOptions ackDefaults;
    CHECK_EQ_INT(ackDefaults.retryInterval.count(), 300);
    CHECK_EQ_INT(ackDefaults.timeout.count(), 930);
    CHECK_EQ_INT(ackDefaults.maxAttempts, 4);

    const LanUdpTarget multicastTarget = LanUdpTarget::Multicast();
    CHECK(multicastTarget.kind == LanUdpTarget::Kind::kMulticast);
    CHECK_EQ_INT(multicastTarget.port, 0);
    const LanUdpTarget unicastTarget = LanUdpTarget::Unicast("127.0.0.1", 1234);
    CHECK(unicastTarget.kind == LanUdpTarget::Kind::kUnicast);
    CHECK_EQ_STR(unicastTarget.address, "127.0.0.1");
    CHECK_EQ_INT(unicastTarget.port, 1234);
}

// ---------------------------------------------------------------------------
// 2. lifecycle
// ---------------------------------------------------------------------------

void TestStartStopLifecycle()
{
    {
        LanUdpService service(LoopbackOptions());
        CHECK(!service.IsRunning());
        CHECK_EQ_INT(service.BoundPort(), 0);
        CHECK(service.LastError().empty());

        CHECK(service.Start());
        CHECK(service.IsRunning());
        const std::uint16_t port = service.BoundPort();
        CHECK(port != 0);
        CHECK(service.LastError().empty());

        CHECK(!service.Start()); // already running
        CHECK(!service.LastError().empty());

        service.Stop();
        CHECK(!service.IsRunning());
        CHECK_EQ_INT(service.BoundPort(), 0);
        service.Stop(); // idempotent
        service.Stop();
        CHECK(!service.IsRunning());

        CHECK(service.Start());
        CHECK(service.IsRunning());
        CHECK(service.LastError().empty());
        CHECK(service.BoundPort() != 0);
        service.Stop();
    }
    {
        // A requested fixed port is honoured and can be re-bound after Stop.
        const std::uint16_t port = ReserveFreeLoopbackUdpPort();
        CHECK(port != 0);
        LanUdpServiceOptions options = LoopbackOptions();
        options.bindPort             = port;
        LanUdpService service(options);
        CHECK(service.Start());
        CHECK_EQ_INT(service.BoundPort(), port);
        service.Stop();
        CHECK(service.Start());
        CHECK_EQ_INT(service.BoundPort(), port);
        service.Stop();
    }
    {
        // The destructor stops a running service (joins the receive thread).
        auto service = std::make_unique<LanUdpService>(LoopbackOptions());
        CHECK(service->Start());
        CHECK(service->IsRunning());
        service.reset();
    }
}

void TestStartValidationErrors()
{
    {
        LanUdpServiceOptions options = LoopbackOptions();
        options.bindAddress          = "not.an.ip.address";
        LanUdpService service(options);
        CHECK(!service.Start());
        CHECK(!service.IsRunning());
        CHECK_EQ_INT(service.BoundPort(), 0);
        CHECK(service.LastError().find("bindAddress") != std::string::npos);
    }
    {
        LanUdpServiceOptions options = LoopbackOptions();
        options.bindAddress          = "192.0.2.123"; // TEST-NET-1, not a local address
        LanUdpService service(options);
        CHECK(!service.Start());
        CHECK(!service.IsRunning());
        CHECK(service.LastError().find("bind") != std::string::npos);
    }
    {
        LanUdpServiceOptions options = LoopbackOptions();
        options.sendDeviceId         = "FFFF";
        LanUdpService service(options);
        CHECK(!service.Start());
        CHECK(service.LastError().find("sendDeviceId") != std::string::npos);
    }
    {
        LanUdpServiceOptions options = LoopbackOptions();
        options.joinMulticastGroup   = true;
        options.multicastAddress     = "127.0.0.1"; // not multicast
        LanUdpService service(options);
        CHECK(!service.Start());
        CHECK(service.LastError().find("multicastAddress") != std::string::npos);
    }
    {
        LanUdpServiceOptions options = LoopbackOptions();
        options.joinMulticastGroup   = true;
        options.multicastAddress.clear();
        LanUdpService service(options);
        CHECK(!service.Start());
        CHECK(service.LastError().find("multicast") != std::string::npos);
    }
    {
        LanUdpServiceOptions options = LoopbackOptions();
        options.multicastInterface   = "::1"; // IPv6 literal is not accepted
        LanUdpService service(options);
        CHECK(!service.Start());
        CHECK(service.LastError().find("multicastInterface") != std::string::npos);
    }
    {
        // A failed Start leaves the service restartable after the option is fixed.
        LanUdpServiceOptions badOptions = LoopbackOptions();
        badOptions.sendDeviceId         = "not-hex";
        LanUdpService service(badOptions);
        CHECK(!service.Start());
        CHECK(!service.IsRunning());
        CHECK(!service.LastError().empty());
        service.Stop(); // harmless after a failed Start
    }
}

// ---------------------------------------------------------------------------
// 3. SendJson wire frame (raw socket capture)
// ---------------------------------------------------------------------------

void TestSendJsonRawFrameHeader()
{
    RawUdpSocket raw;
    CHECK(raw.Valid());

    LanUdpService sender(LoopbackOptions());
    CHECK(sender.Start());

    const std::string jsonText          = R"({"traceId":"t-1","version":"1.0","type":"sys.op","data":{"value":23}})";
    const std::optional<JsonValue> json = JsonValue::Parse(jsonText);
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }
    const Bytes cipher = EncryptText(json->Serialize(), kKeyHex);

    // ---- a plain request (no ACK requested) ---------------------------------
    const LanUdpSendResult result = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", raw.Port()), false);
    CHECK(result.ok);
    CHECK(result.error == LanUdpSendError::kNone);
    CHECK(result.detail.empty());
    CHECK_EQ_INT(result.attempts, 1);
    CHECK_EQ_INT(result.targetPort, raw.Port());
    CHECK_EQ_INT(result.messageId.size(), 4);
    CHECK(IsUpperHex4(result.messageId));
    CHECK(result.bytesSent > cipher.size());
    CHECK_EQ_STR(dxh::duwi::kUdpSendDeviceId, "FFFFFFFFFFFF");

    Bytes frame;
    CHECK(raw.Receive(frame, Ms(2000)));
    CHECK_EQ_INT(frame.size(), result.bytesSent);

    UdpPackage parsed;
    std::string parseError;
    CHECK(dxh::duwi::ParseUdpPackage(frame, parsed, &parseError));
    CHECK_EQ_INT(parsed.version, 0);
    CHECK_EQ_INT(parsed.msgType, static_cast<int>(LanUdpMessageType::kRequest));
    CHECK_EQ_INT(parsed.reserved, 0);
    CHECK_EQ_STR(parsed.deviceId, "FFFFFFFFFFFF");
    CHECK_EQ_STR(parsed.messageId, result.messageId);
    CHECK_EQ_INT(parsed.payloadLenByteCount, 1);
    CHECK_EQ_INT(parsed.payloadLenByteCount, dxh::duwi::UdpPayloadLengthByteCount(parsed.payload.size()));
    CHECK(parsed.payload == cipher);
    CHECK(parsed.payload != BytesFromText(json->Serialize()));

    Bytes decrypted;
    std::string decryptError;
    CHECK(dxh::duwi::DuwiAesDecrypt(parsed.payload, kKeyHex, decrypted, &decryptError));
    CHECK_EQ_STR(TextFromBytes(decrypted), json->Serialize());

    // ---- requestAck=true -> MsgType 0 ---------------------------------------
    const LanUdpSendResult ackRequested = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", raw.Port()), true);
    CHECK(ackRequested.ok);
    CHECK(ackRequested.messageId != result.messageId);
    CHECK(IsUpperHex4(ackRequested.messageId));
    CHECK(raw.Receive(frame, Ms(2000)));
    UdpPackage ackParsed;
    CHECK(dxh::duwi::ParseUdpPackage(frame, ackParsed, &parseError));
    CHECK_EQ_INT(ackParsed.msgType, static_cast<int>(LanUdpMessageType::kRequestAck));
    CHECK_EQ_STR(ackParsed.messageId, ackRequested.messageId);
    CHECK_EQ_INT(ackParsed.version, 0);
    CHECK_EQ_INT(ackParsed.reserved, 0);
    CHECK_EQ_STR(ackParsed.deviceId, "FFFFFFFFFFFF");

    const LanUdpStats senderStats = sender.Stats();
    CHECK_EQ_INT(senderStats.sendAttempts, 2);
    CHECK_EQ_INT(senderStats.sendFailures, 0);
    CHECK_EQ_INT(senderStats.bytesSent, result.bytesSent + ackRequested.bytesSent);

    // ---- configurable sendDeviceId ------------------------------------------
    LanUdpServiceOptions customOptions = LoopbackOptions();
    customOptions.sendDeviceId         = "010203040506";
    LanUdpService customSender(customOptions);
    CHECK(customSender.Start());
    const LanUdpSendResult customResult = customSender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", raw.Port()), false);
    CHECK(customResult.ok);
    CHECK(raw.Receive(frame, Ms(2000)));
    UdpPackage customParsed;
    CHECK(dxh::duwi::ParseUdpPackage(frame, customParsed, &parseError));
    CHECK_EQ_STR(customParsed.deviceId, "010203040506");
    CHECK_EQ_STR(customParsed.messageId, customResult.messageId);
    customSender.Stop();
    sender.Stop();
}

// ---------------------------------------------------------------------------
// 4. encrypted receive -> copyable event
// ---------------------------------------------------------------------------

void TestReceiveEncryptedJsonUnicast()
{
    EventLog receiverLog;
    LanUdpServiceOptions receiverOptions = LoopbackOptions();
    receiverOptions.onEvent              = receiverLog.Sink();
    LanUdpService receiver(receiverOptions);
    CHECK(receiver.Start());

    LanUdpService sender(LoopbackOptions());
    CHECK(sender.Start());

    const std::string jsonText =
        R"({"traceId":"t-2","version":"1.0","type":"device.power","data":{"sequence":"S1","route":1,"property":{"on":true}}})";
    const std::optional<JsonValue> json = JsonValue::Parse(jsonText);
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }
    const std::string canonical = json->Serialize();
    const Bytes cipher          = EncryptText(canonical, kKeyHex);

    const LanUdpSendResult result = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort()), false);
    CHECK(result.ok);
    CHECK(receiverLog.WaitForSize(1, Ms(2000)));
    const std::vector<LanUdpEvent> events = receiverLog.Snapshot();
    CHECK_EQ_INT(events.size(), 1);
    if (events.empty())
    {
        return;
    }
    const LanUdpEvent & event = events[0];

    CHECK_EQ_STR(event.sourceAddress, "127.0.0.1");
    CHECK_EQ_INT(event.sourcePort, sender.BoundPort());
    CHECK_EQ_STR(event.messageId, result.messageId);
    CHECK_EQ_STR(event.deviceId, "FFFFFFFFFFFF");
    CHECK_EQ_INT(event.version, 0);
    CHECK_EQ_INT(event.msgType, 1);
    CHECK_EQ_INT(event.reserved, 0);
    CHECK_EQ_INT(event.payloadLenByteCount, 1);
    CHECK(event.payload == cipher);
    CHECK(event.encrypted);
    CHECK(!event.ackRequested);
    CHECK(!event.heartbeat);
    CHECK(event.plaintext.has_value());
    CHECK(event.json.has_value());
    if (event.plaintext)
    {
        CHECK_EQ_STR(TextFromBytes(*event.plaintext), canonical);
        CHECK(*event.plaintext != event.payload);
    }
    if (event.json)
    {
        CHECK_EQ_STR(event.json->Serialize(), canonical);
    }

    // A copy is independent and still usable after the callback returned.
    LanUdpEvent copy = event;
    copy.sourcePort  = 0;
    CHECK_EQ_INT(event.sourcePort, sender.BoundPort());
    copy.json.reset();
    CHECK(event.json.has_value());
    copy.payload.clear();
    CHECK(!event.payload.empty());

    const LanUdpStats stats = receiver.Stats();
    CHECK_EQ_INT(stats.datagramsReceived, 1);
    CHECK_EQ_INT(stats.bytesReceived, result.bytesSent);
    CHECK_EQ_INT(stats.framesParsed, 1);
    CHECK_EQ_INT(stats.malformedFrames, 0);
    CHECK_EQ_INT(stats.emptyPayloadFrames, 0);
    CHECK_EQ_INT(stats.framesDelivered, 1);
    CHECK_EQ_INT(stats.framesMissingKey, 0);
    CHECK_EQ_INT(stats.decryptFailures, 0);
    CHECK_EQ_INT(stats.jsonParseFailures, 0);
    CHECK_EQ_INT(stats.plaintextFrames, 0);
    CHECK_EQ_INT(stats.receiveErrors, 0);
    CHECK_EQ_INT(stats.pollErrors, 0);
}

// ---------------------------------------------------------------------------
// 5. ACK reply (msgType 0 request -> SendAck(event) -> msgType 2 at sender)
// ---------------------------------------------------------------------------

void TestAckReply()
{
    EventLog receiverLog;
    EventLog senderLog;
    LanUdpServiceOptions receiverOptions = LoopbackOptions();
    receiverOptions.onEvent              = receiverLog.Sink();
    LanUdpService receiver(receiverOptions);
    CHECK(receiver.Start());
    LanUdpServiceOptions senderOptions = LoopbackOptions();
    senderOptions.onEvent              = senderLog.Sink();
    LanUdpService sender(senderOptions);
    CHECK(sender.Start());

    const std::optional<JsonValue> json =
        JsonValue::Parse(R"({"type":"sys.op","version":"1.0","data":{"terminalSearch":{"sequence":["H1"]}}})");
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }

    const LanUdpSendResult request = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort()), true);
    CHECK(request.ok);
    CHECK(receiverLog.WaitForSize(1, Ms(2000)));
    const std::vector<LanUdpEvent> received = receiverLog.Snapshot();
    CHECK_EQ_INT(received.size(), 1);
    if (received.empty())
    {
        return;
    }
    const LanUdpEvent & event = received[0];
    CHECK(event.ackRequested);
    CHECK_EQ_INT(event.msgType, static_cast<int>(LanUdpMessageType::kRequestAck));
    CHECK(!event.heartbeat);
    CHECK(event.encrypted);
    CHECK_EQ_STR(event.messageId, request.messageId);

    // Explicit ACK reply for the event (same MessageID, empty payload, msgType 2).
    const LanUdpSendResult ack = receiver.SendAck(event);
    CHECK(ack.ok);
    CHECK(ack.error == LanUdpSendError::kNone);
    CHECK_EQ_INT(ack.attempts, 1);
    CHECK_EQ_STR(ack.messageId, request.messageId);

    CHECK(senderLog.WaitForSize(1, Ms(2000)));
    const std::vector<LanUdpEvent> acks = senderLog.Snapshot();
    CHECK_EQ_INT(acks.size(), 1);
    if (!acks.empty())
    {
        const LanUdpEvent & ackEvent = acks[0];
        CHECK_EQ_STR(ackEvent.messageId, request.messageId);
        CHECK_EQ_INT(ackEvent.msgType, static_cast<int>(LanUdpMessageType::kReply));
        CHECK(ackEvent.payload.empty());
        CHECK(!ackEvent.plaintext.has_value());
        CHECK(!ackEvent.json.has_value());
        CHECK(!ackEvent.encrypted);
        CHECK(!ackEvent.ackRequested);
        CHECK(ackEvent.heartbeat); // Go's heartbeat classification: msgType 2 + empty payload
        CHECK_EQ_STR(ackEvent.sourceAddress, "127.0.0.1");
        CHECK_EQ_INT(ackEvent.sourcePort, receiver.BoundPort());
        CHECK_EQ_STR(ackEvent.deviceId, "FFFFFFFFFFFF");
    }

    const LanUdpStats receiverStats = receiver.Stats();
    CHECK_EQ_INT(receiverStats.emptyPayloadFrames, 0); // the receiver saw the encrypted request
    CHECK_EQ_INT(receiverStats.framesDelivered, 1);
    const LanUdpStats senderStats = sender.Stats();
    CHECK_EQ_INT(senderStats.emptyPayloadFrames, 1);
    CHECK_EQ_INT(senderStats.framesDelivered, 1);
    CHECK_EQ_INT(senderStats.framesMissingKey, 0);
    CHECK_EQ_INT(senderStats.decryptFailures, 0);

    // The string overload works too.
    const LanUdpSendResult secondAck = receiver.SendAck(event.messageId, event.sourceAddress, event.sourcePort);
    CHECK(secondAck.ok);
    CHECK(senderLog.WaitForSize(2, Ms(2000)));
    CHECK_EQ_INT(receiver.Stats().emptyPayloadFrames, 0);
    CHECK_EQ_INT(sender.Stats().emptyPayloadFrames, 2);

    // An empty MessageID is rejected before any send.
    const LanUdpSendResult badAck = receiver.SendAck("", "127.0.0.1", 1234);
    CHECK(!badAck.ok);
    CHECK(badAck.error == LanUdpSendError::kInvalidArgument);
}

// ---------------------------------------------------------------------------
// 6. heartbeat + empty payloads without a key
// ---------------------------------------------------------------------------

void TestHeartbeatAndEmptyPayloadsWithoutKey()
{
    EventLog receiverLog;
    EventLog senderLog;
    LanUdpServiceOptions receiverOptions = LoopbackOptions();
    receiverOptions.lanSecretKey.clear();
    receiverOptions.onEvent = receiverLog.Sink();
    LanUdpService receiver(receiverOptions);
    CHECK(receiver.Start());

    LanUdpServiceOptions senderOptions = LoopbackOptions();
    senderOptions.lanSecretKey.clear();
    senderOptions.onEvent = senderLog.Sink();
    LanUdpService sender(senderOptions);
    CHECK(sender.Start());

    const std::uint16_t receiverPort = receiver.BoundPort();
    const LanUdpSendResult heartbeat = sender.SendHeartbeat(LanUdpTarget::Unicast("127.0.0.1", receiverPort));
    CHECK(heartbeat.ok);
    CHECK(IsUpperHex4(heartbeat.messageId));
    CHECK(heartbeat.attempts == 1);

    CHECK(receiverLog.WaitForSize(1, Ms(2000)));
    const std::vector<LanUdpEvent> events = receiverLog.Snapshot();
    CHECK_EQ_INT(events.size(), 1);
    if (events.empty())
    {
        return;
    }
    const LanUdpEvent & event = events[0];
    CHECK(event.payload.empty());
    CHECK(!event.plaintext.has_value());
    CHECK(!event.json.has_value());
    CHECK(!event.encrypted);
    CHECK(event.ackRequested); // msgType 0: a heartbeat request carries the needAck bit
    CHECK(!event.heartbeat);   // Go's heartbeat branch is msgType 2 + empty payload
    CHECK_EQ_INT(event.msgType, static_cast<int>(LanUdpMessageType::kRequestAck));
    CHECK_EQ_STR(event.messageId, heartbeat.messageId);
    CHECK_EQ_STR(event.deviceId, "FFFFFFFFFFFF");

    const LanUdpStats receiverStats = receiver.Stats();
    CHECK_EQ_INT(receiverStats.emptyPayloadFrames, 1);
    CHECK_EQ_INT(receiverStats.framesDelivered, 1);
    CHECK_EQ_INT(receiverStats.framesMissingKey, 0);
    CHECK_EQ_INT(receiverStats.decryptFailures, 0);

    // No key was needed to send the ACK either.
    const LanUdpSendResult ack = receiver.SendAck(event);
    CHECK(ack.ok);
    CHECK(senderLog.WaitForSize(1, Ms(2000)));
    const std::vector<LanUdpEvent> replies = senderLog.Snapshot();
    CHECK_EQ_INT(replies.size(), 1);
    if (!replies.empty())
    {
        CHECK_EQ_INT(replies[0].msgType, static_cast<int>(LanUdpMessageType::kReply));
        CHECK(replies[0].heartbeat);
        CHECK(!replies[0].ackRequested);
        CHECK(replies[0].payload.empty());
        CHECK_EQ_STR(replies[0].messageId, heartbeat.messageId);
    }

    // Non-empty payloads still drop with no key (Go returns before decrypt).
    const std::optional<JsonValue> json = JsonValue::Parse(R"({"type":"sys.op","version":"1.0","data":{}})");
    CHECK(json.has_value());
    if (json)
    {
        const LanUdpSendResult encrypted = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", receiverPort), false);
        CHECK(!encrypted.ok);
        CHECK(encrypted.error == LanUdpSendError::kKeyUnavailable);
        CHECK_EQ_INT(receiver.Stats().framesMissingKey, 0); // sender could not even encrypt
    }

    // A no-key receiver drops real ciphertext and counts it.
    RawUdpSocket raw;
    CHECK(raw.Valid());
    const Bytes cipher = EncryptText(json->Serialize(), kKeyHex);
    UdpPackage package = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, cipher, false);
    package.messageId  = "A1B2";
    const Bytes frame  = SerializeChecked(package);
    CHECK(raw.SendTo(frame, "127.0.0.1", receiverPort));
    CHECK(WaitFor([&] { return receiver.Stats().framesMissingKey == 1; }));
    CHECK_EQ_INT(receiver.Stats().framesDelivered, 1);
    CHECK_EQ_INT(receiver.Stats().decryptFailures, 0);

    // Empty payload frame sent raw is delivered even when the sender is unknown.
    Bytes emptyFrame = SerializeChecked(dxh::duwi::MakeUdpReplyPackage(kLanUdpSendDeviceId, "CDEF"));
    CHECK(raw.SendTo(emptyFrame, "127.0.0.1", receiverPort));
    CHECK(receiverLog.WaitForSize(2, Ms(2000)));
    const std::vector<LanUdpEvent> all = receiverLog.Snapshot();
    CHECK_EQ_INT(all.size(), 2);
    if (all.size() == 2)
    {
        CHECK(all[1].heartbeat);
        CHECK_EQ_STR(all[1].messageId, "CDEF");
        CHECK_EQ_INT(all[1].sourcePort, raw.Port());
    }
}

// ---------------------------------------------------------------------------
// 7. missing key / key provider
// ---------------------------------------------------------------------------

void TestMissingKeyAndSecretKeyProvider()
{
    const std::optional<JsonValue> json =
        JsonValue::Parse(R"({"type":"device.light","version":"1.0","data":{"property":{"brightness":50}}})");
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }

    // ---- static key absent: non-empty payload dropped and counted ----------
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey.clear();
        options.onEvent = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const LanUdpSendResult sent = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort()), false);
        CHECK(sent.ok);
        CHECK(WaitFor([&] { return receiver.Stats().framesMissingKey == 1; }));
        CHECK_EQ_INT(receiver.Stats().framesParsed, 1);
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 0);
        CHECK_EQ_INT(receiver.Stats().decryptFailures, 0);
        CHECK_EQ_INT(log.Size(), 0);
    }

    // ---- provider: consulted per frame, empty -> missing, key -> accepted ---
    {
        EventLog log;
        std::atomic<bool> provideKey{ false };
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey.clear();
        options.lanSecretKeyProvider = [&provideKey]() { return provideKey.load() ? std::string(kKeyHex) : std::string(); };
        options.onEvent              = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const auto target = LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort());

        const LanUdpSendResult first = sender.SendJson(*json, target, false);
        CHECK(first.ok);
        CHECK(WaitFor([&] { return receiver.Stats().framesMissingKey == 1; }));
        CHECK_EQ_INT(log.Size(), 0);

        provideKey.store(true);
        const LanUdpSendResult second = sender.SendJson(*json, target, false);
        CHECK(second.ok);
        CHECK(log.WaitForSize(1, Ms(2000)));
        const std::vector<LanUdpEvent> events = log.Snapshot();
        CHECK_EQ_INT(events.size(), 1);
        if (!events.empty())
        {
            CHECK(events[0].encrypted);
            CHECK_EQ_STR(events[0].messageId, second.messageId);
            CHECK(events[0].json.has_value());
        }
        CHECK_EQ_INT(receiver.Stats().framesMissingKey, 1);
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 1);
        CHECK_EQ_INT(receiver.Stats().decryptFailures, 0);
    }

    // ---- provider result overrides the static key ----------------------------
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey         = kOtherKeyHex;                          // would be wrong ...
        options.lanSecretKeyProvider = []() { return std::string(kKeyHex); }; // ... but the provider wins
        options.onEvent              = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const LanUdpSendResult sent = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort()), false);
        CHECK(sent.ok);
        CHECK(log.WaitForSize(1, Ms(2000)));
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 1);
        CHECK_EQ_INT(receiver.Stats().framesMissingKey, 0);
        CHECK_EQ_INT(receiver.Stats().decryptFailures, 0);
    }

    // ---- provider exception == no key; receive thread survives ---------------
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey.clear();
        options.lanSecretKeyProvider = []() -> std::string { throw std::runtime_error("provider failure"); };
        options.onEvent              = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const LanUdpSendResult sent = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort()), false);
        CHECK(sent.ok);
        CHECK(WaitFor([&] { return receiver.Stats().framesMissingKey == 1; }));
        CHECK(receiver.IsRunning());
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 0);
        CHECK_EQ_INT(log.Size(), 0);
    }
}

// ---------------------------------------------------------------------------
// 8. wrong / invalid keys and send errors
// ---------------------------------------------------------------------------

void TestWrongKeyAndSendErrors()
{
    const std::string jsonText          = R"({"type":"device.power","version":"1.0","data":{"property":{"on":true}}})";
    const std::optional<JsonValue> json = JsonValue::Parse(jsonText);
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }

    // ---- valid but different key: dropped, no event --------------------------
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey         = kOtherKeyHex;
        options.onEvent              = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const auto target           = LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort());
        const LanUdpSendResult sent = sender.SendJson(*json, target, false);
        CHECK(sent.ok);
        CHECK(WaitFor([&] {
            const LanUdpStats s = receiver.Stats();
            return s.framesParsed == 1 && (s.decryptFailures + s.jsonParseFailures) == 1;
        }));
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 0);
        CHECK_EQ_INT(log.Size(), 0);
        CHECK_EQ_INT(receiver.Stats().malformedFrames, 0);
    }

    // ---- invalid hex key at the receiver: decrypt failure, no crash ----------
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey         = "THIS-IS-NOT-HEX";
        options.onEvent              = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const LanUdpSendResult sent = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort()), false);
        CHECK(sent.ok);
        CHECK(WaitFor([&] { return receiver.Stats().decryptFailures == 1; }));
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 0);
        CHECK(receiver.IsRunning());
    }

    // ---- sender: empty key -> kKeyUnavailable --------------------------------
    {
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey.clear();
        LanUdpService sender(options);
        CHECK(sender.Start());
        const LanUdpSendResult sent = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", 9), false);
        CHECK(!sent.ok);
        CHECK(sent.error == LanUdpSendError::kKeyUnavailable);
        CHECK(!sent.detail.empty());
        CHECK_EQ_INT(sent.messageId.size(), 4);
        CHECK_EQ_INT(sent.attempts, 0);
        CHECK_EQ_INT(sender.Stats().sendAttempts, 0);
        CHECK_EQ_INT(sender.Stats().sendFailures, 0);
    }

    // ---- sender: invalid / wrong-length key -> kEncryptFailed, no key leaked -
    {
        const char * const badKeys[] = { "THIS-IS-NOT-HEX-SECRET", "0011223344556677" };
        for (const char * badKey : badKeys)
        {
            LanUdpServiceOptions options = LoopbackOptions();
            options.lanSecretKey         = badKey;
            LanUdpService sender(options);
            CHECK(sender.Start());
            const LanUdpSendResult sent = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", 9), false);
            CHECK(!sent.ok);
            CHECK(sent.error == LanUdpSendError::kEncryptFailed);
            CHECK(sent.detail.find(badKey) == std::string::npos);
            CHECK(sent.detail.find("key") != std::string::npos);
            CHECK_EQ_INT(sent.attempts, 0);
            CHECK_EQ_INT(sender.Stats().sendAttempts, 0);
        }
    }

    // ---- not running ----------------------------------------------------------
    {
        LanUdpService service(LoopbackOptions());
        CHECK(!service.IsRunning());
        CHECK(service.SendJson(*json, false).error == LanUdpSendError::kNotRunning);
        CHECK(service.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", 9), false).error == LanUdpSendError::kNotRunning);
        CHECK(service.SendJsonWithAck(*json, LanUdpTarget::Unicast("127.0.0.1", 9)).error == LanUdpSendError::kNotRunning);
        CHECK(service.SendAck("A1B2", "127.0.0.1", 9).error == LanUdpSendError::kNotRunning);
        CHECK(service.SendHeartbeat().error == LanUdpSendError::kNotRunning);
        CHECK(service.SendPackage(dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, Bytes{ 1 }, false), LanUdpTarget::Multicast())
                  .error == LanUdpSendError::kNotRunning);
    }

    // ---- started sender: bad targets / invalid ack options / encode errors ---
    {
        RawUdpSocket raw;
        CHECK(raw.Valid());
        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const auto goodTarget = LanUdpTarget::Unicast("127.0.0.1", raw.Port());

        const LanUdpSendResult badAddress = sender.SendJson(*json, LanUdpTarget::Unicast("300.1.1.1", raw.Port()), false);
        CHECK(!badAddress.ok);
        CHECK(badAddress.error == LanUdpSendError::kInvalidTarget);
        CHECK(!badAddress.detail.empty());
        CHECK_EQ_INT(badAddress.attempts, 0);
        CHECK(sender.Stats().sendFailures >= 1);

        const LanUdpSendResult emptyAddress = sender.SendJson(*json, LanUdpTarget::Unicast("", raw.Port()), false);
        CHECK(emptyAddress.error == LanUdpSendError::kInvalidTarget);

        // No multicast address is configured in LoopbackOptions -> multicast target invalid.
        const LanUdpSendResult multicast = sender.SendJson(*json, LanUdpTarget::Multicast(), false);
        CHECK(multicast.error == LanUdpSendError::kInvalidTarget);
        CHECK_EQ_INT(sender.Stats().framesDelivered, 0);

        // invalid ACK options are rejected before building/sending anything
        const std::uint64_t attemptsBefore = sender.Stats().sendAttempts;
        LanUdpAckOptions zeroRetry;
        zeroRetry.retryInterval = Ms(0);
        CHECK(sender.SendJsonWithAck(*json, goodTarget, zeroRetry).error == LanUdpSendError::kInvalidArgument);
        LanUdpAckOptions zeroAttempts;
        zeroAttempts.maxAttempts = 0;
        CHECK(sender.SendJsonWithAck(*json, goodTarget, zeroAttempts).error == LanUdpSendError::kInvalidArgument);
        CHECK_EQ_INT(sender.Stats().sendAttempts, attemptsBefore);

        // SerializeUdpPackage rejects a non-hex messageId: encode error, no send.
        UdpPackage broken                        = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, Bytes{ 1, 2, 3 }, false);
        broken.messageId                         = "NOT-HEX";
        const std::uint64_t attemptsBeforeEncode = sender.Stats().sendAttempts;
        const LanUdpSendResult encodeResult      = sender.SendPackage(broken, goodTarget);
        CHECK(!encodeResult.ok);
        CHECK(encodeResult.error == LanUdpSendError::kEncodeFailed);
        CHECK_EQ_INT(sender.Stats().sendAttempts, attemptsBeforeEncode);

        // A payload above the maximum UDP datagram -> sendto fails -> kSocketError.
        const JsonValue tooLarge(std::string(70000, 'a'));
        const LanUdpSendResult oversize = sender.SendJson(tooLarge, goodTarget, false);
        CHECK(!oversize.ok);
        CHECK(oversize.error == LanUdpSendError::kSocketError);
        CHECK(oversize.detail.find("sendto") != std::string::npos);
        CHECK(oversize.attempts == 1);
        CHECK(sender.Stats().sendFailures >= 2);

        // ... while a normal send still works afterwards.
        const LanUdpSendResult small = sender.SendJson(*json, goodTarget, false);
        CHECK(small.ok);
        Bytes frame;
        CHECK(raw.Receive(frame, Ms(2000)));
    }
}

// ---------------------------------------------------------------------------
// 9. plaintext: default (strict Go) vs acceptPlaintextJson opt-in
// ---------------------------------------------------------------------------

void TestPlaintextHandling()
{
    const std::string plainText = R"({"type":"sys.op","version":"1.0","data":{"on":true}})";
    const Bytes plainBytes      = BytesFromText(plainText);
    CHECK(plainBytes.size() % 16 != 0); // deterministic decrypt failure on the default path

    // ---- default acceptPlaintextJson=false: raw JSON goes through AES --------
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.onEvent              = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());

        UdpPackage package          = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, plainBytes, false);
        const LanUdpSendResult sent = sender.SendPackage(package, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort()));
        CHECK(sent.ok);
        CHECK(WaitFor([&] {
            const LanUdpStats s = receiver.Stats();
            return s.framesParsed == 1 && (s.decryptFailures + s.jsonParseFailures) == 1;
        }));
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 0);
        CHECK_EQ_INT(receiver.Stats().plaintextFrames, 0);
        CHECK_EQ_INT(receiver.Stats().framesMissingKey, 0);
        CHECK_EQ_INT(log.Size(), 0);
    }

    // ---- default with no key: plaintext is just a missing-key payload -------
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey.clear();
        options.onEvent = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        UdpPackage package = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, plainBytes, false);
        CHECK(sender.SendPackage(package, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort())).ok);
        CHECK(WaitFor([&] { return receiver.Stats().framesMissingKey == 1; }));
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 0);
        CHECK_EQ_INT(log.Size(), 0);
    }

    // ---- acceptPlaintextJson=true, no key: plain JSON accepted, ciphertext not
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.lanSecretKey.clear();
        options.acceptPlaintextJson = true;
        options.onEvent             = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const auto target = LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort());

        UdpPackage plainPackage     = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, plainBytes, false);
        plainPackage.messageId      = "ABCD";
        const LanUdpSendResult sent = sender.SendPackage(plainPackage, target);
        CHECK(sent.ok);
        CHECK(log.WaitForSize(1, Ms(2000)));
        const std::vector<LanUdpEvent> events = log.Snapshot();
        CHECK_EQ_INT(events.size(), 1);
        if (!events.empty())
        {
            const LanUdpEvent & event = events[0];
            CHECK(!event.encrypted);
            CHECK(event.payload == plainBytes);
            CHECK(event.plaintext.has_value());
            CHECK(event.json.has_value());
            if (event.plaintext)
            {
                CHECK(*event.plaintext == plainBytes);
            }
            if (event.json)
            {
                CHECK_EQ_STR(event.json->Serialize(), plainText);
            }
            CHECK_EQ_STR(event.messageId, "ABCD");
            CHECK_EQ_INT(event.msgType, 1); // MakeUdpPackage(needAck=false)
            CHECK(!event.heartbeat);
        }
        CHECK_EQ_INT(receiver.Stats().plaintextFrames, 1);
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 1);
        CHECK_EQ_INT(receiver.Stats().framesMissingKey, 0);
        CHECK_EQ_INT(receiver.Stats().decryptFailures, 0);

        // Ciphertext without a key is still a missing-key drop, even with the
        // plaintext option enabled.
        const std::optional<JsonValue> json = JsonValue::Parse(kPlaintextTestJson);
        CHECK(json.has_value());
        if (json)
        {
            CHECK(sender.SendJson(*json, target, false).ok);
            CHECK(WaitFor([&] { return receiver.Stats().framesMissingKey == 1; }));
            CHECK_EQ_INT(receiver.Stats().framesDelivered, 1);
        }
    }

    // ---- acceptPlaintextJson=true with a key: both paths work ----------------
    {
        EventLog log;
        LanUdpServiceOptions options = LoopbackOptions();
        options.acceptPlaintextJson  = true;
        options.onEvent              = log.Sink();
        LanUdpService receiver(options);
        CHECK(receiver.Start());

        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const auto target = LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort());

        UdpPackage plainPackage = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, plainBytes, false);
        CHECK(sender.SendPackage(plainPackage, target).ok);
        CHECK(log.WaitForSize(1, Ms(2000)));

        const std::optional<JsonValue> json = JsonValue::Parse(kPlaintextTestJson);
        CHECK(json.has_value());
        if (json)
        {
            const LanUdpSendResult encrypted = sender.SendJson(*json, target, false);
            CHECK(encrypted.ok);
            CHECK(log.WaitForSize(2, Ms(2000)));
            const std::vector<LanUdpEvent> events = log.Snapshot();
            CHECK_EQ_INT(events.size(), 2);
            if (events.size() == 2)
            {
                CHECK(!events[0].encrypted);
                CHECK(events[1].encrypted);
                CHECK(events[1].json.has_value());
                CHECK_EQ_STR(events[1].messageId, encrypted.messageId);
                if (events[1].json)
                {
                    CHECK_EQ_STR(events[1].json->Serialize(), json->Serialize());
                }
            }
        }
        CHECK_EQ_INT(receiver.Stats().plaintextFrames, 1);
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 2);
        CHECK_EQ_INT(receiver.Stats().decryptFailures, 0);
    }
}

// ---------------------------------------------------------------------------
// 10. malformed frames / decrypt-success-but-invalid-JSON
// ---------------------------------------------------------------------------

void TestMalformedFramesAreIgnoredAndCounted()
{
    EventLog log;
    LanUdpServiceOptions options = LoopbackOptions();
    options.onEvent              = log.Sink();
    LanUdpService receiver(options);
    CHECK(receiver.Start());
    const std::uint16_t port = receiver.BoundPort();

    RawUdpSocket raw;
    CHECK(raw.Valid());

    Bytes bytes;

    // (a) empty datagram
    CHECK(raw.SendTo(Bytes{}, "127.0.0.1", port));
    // (b) one zero byte
    CHECK(raw.SendTo(Bytes{ 0x00 }, "127.0.0.1", port));
    // (c) too short (12 bytes) with a valid-looking start
    bytes = Bytes{ 0xFA, 0xAF, 0x01, 0xAA, 0xBB, 1, 2, 3, 4, 5, 6, 0x00 };
    CHECK(raw.SendTo(bytes, "127.0.0.1", port));
    // (d) bad header, 13+ bytes
    bytes = Bytes(13, 0x00);
    CHECK(raw.SendTo(bytes, "127.0.0.1", port));
    // (e) valid header, payloadLenByteCount=1, but the length field is missing
    bytes = Bytes{ 0xFA, 0xAF, 0x01, 0xAA, 0xBB, 1, 2, 3, 4, 5, 6, 7 };
    CHECK(raw.SendTo(bytes, "127.0.0.1", port));
    // (f) payload length 5 declared, only 2 payload bytes present
    bytes = Bytes{ 0xFA, 0xAF, 0x01, 0xAA, 0xBB, 1, 2, 3, 4, 5, 6, 0x05, 0x01, 0x02 };
    CHECK(raw.SendTo(bytes, "127.0.0.1", port));
    // (g) valid frame, footer corrupted
    {
        Bytes footer              = SerializeChecked(dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, Bytes{ 1, 2, 3 }, false));
        footer[footer.size() - 1] = 0x00;
        CHECK(raw.SendTo(footer, "127.0.0.1", port));
    }
    // (h) valid frame, payloadLenByteCount / payload disagree
    {
        Bytes mismatch = SerializeChecked(dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, Bytes{ 1, 2, 3 }, false));
        // Header is FAAF, then the special byte, then 2+6 bytes, then the length.
        mismatch[2] = static_cast<std::uint8_t>((mismatch[2] & 0xFC) | 0x02);
        CHECK(raw.SendTo(mismatch, "127.0.0.1", port));
    }
    const long long expectedMalformed = 8;

    CHECK(WaitFor([&] { return receiver.Stats().malformedFrames == static_cast<std::uint64_t>(expectedMalformed); }));
    CHECK_EQ_INT(receiver.Stats().malformedFrames, expectedMalformed);
    CHECK_EQ_INT(receiver.Stats().datagramsReceived, expectedMalformed);
    CHECK_EQ_INT(receiver.Stats().framesParsed, 0);
    CHECK_EQ_INT(receiver.Stats().framesDelivered, 0);
    CHECK_EQ_INT(log.Size(), 0);
    CHECK(receiver.IsRunning());

    // ---- decrypt succeeds but the plaintext is not JSON ----------------------
    {
        const Bytes notJson = EncryptText("this is definitely not json", kKeyHex);
        UdpPackage package  = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, notJson, false);
        package.messageId   = "A000";
        CHECK(raw.SendTo(SerializeChecked(package), "127.0.0.1", port));
        CHECK(WaitFor([&] { return receiver.Stats().jsonParseFailures == 1; }));
        CHECK_EQ_INT(receiver.Stats().framesParsed, 1);
        CHECK_EQ_INT(receiver.Stats().framesDelivered, 0);
        CHECK_EQ_INT(receiver.Stats().decryptFailures, 0);
        CHECK_EQ_INT(receiver.Stats().malformedFrames, expectedMalformed);
        CHECK_EQ_INT(log.Size(), 0);
    }

    // ---- a valid encrypted JSON frame is still handled after the noise ------
    {
        LanUdpService sender(LoopbackOptions());
        CHECK(sender.Start());
        const std::optional<JsonValue> json =
            JsonValue::Parse(R"({"type":"sys.op","version":"1.0","data":{"afterMalformed":true}})");
        CHECK(json.has_value());
        if (json)
        {
            const LanUdpSendResult sent = sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", port), false);
            CHECK(sent.ok);
            CHECK(log.WaitForSize(1, Ms(2000)));
            CHECK_EQ_INT(receiver.Stats().framesParsed, 2);
            CHECK_EQ_INT(receiver.Stats().framesDelivered, 1);
            CHECK_EQ_INT(sender.Stats().framesDelivered, 0);
        }
    }
}

// ---------------------------------------------------------------------------
// 11. SendJsonWithAck: success via an auto-ACK in the event sink
// ---------------------------------------------------------------------------

void TestSendJsonWithAckSuccess()
{
    EventLog receiverLog;
    std::mutex ackResultsMutex;
    std::vector<LanUdpSendResult> ackResults;
    std::unique_ptr<LanUdpService> receiver;
    {
        LanUdpServiceOptions receiverOptions = LoopbackOptions();
        receiverOptions.onEvent              = [&](const LanUdpEvent & event) {
            receiverLog.Push(event);
            if (event.ackRequested)
            {
                const LanUdpSendResult ack = receiver->SendAck(event); // allowed from the sink
                std::lock_guard<std::mutex> lock(ackResultsMutex);
                ackResults.push_back(ack);
            }
        };
        receiver = std::make_unique<LanUdpService>(std::move(receiverOptions));
    }
    CHECK(receiver->Start());

    LanUdpService sender(LoopbackOptions());
    CHECK(sender.Start());

    const std::optional<JsonValue> json =
        JsonValue::Parse(R"({"type":"terminal.host","version":"1.0","data":{"service":{"deviceGroupCmdDown":{"groupNo":"G1"}}}})");
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }

    LanUdpAckOptions ackOptions;
    ackOptions.retryInterval = Ms(30);
    ackOptions.timeout       = Ms(500);
    ackOptions.maxAttempts   = 4;

    const auto started = std::chrono::steady_clock::now();
    const LanUdpSendResult result =
        sender.SendJsonWithAck(*json, LanUdpTarget::Unicast("127.0.0.1", receiver->BoundPort()), ackOptions);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);

    CHECK(result.ok);
    CHECK(result.error == LanUdpSendError::kNone);
    CHECK(result.detail.empty());
    CHECK_EQ_INT(result.attempts, 1);
    CHECK(IsUpperHex4(result.messageId));
    CHECK(elapsed.count() < 500);

    CHECK(receiverLog.WaitForSize(1, Ms(2000)));
    const std::vector<LanUdpEvent> events = receiverLog.Snapshot();
    CHECK_EQ_INT(events.size(), 1);
    if (!events.empty())
    {
        CHECK(events[0].ackRequested);
        CHECK_EQ_INT(events[0].msgType, 0);
        CHECK_EQ_STR(events[0].messageId, result.messageId);
        CHECK(events[0].encrypted);
        CHECK(events[0].json.has_value());
        CHECK_EQ_STR(events[0].deviceId, "FFFFFFFFFFFF");
    }
    {
        std::lock_guard<std::mutex> lock(ackResultsMutex);
        CHECK_EQ_INT(ackResults.size(), 1);
        if (!ackResults.empty())
        {
            CHECK(ackResults[0].ok);
            CHECK_EQ_STR(ackResults[0].messageId, result.messageId);
        }
    }
    CHECK(WaitFor([&] { return sender.Stats().emptyPayloadFrames == 1; }));
    const LanUdpStats stats = sender.Stats();
    CHECK_EQ_INT(stats.acksMatched, 1);
    CHECK_EQ_INT(stats.ackResends, 0);
    CHECK_EQ_INT(stats.ackTimeouts, 0);
    CHECK_EQ_INT(stats.sendAttempts, 1);
    CHECK_EQ_INT(stats.sendFailures, 0);
    CHECK_EQ_INT(stats.emptyPayloadFrames, 1); // the ACK reply that resolved the wait
    receiver->Stop();                          // join before the unique_ptr holder the sink lambda reads is destroyed
}

// ---------------------------------------------------------------------------
// 12. SendJsonWithAck: timeout, retransmissions, wrong MessageID ignored
// ---------------------------------------------------------------------------

void TestSendJsonWithAckTimeoutAndRetransmits()
{
    EventLog receiverLog;
    std::unique_ptr<LanUdpService> receiver;
    {
        LanUdpServiceOptions receiverOptions = LoopbackOptions();
        receiverOptions.onEvent              = [&](const LanUdpEvent & event) {
            receiverLog.Push(event);
            if (event.ackRequested)
            {
                // Reply, but with a MessageID that does not match the request:
                // this must NOT satisfy the waiter.
                const std::string wrongId = event.messageId == "0000" ? "0001" : "0000";
                receiver->SendAck(wrongId, event.sourceAddress, event.sourcePort);
            }
        };
        receiver = std::make_unique<LanUdpService>(std::move(receiverOptions));
    }
    CHECK(receiver->Start());

    LanUdpService sender(LoopbackOptions());
    CHECK(sender.Start());

    const std::optional<JsonValue> json = JsonValue::Parse(R"({"type":"terminal.host","version":"1.0","data":{"service":{}}})");
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }

    LanUdpAckOptions ackOptions;
    ackOptions.retryInterval = Ms(30);
    ackOptions.timeout       = Ms(130);
    ackOptions.maxAttempts   = 4;

    const auto started = std::chrono::steady_clock::now();
    const LanUdpSendResult result =
        sender.SendJsonWithAck(*json, LanUdpTarget::Unicast("127.0.0.1", receiver->BoundPort()), ackOptions);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);

    CHECK(!result.ok);
    CHECK(result.error == LanUdpSendError::kAckTimeout);
    CHECK(IsUpperHex4(result.messageId));
    CHECK_EQ_INT(result.attempts, 4);
    CHECK(elapsed.count() >= 90); // timeout is 130 ms; allow scheduling slack downwards
    CHECK(elapsed.count() < 3000);

    CHECK(receiverLog.WaitForSize(4, Ms(2000)));
    const std::vector<LanUdpEvent> events = receiverLog.Snapshot();
    CHECK_EQ_INT(events.size(), 4);
    for (const LanUdpEvent & event : events)
    {
        CHECK_EQ_STR(event.messageId, result.messageId); // retransmissions reuse the MessageID
        CHECK_EQ_INT(event.msgType, 0);
        CHECK(event.ackRequested);
        CHECK(event.payload.size() > 0);
    }
    if (events.size() == 4)
    {
        CHECK(events[0].payload == events[1].payload);
        CHECK(events[1].payload == events[2].payload);
        CHECK(events[2].payload == events[3].payload);
    }

    const LanUdpStats stats = sender.Stats();
    CHECK_EQ_INT(stats.ackTimeouts, 1);
    CHECK_EQ_INT(stats.ackResends, 3);
    CHECK_EQ_INT(stats.acksMatched, 0);
    CHECK_EQ_INT(stats.sendAttempts, 4);
    CHECK_EQ_INT(stats.sendFailures, 0);
    CHECK_EQ_INT(stats.bytesSent, 4 * result.bytesSent);
    // Each of the four wrong-MessageID replies is still delivered as an
    // ordinary empty-payload event on the sender.
    CHECK(WaitFor([&] { return sender.Stats().emptyPayloadFrames == 4; }, Ms(2000)));
    CHECK_EQ_INT(sender.Stats().acksMatched, 0);

    // A late ACK after the timeout must not resurrect the wait or be counted
    // as matched; it is just an ordinary inbound heartbeat event.
    CHECK(!events.empty());
    if (!events.empty())
    {
        const LanUdpSendResult lateAck = receiver->SendAck(events[0]);
        CHECK(lateAck.ok);
        CHECK(WaitFor([&] { return sender.Stats().emptyPayloadFrames == 5; }, Ms(2000)));
        CHECK_EQ_INT(sender.Stats().acksMatched, 0);
        CHECK_EQ_INT(sender.Stats().ackTimeouts, 1);
    }
    receiver->Stop(); // join before the unique_ptr holder the sink lambda reads is destroyed
}

// ---------------------------------------------------------------------------
// 13. Go's ack-map rule: ANY parsed frame from the target IP with the request
//     MessageID resolves the wait (not only MsgType 2 / empty payload)
// ---------------------------------------------------------------------------

void TestAckMatchesAnyParsedFrameWithSameMessageId()
{
    EventLog receiverLog;
    std::unique_ptr<LanUdpService> receiver;
    {
        LanUdpServiceOptions receiverOptions = LoopbackOptions();
        receiverOptions.onEvent              = [&](const LanUdpEvent & event) {
            receiverLog.Push(event);
            if (!event.ackRequested)
            {
                return;
            }
            // Reply with a normal encrypted request (MsgType 1), not a reply,
            // reusing the request MessageID.
            const std::string replyText = R"({"type":"sys.reply","version":"1.0","data":{"accepted":true}})";
            Bytes cipher;
            std::string error;
            if (!dxh::duwi::DuwiAesEncrypt(BytesFromText(replyText), kKeyHex, cipher, &error))
            {
                return;
            }
            UdpPackage package = dxh::duwi::MakeUdpPackage(kLanUdpSendDeviceId, cipher, false);
            package.messageId  = event.messageId;
            receiver->SendPackage(package, LanUdpTarget::Unicast(event.sourceAddress, event.sourcePort));
        };
        receiver = std::make_unique<LanUdpService>(std::move(receiverOptions));
    }
    CHECK(receiver->Start());

    EventLog senderLog;
    LanUdpServiceOptions senderOptions = LoopbackOptions();
    senderOptions.onEvent              = senderLog.Sink();
    LanUdpService sender(senderOptions);
    CHECK(sender.Start());

    const std::optional<JsonValue> json = JsonValue::Parse(R"({"type":"terminal.host","version":"1.0","data":{"service":{}}})");
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }

    LanUdpAckOptions ackOptions;
    ackOptions.retryInterval = Ms(30);
    ackOptions.timeout       = Ms(500);
    ackOptions.maxAttempts   = 4;

    const LanUdpSendResult result =
        sender.SendJsonWithAck(*json, LanUdpTarget::Unicast("127.0.0.1", receiver->BoundPort()), ackOptions);
    CHECK(result.ok);
    CHECK(result.error == LanUdpSendError::kNone);
    CHECK_EQ_INT(result.attempts, 1);
    CHECK_EQ_INT(sender.Stats().acksMatched, 1);

    CHECK(senderLog.WaitForSize(1, Ms(2000)));
    const std::vector<LanUdpEvent> events = senderLog.Snapshot();
    CHECK_EQ_INT(events.size(), 1);
    if (!events.empty())
    {
        CHECK_EQ_INT(events[0].msgType, static_cast<int>(LanUdpMessageType::kRequest));
        CHECK_EQ_STR(events[0].messageId, result.messageId);
        CHECK(events[0].encrypted);
        CHECK(events[0].json.has_value());
        if (events[0].json)
        {
            CHECK_EQ_STR(events[0].json->Serialize(), R"({"type":"sys.reply","version":"1.0","data":{"accepted":true}})");
        }
    }
    receiver->Stop(); // join before the unique_ptr holder the sink lambda reads is destroyed
}

// ---------------------------------------------------------------------------
// 14. Stop() from the event sink and Stop() waking a blocked ACK waiter
// ---------------------------------------------------------------------------

void TestStopFromSink()
{
    EventLog log;
    std::unique_ptr<LanUdpService> receiver;
    {
        LanUdpServiceOptions options = LoopbackOptions();
        options.onEvent              = [&](const LanUdpEvent & event) {
            log.Push(event);
            receiver->Stop(); // must not try to join its own thread
        };
        receiver = std::make_unique<LanUdpService>(std::move(options));
    }
    CHECK(receiver->Start());

    LanUdpService sender(LoopbackOptions());
    CHECK(sender.Start());
    const std::optional<JsonValue> json = JsonValue::Parse(R"({"type":"sys.op","version":"1.0","data":{"stop":true}})");
    CHECK(json.has_value());
    if (json)
    {
        CHECK(sender.SendJson(*json, LanUdpTarget::Unicast("127.0.0.1", receiver->BoundPort()), false).ok);
        CHECK(log.WaitForSize(1, Ms(2000)));
    }
    CHECK(WaitFor([&] { return !receiver->IsRunning(); }, Ms(2000)));
    CHECK(!receiver->IsRunning());
    receiver->Stop(); // joins the thread that returned from the sink
    CHECK(!receiver->IsRunning());
    CHECK_EQ_INT(receiver->BoundPort(), 0);

    // Start() again joins the old thread and works.
    CHECK(receiver->Start());
    CHECK(receiver->IsRunning());
    receiver->Stop();
    CHECK(!receiver->IsRunning());
}

void TestStopWakesAckWaiter()
{
    EventLog receiverLog;
    LanUdpServiceOptions receiverOptions = LoopbackOptions();
    receiverOptions.onEvent              = receiverLog.Sink();
    LanUdpService receiver(receiverOptions);
    CHECK(receiver.Start());

    LanUdpService sender(LoopbackOptions());
    CHECK(sender.Start());

    const std::optional<JsonValue> json = JsonValue::Parse(R"({"type":"terminal.host","version":"1.0","data":{"service":{}}})");
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }
    LanUdpAckOptions ackOptions;
    ackOptions.retryInterval = Ms(50);
    ackOptions.timeout       = Ms(5000);
    ackOptions.maxAttempts   = 100;

    LanUdpSendResult waiterResult;
    std::atomic<bool> waiterFinished{ false };
    std::thread waiter([&] {
        waiterResult = sender.SendJsonWithAck(*json, LanUdpTarget::Unicast("127.0.0.1", receiver.BoundPort()), ackOptions);
        waiterFinished.store(true);
    });

    CHECK(receiverLog.WaitForSize(1, Ms(2000))); // the request reached the receiver; the waiter is now waiting

    const auto started = std::chrono::steady_clock::now();
    sender.Stop();
    waiter.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);

    CHECK(waiterFinished.load());
    CHECK(!waiterResult.ok);
    CHECK(waiterResult.error == LanUdpSendError::kStopped);
    CHECK(elapsed.count() < 2000); // far below the 5 s ack timeout
    CHECK(!sender.IsRunning());
}

// ---------------------------------------------------------------------------
// 15. optional multicast loopback probe (prints SKIP when unavailable)
// ---------------------------------------------------------------------------

void TestMulticastOptional()
{
    const std::string group  = "239.255.42.99";
    const std::uint16_t port = ReserveFreeLoopbackUdpPort();
    CHECK(port != 0);

    EventLog log;
    LanUdpServiceOptions receiverOptions;
    receiverOptions.bindAddress        = "0.0.0.0";
    receiverOptions.bindPort           = port;
    receiverOptions.joinMulticastGroup = true;
    receiverOptions.multicastAddress   = group;
    receiverOptions.multicastInterface = "127.0.0.1"; // loopback-only multicast path for the test
    receiverOptions.lanSecretKey       = kKeyHex;
    receiverOptions.onEvent            = log.Sink();
    LanUdpService receiver(receiverOptions);
    if (!receiver.Start())
    {
        std::printf("  SKIP multicast: Start failed: %s\n", receiver.LastError().c_str());
        return;
    }

    LanUdpServiceOptions senderOptions;
    senderOptions.bindAddress        = "0.0.0.0";
    senderOptions.bindPort           = 0;
    senderOptions.joinMulticastGroup = false;
    senderOptions.multicastAddress   = group;
    senderOptions.multicastInterface = "127.0.0.1";
    senderOptions.lanSecretKey       = kKeyHex;
    LanUdpService sender(senderOptions);
    if (!sender.Start())
    {
        std::printf("  SKIP multicast: sender Start failed: %s\n", sender.LastError().c_str());
        return;
    }

    const std::optional<JsonValue> json = JsonValue::Parse(R"({"type":"sys.op","version":"1.0","data":{"search":true}})");
    CHECK(json.has_value());
    if (!json)
    {
        return;
    }

    LanUdpTarget target           = LanUdpTarget::Multicast();
    target.port                   = port;
    const LanUdpSendResult result = sender.SendJson(*json, target, false);
    if (!result.ok)
    {
        std::printf("  SKIP multicast: SendJson failed: %s (%s)\n", LanUdpSendErrorName(result.error), result.detail.c_str());
        return;
    }
    CHECK(result.ok);
    CHECK_EQ_INT(result.targetPort, port);

    if (!log.WaitForSize(1, Ms(1500)))
    {
        std::printf("  SKIP multicast: no looped-back multicast datagram delivered in this environment\n");
        return;
    }
    const std::vector<LanUdpEvent> events = log.Snapshot();
    CHECK_EQ_INT(events.size(), 1);
    if (!events.empty())
    {
        CHECK_EQ_STR(events[0].messageId, result.messageId);
        CHECK_EQ_INT(events[0].msgType, 1);
        CHECK(events[0].encrypted);
        CHECK(events[0].json.has_value());
        if (events[0].json)
        {
            CHECK_EQ_STR(events[0].json->Serialize(), json->Serialize());
        }
        CHECK(!events[0].sourceAddress.empty()); // 127.0.0.1 on the loopback multicast path
    }
    CHECK_EQ_INT(sender.Stats().sendFailures, 0);
}

} // namespace

int main()
{
    struct TestCase
    {
        const char * name;
        void (*function)();
    };
    const TestCase tests[] = {
        { "constants/defaults", TestConstantsAndDefaults },
        { "start/stop lifecycle", TestStartStopLifecycle },
        { "start validation errors", TestStartValidationErrors },
        { "send-json wire header/MessageID", TestSendJsonRawFrameHeader },
        { "receive encrypted JSON -> event", TestReceiveEncryptedJsonUnicast },
        { "ACK reply", TestAckReply },
        { "heartbeat/empty payload without key", TestHeartbeatAndEmptyPayloadsWithoutKey },
        { "missing key + key provider", TestMissingKeyAndSecretKeyProvider },
        { "wrong key + send errors", TestWrongKeyAndSendErrors },
        { "plaintext default vs opt-in", TestPlaintextHandling },
        { "malformed frames ignored/counted", TestMalformedFramesAreIgnoredAndCounted },
        { "SendJsonWithAck success", TestSendJsonWithAckSuccess },
        { "SendJsonWithAck timeout/retransmits", TestSendJsonWithAckTimeoutAndRetransmits },
        { "ACK matches any parsed frame with same MessageID", TestAckMatchesAnyParsedFrameWithSameMessageId },
        { "Stop from sink", TestStopFromSink },
        { "Stop wakes ACK waiter", TestStopWakesAckWaiter },
        { "optional multicast probe", TestMulticastOptional },
    };

    int testCount = 0;
    for (const TestCase & test : tests)
    {
        const int failuresBefore = gFailures.load();
        std::printf("== %s\n", test.name);
        test.function();
        ++testCount;
        if (gFailures.load() != failuresBefore)
        {
            std::printf("   (failures in this test: %d)\n", gFailures.load() - failuresBefore);
        }
    }

    std::printf("\nLAN UDP service tests: %d test functions, %d checks, %d failure(s)\n", testCount, gChecks.load(),
                gFailures.load());
    return gFailures.load() == 0 ? 0 : 1;
}
