/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "duwi/MqttClient.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace dxh::duwi {

namespace {

using Clock = std::chrono::steady_clock;

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

std::string ErrnoText(int code)
{
    return std::string(std::strerror(code));
}

void SetNonBlocking(int fd)
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
    {
        (void) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

void SetCloseOnExec(int fd)
{
    (void) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
}

void SetNoSigPipe(int fd)
{
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    (void) ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#else
    (void) fd;
#endif
}

std::int64_t UnixNowMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int NsToPollMs(std::int64_t nanoseconds)
{
    if (nanoseconds <= 0)
    {
        return 0;
    }
    const std::int64_t ms = (nanoseconds + 999999) / 1000000;
    return ms > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : static_cast<int>(ms);
}

int DurationToPollMs(Clock::duration duration)
{
    return NsToPollMs(std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
}

bool AnyTopicSet(const MqttTopics & topics)
{
    return !(topics.systemServicePublish.empty() && topics.terminalPropertyPublish.empty() &&
             topics.terminalServicePublish.empty() && topics.terminalEventPublish.empty() &&
             topics.devicePropertyPublish.empty() && topics.deviceServicePublish.empty() &&
             topics.systemServiceSubscribe.empty() && topics.terminalPropertySubscribe.empty() &&
             topics.terminalServiceSubscribe.empty() && topics.devicePropertySubscribe.empty() &&
             topics.deviceServiceSubscribe.empty());
}

} // namespace

MqttClient::MqttClient(MqttClientOptions options, MqttClientCallbacks callbacks)
    : m_options(std::move(options)), m_callbacks(std::move(callbacks))
{
    m_topics = m_options.topics;
    if (!AnyTopicSet(m_topics) && !m_options.productModel.empty() && !m_options.hostSequence.empty())
    {
        m_topics = BuildMqttTopics(m_options.productModel, m_options.hostSequence);
    }

    if (!m_options.subscribeTopics.empty())
    {
        m_subscribeTopics = m_options.subscribeTopics;
    }
    else
    {
        // Same order as CloudService.subscribe() in the Go baseline.
        const std::string * candidates[] = {
            &m_topics.systemServiceSubscribe,    &m_topics.terminalPropertySubscribe,
            &m_topics.terminalServiceSubscribe,  &m_topics.devicePropertySubscribe,
            &m_topics.deviceServiceSubscribe,
        };
        for (const std::string * topic : candidates)
        {
            if (!topic->empty())
            {
                m_subscribeTopics.push_back(*topic);
            }
        }
    }

    if (::pipe(m_wakePipe) == 0)
    {
        SetNonBlocking(m_wakePipe[0]);
        SetNonBlocking(m_wakePipe[1]);
        SetCloseOnExec(m_wakePipe[0]);
        SetCloseOnExec(m_wakePipe[1]);
        m_wakePipeReady = true;
    }
    else
    {
        m_wakePipe[0] = -1;
        m_wakePipe[1] = -1;
    }
}

MqttClient::~MqttClient()
{
    Stop();
    if (m_wakePipeReady)
    {
        ::close(m_wakePipe[0]);
        ::close(m_wakePipe[1]);
        m_wakePipeReady = false;
    }
}

bool MqttClient::ValidateOptions(std::string & error) const
{
    if (m_options.host.empty())
    {
        error = "host is empty";
        return false;
    }
    if (m_options.port == 0)
    {
        error = "port is 0";
        return false;
    }
    if (m_options.maxPacketBytes < 2)
    {
        error = "maxPacketBytes must be at least 2";
        return false;
    }
    if (m_options.connectTimeout.count() <= 0)
    {
        error = "connectTimeout must be positive";
        return false;
    }
    if (m_options.writeTimeout.count() <= 0)
    {
        error = "writeTimeout must be positive";
        return false;
    }
    if (m_options.keepAliveSeconds > 0 && m_options.pingTimeout.count() <= 0)
    {
        error = "pingTimeout must be positive when keepalive is enabled";
        return false;
    }
    if (m_options.autoReconnect)
    {
        if (m_options.reconnectMinDelay.count() <= 0)
        {
            error = "reconnectMinDelay must be positive";
            return false;
        }
        if (m_options.reconnectMaxDelay < m_options.reconnectMinDelay)
        {
            error = "reconnectMaxDelay must not be less than reconnectMinDelay";
            return false;
        }
    }
    if (!m_wakePipeReady)
    {
        error = "failed to create the internal wake pipe";
        return false;
    }

    if (!m_options.hostSequence.empty())
    {
        if (!MqttPassword("duwi_host_probe", m_options.secretKeyHex).has_value())
        {
            error = "secretKeyHex is not valid hex for an AES-128/192/256 key";
            return false;
        }
        if (m_subscribeTopics.empty())
        {
            error = "DUWI credential mode needs productModel+hostSequence (or explicit topics/subscribeTopics)";
            return false;
        }
    }
    else
    {
        if (m_options.clientId.empty())
        {
            error = "clientId is empty and hostSequence is empty";
            return false;
        }
        if (!MqttIsValidUtf8(m_options.clientId))
        {
            error = "clientId is not valid MQTT UTF-8";
            return false;
        }
        if (!m_options.password.empty() && m_options.username.empty())
        {
            error = "password is set without a username";
            return false;
        }
        if (m_options.username.size() > kMqttMaxStringBytes || m_options.password.size() > kMqttMaxStringBytes)
        {
            error = "username/password exceeds the MQTT string limit";
            return false;
        }
    }

    for (const std::string & filter : m_subscribeTopics)
    {
        if (!MqttIsValidTopicFilter(filter))
        {
            error = "invalid subscribe topic filter: " + filter;
            return false;
        }
    }
    return true;
}

bool MqttClient::ResolveIdentity(std::string & clientId, std::optional<std::string> & username,
                                 std::optional<std::string> & password, std::string & error)
{
    username.reset();
    password.reset();

    if (!m_options.hostSequence.empty())
    {
        // The timestamp is taken at connect time, exactly like module.go's
        // connect() and onReconnecting() do for every attempt.
        const std::string milliseconds = std::to_string(UnixNowMillis());
        clientId = MqttClientId(m_options.hostSequence, milliseconds);
        username = MqttUsername(m_options.hostSequence);
        std::optional<std::string> derived = MqttPassword(clientId, m_options.secretKeyHex);
        if (!derived.has_value())
        {
            error = "MqttPassword failed: invalid secretKeyHex";
            return false;
        }
        password = std::move(derived);
        return true;
    }

    clientId = m_options.clientId;
    if (!m_options.username.empty())
    {
        username = m_options.username;
    }
    if (!m_options.password.empty())
    {
        password = m_options.password;
    }
    return true;
}

bool MqttClient::Start()
{
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    if (m_running.load())
    {
        SetLastError("already running");
        return false;
    }

    std::string error;
    if (!ValidateOptions(error))
    {
        SetLastError(error);
        return false;
    }

    if (m_thread.joinable())
    {
        // The previous worker ended by itself (failed connect without
        // auto-reconnect); reap it before starting a new one.
        m_thread.join();
    }

    DrainWakePipe();
    m_stopRequested.store(false);
    m_connected.store(false);
    m_running.store(true);
    try
    {
        m_thread = std::thread([this] { Run(); });
    }
    catch (const std::exception & exception)
    {
        m_running.store(false);
        SetLastError(std::string("cannot start the worker thread: ") + exception.what());
        return false;
    }
    return true;
}

void MqttClient::Stop()
{
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    if (!m_thread.joinable())
    {
        m_running.store(false);
        return;
    }

    m_stopRequested.store(true);
    m_waitCv.notify_all();
    WriteWakeByte();
    m_thread.join();
    m_running.store(false);
}

void MqttClient::WriteWakeByte()
{
    if (!m_wakePipeReady)
    {
        return;
    }
    const char byte = 1;
    ssize_t written;
    do
    {
        written = ::write(m_wakePipe[1], &byte, 1);
    } while (written < 0 && errno == EINTR);
}

void MqttClient::DrainWakePipe()
{
    if (!m_wakePipeReady)
    {
        return;
    }
    char buffer[64];
    for (;;)
    {
        const ssize_t n = ::read(m_wakePipe[0], buffer, sizeof(buffer));
        if (n > 0 || (n < 0 && errno == EINTR))
        {
            continue;
        }
        break;
    }
}

bool MqttClient::SleepBeforeReconnect(std::chrono::milliseconds delay)
{
    std::unique_lock<std::mutex> lock(m_waitMutex);
    return !m_waitCv.wait_for(lock, delay, [this] { return m_stopRequested.load(); });
}

int MqttClient::PollSocket(int fd, short events, int timeoutMs, short & revents)
{
    pollfd fds[2];
    fds[0].fd      = fd;
    fds[0].events  = events;
    fds[0].revents = 0;
    fds[1].fd      = m_wakePipe[0];
    fds[1].events  = POLLIN;
    fds[1].revents = 0;

    const nfds_t count = m_wakePipeReady ? 2 : 1;
    int rc;
    do
    {
        rc = ::poll(fds, count, timeoutMs);
    } while (rc < 0 && errno == EINTR);

    revents = (rc > 0) ? fds[0].revents : 0;
    return rc;
}

void MqttClient::CloseSocket()
{
    std::lock_guard<std::mutex> lock(m_sendMutex);
    m_connected.store(false);
    if (m_socketFd >= 0)
    {
        ::close(m_socketFd);
        m_socketFd = -1;
    }
}

void MqttClient::TrySendDisconnect()
{
    std::string packet;
    (void) EncodeMqttDisconnect(packet);

    std::lock_guard<std::mutex> lock(m_sendMutex);
    if (m_socketFd < 0)
    {
        return;
    }

    // Best effort, and deliberately without PollSocket(): Stop() has already
    // made the wake pipe readable, so waiting on it would spin.  The two byte
    // DISCONNECT normally fits into the socket buffer immediately.
    const Clock::time_point deadline = Clock::now() + std::min(m_options.writeTimeout, std::chrono::milliseconds(250));
    std::size_t offset = 0;
    while (offset < packet.size())
    {
        const ssize_t sent = ::send(m_socketFd, packet.data() + offset, packet.size() - offset, kSendFlags);
        if (sent > 0)
        {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && errno == EINTR)
        {
            continue;
        }
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        {
            return;
        }
        const Clock::time_point now = Clock::now();
        if (now >= deadline)
        {
            return;
        }
        pollfd fd{};
        fd.fd     = m_socketFd;
        fd.events = POLLOUT;
        const int polled = ::poll(&fd, 1, DurationToPollMs(deadline - now));
        if (polled < 0 && errno == EINTR)
        {
            continue;
        }
        if (polled <= 0)
        {
            return;
        }
    }
}

bool MqttClient::WriteAll(int fd, std::string_view data, Clock::time_point deadline, bool abortOnStop, std::string & error)
{
    std::size_t offset = 0;
    while (offset < data.size())
    {
        const ssize_t sent = ::send(fd, data.data() + offset, data.size() - offset, kSendFlags);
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
                error = "send failed: " + ErrnoText(errno);
                return false;
            }
        }

        if (abortOnStop && m_stopRequested.load())
        {
            error = "stopped by client";
            return false;
        }
        const Clock::time_point now = Clock::now();
        if (now >= deadline)
        {
            error = "write timeout";
            return false;
        }
        short revents = 0;
        const int polled = PollSocket(fd, POLLOUT, DurationToPollMs(deadline - now), revents);
        if (polled < 0)
        {
            error = "poll failed: " + ErrnoText(errno);
            return false;
        }
        if (polled == 0)
        {
            error = "write timeout";
            return false;
        }
        if (abortOnStop && m_stopRequested.load())
        {
            error = "stopped by client";
            return false;
        }
        if ((revents & (POLLOUT | POLLERR | POLLHUP)) == 0)
        {
            continue;
        }
    }
    return true;
}

bool MqttClient::SendPacket(std::string_view packet, bool requireConnected, std::string & error)
{
    std::lock_guard<std::mutex> lock(m_sendMutex);
    if (m_socketFd < 0 || (requireConnected && !m_connected.load()))
    {
        error = "not connected";
        return false;
    }

    std::string writeError;
    if (!WriteAll(m_socketFd, packet, Clock::now() + m_options.writeTimeout, true, writeError))
    {
        error = writeError;
        if (!m_stopRequested.load())
        {
            // A failed write means the connection is unusable.  Wake the
            // reader so the worker runs its disconnect path promptly.
            (void) ::shutdown(m_socketFd, SHUT_RDWR);
        }
        return false;
    }
    m_lastSendNs.store(SteadyNowNs());
    return true;
}

int MqttClient::OpenTcpConnection(std::string & error)
{
    addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const std::string service = std::to_string(m_options.port);
    addrinfo * list          = nullptr;
    const int lookup          = ::getaddrinfo(m_options.host.c_str(), service.c_str(), &hints, &list);
    if (lookup != 0)
    {
        error = "getaddrinfo(" + m_options.host + ") failed: " + ::gai_strerror(lookup);
        return -1;
    }

    const Clock::time_point deadline = Clock::now() + m_options.connectTimeout;
    std::string lastError            = "no usable address";
    int result                       = -1;

    for (addrinfo * entry = list; entry != nullptr && result < 0; entry = entry->ai_next)
    {
        if (m_stopRequested.load())
        {
            lastError = "stopped by client";
            break;
        }
        const int fd = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
        if (fd < 0)
        {
            lastError = "socket failed: " + ErrnoText(errno);
            continue;
        }
        SetNonBlocking(fd);
        SetCloseOnExec(fd);
        SetNoSigPipe(fd);

        bool connected = false;
        const int call = ::connect(fd, entry->ai_addr, entry->ai_addrlen);
        if (call == 0)
        {
            connected = true;
        }
        else if (errno == EINPROGRESS)
        {
            for (;;)
            {
                if (m_stopRequested.load())
                {
                    lastError = "stopped by client";
                    break;
                }
                const Clock::time_point now = Clock::now();
                if (now >= deadline)
                {
                    lastError = "connect timeout";
                    break;
                }
                short revents = 0;
                const int polled = PollSocket(fd, POLLOUT, DurationToPollMs(deadline - now), revents);
                if (polled < 0)
                {
                    lastError = "poll failed: " + ErrnoText(errno);
                    break;
                }
                if (polled == 0)
                {
                    continue;
                }
                if (m_stopRequested.load())
                {
                    lastError = "stopped by client";
                    break;
                }
                if ((revents & (POLLOUT | POLLERR | POLLHUP)) == 0)
                {
                    continue;
                }
                int sockError = 0;
                socklen_t sockErrorLength = sizeof(sockError);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockError, &sockErrorLength) != 0)
                {
                    lastError = "getsockopt failed: " + ErrnoText(errno);
                    break;
                }
                if (sockError == 0)
                {
                    connected = true;
                }
                else
                {
                    lastError = "connect failed: " + ErrnoText(sockError);
                }
                break;
            }
        }
        else
        {
            lastError = "connect failed: " + ErrnoText(errno);
        }

        if (connected)
        {
            result = fd;
        }
        else
        {
            if (lastError == "stopped by client")
            {
                ::close(fd);
                break;
            }
            ::close(fd);
        }
    }

    ::freeaddrinfo(list);
    if (result < 0)
    {
        error = lastError;
    }
    return result;
}

bool MqttClient::WaitForConnAck(int fd, MqttPacketDecoder & decoder, MqttConnAck & ack, std::string & error)
{
    const Clock::time_point deadline = Clock::now() + m_options.connectTimeout;
    for (;;)
    {
        MqttPacketView packet;
        while (decoder.Next(packet))
        {
            if (packet.type != MqttPacketType::ConnAck)
            {
                error = "expected CONNACK as the first server packet, got type " +
                        std::to_string(static_cast<unsigned>(packet.type));
                return false;
            }
            return ParseMqttConnAck(packet, ack, &error);
        }
        if (decoder.failed())
        {
            error = decoder.error();
            return false;
        }
        if (m_stopRequested.load())
        {
            error = "stopped by client";
            return false;
        }
        const Clock::time_point now = Clock::now();
        if (now >= deadline)
        {
            error = "timed out waiting for CONNACK";
            return false;
        }

        short revents = 0;
        const int polled = PollSocket(fd, POLLIN, DurationToPollMs(deadline - now), revents);
        if (polled < 0)
        {
            error = "poll failed: " + ErrnoText(errno);
            return false;
        }
        if (polled == 0)
        {
            continue;
        }
        if (m_stopRequested.load())
        {
            error = "stopped by client";
            return false;
        }
        if ((revents & (POLLIN | POLLHUP | POLLERR)) == 0)
        {
            continue;
        }

        char buffer[4096];
        const ssize_t received = ::recv(fd, buffer, sizeof(buffer), 0);
        if (received > 0)
        {
            if (!decoder.Feed(std::string_view(buffer, static_cast<std::size_t>(received))))
            {
                error = decoder.error();
                return false;
            }
            continue;
        }
        if (received == 0)
        {
            error = "connection closed by broker before CONNACK";
            return false;
        }
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        {
            continue;
        }
        error = "recv failed: " + ErrnoText(errno);
        return false;
    }
}

bool MqttClient::HandleSubAck(const MqttSubAck & ack, std::string & error)
{
    std::vector<std::string> topics;
    {
        std::lock_guard<std::mutex> lock(m_packetMutex);
        const auto it = m_pendingSubscribes.find(ack.packetId);
        if (it == m_pendingSubscribes.end())
        {
            error = "SUBACK for unknown packet id " + std::to_string(ack.packetId);
            return false;
        }
        topics = std::move(it->second);
        m_pendingSubscribes.erase(it);
    }
    if (topics.size() != ack.returnCodes.size())
    {
        error = "SUBACK return-code count does not match the SUBSCRIBE request";
        return false;
    }
    for (std::size_t i = 0; i < topics.size(); ++i)
    {
        if (m_callbacks.onSubscribeAck)
        {
            try
            {
                m_callbacks.onSubscribeAck(topics[i], ack.returnCodes[i]);
            }
            catch (...)
            {
                SetLastError("onSubscribeAck callback threw");
            }
        }
    }
    return true;
}

bool MqttClient::ProcessPackets(MqttPacketDecoder & decoder, bool & pingOutstanding, std::string & error)
{
    MqttPacketView packet;
    while (decoder.Next(packet))
    {
        switch (packet.type)
        {
        case MqttPacketType::Publish: {
            MqttPublish publish;
            if (!ParseMqttPublish(packet, publish, &error))
            {
                return false;
            }
            if (publish.qos == 1)
            {
                std::string acknowledgement;
                std::string encodeError;
                if (!EncodeMqttPubAck(publish.packetId, acknowledgement, &encodeError))
                {
                    error = encodeError;
                    return false;
                }
                std::string sendError;
                if (!SendPacket(acknowledgement, true, sendError))
                {
                    error = "sending PUBACK failed: " + sendError;
                    return false;
                }
            }
            if (m_callbacks.onMessage)
            {
                MqttIncomingMessage message;
                message.topic     = std::move(publish.topic);
                message.payload   = std::move(publish.payload);
                message.qos       = publish.qos;
                message.duplicate = publish.duplicate;
                message.retain    = publish.retain;
                try
                {
                    m_callbacks.onMessage(message);
                }
                catch (...)
                {
                    SetLastError("onMessage callback threw");
                }
            }
            break;
        }
        case MqttPacketType::SubAck: {
            MqttSubAck subAck;
            if (!ParseMqttSubAck(packet, subAck, &error))
            {
                return false;
            }
            if (!HandleSubAck(subAck, error))
            {
                return false;
            }
            break;
        }
        case MqttPacketType::PingResp: {
            if (!IsMqttPingResp(packet, &error))
            {
                return false;
            }
            pingOutstanding = false;
            break;
        }
        default: {
            error = "unexpected server packet type " + std::to_string(static_cast<unsigned>(packet.type));
            return false;
        }
        }
    }
    if (decoder.failed())
    {
        error = decoder.error();
        return false;
    }
    return true;
}

bool MqttClient::ConnectAndServe(std::string & error)
{
    error.clear();

    std::string clientId;
    std::optional<std::string> username;
    std::optional<std::string> password;
    if (!ResolveIdentity(clientId, username, password, error))
    {
        return false;
    }

    MqttConnectParams connectParams;
    connectParams.clientId           = clientId;
    connectParams.username           = username;
    connectParams.password           = password;
    connectParams.cleanSession       = true;
    connectParams.keepAliveSeconds   = m_options.keepAliveSeconds;

    std::string connectPacket;
    if (!EncodeMqttConnect(connectParams, connectPacket, &error))
    {
        return false;
    }

    const int fd = OpenTcpConnection(error);
    if (fd < 0)
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_socketFd = fd;
        m_lastSendNs.store(SteadyNowNs());
    }

    {
        std::string writeError;
        if (!SendPacket(connectPacket, false, writeError))
        {
            error = "sending CONNECT failed: " + writeError;
            CloseSocket();
            return false;
        }
    }

    MqttPacketDecoder decoder(m_options.maxPacketBytes);
    MqttConnAck connAck;
    if (!WaitForConnAck(fd, decoder, connAck, error))
    {
        CloseSocket();
        return false;
    }
    if (connAck.returnCode != 0)
    {
        error = "CONNACK refused the connection (return code " + std::to_string(connAck.returnCode) + ")";
        CloseSocket();
        return false;
    }

    m_connected.store(true);
    if (m_callbacks.onConnected)
    {
        try
        {
            m_callbacks.onConnected();
        }
        catch (...)
        {
            SetLastError("onConnected callback threw");
        }
    }

    bool subscribed = true;
    std::string subscribeError;
    for (const std::string & topic : m_subscribeTopics)
    {
        if (!Subscribe(topic))
        {
            subscribeError = LastError();
            subscribed     = false;
            break;
        }
    }

    bool pingOutstanding     = false;
    std::int64_t pingSentNs  = 0;
    const std::int64_t keepAliveNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::seconds(m_options.keepAliveSeconds)).count();
    const std::int64_t pingTimeoutNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(m_options.pingTimeout).count();

    if (subscribed)
    {
        // CONNACK and following packets may have arrived in one TCP segment;
        // drain whatever the decoder already holds before blocking in poll().
        if (!ProcessPackets(decoder, pingOutstanding, error))
        {
            subscribed = false;
        }
    }

    while (subscribed && !m_stopRequested.load())
    {
        const std::int64_t nowNs = SteadyNowNs();
        int waitMs               = 1000;

        if (m_options.keepAliveSeconds > 0)
        {
            if (pingOutstanding)
            {
                const std::int64_t left = pingSentNs + pingTimeoutNs - nowNs;
                if (left <= 0)
                {
                    error = "PINGRESP timeout after " + std::to_string(m_options.pingTimeout.count()) + " ms";
                    break;
                }
                waitMs = std::min(waitMs, std::max(1, NsToPollMs(left)));
            }
            else
            {
                const std::int64_t left = m_lastSendNs.load() + keepAliveNs - nowNs;
                if (left <= 0)
                {
                    std::string ping;
                    (void) EncodeMqttPingReq(ping);
                    std::string sendError;
                    if (!SendPacket(ping, true, sendError))
                    {
                        error = "sending PINGREQ failed: " + sendError;
                        break;
                    }
                    pingOutstanding = true;
                    pingSentNs      = SteadyNowNs();
                    continue;
                }
                waitMs = std::min(waitMs, std::max(1, NsToPollMs(left)));
            }
        }

        short revents = 0;
        const int polled = PollSocket(fd, POLLIN, waitMs, revents);
        if (polled < 0)
        {
            error = "poll failed: " + ErrnoText(errno);
            break;
        }
        if (m_stopRequested.load())
        {
            break;
        }
        if (polled == 0)
        {
            continue;
        }
        if ((revents & (POLLIN | POLLHUP | POLLERR)) == 0)
        {
            continue;
        }

        char buffer[4096];
        const ssize_t received = ::recv(fd, buffer, sizeof(buffer), 0);
        if (received > 0)
        {
            if (!decoder.Feed(std::string_view(buffer, static_cast<std::size_t>(received))))
            {
                error = decoder.error();
                break;
            }
            if (!ProcessPackets(decoder, pingOutstanding, error))
            {
                break;
            }
        }
        else if (received == 0)
        {
            error = "connection closed by broker";
            break;
        }
        else if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        {
            continue;
        }
        else
        {
            error = "recv failed: " + ErrnoText(errno);
            break;
        }
    }

    if (!subscribed && error.empty())
    {
        error = "SUBSCRIBE failed: " + subscribeError;
    }

    const bool stopped = m_stopRequested.load();
    if (stopped)
    {
        TrySendDisconnect();
        if (error.empty())
        {
            error = "stopped by client";
        }
    }

    CloseSocket();
    {
        std::lock_guard<std::mutex> lock(m_packetMutex);
        m_pendingSubscribes.clear();
    }

    if (m_callbacks.onDisconnected)
    {
        try
        {
            m_callbacks.onDisconnected(error);
        }
        catch (...)
        {
            SetLastError("onDisconnected callback threw");
        }
    }
    return true;
}

void MqttClient::Run()
{
    std::chrono::milliseconds delay = m_options.reconnectMinDelay;
    for (;;)
    {
        if (m_stopRequested.load())
        {
            break;
        }
        std::string error;
        const bool established = ConnectAndServe(error);
        if (m_stopRequested.load())
        {
            break;
        }

        if (!established)
        {
            SetLastError(error);
            if (!m_options.autoReconnect)
            {
                break;
            }
        }
        else
        {
            if (!error.empty())
            {
                SetLastError(error);
            }
            if (!m_options.autoReconnect)
            {
                break;
            }
            delay = m_options.reconnectMinDelay;
        }

        if (!SleepBeforeReconnect(delay))
        {
            break;
        }
        if (delay < m_options.reconnectMaxDelay)
        {
            delay *= 2;
            if (delay > m_options.reconnectMaxDelay)
            {
                delay = m_options.reconnectMaxDelay;
            }
        }
    }
    m_running.store(false);
}

bool MqttClient::Publish(std::string_view topic, std::string_view payload)
{
    if (!m_connected.load())
    {
        SetLastError("not connected");
        return false;
    }
    std::string packet;
    std::string encodeError;
    if (!EncodeMqttPublish(topic, payload, packet, &encodeError))
    {
        SetLastError(encodeError);
        return false;
    }
    std::string sendError;
    if (!SendPacket(packet, true, sendError))
    {
        SetLastError(sendError);
        return false;
    }
    return true;
}

bool MqttClient::Subscribe(std::string_view topicFilter)
{
    if (!MqttIsValidTopicFilter(topicFilter))
    {
        SetLastError("invalid topic filter");
        return false;
    }
    if (!m_connected.load())
    {
        SetLastError("not connected");
        return false;
    }

    std::uint16_t packetId = 0;
    {
        std::lock_guard<std::mutex> lock(m_packetMutex);
        for (std::uint32_t attempt = 0; attempt < 65535U; ++attempt)
        {
            const std::uint16_t candidate = m_nextPacketId;
            m_nextPacketId = (candidate == 65535U) ? static_cast<std::uint16_t>(1)
                                                   : static_cast<std::uint16_t>(candidate + 1);
            if (m_pendingSubscribes.find(candidate) == m_pendingSubscribes.end())
            {
                packetId = candidate;
                m_pendingSubscribes.emplace(candidate, std::vector<std::string>{ std::string(topicFilter) });
                break;
            }
        }
    }
    if (packetId == 0)
    {
        SetLastError("no free MQTT packet identifier (65535 subscriptions pending)");
        return false;
    }

    std::vector<std::string_view> filters;
    filters.push_back(topicFilter);
    std::string packet;
    std::string encodeError;
    bool encoded = EncodeMqttSubscribe(packetId, filters, packet, &encodeError);
    std::string sendError;
    const bool sent = encoded && SendPacket(packet, true, sendError);

    if (!encoded || !sent)
    {
        {
            // Only forget our own entry: a fast SUBACK may already have
            // removed it and the id may have been reissued afterwards.
            std::lock_guard<std::mutex> lock(m_packetMutex);
            const auto it = m_pendingSubscribes.find(packetId);
            if (it != m_pendingSubscribes.end() && it->second.size() == 1 && it->second[0] == topicFilter)
            {
                m_pendingSubscribes.erase(it);
            }
        }
        SetLastError(encoded ? sendError : encodeError);
        return false;
    }
    return true;
}

bool MqttClient::PublishDuwi(DuwiMqttPublishChannel channel, std::string_view payload)
{
    const std::string * topic = nullptr;
    switch (channel)
    {
    case DuwiMqttPublishChannel::SystemService:
        topic = &m_topics.systemServicePublish;
        break;
    case DuwiMqttPublishChannel::TerminalProperty:
        topic = &m_topics.terminalPropertyPublish;
        break;
    case DuwiMqttPublishChannel::TerminalService:
        topic = &m_topics.terminalServicePublish;
        break;
    case DuwiMqttPublishChannel::TerminalEvent:
        topic = &m_topics.terminalEventPublish;
        break;
    case DuwiMqttPublishChannel::DeviceProperty:
        topic = &m_topics.devicePropertyPublish;
        break;
    case DuwiMqttPublishChannel::DeviceService:
        topic = &m_topics.deviceServicePublish;
        break;
    }
    if (topic == nullptr || topic->empty())
    {
        SetLastError("no publish topic configured for this channel");
        return false;
    }
    return Publish(*topic, payload);
}

bool MqttClient::PublishSystem(std::string_view payload)
{
    return PublishDuwi(DuwiMqttPublishChannel::SystemService, payload);
}

bool MqttClient::PublishTerminalProperty(std::string_view payload)
{
    return PublishDuwi(DuwiMqttPublishChannel::TerminalProperty, payload);
}

bool MqttClient::PublishTerminalService(std::string_view payload)
{
    return PublishDuwi(DuwiMqttPublishChannel::TerminalService, payload);
}

bool MqttClient::PublishTerminalEvent(std::string_view payload)
{
    return PublishDuwi(DuwiMqttPublishChannel::TerminalEvent, payload);
}

bool MqttClient::PublishDeviceProperty(std::string_view payload)
{
    return PublishDuwi(DuwiMqttPublishChannel::DeviceProperty, payload);
}

bool MqttClient::PublishDeviceService(std::string_view payload)
{
    return PublishDuwi(DuwiMqttPublishChannel::DeviceService, payload);
}

std::string MqttClient::LastError() const
{
    std::lock_guard<std::mutex> lock(m_errorMutex);
    return m_lastError;
}

void MqttClient::SetLastError(std::string text)
{
    std::lock_guard<std::mutex> lock(m_errorMutex);
    m_lastError = std::move(text);
}

std::int64_t MqttClient::SteadyNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

} // namespace dxh::duwi