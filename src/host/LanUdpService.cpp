/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Implementation of the SDK-free DUWI LAN UDP transport service.  See
 * host/LanUdpService.h for the contract (wire/decrypt rules, Go differences,
 * threading, ACK/retry semantics and the manual build command).
 */

#include "host/LanUdpService.h"

#include "platform/Log.h"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <ifaddrs.h>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace dxh::host {

namespace {

using SteadyClock = std::chrono::steady_clock;

std::string SystemErrorText(int errorNumber)
{
    return std::error_code(errorNumber, std::generic_category()).message();
}

bool ParseIpv4Literal(std::string_view text, in_addr & out)
{
    if (text.empty() || text.size() > 15)
    {
        return false;
    }
    std::string copy(text);
    return ::inet_pton(AF_INET, copy.c_str(), &out) == 1;
}

std::string FormatIpv4(const in_addr & address)
{
    char buffer[INET_ADDRSTRLEN] = { 0 };
    if (::inet_ntop(AF_INET, &address, buffer, sizeof(buffer)) == nullptr)
    {
        return std::string();
    }
    return std::string(buffer);
}

bool IsMulticastAddress(const in_addr & address)
{
    return (ntohl(address.s_addr) & 0xF0000000u) == 0xE0000000u;
}

/// Set O_NONBLOCK and FD_CLOEXEC.  Returns false and fills error on failure.
bool SetNonBlockingCloseOnExec(int fd, std::string * error)
{
    const int statusFlags = ::fcntl(fd, F_GETFL, 0);
    if (statusFlags < 0 || ::fcntl(fd, F_SETFL, statusFlags | O_NONBLOCK) < 0)
    {
        *error = "fcntl(F_SETFL, O_NONBLOCK) failed: " + SystemErrorText(errno);
        return false;
    }
    const int descriptorFlags = ::fcntl(fd, F_GETFD, 0);
    if (descriptorFlags < 0 || ::fcntl(fd, F_SETFD, descriptorFlags | FD_CLOEXEC) < 0)
    {
        *error = "fcntl(F_SETFD, FD_CLOEXEC) failed: " + SystemErrorText(errno);
        return false;
    }
    return true;
}

void SetSendError(LanUdpSendResult & result, LanUdpSendError error, std::string detail)
{
    result.ok     = false;
    result.error  = error;
    result.detail = std::move(detail);
}

/// Go's ackKey is targetIP + messageID; multicast uses targetIP == "".
/// We insert a separator that cannot occur in an IPv4 literal.
std::string MakeAckKey(std::string_view targetIp, std::string_view messageId)
{
    std::string key;
    key.reserve(targetIp.size() + 1 + messageId.size());
    key.append(targetIp);
    key.push_back('|');
    key.append(messageId);
    return key;
}

} // namespace

const char * LanUdpMessageTypeName(LanUdpMessageType type) noexcept
{
    switch (type)
    {
    case LanUdpMessageType::kRequestAck:
        return "request-ack";
    case LanUdpMessageType::kRequest:
        return "request";
    case LanUdpMessageType::kReply:
        return "reply";
    }
    return "unknown";
}

const char * LanUdpSendErrorName(LanUdpSendError error) noexcept
{
    switch (error)
    {
    case LanUdpSendError::kNone:
        return "none";
    case LanUdpSendError::kInvalidArgument:
        return "invalid-argument";
    case LanUdpSendError::kNotRunning:
        return "not-running";
    case LanUdpSendError::kInvalidTarget:
        return "invalid-target";
    case LanUdpSendError::kKeyUnavailable:
        return "key-unavailable";
    case LanUdpSendError::kEncryptFailed:
        return "encrypt-failed";
    case LanUdpSendError::kEncodeFailed:
        return "encode-failed";
    case LanUdpSendError::kSocketError:
        return "socket-error";
    case LanUdpSendError::kAckTimeout:
        return "ack-timeout";
    case LanUdpSendError::kStopped:
        return "stopped";
    }
    return "unknown";
}

struct LanUdpService::Impl
{
    struct AckWaiter
    {
        bool acked = false;
    };

    explicit Impl(LanUdpServiceOptions input) : options(std::move(input)) {}
    ~Impl() { Stop(); }

    Impl(const Impl &)             = delete;
    Impl & operator=(const Impl &) = delete;

    // ---- lifecycle / socket -------------------------------------------------
    LanUdpServiceOptions options;

    std::atomic<bool> running{ false };
    std::atomic<bool> stopRequested{ false };
    std::atomic<std::uint16_t> boundPort{ 0 };

    std::thread receiveThread;

    /// Serializes sendto() against socket close (Stop() joins before closing).
    std::mutex socketMutex;
    int socketFd    = -1;
    int wakeReadFd  = -1;
    int wakeWriteFd = -1;

    mutable std::mutex errorMutex;
    std::string lastError;

    // ---- counters ------------------------------------------------------------
    std::atomic<std::uint64_t> datagramsReceived{ 0 };
    std::atomic<std::uint64_t> bytesReceived{ 0 };
    std::atomic<std::uint64_t> framesParsed{ 0 };
    std::atomic<std::uint64_t> malformedFrames{ 0 };
    std::atomic<std::uint64_t> emptyPayloadFrames{ 0 };
    std::atomic<std::uint64_t> framesDelivered{ 0 };
    std::atomic<std::uint64_t> framesMissingKey{ 0 };
    std::atomic<std::uint64_t> decryptFailures{ 0 };
    std::atomic<std::uint64_t> jsonParseFailures{ 0 };
    std::atomic<std::uint64_t> plaintextFrames{ 0 };
    std::atomic<std::uint64_t> sendAttempts{ 0 };
    std::atomic<std::uint64_t> sendFailures{ 0 };
    std::atomic<std::uint64_t> bytesSent{ 0 };
    std::atomic<std::uint64_t> ackResends{ 0 };
    std::atomic<std::uint64_t> acksMatched{ 0 };
    std::atomic<std::uint64_t> ackTimeouts{ 0 };
    std::atomic<std::uint64_t> receiveErrors{ 0 };
    std::atomic<std::uint64_t> pollErrors{ 0 };

    // ---- ACK waiters ---------------------------------------------------------
    std::mutex ackMutex;
    std::condition_variable ackCv;
    std::unordered_map<std::string, std::shared_ptr<AckWaiter>> pendingAcks;

    // ---- error helpers -------------------------------------------------------
    void SetLastError(std::string text)
    {
        std::lock_guard<std::mutex> lock(errorMutex);
        lastError = std::move(text);
    }

    std::string LastError() const
    {
        std::lock_guard<std::mutex> lock(errorMutex);
        return lastError;
    }

    // ---- secret key ----------------------------------------------------------
    /// Resolve the lanSecretKey for one frame.  Provider return value is used
    /// verbatim (even empty); provider exceptions mean "no key".  Never logs.
    std::string CurrentSecretKey() const
    {
        if (options.lanSecretKeyProvider)
        {
            try
            {
                return options.lanSecretKeyProvider();
            } catch (...)
            {
                return std::string();
            }
        }
        return options.lanSecretKey;
    }

    // ---- option validation ---------------------------------------------------
    bool ValidateOptions(std::string * error) const
    {
        in_addr address{};
        if (!options.bindAddress.empty() && !ParseIpv4Literal(options.bindAddress, address))
        {
            *error = "invalid bindAddress (IPv4 literal expected): " + options.bindAddress;
            return false;
        }

        const auto deviceId = duwi::HexDecode(options.sendDeviceId);
        if (!deviceId || deviceId->size() != duwi::kUdpDeviceIdSize)
        {
            *error = "sendDeviceId must be 6 bytes of hex (12 hex characters)";
            return false;
        }

        if (!options.multicastAddress.empty())
        {
            if (!ParseIpv4Literal(options.multicastAddress, address) || !IsMulticastAddress(address))
            {
                *error = "multicastAddress is not an IPv4 multicast literal: " + options.multicastAddress;
                return false;
            }
        }
        else if (options.joinMulticastGroup)
        {
            *error = "joinMulticastGroup is true but multicastAddress is empty";
            return false;
        }

        if (!options.multicastInterface.empty() && !ParseIpv4Literal(options.multicastInterface, address))
        {
            *error = "invalid multicastInterface (IPv4 literal expected): " + options.multicastInterface;
            return false;
        }
        return true;
    }

    // ---- socket setup --------------------------------------------------------
    bool CreateSocket(std::string * error)
    {
        in_addr bindAddress{};
        const std::string_view bindText =
            options.bindAddress.empty() ? std::string_view("0.0.0.0") : std::string_view(options.bindAddress);
        if (!ParseIpv4Literal(bindText, bindAddress))
        {
            *error = "invalid bindAddress (IPv4 literal expected): " + options.bindAddress;
            return false;
        }

        const int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd < 0)
        {
            *error = "socket(AF_INET, SOCK_DGRAM) failed: " + SystemErrorText(errno);
            return false;
        }

        std::string setupError;
        if (!SetNonBlockingCloseOnExec(fd, &setupError))
        {
            *error = "failed to configure the UDP socket: " + setupError;
            ::close(fd);
            return false;
        }

        const int one = 1;
        // Best effort: lets a restarted listener (and other multicast
        // listeners) share the port.  Failure is not fatal.
        (void) ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
        (void) ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port   = htons(options.bindPort);
        local.sin_addr   = bindAddress;
        if (::bind(fd, reinterpret_cast<const sockaddr *>(&local), sizeof(local)) != 0)
        {
            *error =
                "bind " + FormatIpv4(bindAddress) + ":" + std::to_string(options.bindPort) + " failed: " + SystemErrorText(errno);
            ::close(fd);
            return false;
        }

        sockaddr_in actual{};
        socklen_t actualLength = sizeof(actual);
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&actual), &actualLength) != 0 || actual.sin_family != AF_INET)
        {
            *error = "getsockname on the UDP socket failed: " + SystemErrorText(errno);
            ::close(fd);
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(socketMutex);
            socketFd = fd;
        }
        boundPort.store(ntohs(actual.sin_port));
        return true;
    }

    bool AddMembership(const in_addr & group, const in_addr & interfaceAddress)
    {
        ip_mreq request{};
        request.imr_multiaddr = group;
        request.imr_interface = interfaceAddress;
        return ::setsockopt(socketFd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request)) == 0;
    }

    /// Join options.multicastAddress on every IPv4 interface (Go: net.Interfaces
    /// + JoinGroup, ignoring per-interface failures) or only multicastInterface.
    bool JoinMulticastGroup(std::string * error)
    {
        in_addr group{};
        if (!ParseIpv4Literal(options.multicastAddress, group) || !IsMulticastAddress(group))
        {
            *error = "multicastAddress is not an IPv4 multicast literal: " + options.multicastAddress;
            return false;
        }

        if (!options.multicastInterface.empty())
        {
            in_addr interfaceAddress{};
            if (!ParseIpv4Literal(options.multicastInterface, interfaceAddress))
            {
                *error = "invalid multicastInterface (IPv4 literal expected): " + options.multicastInterface;
                return false;
            }
            if (!AddMembership(group, interfaceAddress))
            {
                *error = "IP_ADD_MEMBERSHIP for " + options.multicastAddress + " on " + options.multicastInterface +
                    " failed: " + SystemErrorText(errno);
                return false;
            }
            return true;
        }

        ifaddrs * interfaces = nullptr;
        if (::getifaddrs(&interfaces) != 0)
        {
            *error = "getifaddrs failed: " + SystemErrorText(errno);
            return false;
        }

        int joined    = 0;
        int lastErrno = 0;
        std::string lastInterface;
        for (ifaddrs * entry = interfaces; entry != nullptr; entry = entry->ifa_next)
        {
            if (entry->ifa_addr == nullptr || entry->ifa_addr->sa_family != AF_INET)
            {
                continue;
            }
            const auto * address = reinterpret_cast<const sockaddr_in *>(entry->ifa_addr);
            if (AddMembership(group, address->sin_addr))
            {
                ++joined;
            }
            else
            {
                lastErrno     = errno;
                lastInterface = entry->ifa_name != nullptr ? entry->ifa_name : "";
            }
        }
        ::freeifaddrs(interfaces);

        if (joined == 0)
        {
            *error = "IP_ADD_MEMBERSHIP for multicast group " + options.multicastAddress + " failed on every IPv4 interface";
            if (lastErrno != 0)
            {
                *error += " (last error on " + lastInterface + ": " + SystemErrorText(lastErrno) + ")";
            }
            return false;
        }
        return true;
    }

    bool ConfigureMulticastSend(std::string * error)
    {
        if (!options.multicastInterface.empty())
        {
            in_addr interfaceAddress{};
            if (!ParseIpv4Literal(options.multicastInterface, interfaceAddress))
            {
                *error = "invalid multicastInterface (IPv4 literal expected): " + options.multicastInterface;
                return false;
            }
            if (::setsockopt(socketFd, IPPROTO_IP, IP_MULTICAST_IF, &interfaceAddress, sizeof(interfaceAddress)) != 0)
            {
                *error = "IP_MULTICAST_IF on " + options.multicastInterface + " failed: " + SystemErrorText(errno);
                return false;
            }
        }

        // Linux expects an int for both options; BSD/macOS expect u_char.
#ifdef __linux__
        const int ttl              = static_cast<int>(options.multicastTtl);
        const int loopback         = options.multicastLoopback ? 1 : 0;
        const void * ttlValue      = &ttl;
        const void * loopbackValue = &loopback;
        const socklen_t valueSize  = sizeof(int);
#else
        const unsigned char ttl      = options.multicastTtl;
        const unsigned char loopback = options.multicastLoopback ? 1u : 0u;
        const void * ttlValue        = &ttl;
        const void * loopbackValue   = &loopback;
        const socklen_t valueSize    = sizeof(unsigned char);
#endif
        if (::setsockopt(socketFd, IPPROTO_IP, IP_MULTICAST_TTL, ttlValue, valueSize) != 0)
        {
            *error = "IP_MULTICAST_TTL failed: " + SystemErrorText(errno);
            return false;
        }
        if (::setsockopt(socketFd, IPPROTO_IP, IP_MULTICAST_LOOP, loopbackValue, valueSize) != 0)
        {
            *error = "IP_MULTICAST_LOOP failed: " + SystemErrorText(errno);
            return false;
        }
        return true;
    }

    bool CreateWakePipe(std::string * error)
    {
        int descriptors[2] = { -1, -1 };
        if (::pipe(descriptors) != 0)
        {
            *error = "pipe() for the receive-thread wake-up failed: " + SystemErrorText(errno);
            return false;
        }
        std::string setupError;
        if (!SetNonBlockingCloseOnExec(descriptors[0], &setupError) || !SetNonBlockingCloseOnExec(descriptors[1], &setupError))
        {
            *error = "failed to configure the wake-up pipe: " + setupError;
            ::close(descriptors[0]);
            ::close(descriptors[1]);
            return false;
        }
        wakeReadFd  = descriptors[0];
        wakeWriteFd = descriptors[1];
        return true;
    }

    /// Close all descriptors.  Called after the receive thread has been joined
    /// (or when no thread is running).
    void CloseFds()
    {
        std::lock_guard<std::mutex> lock(socketMutex);
        if (socketFd >= 0)
        {
            ::close(socketFd);
            socketFd = -1;
        }
        if (wakeReadFd >= 0)
        {
            ::close(wakeReadFd);
            wakeReadFd = -1;
        }
        if (wakeWriteFd >= 0)
        {
            ::close(wakeWriteFd);
            wakeWriteFd = -1;
        }
        boundPort.store(0);
    }

    // ---- lifecycle -----------------------------------------------------------
    bool Start()
    {
        if (running.load())
        {
            SetLastError("LAN UDP service is already running");
            return false;
        }
        if (receiveThread.joinable())
        {
            receiveThread.join();
        }
        CloseFds();

        std::string error;
        auto failStart = [&](const std::string & message) {
            DXH_LOG_ERROR("lan: start failed: %s", message.c_str());
            CloseFds();
            SetLastError(message);
            return false;
        };
        if (!ValidateOptions(&error))
        {
            return failStart(error);
        }
        SetLastError(std::string());

        stopRequested.store(false);
        if (!CreateSocket(&error))
        {
            return failStart(error);
        }
        if (options.joinMulticastGroup && !JoinMulticastGroup(&error))
        {
            return failStart(error);
        }
        if (!ConfigureMulticastSend(&error))
        {
            return failStart(error);
        }
        if (!CreateWakePipe(&error))
        {
            return failStart(error);
        }

        running.store(true);
        try
        {
            receiveThread = std::thread(&Impl::ReceiveLoop, this);
        } catch (const std::exception & exception)
        {
            running.store(false);
            return failStart(std::string("failed to start the LAN UDP receive thread: ") + exception.what());
        }
        DXH_LOG_INFO("lan: listening on port=%u multicast=%s", static_cast<unsigned>(boundPort.load()),
                     options.multicastAddress.c_str());
        return true;
    }

    void WakeReceiveLoop()
    {
        if (wakeWriteFd >= 0)
        {
            const char byte       = 'w';
            const ssize_t ignored = ::write(wakeWriteFd, &byte, 1);
            (void) ignored;
        }
    }

    void Stop()
    {
        stopRequested.store(true);
        WakeReceiveLoop();
        ackCv.notify_all();

        if (receiveThread.joinable())
        {
            if (receiveThread.get_id() == std::this_thread::get_id())
            {
                // Called from the event sink: only request the stop.  Joining
                // the current thread would deadlock; the receive loop unwinds
                // after the callback returns.
                return;
            }
            receiveThread.join();
        }
        CloseFds();
        running.store(false);
        DXH_LOG_INFO("lan: stopped");
    }

    // ---- receive loop --------------------------------------------------------
    void DrainWakePipe()
    {
        char scratch[64];
        for (;;)
        {
            const ssize_t count = ::read(wakeReadFd, scratch, sizeof(scratch));
            if (count > 0)
            {
                continue;
            }
            if (count < 0 && errno == EINTR)
            {
                continue;
            }
            break;
        }
    }

    void ReceiveLoop()
    {
        const std::size_t bufferSize = options.receiveBufferSize == 0 ? kLanUdpDatagramSize : options.receiveBufferSize;
        std::vector<std::uint8_t> buffer(bufferSize);

        int pollTimeoutMs = -1;
        if (options.pollTimeout.count() >= 0)
        {
            const long long milliseconds = options.pollTimeout.count();
            pollTimeoutMs                = milliseconds > 60000 ? 60000 : static_cast<int>(milliseconds);
        }

        while (!stopRequested.load())
        {
            pollfd descriptors[2];
            descriptors[0].fd      = socketFd;
            descriptors[0].events  = POLLIN;
            descriptors[0].revents = 0;
            descriptors[1].fd      = wakeReadFd;
            descriptors[1].events  = POLLIN;
            descriptors[1].revents = 0;

            const int ready = ::poll(descriptors, 2, pollTimeoutMs);
            if (ready < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                pollErrors.fetch_add(1);
                SetLastError("LAN UDP poll() failed: " + SystemErrorText(errno));
                break;
            }
            if (descriptors[1].revents != 0)
            {
                DrainWakePipe();
            }
            if (stopRequested.load())
            {
                break;
            }
            if (ready == 0 || descriptors[0].revents == 0)
            {
                continue;
            }
            if ((descriptors[0].revents & (POLLERR | POLLNVAL)) != 0 && (descriptors[0].revents & POLLIN) == 0)
            {
                pollErrors.fetch_add(1);
                SetLastError("LAN UDP socket poll() reported an error");
                break;
            }
            if ((descriptors[0].revents & POLLIN) == 0)
            {
                continue;
            }

            sockaddr_in from{};
            socklen_t fromLength = sizeof(from);
            const ssize_t received =
                ::recvfrom(socketFd, buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr *>(&from), &fromLength);
            if (received < 0)
            {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    continue;
                }
                receiveErrors.fetch_add(1);
                SetLastError("LAN UDP recvfrom() failed: " + SystemErrorText(errno));
                break;
            }
            if (fromLength < sizeof(sockaddr_in) || from.sin_family != AF_INET)
            {
                continue;
            }
            try
            {
                HandleDatagram(buffer.data(), static_cast<std::size_t>(received), from);
            } catch (...)
            {
                // A callback must never be able to kill the receive thread.
                // Deliver() already swallows sink exceptions; this is the last
                // line of defence for unexpected allocation errors.
            }
        }

        running.store(false);
        ackCv.notify_all();
    }

    // ---- ACK bookkeeping -----------------------------------------------------
    /// Any parsed frame from the target IP (or from any IP for a multicast
    /// target) with a pending MessageID resolves that wait, whatever its
    /// MsgType - Go deletes its ack entry before publishing the event.
    void ResolveAck(const std::string & sourceIp, const std::string & messageId)
    {
        bool matched = false;
        {
            std::lock_guard<std::mutex> lock(ackMutex);
            const std::string candidates[2] = { MakeAckKey(sourceIp, messageId), MakeAckKey(std::string_view(), messageId) };
            for (const std::string & candidate : candidates)
            {
                const auto found = pendingAcks.find(candidate);
                if (found != pendingAcks.end())
                {
                    found->second->acked = true;
                    pendingAcks.erase(found);
                    acksMatched.fetch_add(1);
                    matched = true;
                    break;
                }
            }
        }
        if (matched)
        {
            ackCv.notify_all();
        }
    }

    void EraseAckWaiter(const std::string & key, const std::shared_ptr<AckWaiter> & waiter)
    {
        std::lock_guard<std::mutex> lock(ackMutex);
        const auto found = pendingAcks.find(key);
        if (found != pendingAcks.end() && found->second == waiter)
        {
            pendingAcks.erase(found);
        }
    }

    // ---- datagram handling ---------------------------------------------------
    void Deliver(const LanUdpEvent & event)
    {
        framesDelivered.fetch_add(1);
        if (options.onEvent)
        {
            try
            {
                options.onEvent(event);
            } catch (...)
            {}
        }
    }

    void HandleDatagram(const std::uint8_t * data, std::size_t size, const sockaddr_in & from)
    {
        datagramsReceived.fetch_add(1);
        bytesReceived.fetch_add(size);

        duwi::UdpPackage package;
        std::string parseError;
        if (!duwi::ParseUdpPackage(data, size, package, &parseError))
        {
            malformedFrames.fetch_add(1);
            return;
        }
        framesParsed.fetch_add(1);

        const std::string sourceIp = FormatIpv4(from.sin_addr);
        ResolveAck(sourceIp, package.messageId);

        LanUdpEvent event;
        event.sourceAddress       = sourceIp;
        event.sourcePort          = ntohs(from.sin_port);
        event.messageId           = package.messageId;
        event.deviceId            = package.deviceId;
        event.version             = package.version;
        event.msgType             = package.msgType;
        event.reserved            = package.reserved;
        event.payloadLenByteCount = package.payloadLenByteCount;
        event.payload             = package.payload;
        event.ackRequested        = package.msgType == duwi::kUdpMsgTypeRequestAck;
        event.heartbeat           = package.msgType == duwi::kUdpMsgTypeReply && package.payload.empty();

        if (package.payload.empty())
        {
            emptyPayloadFrames.fetch_add(1);
            Deliver(event);
            return;
        }

        if (options.acceptPlaintextJson)
        {
            const std::string_view rawText(reinterpret_cast<const char *>(event.payload.data()), event.payload.size());
            std::string jsonError;
            std::optional<duwi::JsonValue> parsed = duwi::JsonValue::Parse(rawText, &jsonError);
            if (parsed)
            {
                event.plaintext = event.payload;
                event.json      = std::move(*parsed);
                event.encrypted = false;
                plaintextFrames.fetch_add(1);
                Deliver(event);
                return;
            }
        }

        const std::string key = CurrentSecretKey();
        if (key.empty())
        {
            framesMissingKey.fetch_add(1);
            return;
        }

        duwi::Bytes decrypted;
        std::string decryptError;
        if (!duwi::DuwiAesDecrypt(event.payload, key, decrypted, &decryptError))
        {
            decryptFailures.fetch_add(1);
            return;
        }

        const std::string_view plainText(reinterpret_cast<const char *>(decrypted.data()), decrypted.size());
        std::string jsonError;
        std::optional<duwi::JsonValue> parsed = duwi::JsonValue::Parse(plainText, &jsonError);
        if (!parsed)
        {
            jsonParseFailures.fetch_add(1);
            return;
        }

        event.plaintext = std::move(decrypted);
        event.json      = std::move(*parsed);
        event.encrypted = true;
        Deliver(event);
    }

    // ---- sending -------------------------------------------------------------
    bool ResolveTarget(const LanUdpTarget & target, sockaddr_in & destination, LanUdpSendResult & result) const
    {
        destination            = sockaddr_in{};
        destination.sin_family = AF_INET;
        if (target.kind == LanUdpTarget::Kind::kUnicast)
        {
            if (!ParseIpv4Literal(target.address, destination.sin_addr))
            {
                SetSendError(result, LanUdpSendError::kInvalidTarget,
                             "unicast target address is not an IPv4 literal: " + target.address);
                return false;
            }
        }
        else
        {
            if (!ParseIpv4Literal(options.multicastAddress, destination.sin_addr) || !IsMulticastAddress(destination.sin_addr))
            {
                SetSendError(result, LanUdpSendError::kInvalidTarget,
                             "multicastAddress is not an IPv4 multicast literal: " + options.multicastAddress);
                return false;
            }
        }

        std::uint16_t port = target.port;
        if (port == 0)
        {
            port = boundPort.load();
        }
        if (port == 0)
        {
            SetSendError(result, LanUdpSendError::kInvalidTarget,
                         "no destination port: target port is 0 and the service has no bound port");
            return false;
        }
        destination.sin_port = htons(port);
        result.targetPort    = port;
        return true;
    }

    /// One send attempt of a fully built frame.  Never waits for an ACK.
    bool SendFrameBytes(const duwi::Bytes & frame, const LanUdpTarget & target, LanUdpSendResult & result)
    {
        sendAttempts.fetch_add(1);
        sockaddr_in destination{};
        if (!ResolveTarget(target, destination, result))
        {
            sendFailures.fetch_add(1);
            return false;
        }

        std::lock_guard<std::mutex> lock(socketMutex);
        if (!running.load() || socketFd < 0)
        {
            SetSendError(result, LanUdpSendError::kNotRunning, "LAN UDP service is not running");
            sendFailures.fetch_add(1);
            return false;
        }

        // From here on a send attempt is made, even if sendto() itself fails
        // (the documented meaning of LanUdpSendResult::attempts).
        result.attempts += 1;

        ssize_t sent;
        do
        {
            sent = ::sendto(socketFd, frame.data(), frame.size(), 0, reinterpret_cast<const sockaddr *>(&destination),
                            sizeof(destination));
        } while (sent < 0 && errno == EINTR);

        if (sent < 0)
        {
            SetSendError(result, LanUdpSendError::kSocketError,
                         "sendto failed: " + SystemErrorText(errno) + " (frame size " + std::to_string(frame.size()) + ")");
            sendFailures.fetch_add(1);
            return false;
        }
        if (static_cast<std::size_t>(sent) != frame.size())
        {
            SetSendError(result, LanUdpSendError::kSocketError, "sendto wrote fewer bytes than the frame size");
            sendFailures.fetch_add(1);
            return false;
        }

        bytesSent.fetch_add(static_cast<std::uint64_t>(sent));
        result.ok    = true;
        result.error = LanUdpSendError::kNone;
        result.detail.clear();
        result.bytesSent = frame.size();
        return true;
    }

    /// Build the ciphertext frame for a JsonValue (no send).
    bool BuildEncryptedFrame(const duwi::JsonValue & json, bool requestAck, const std::string & messageId, duwi::Bytes & out,
                             LanUdpSendResult & result) const
    {
        result.messageId = messageId;

        const std::string key = CurrentSecretKey();
        if (key.empty())
        {
            SetSendError(result, LanUdpSendError::kKeyUnavailable, "lanSecretKey is not available (empty)");
            return false;
        }

        const std::string text = json.Serialize();
        const duwi::Bytes plaintext(text.begin(), text.end());
        duwi::Bytes ciphertext;
        std::string encryptionError;
        if (!duwi::DuwiAesEncrypt(plaintext, key, ciphertext, &encryptionError))
        {
            SetSendError(result, LanUdpSendError::kEncryptFailed, "AES encryption failed: " + encryptionError);
            return false;
        }

        duwi::UdpPackage package = duwi::MakeUdpPackage(options.sendDeviceId, ciphertext, requestAck);
        package.messageId        = messageId;
        std::string serializeError;
        if (!duwi::SerializeUdpPackage(package, out, &serializeError))
        {
            out.clear();
            SetSendError(result, LanUdpSendError::kEncodeFailed, "UDP frame serialization failed: " + serializeError);
            return false;
        }
        return true;
    }

    LanUdpSendResult SendJson(const duwi::JsonValue & json, const LanUdpTarget & target, bool requestAck)
    {
        LanUdpSendResult result;
        if (!running.load())
        {
            SetSendError(result, LanUdpSendError::kNotRunning, "LAN UDP service is not running");
            return result;
        }
        duwi::Bytes frame;
        if (!BuildEncryptedFrame(json, requestAck, duwi::GenerateUdpMessageId(), frame, result))
        {
            return result;
        }
        SendFrameBytes(frame, target, result);
        return result;
    }

    LanUdpSendResult SendJsonWithAck(const duwi::JsonValue & json, const LanUdpTarget & target, const LanUdpAckOptions & ackOptions)
    {
        LanUdpSendResult result;
        if (!running.load())
        {
            SetSendError(result, LanUdpSendError::kNotRunning, "LAN UDP service is not running");
            return result;
        }
        if (ackOptions.maxAttempts < 1 || ackOptions.retryInterval.count() <= 0 || ackOptions.timeout.count() < 0)
        {
            SetSendError(result, LanUdpSendError::kInvalidArgument,
                         "ackOptions requires maxAttempts >= 1, retryInterval > 0 and timeout >= 0");
            return result;
        }

        sockaddr_in destination{};
        if (!ResolveTarget(target, destination, result))
        {
            return result;
        }
        const std::string targetIp = target.kind == LanUdpTarget::Kind::kUnicast ? FormatIpv4(destination.sin_addr) : std::string();

        // Choose a MessageID that cannot collide with another in-flight ACK
        // wait; Go only keeps targetIP+messageID in a sync.Map.
        auto waiter = std::make_shared<AckWaiter>();
        std::string key;
        std::string messageId;
        {
            std::lock_guard<std::mutex> lock(ackMutex);
            do
            {
                messageId = duwi::GenerateUdpMessageId();
                key       = MakeAckKey(targetIp, messageId);
            } while (pendingAcks.find(key) != pendingAcks.end());
            pendingAcks.emplace(key, waiter);
        }
        result.messageId = messageId;

        duwi::Bytes frame;
        if (!BuildEncryptedFrame(json, true, messageId, frame, result))
        {
            EraseAckWaiter(key, waiter);
            return result;
        }
        if (!SendFrameBytes(frame, target, result))
        {
            EraseAckWaiter(key, waiter);
            return result;
        }

        const auto start    = SteadyClock::now();
        const auto deadline = start + ackOptions.timeout;
        auto nextRetry      = start + ackOptions.retryInterval;
        int attempts        = result.attempts;

        for (;;)
        {
            std::unique_lock<std::mutex> lock(ackMutex);
            if (waiter->acked)
            {
                lock.unlock();
                result.ok    = true;
                result.error = LanUdpSendError::kNone;
                result.detail.clear();
                return result;
            }
            if (stopRequested.load())
            {
                const auto found = pendingAcks.find(key);
                if (found != pendingAcks.end() && found->second == waiter)
                {
                    pendingAcks.erase(found);
                }
                lock.unlock();
                SetSendError(result, LanUdpSendError::kStopped, "LAN UDP service stopped while waiting for the ACK");
                return result;
            }
            if (!running.load())
            {
                const auto found = pendingAcks.find(key);
                if (found != pendingAcks.end() && found->second == waiter)
                {
                    pendingAcks.erase(found);
                }
                lock.unlock();
                SetSendError(result, LanUdpSendError::kNotRunning, "the LAN UDP receive loop stopped while waiting for the ACK");
                return result;
            }

            auto now = SteadyClock::now();
            if (now >= deadline)
            {
                const auto found = pendingAcks.find(key);
                if (found != pendingAcks.end() && found->second == waiter)
                {
                    pendingAcks.erase(found);
                }
                ackTimeouts.fetch_add(1);
                lock.unlock();
                SetSendError(result, LanUdpSendError::kAckTimeout,
                             "no matching ACK for message " + messageId + " after " + std::to_string(attempts) + " attempt(s)");
                return result;
            }

            auto wakeAt = deadline;
            if (attempts < ackOptions.maxAttempts && nextRetry < wakeAt)
            {
                wakeAt = nextRetry;
            }
            ackCv.wait_until(lock, wakeAt);
            if (waiter->acked || stopRequested.load() || !running.load())
            {
                continue;
            }
            now = SteadyClock::now();
            if (now >= deadline || attempts >= ackOptions.maxAttempts || now < nextRetry)
            {
                continue;
            }
            lock.unlock();

            // Go resends the identical frame (same MessageID) every 300 ms.
            if (!SendFrameBytes(frame, target, result))
            {
                EraseAckWaiter(key, waiter);
                if (stopRequested.load())
                {
                    SetSendError(result, LanUdpSendError::kStopped, "LAN UDP service stopped while waiting for the ACK");
                }
                return result;
            }
            ackResends.fetch_add(1);
            attempts  = result.attempts;
            nextRetry = SteadyClock::now() + ackOptions.retryInterval;
        }
    }

    LanUdpSendResult SendAck(std::string_view messageId, std::string_view address, std::uint16_t port)
    {
        LanUdpSendResult result;
        if (!running.load())
        {
            SetSendError(result, LanUdpSendError::kNotRunning, "LAN UDP service is not running");
            return result;
        }
        if (messageId.empty())
        {
            SetSendError(result, LanUdpSendError::kInvalidArgument, "SendAck requires a 4-hex MessageID");
            return result;
        }

        duwi::UdpPackage package = duwi::MakeUdpReplyPackage(options.sendDeviceId, messageId);
        result.messageId         = package.messageId;
        duwi::Bytes frame;
        std::string serializeError;
        if (!duwi::SerializeUdpPackage(package, frame, &serializeError))
        {
            SetSendError(result, LanUdpSendError::kEncodeFailed, "UDP frame serialization failed: " + serializeError);
            return result;
        }
        std::string addressCopy(address);
        SendFrameBytes(frame, LanUdpTarget::Unicast(std::move(addressCopy), port), result);
        return result;
    }

    LanUdpSendResult SendHeartbeat(const LanUdpTarget & target)
    {
        LanUdpSendResult result;
        if (!running.load())
        {
            SetSendError(result, LanUdpSendError::kNotRunning, "LAN UDP service is not running");
            return result;
        }
        duwi::UdpPackage package = duwi::MakeUdpHeartbeatPackage(options.sendDeviceId);
        package.messageId        = duwi::GenerateUdpMessageId();
        result.messageId         = package.messageId;
        duwi::Bytes frame;
        std::string serializeError;
        if (!duwi::SerializeUdpPackage(package, frame, &serializeError))
        {
            SetSendError(result, LanUdpSendError::kEncodeFailed, "UDP frame serialization failed: " + serializeError);
            return result;
        }
        SendFrameBytes(frame, target, result);
        return result;
    }

    LanUdpSendResult SendPackage(const duwi::UdpPackage & package, const LanUdpTarget & target)
    {
        LanUdpSendResult result;
        if (!running.load())
        {
            SetSendError(result, LanUdpSendError::kNotRunning, "LAN UDP service is not running");
            return result;
        }
        duwi::UdpPackage copy = package;
        if (copy.messageId.empty())
        {
            copy.messageId = duwi::GenerateUdpMessageId();
        }
        result.messageId = copy.messageId;
        duwi::Bytes frame;
        std::string serializeError;
        if (!duwi::SerializeUdpPackage(copy, frame, &serializeError))
        {
            SetSendError(result, LanUdpSendError::kEncodeFailed, "UDP frame serialization failed: " + serializeError);
            return result;
        }
        SendFrameBytes(frame, target, result);
        return result;
    }

    LanUdpStats Snapshot() const noexcept
    {
        LanUdpStats stats;
        stats.datagramsReceived  = datagramsReceived.load();
        stats.bytesReceived      = bytesReceived.load();
        stats.framesParsed       = framesParsed.load();
        stats.malformedFrames    = malformedFrames.load();
        stats.emptyPayloadFrames = emptyPayloadFrames.load();
        stats.framesDelivered    = framesDelivered.load();
        stats.framesMissingKey   = framesMissingKey.load();
        stats.decryptFailures    = decryptFailures.load();
        stats.jsonParseFailures  = jsonParseFailures.load();
        stats.plaintextFrames    = plaintextFrames.load();
        stats.sendAttempts       = sendAttempts.load();
        stats.sendFailures       = sendFailures.load();
        stats.bytesSent          = bytesSent.load();
        stats.ackResends         = ackResends.load();
        stats.acksMatched        = acksMatched.load();
        stats.ackTimeouts        = ackTimeouts.load();
        stats.receiveErrors      = receiveErrors.load();
        stats.pollErrors         = pollErrors.load();
        return stats;
    }
};

LanUdpService::LanUdpService(LanUdpServiceOptions options) : mImpl(std::make_unique<Impl>(std::move(options))) {}

LanUdpService::~LanUdpService() = default;

bool LanUdpService::Start()
{
    return mImpl->Start();
}

void LanUdpService::Stop()
{
    mImpl->Stop();
}

bool LanUdpService::IsRunning() const noexcept
{
    return mImpl->running.load();
}

std::uint16_t LanUdpService::BoundPort() const noexcept
{
    return mImpl->boundPort.load();
}

std::string LanUdpService::LastError() const
{
    return mImpl->LastError();
}

LanUdpStats LanUdpService::Stats() const noexcept
{
    return mImpl->Snapshot();
}

LanUdpSendResult LanUdpService::SendJson(const duwi::JsonValue & json, bool requestAck)
{
    return mImpl->SendJson(json, LanUdpTarget::Multicast(), requestAck);
}

LanUdpSendResult LanUdpService::SendJson(const duwi::JsonValue & json, const LanUdpTarget & target, bool requestAck)
{
    return mImpl->SendJson(json, target, requestAck);
}

LanUdpSendResult LanUdpService::SendJsonWithAck(const duwi::JsonValue & json, const LanUdpTarget & target,
                                                const LanUdpAckOptions & ackOptions)
{
    return mImpl->SendJsonWithAck(json, target, ackOptions);
}

LanUdpSendResult LanUdpService::SendAck(std::string_view messageId, std::string_view address, std::uint16_t port)
{
    return mImpl->SendAck(messageId, address, port);
}

LanUdpSendResult LanUdpService::SendAck(const LanUdpEvent & event)
{
    return mImpl->SendAck(event.messageId, event.sourceAddress, event.sourcePort);
}

LanUdpSendResult LanUdpService::SendHeartbeat(const LanUdpTarget & target)
{
    return mImpl->SendHeartbeat(target);
}

LanUdpSendResult LanUdpService::SendPackage(const duwi::UdpPackage & package, const LanUdpTarget & target)
{
    return mImpl->SendPackage(package, target);
}

} // namespace dxh::host
