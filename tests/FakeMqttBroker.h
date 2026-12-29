/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Test-only minimal MQTT 3.1.1 loopback broker used by the MQTT cloud
 * service and HostRuntime MQTT tests.  It only implements what the DUWI
 * service exercises: CONNECT/CONNACK, SUBSCRIBE/SUBACK (per-topic return
 * codes, 0x80 configurable), client PUBLISH capture, broker->client QoS 0
 * PUBLISH, PINGREQ/PINGRESP and DISCONNECT.  Loopback 127.0.0.1:0 only; no
 * TLS, no QoS 1/2, no retained messages, no persistence.
 */

#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "duwi/MqttCodec.h"

namespace dxh::testutil {

struct FakeMqttConnect
{
    std::string clientId;
    std::string username;
    std::string password;
    bool hasUsername = false;
    bool hasPassword = false;
};

struct FakeMqttPublish
{
    std::string topic;
    std::string payload;
    std::uint8_t qos = 0;
};

class FakeMqttBroker
{
public:
    FakeMqttBroker() = default;
    ~FakeMqttBroker() { Stop(); }
    FakeMqttBroker(const FakeMqttBroker &)             = delete;
    FakeMqttBroker & operator=(const FakeMqttBroker &) = delete;

    bool Start()
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
        {
            return false;
        }
        const int one = 1;
        (void) ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in address{};
        address.sin_family      = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port        = 0;
        if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(fd, 16) != 0)
        {
            ::close(fd);
            return false;
        }
        socklen_t length = sizeof(address);
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) != 0)
        {
            ::close(fd);
            return false;
        }
        mListenFd = fd;
        mPort     = ntohs(address.sin_port);
        mStop.store(false);
        mThread = std::thread([this] { AcceptLoop(); });
        return true;
    }

    void Stop()
    {
        mStop.store(true);
        if (mListenFd >= 0)
        {
            (void) ::shutdown(mListenFd, SHUT_RDWR);
        }
        if (mThread.joinable())
        {
            mThread.join();
        }
        if (mListenFd >= 0)
        {
            ::close(mListenFd);
            mListenFd = -1;
        }
        int fd = mConnFd.exchange(-1);
        if (fd >= 0)
        {
            (void) ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
        }
    }

    std::uint16_t Port() const { return mPort; }

    void SetFailSubscribeTopics(std::set<std::string> topics)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mFailTopics = std::move(topics);
    }

    bool DropConnection()
    {
        const int fd = mConnFd.load();
        if (fd < 0)
        {
            return false;
        }
        (void) ::shutdown(fd, SHUT_RDWR);
        return true;
    }

    std::size_t ConnectionCount() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mConnects.size();
    }

    bool WaitForConnects(std::size_t count, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [&] { return mConnects.size() >= count; });
    }

    bool WaitForSubscribeAcks(std::size_t count, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [&] { return mSubscribeAcks.size() >= count; });
    }

    bool WaitForPublished(std::size_t count, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [&] { return mPublishes.size() >= count; });
    }

    bool WaitForSubscriptionTopics(std::size_t count, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
    {
        std::unique_lock<std::mutex> lock(mMutex);
        return mCv.wait_for(lock, timeout, [&] { return mSubscribeTopics.size() >= count; });
    }

    std::vector<FakeMqttConnect> Connects() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mConnects;
    }

    std::vector<std::string> SubscribeTopics() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mSubscribeTopics;
    }

    std::vector<FakeMqttPublish> Publishes() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mPublishes;
    }

    /// Sends one QoS 0 PUBLISH to the currently connected client.
    bool PublishToClient(std::string_view topic, std::string_view payload)
    {
        std::string packet;
        std::string error;
        if (!duwi::EncodeMqttPublish(topic, payload, packet, &error))
        {
            return false;
        }
        const int fd = mConnFd.load();
        if (fd < 0)
        {
            return false;
        }
        std::lock_guard<std::mutex> sendLock(mSendMutex);
        return WriteAll(fd, packet);
    }

private:
    struct PendingSubscribe
    {
        std::uint16_t packetId = 0;
        std::vector<std::string> topics;
    };

    static bool ReadU16(std::string_view body, std::size_t & pos, std::uint16_t & out)
    {
        if (pos + 2 > body.size())
        {
            return false;
        }
        out = static_cast<std::uint16_t>((static_cast<unsigned>(static_cast<std::uint8_t>(body[pos])) << 8) |
                                         static_cast<unsigned>(static_cast<std::uint8_t>(body[pos + 1])));
        pos += 2;
        return true;
    }

    static bool ReadString(std::string_view body, std::size_t & pos, std::string & out)
    {
        std::uint16_t length = 0;
        if (!ReadU16(body, pos, length) || pos + length > body.size())
        {
            return false;
        }
        out.assign(body.substr(pos, length));
        pos += length;
        return true;
    }

    static bool ParseConnect(std::string_view body, FakeMqttConnect & out)
    {
        std::size_t pos = 0;
        std::string protocol;
        if (!ReadString(body, pos, protocol) || body.size() - pos < 4)
        {
            return false;
        }
        const auto flags = static_cast<std::uint8_t>(body[pos + 1]);
        pos += 4;
        std::string clientId;
        if (!ReadString(body, pos, clientId))
        {
            return false;
        }
        out.clientId = clientId;
        if ((flags & 0x04u) != 0u)
        {
            std::string willTopic;
            std::string willMessage;
            if (!ReadString(body, pos, willTopic) || !ReadString(body, pos, willMessage))
            {
                return false;
            }
        }
        if ((flags & 0x80u) != 0u)
        {
            if (!ReadString(body, pos, out.username))
            {
                return false;
            }
            out.hasUsername = true;
        }
        if ((flags & 0x40u) != 0u)
        {
            if (!ReadString(body, pos, out.password))
            {
                return false;
            }
            out.hasPassword = true;
        }
        return true;
    }

    static bool ParseSubscribe(std::string_view body, PendingSubscribe & out)
    {
        std::size_t pos = 0;
        if (!ReadU16(body, pos, out.packetId) || out.packetId == 0)
        {
            return false;
        }
        while (pos < body.size())
        {
            std::string topic;
            if (!ReadString(body, pos, topic) || pos >= body.size())
            {
                return false;
            }
            ++pos; // requested QoS byte
            out.topics.push_back(std::move(topic));
        }
        return !out.topics.empty();
    }

    bool WriteAll(int fd, std::string_view data)
    {
        std::size_t sent = 0;
        while (sent < data.size())
        {
            const ssize_t result = ::send(fd, data.data() + sent, data.size() - sent, 0);
            if (result <= 0)
            {
                if (result < 0 && errno == EINTR)
                {
                    continue;
                }
                return false;
            }
            sent += static_cast<std::size_t>(result);
        }
        return true;
    }

    void AcceptLoop()
    {
        while (!mStop.load())
        {
            pollfd item{};
            item.fd      = mListenFd;
            item.events  = POLLIN;
            item.revents = 0;
            const int polled = ::poll(&item, 1, 50);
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
            if ((item.revents & POLLIN) == 0)
            {
                continue;
            }
            const int fd = ::accept(mListenFd, nullptr, nullptr);
            if (fd < 0)
            {
                continue;
            }
            mConnFd.store(fd);
            Serve(fd);
            int expected = fd;
            (void) mConnFd.compare_exchange_strong(expected, -1);
            ::close(fd);
        }
    }

    void Serve(int fd)
    {
        duwi::MqttPacketDecoder decoder;
        while (!mStop.load())
        {
            pollfd item{};
            item.fd      = fd;
            item.events  = POLLIN;
            item.revents = 0;
            const int polled = ::poll(&item, 1, 50);
            if (polled < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return;
            }
            if (polled == 0)
            {
                continue;
            }
            if ((item.revents & (POLLIN | POLLHUP | POLLERR)) == 0)
            {
                continue;
            }
            char buffer[4096];
            const ssize_t received = ::recv(fd, buffer, sizeof(buffer), 0);
            if (received <= 0)
            {
                if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                {
                    continue;
                }
                return;
            }
            if (!decoder.Feed(std::string_view(buffer, static_cast<std::size_t>(received))))
            {
                return;
            }
            duwi::MqttPacketView packet;
            while (decoder.Next(packet))
            {
                switch (packet.type)
                {
                case duwi::MqttPacketType::Connect: {
                    FakeMqttConnect record;
                    const bool ok = ParseConnect(packet.body, record);
                    {
                        std::lock_guard<std::mutex> lock(mMutex);
                        if (ok)
                        {
                            mConnects.push_back(std::move(record));
                        }
                        else
                        {
                            ++mProtocolErrors;
                        }
                    }
                    mCv.notify_all();
                    if (!WriteAll(fd, std::string_view("\x20\x02\x00\x00", 4)))
                    {
                        return;
                    }
                    break;
                }
                case duwi::MqttPacketType::Subscribe: {
                    PendingSubscribe subscribe;
                    if (!ParseSubscribe(packet.body, subscribe))
                    {
                        std::lock_guard<std::mutex> lock(mMutex);
                        ++mProtocolErrors;
                        return;
                    }
                    std::string socBody;
                    socBody.push_back(static_cast<char>((subscribe.packetId >> 8) & 0xFFu));
                    socBody.push_back(static_cast<char>(subscribe.packetId & 0xFFu));
                    {
                        std::lock_guard<std::mutex> lock(mMutex);
                        for (const std::string & topic : subscribe.topics)
                        {
                            mSubscribeTopics.push_back(topic);
                            const bool failed = mFailTopics.find(topic) != mFailTopics.end();
                            socBody.push_back(static_cast<char>(failed ? 0x80 : 0x00));
                            mSubscribeAcks.push_back({ topic, static_cast<std::uint8_t>(failed ? 0x80 : 0x00) });
                        }
                    }
                    mCv.notify_all();
                    std::string packetBytes;
                    packetBytes.push_back(static_cast<char>(0x90));
                    if (!duwi::AppendMqttRemainingLength(packetBytes, static_cast<std::uint32_t>(socBody.size())))
                    {
                        return;
                    }
                    packetBytes += socBody;
                    if (!WriteAll(fd, packetBytes))
                    {
                        return;
                    }
                    break;
                }
                case duwi::MqttPacketType::Publish: {
                    duwi::MqttPublish publish;
                    std::string error;
                    if (!duwi::ParseMqttPublish(packet, publish, &error))
                    {
                        std::lock_guard<std::mutex> lock(mMutex);
                        ++mProtocolErrors;
                        return;
                    }
                    FakeMqttPublish record;
                    record.topic   = std::move(publish.topic);
                    record.payload = std::move(publish.payload);
                    record.qos     = publish.qos;
                    {
                        std::lock_guard<std::mutex> lock(mMutex);
                        mPublishes.push_back(std::move(record));
                    }
                    mCv.notify_all();
                    break;
                }
                case duwi::MqttPacketType::PingReq: {
                    if (!WriteAll(fd, std::string_view("\xD0\x00", 2)))
                    {
                        return;
                    }
                    break;
                }
                case duwi::MqttPacketType::Disconnect:
                    return;
                default: {
                    std::lock_guard<std::mutex> lock(mMutex);
                    ++mProtocolErrors;
                    return;
                }
                }
            }
            if (decoder.failed())
            {
                return;
            }
        }
    }

    int mListenFd            = -1;
    std::uint16_t mPort      = 0;
    std::thread mThread;
    std::atomic<bool> mStop{ false };
    std::mutex mSendMutex;
    mutable std::mutex mMutex;
    std::condition_variable mCv;
    std::atomic<int> mConnFd{ -1 };
    std::set<std::string> mFailTopics;
    std::vector<FakeMqttConnect> mConnects;
    std::vector<std::string> mSubscribeTopics;
    std::vector<std::pair<std::string, std::uint8_t>> mSubscribeAcks;
    std::vector<FakeMqttPublish> mPublishes;
    std::size_t mProtocolErrors = 0;
};

} // namespace dxh::testutil
