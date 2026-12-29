/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * SDK-free C++17 DUWI LAN UDP transport service.
 *
 * Baseline (dxh.homekit.core):
 *   src/internal/lan/internal/udp/udp_service.go     socket, multicast join,
 *                                                    ACK wait/retry, heartbeat sends
 *   src/internal/lan/internal/udp/udp_package.go     frame codec (already ported
 *                                                    to duwi/UdpPackage.*)
 *   src/internal/lan/internal/command_handler/udp_command_handler.go
 *                                                    AES key/IV convention,
 *                                                    heartbeat classification,
 *                                                    ACK reply frame shape
 *
 * WHAT THIS IS
 * ============
 *   A POSIX UDP (IPv4) listener plus a small set of sends.  It owns:
 *     - one UDP socket, bound to bindAddress:bindPort, optionally joined to an
 *       IPv4 multicast group on every IPv4 interface (or one interface);
 *     - one receive thread blocked in poll(2) with a self-pipe wake-up, so
 *       Stop() interrupts it and joins it;
 *     - datagram -> duwi::ParseUdpPackage -> (AES decrypt) -> JsonValue::Parse;
 *     - copyable LanUdpEvent values handed to a sink callback;
 *     - SendJson / SendJsonWithAck / SendAck / SendHeartbeat / SendPackage;
 *     - a LanUdpStats snapshot, LastError() and per-send LanUdpSendResult.
 *
 *   It does NOT parse the DUWI command JSON, map commands to Matter, keep a
 *   host/device table, choose cloud vs LAN routing, or retry outside
 *   SendJsonWithAck.  Those belong to HostRuntime.
 *
 * WIRE FORMAT (duwi/UdpPackage.h; Go udp_package.go)
 * =================================================
 *   "FAAF" | special byte | MessageID (2) | DeviceID (6) | payload length
 *   (0..3 bytes, width from the low 2 bits of the special byte) | payload |
 *   "FBBF".  The special byte is [version:2][msgType:2][reserved:2]
 *   [payloadLenByteCount:2].  MessageID / DeviceID are hex strings (4 / 12
 *   characters).
 *
 *   MsgType values (LanUdpMessageType, same as Go's constructors):
 *     0 kRequestAck  MakeUdpPackage(needAck=true): request expecting a reply.
 *                    Also the msgType of a heartbeat request (empty payload).
 *     1 kRequest     MakeUdpPackage(needAck=false): request, no reply expected.
 *     2 kReply       MakeUdpReplyPackage / SendAck: reply carrying the request
 *                    MessageID, normally with an empty payload.
 *
 *   Defaults (Go udp_service.go UDP_GROUP_IP / UDP_GROUP_PORT /
 *   UDP_SEND_DEVICE_ID): multicast 239.0.0.188, port 54283, sender DeviceID
 *   "FFFFFFFFFFFF".
 *
 * DECRYPTION / EVENT RULE (Go udp_command_handler.go)
 * ==================================================
 *   Every parsed frame produces an event; the service itself never drops
 *   frames for their DeviceID or source address.  Go's command handler drops
 *   DeviceID == UDP_SEND_DEVICE_ID (its own/app frames) and the UDP service
 *   drops frames from the host's own IP; that filtering is HostRuntime's job.
 *
 *   payload empty:  delivered with no plaintext/json, no key is consulted.
 *                   heartbeat == true exactly for Go's heartbeat branch
 *                   (msgType == 2 && payload empty); a msgType 0 empty frame
 *                   is Go's heartbeat request and has heartbeat == false.
 *                   msgType is still exposed on the event.
 *   payload present: default = strict Go path.  lanSecretKey (provider or
 *                   option) must be non-empty; DuwiAesDecrypt uses key =
 *                   hexDecode(lanSecretKey), IV = MD5(key bytes).  Decrypt
 *                   success is followed by JsonValue::Parse.  Success fills
 *                   plaintext (decrypted bytes), json and encrypted=true and
 *                   delivers the event.  An empty key drops the frame
 *                   (framesMissingKey); decrypt failure (including invalid
 *                   hex / bad key length / padding) drops it (decryptFailures);
 *                   invalid JSON after decrypt drops it (jsonParseFailures).
 *                   With an empty key Go returns before decrypting, so it
 *                   never processes a non-empty payload without a key.
 *
 *   Plaintext is NOT part of Go's LAN UDP path.  Only when the opt-in
 *   option acceptPlaintextJson is true (default false; tests use it) is the
 *   raw payload first tried as UTF-8 JSON: if JsonValue::Parse succeeds the
 *   event is delivered with encrypted=false, plaintext=payload, json set,
 *   without needing a key (plaintextFrames counter).  If it does not parse,
 *   the normal key/decrypt path runs.  With acceptPlaintextJson=false a
 *   plaintext JSON payload goes through AES and is dropped as a decrypt or
 *   JSON failure, exactly like Go.
 *
 *   The key is resolved per frame: if lanSecretKeyProvider is set its return
 *   value is used verbatim (an empty return means "no key"); otherwise the
 *   static options.lanSecretKey is used.  A provider exception is treated as
 *   an empty key.  The provider is called on the receive thread for inbound
 *   frames and on the calling thread for outbound frames; it must be
 *   thread-safe and must not block.  No key is ever stored in stats, error
 *   strings or send results.
 *
 * SENDING / ACK / RETRY (Go udp_service.go SendUDPPackageWithAck)
 * =============================================================
 *   SendJson serializes the JsonValue, AES-encrypts the UTF-8 JSON with the
 *   current key, calls MakeUdpPackage(sendDeviceId, ciphertext, requestAck),
 *   assigns a fresh MessageID and SerializeUdpPackage.  requestAck=true ->
 *   MsgType 0, false -> MsgType 1.  A target is either the configured
 *   multicast group or a unicast IPv4 address:port.  "By device ID" means the
 *   DeviceID field of outgoing frames (options.sendDeviceId, default
 *   FFFFFFFFFFFF); this service keeps no deviceId -> IP map (Go's UDP service
 *   does not either: its command handler resolves hostSequence -> HostIp in
 *   HouseHostTerminalInfoMap, which is HostRuntime state).
 *
 *   Nothing is ACKed automatically.  After accepting an event whose
 *   ackRequested is true, the caller may reply with SendAck(event) /
 *   SendAck(messageId, address, port); that sends MakeUdpReplyPackage (MsgType
 *   2, empty payload, same MessageID, sendDeviceId).  Go defines
 *   NewUDPReplyPackage but never sends one itself either.  SendAck needs no
 *   key and is safe to call from the event sink.
 *
 *   SendJsonWithAck(json, target, ackOptions) is the explicit Go-shaped wait:
 *   it sends the frame with MsgType 0, then waits for a parsed frame whose
 *   source IP equals the unicast target IP and whose MessageID equals the
 *   request MessageID (any MsgType: Go deletes the ACK entry for any parsed
 *   frame with that ID from that IP).  It retransmits the identical frame
 *   every ackOptions.retryInterval (default 300 ms) up to
 *   ackOptions.maxAttempts (default 4 = initial + 3 resends), and gives up at
 *   ackOptions.timeout (default 930 ms).  Both defaults mirror Go's
 *   30 ms-tick loop: sends at 0/300/600/900 ms, then a timeout at ~930 ms.
 *   For a multicast target the ACK key is the MessageID alone (Go's ackKey is
 *   targetIP + messageId with targetIP == ""), i.e. a matching frame from ANY
 *   source IP resolves the wait.  The call is blocking (run it off the
 *   receive thread and off the event sink; a sink call that blocks on it
 *   cannot process the ACK and will simply time out).  It returns
 *   ok=true/error kNone only after a matching frame arrived; otherwise
 *   ok=false with kAckTimeout / kStopped / an earlier send error.  No other
 *   dedupe, persistence, ordering or delivery guarantee exists.
 *
 *   ACK matching and retransmission are per call (waiter object in a map
 *   keyed by normalized target IP + MessageID, or "|" + MessageID for
 *   multicast).  A retry uses the same MessageID and byte-identical frame.
 *
 *   SendHeartbeat(target) sends MakeUdpHeartbeatPackage (MsgType 0, empty
 *   payload); SendPackage sends a caller-built duwi::UdpPackage unchanged
 *   (MessageID is generated only if empty).  This service runs NO periodic
 *   heartbeat timer and keeps no host list: Go's 20 s heartbeat job and its
 *   network-change restart are HostRuntime policy.
 *
 * THREADING / LIFECYCLE
 * =====================
 *   Start() validates the options, opens/binds the socket, joins the group
 *   (Start fails if no IPv4 interface could join), sets up the wake pipe and
 *   starts the receive thread; it is non-blocking afterwards.  Start()
 *   returns false when already running or on any setup error; LastError()
 *   then says why and the service stays stopped.
 *   Stop() sets the stop flag, writes the wake pipe, joins the receive thread
 *   (unless called from the sink on that thread: then it only requests the
 *   stop and returns, like RpsClient) and closes the socket.  It is
 *   idempotent and wakes SendJsonWithAck waiters (they return kStopped).
 *   After Stop() returns from another thread no callback is running or will
 *   run.  The destructor calls Stop().
 *   Start() after Stop() (or after the receive thread exited on a socket
 *   error) joins the old thread and starts a fresh socket.
 *   Start()/Stop()/the destructor must be serialized by the owner; Stop()
 *   from the event sink is the one allowed re-entry.  Do not destroy the
 *   object from its own sink.
 *
 *   SendJson, SendJsonWithAck, SendAck, SendHeartbeat, SendPackage,
 *   BoundPort, IsRunning, Stats and LastError are thread-safe.  SendJson* may
 *   be called from any thread (including the event sink) except
 *   SendJsonWithAck, which blocks the caller.
 *   The event sink runs synchronously on the receive thread, in arrival
 *   order.  It must enqueue/post and return quickly: a slow sink blocks
 *   reception (the kernel socket buffer is the only queue; there is no
 *   unbounded inbox in this service).  Exceptions from the sink are
 *   swallowed.  The sink may call SendJson, SendAck and Stop().
 *
 *   Go's UDP service suppresses packets whose source IP is the host's own IP
 *   and auto-restarts its listener every 10 s / on network-change events.
 *   This class does neither: host filtering is HostRuntime's job and restart
 *   policy is the owner's (call Stop()/Start()).
 *
 * SOCKET DETAILS / DIFFERENCES FROM GO
 * ====================================
 *   - bindAddress defaults to "0.0.0.0" (receive unicast and multicast), the
 *     Go baseline binds the socket to the multicast group address itself.
 *     Set bindAddress="239.0.0.188" for the Go binding.  bindPort 0 asks the
 *     OS for an ephemeral port (BoundPort() reports it); default 54283.
 *   - joinMulticastGroup defaults true; joining uses IP_ADD_MEMBERSHIP on
 *     every IPv4 interface returned by getifaddrs (or only multicastInterface
 *     when that is set), ignores per-interface failures like Go, and fails
 *     Start when zero joins succeed.  A non-empty multicastAddress must be an
 *     IPv4 multicast literal (whether or not joining is enabled).  With
 *     joinMulticastGroup=false Start does not join; a multicast SendJson
 *     still targets options.multicastAddress.
 *   - SO_REUSEADDR and (where defined) SO_REUSEPORT are set so a restarted
 *     listener or another multicast listener on the same host can share the
 *     port; the Go baseline does not request these explicitly.
 *   - multicastTtl (default 1) and multicastLoopback (default true) map to
 *     IP_MULTICAST_TTL / IP_MULTICAST_LOOP; multicastInterface selects
 *     IP_MULTICAST_IF and the single join interface.
 *   - The receive buffer is receiveBufferSize bytes (default 1024, Go's
 *     buf := make([]byte, 1024)); longer datagrams are truncated like Go and
 *     normally fail ParseUdpPackage (malformedFrames).
 *   - Poll/receive errors are counted (pollErrors, receiveErrors), recorded
 *     in LastError() and leave IsRunning()==false (the receive thread exits;
 *     Start() again to recover).  Go sleeps 5 s and retries; no retry here.
 *   - Go's ACK wait runs inside the sending goroutine for up to ~930 ms; ours
 *     is SendJsonWithAck only.  SendJson never waits.  There is no
 *     automatic ACK, no packet deduplication, no ordered delivery and no
 *     other reliability claim.
 *
 * Manual build (macOS, Homebrew OpenSSL; Linux drops the include/lib flags):
 *
 *   c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src -pthread \
 *       tests/test_lan_udp_service.cpp src/host/LanUdpService.cpp \
 *       src/duwi/UdpPackage.cpp src/duwi/Crypto.cpp src/duwi/JsonValue.cpp \
 *       -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
 *       -Wl,-rpath,/opt/homebrew/opt/openssl/lib -lcrypto \
 *       -o out/tests/dxh-lan-udp-service-tests
 *   out/tests/dxh-lan-udp-service-tests
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "duwi/Crypto.h"
#include "duwi/JsonValue.h"
#include "duwi/UdpPackage.h"

namespace dxh::host {

/// Go udp_service.go UDP_GROUP_IP / UDP_GROUP_PORT / UDP_SEND_DEVICE_ID.
inline constexpr char kLanUdpMulticastAddress[] = "239.0.0.188";
inline constexpr std::uint16_t kLanUdpPort      = 54283;
inline constexpr char kLanUdpSendDeviceId[]     = "FFFFFFFFFFFF";

/// Go udp_service.go listenUDPPackage: buf := make([]byte, 1024).
inline constexpr std::size_t kLanUdpDatagramSize = 1024;

/// The 2-bit MsgType field of the special byte (Go udp_package.go constructors).
enum class LanUdpMessageType : std::uint8_t
{
    kRequestAck = 0, ///< needAck=true; also heartbeat requests (empty payload)
    kRequest    = 1, ///< needAck=false
    kReply      = 2, ///< reply / ACK, echoes the request MessageID; empty payload = heartbeat
};

const char * LanUdpMessageTypeName(LanUdpMessageType type) noexcept;

/// One parsed inbound datagram with a copyable event body.  `payload` is the
/// wire payload exactly as received (ciphertext for encrypted frames).
struct LanUdpEvent
{
    /// Dotted-quad IPv4 source address and host-byte-order source port.
    std::string sourceAddress;
    std::uint16_t sourcePort = 0;

    /// 4 / 12 upper-case hex characters, as produced by ParseUdpPackage.
    std::string messageId;
    std::string deviceId;

    std::uint8_t version             = 0;
    std::uint8_t msgType             = 0; ///< LanUdpMessageType
    std::uint8_t reserved            = 0;
    std::uint8_t payloadLenByteCount = 0;

    /// Raw wire payload (empty for heartbeat / ACK frames).
    duwi::Bytes payload;

    /// Decrypted JSON bytes when encrypted==true, or the raw payload when an
    /// opt-in plaintext JSON frame was accepted; nullopt for empty payloads.
    std::optional<duwi::Bytes> plaintext;

    /// Parsed JSON (only when plaintext parsed as JSON).
    std::optional<duwi::JsonValue> json;

    /// True iff payload was AES-decrypted with lanSecretKey.
    bool encrypted = false;

    /// Wire "need ACK" bit: msgType == kRequestAck (0).  Heartbeat requests
    /// also carry it; check payload.empty() / heartbeat before acknowledging.
    bool ackRequested = false;

    /// Go command_handler heartbeat classification: msgType == kReply &&
    /// payload.empty().  A msgType 0 empty frame is a heartbeat *request* and
    /// has heartbeat == false.
    bool heartbeat = false;
};

/// Called synchronously on the receive thread.  Must be quick, non-blocking
/// and must only post/enqueue; exceptions are swallowed.  The reference is
/// only valid for the duration of the call: copy the event to keep it.
using LanUdpEventSink = std::function<void(const LanUdpEvent & event)>;

/// Returns the lanSecretKey hex string (possibly empty = no key yet), or
/// nullopt-like empty when unavailable.  Called on the receive thread for
/// inbound frames and on the caller thread for sends; must be thread-safe.
using LanUdpSecretKeyProvider = std::function<std::string()>;

struct LanUdpServiceOptions
{
    // ---- local socket -------------------------------------------------------
    /// IPv4 literal to bind (empty == "0.0.0.0").  Unlike Go the default
    /// receives unicast too; use the multicast literal for Go's binding.
    std::string bindAddress = "0.0.0.0";
    /// Local UDP port; 0 lets the OS pick one (BoundPort() reports it).
    std::uint16_t bindPort = kLanUdpPort;
    /// Join multicastAddress at Start.  When false no join is attempted; the
    /// socket then receives only unicast traffic sent to bindAddress:bindPort.
    bool joinMulticastGroup = true;
    /// IPv4 multicast literal to join.  Used as the SendJson multicast target
    /// as well.  Empty + joinMulticastGroup=true fails Start; empty with
    /// joinMulticastGroup=false makes a multicast SendJson return
    /// kInvalidTarget (unicast still works).
    std::string multicastAddress = kLanUdpMulticastAddress;
    /// Optional local IPv4 address: only join on that interface and use it
    /// for IP_MULTICAST_IF.  Empty = join every IPv4 interface / kernel route.
    std::string multicastInterface;
    std::uint8_t multicastTtl = 1;
    bool multicastLoopback    = true;

    // ---- frame identity ------------------------------------------------------
    /// DeviceID field of outgoing frames (12 hex chars).  Go UDP_SEND_DEVICE_ID.
    std::string sendDeviceId = kLanUdpSendDeviceId;

    // ---- key / decryption ----------------------------------------------------
    /// Static lanSecretKey (hex, key = hexDecode, IV = MD5(key)).  Empty = no key.
    std::string lanSecretKey;
    /// When set, called per frame and its return value is used verbatim
    /// (even empty); takes precedence over lanSecretKey.
    LanUdpSecretKeyProvider lanSecretKeyProvider;
    /// Opt-in test extension, default false = Go has no plaintext path.
    bool acceptPlaintextJson = false;

    // ---- events / receive loop ----------------------------------------------
    LanUdpEventSink onEvent;
    /// recvfrom buffer, Go: 1024 bytes.  0 -> kLanUdpDatagramSize.
    std::size_t receiveBufferSize = kLanUdpDatagramSize;
    /// poll(2) timeout (safety net; Stop writes the wake pipe regardless).
    /// A negative value means an infinite poll timeout.
    std::chrono::milliseconds pollTimeout{ 100 };
};

/// Destination of a send: the configured multicast group, or a unicast host.
struct LanUdpTarget
{
    enum class Kind : std::uint8_t
    {
        kMulticast,
        kUnicast,
    };

    Kind kind = Kind::kMulticast;
    /// IPv4 literal, only used for kUnicast.
    std::string address;
    /// Destination port; 0 means the service's bound port (54283 by default).
    std::uint16_t port = 0;

    static LanUdpTarget Multicast() { return LanUdpTarget{}; }
    static LanUdpTarget Unicast(std::string ipv4, std::uint16_t targetPort = 0)
    {
        LanUdpTarget target;
        target.kind    = Kind::kUnicast;
        target.address = std::move(ipv4);
        target.port    = targetPort;
        return target;
    }
};

enum class LanUdpSendError : std::uint8_t
{
    kNone = 0,
    kInvalidArgument, ///< bad ackOptions / empty MessageID passed to SendAck
    kNotRunning,      ///< Start() has not succeeded / Stop() has run
    kInvalidTarget,   ///< address is not an IPv4 literal, or not multicast for kMulticast
    kKeyUnavailable,  ///< no lanSecretKey (empty provider result / empty option)
    kEncryptFailed,   ///< DuwiAesEncrypt failed (invalid hex / bad key length / ...)
    kEncodeFailed,    ///< SerializeUdpPackage rejected the frame
    kSocketError,     ///< sendto failed (errno detail in `detail`)
    kAckTimeout,      ///< SendJsonWithAck waited ackOptions.timeout without a matching frame
    kStopped,         ///< Stop() interrupted SendJsonWithAck
};

const char * LanUdpSendErrorName(LanUdpSendError error) noexcept;

struct LanUdpSendResult
{
    bool ok               = false;
    LanUdpSendError error = LanUdpSendError::kNone;
    /// Diagnostic text; never contains the secret key.
    std::string detail;
    /// Request MessageID (4 upper-case hex); also set on ack timeout so the
    /// caller can correlate the frames that were sent.
    std::string messageId;
    std::uint16_t targetPort = 0;
    /// Number of send attempts made for the call (SendJsonWithAck: initial
    /// send + retransmits; 0 when validation/key/encryption failed before
    /// any send).  A failed sendto attempt is still counted.
    int attempts = 0;
    /// Size of one serialized frame (the last send attempt's byte count).
    std::size_t bytesSent = 0;
};

/// Go udp_service.go SendUDPPackageWithAck timing: 30 ms ticker, resent when
/// the tick count is a multiple of 10, give up once the count exceeds 30 =>
/// sends at 0 / 300 / 600 / 900 ms, timeout ~930 ms, 4 attempts in total.
struct LanUdpAckOptions
{
    std::chrono::milliseconds retryInterval{ 300 };
    std::chrono::milliseconds timeout{ 930 };
    int maxAttempts = 4; ///< including the initial send
};

/// Snapshot of the service counters (monotonic, never reset by Start/Stop).
struct LanUdpStats
{
    std::uint64_t datagramsReceived  = 0; ///< recvfrom() successes
    std::uint64_t bytesReceived      = 0;
    std::uint64_t framesParsed       = 0; ///< ParseUdpPackage successes
    std::uint64_t malformedFrames    = 0; ///< ParseUdpPackage failures (ignored)
    std::uint64_t emptyPayloadFrames = 0; ///< parsed frames with no payload
    std::uint64_t framesDelivered    = 0; ///< events produced (onEvent called when set)
    std::uint64_t framesMissingKey   = 0; ///< non-empty payload dropped, no key
    std::uint64_t decryptFailures    = 0; ///< DuwiAesDecrypt failed
    std::uint64_t jsonParseFailures  = 0; ///< JsonValue::Parse failed after decrypt
    std::uint64_t plaintextFrames    = 0; ///< accepted via acceptPlaintextJson
    std::uint64_t sendAttempts       = 0; ///< low-level send routine calls (incl. retries)
    std::uint64_t sendFailures       = 0; ///< send routine calls returning !ok
    std::uint64_t bytesSent          = 0;
    std::uint64_t ackResends         = 0; ///< retransmits after the initial send
    std::uint64_t acksMatched        = 0; ///< inbound frames that resolved a pending ACK wait
    std::uint64_t ackTimeouts        = 0; ///< SendJsonWithAck ended without an ACK
    std::uint64_t receiveErrors      = 0; ///< recvfrom() hard errors
    std::uint64_t pollErrors         = 0; ///< poll() hard errors
};

class LanUdpService
{
public:
    explicit LanUdpService(LanUdpServiceOptions options);
    ~LanUdpService();

    LanUdpService(const LanUdpService &)             = delete;
    LanUdpService & operator=(const LanUdpService &) = delete;
    LanUdpService(LanUdpService &&)                  = delete;
    LanUdpService & operator=(LanUdpService &&)      = delete;

    /// Validates options, creates/binds the socket, joins the multicast group
    /// (when enabled) and starts the receive thread.  Non-blocking.  Returns
    /// false when already running or on any setup error (see LastError()).
    bool Start();

    /// Requests stop, wakes poll(), joins the receive thread and closes the
    /// socket.  Idempotent.  Called from the event sink it only requests stop
    /// and returns (do not join the current thread); a later Stop() joins.
    void Stop();

    bool IsRunning() const noexcept;

    /// Local UDP port while running (0 when never started / stopped).
    std::uint16_t BoundPort() const noexcept;

    /// Last Start() or receive-loop error text; empty after a successful
    /// Start().  Diagnostic only; never contains the secret key.
    std::string LastError() const;

    /// Copy of the counters.
    LanUdpStats Stats() const noexcept;

    /// Encrypt `json` and send one frame to the configured multicast group.
    /// requestAck=true -> MsgType 0 (kRequestAck), false -> MsgType 1
    /// (kRequest).  Does not wait for an ACK and never ACKs anything itself.
    LanUdpSendResult SendJson(const duwi::JsonValue & json, bool requestAck = false);

    /// Encrypt `json` and send one frame to a multicast or unicast target.
    LanUdpSendResult SendJson(const duwi::JsonValue & json, const LanUdpTarget & target, bool requestAck = false);

    /// Send one encrypted JSON frame and wait for a matching ACK frame:
    /// source IP == unicast target IP (any source IP for a multicast target)
    /// and MessageID == the request MessageID, any MsgType.  Retransmits the
    /// identical frame every ackOptions.retryInterval up to
    /// ackOptions.maxAttempts sends and gives up at ackOptions.timeout.
    /// Blocking up to ackOptions.timeout: do not call it from the event sink.
    /// ok=true only when a matching inbound frame actually arrived.
    LanUdpSendResult SendJsonWithAck(const duwi::JsonValue & json, const LanUdpTarget & target,
                                     const LanUdpAckOptions & ackOptions = LanUdpAckOptions{});

    /// Reply / ACK frame (MakeUdpReplyPackage: MsgType 2, empty payload, the
    /// given MessageID, sendDeviceId).  No key is needed.  SendAck(event)
    /// replies to the event's sourceAddress:sourcePort with event.messageId.
    LanUdpSendResult SendAck(std::string_view messageId, std::string_view address, std::uint16_t port);
    LanUdpSendResult SendAck(const LanUdpEvent & event);

    /// MakeUdpHeartbeatPackage(sendDeviceId): MsgType 0, empty payload.
    LanUdpSendResult SendHeartbeat(const LanUdpTarget & target = LanUdpTarget{});

    /// Low-level escape hatch: serialize and send a caller-built frame
    /// unchanged (no encryption).  A MessageID is generated only if empty.
    LanUdpSendResult SendPackage(const duwi::UdpPackage & package, const LanUdpTarget & target);

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace dxh::host
