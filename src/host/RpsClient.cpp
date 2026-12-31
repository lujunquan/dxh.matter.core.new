/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Implementation of the SDK-free RPS WebSocket client state machine.  See
 * host/RpsClient.h for the full contract (state machine, event semantics,
 * threading, timeout and no-reconnect policy).
 */

#include "host/RpsClient.h"

#include "platform/Log.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "duwi/Signatures.h"
#include "platform/SecureRandom.h"

namespace dxh::host {

namespace {

using SteadyClock = std::chrono::steady_clock;

/// How long a failed send waits for the reader thread to post its terminal
/// result.  A read timeout (or any reader-side failure) marks the socket
/// unusable before the reader queues its terminal frame; a heartbeat send
/// racing that state change reports "connection is closed" instead of the
/// real cause.  In practice the frame is queued immediately, so this is only
/// a scheduler-jitter budget.
constexpr std::chrono::milliseconds kReaderTerminalGrace{ 200 };

std::int64_t DefaultNowMs()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

/// The default source of the 16 random bytes of the UUID v4 clientID.
bool DefaultRandomBytes(void * data, std::size_t size, std::string * error)
{
    return platform::FillRandomBytes(data, size, error);
}

/// Go baseline: strings.Replace(message, "&excision&", "", -1).
std::string RemoveExcision(std::string_view text)
{
    constexpr std::string_view kMarker = "&excision&";
    std::string out;
    out.reserve(text.size());
    std::size_t position = 0;
    while (position < text.size())
    {
        const std::size_t hit = text.find(kMarker, position);
        if (hit == std::string_view::npos)
        {
            out.append(text.substr(position));
            break;
        }
        out.append(text.substr(position, hit - position));
        position = hit + kMarker.size();
    }
    return out;
}

/// Formats 16 bytes as a lower-case 8-4-4-4-12 UUID.  The caller sets the
/// version/variant bits (bytes[6] |= 0x40, bytes[8] |= 0x80).
std::string FormatUuid(const unsigned char bytes[16])
{
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (std::size_t i = 0; i < 16; ++i)
    {
        if (i == 4 || i == 6 || i == 8 || i == 10)
        {
            out.push_back('-');
        }
        out.push_back(kHex[bytes[i] >> 4]);
        out.push_back(kHex[bytes[i] & 0x0F]);
    }
    return out;
}

/// One received frame / terminal read result posted by ReaderLoop to the
/// run thread.  Only strings and plain values, so it is cheap to move.
struct InboundFrame
{
    enum class Kind
    {
        kText,
        kBinary,
        kClosed,
        kTimeout,
        kError,
    };

    Kind kind = Kind::kError;
    std::string text;        ///< kText/kBinary payload
    std::uint16_t closeCode = 0;
    std::string closeReason;
    std::string errorDetail; ///< kError: TransportError::ToString()
};

} // namespace

const char * RpsStateName(RpsState state) noexcept
{
    switch (state)
    {
    case RpsState::kDisconnected:
        return "disconnected";
    case RpsState::kConnecting:
        return "connecting";
    case RpsState::kLinking:
        return "linking";
    case RpsState::kBinding:
        return "binding";
    case RpsState::kBound:
        return "bound";
    }
    return "unknown";
}

const char * RpsEventTypeName(RpsEventType type) noexcept
{
    switch (type)
    {
    case RpsEventType::kConnected:
        return "connected";
    case RpsEventType::kLinkAccepted:
        return "link-accepted";
    case RpsEventType::kBound:
        return "bound";
    case RpsEventType::kDeviceValue:
        return "device-value";
    case RpsEventType::kDeviceGroupValue:
        return "device-group-value";
    case RpsEventType::kProtocolWarning:
        return "protocol-warning";
    case RpsEventType::kFailure:
        return "failure";
    case RpsEventType::kDisconnected:
        return "disconnected";
    }
    return "unknown";
}

struct RpsClient::Impl
{
    RpsClientOptions options;
    duwi::WebSocketClient socket;

    std::atomic<bool> stopRequested{ false };
    std::atomic<bool> running{ false };
    std::atomic<RpsState> state{ RpsState::kDisconnected };

    std::thread runThread;
    std::thread readerThread;

    std::mutex inboxMutex;
    std::condition_variable inboxCv;
    std::deque<InboundFrame> inbox;

    explicit Impl(RpsClientOptions value) : options(std::move(value)), socket(options.webSocketOptions) {}

    bool Start()
    {
        if (running.load())
        {
            return false;
        }
        if (options.url.empty())
        {
            DXH_LOG_ERROR("rps: start failed: url is empty");
            return false;
        }
        if (runThread.joinable())
        {
            if (runThread.get_id() == std::this_thread::get_id())
            {
                return false;
            }
            // A previous run that ended without Stop() (failure / disconnect).
            runThread.join();
        }
        {
            std::lock_guard<std::mutex> lock(inboxMutex);
            inbox.clear();
        }
        stopRequested.store(false);
        state.store(RpsState::kConnecting);
        running.store(true);
        try
        {
            runThread = std::thread(&Impl::Run, this);
        }
        catch (...)
        {
            running.store(false);
            state.store(RpsState::kDisconnected);
            DXH_LOG_ERROR("rps: start failed: could not create the run thread");
            return false;
        }
        DXH_LOG_INFO("rps: starting client url=%s", options.url.c_str());
        return true;
    }

    void Stop()
    {
        stopRequested.store(true);
        inboxCv.notify_all();
        socket.Close();

        if (runThread.joinable())
        {
            if (runThread.get_id() == std::this_thread::get_id())
            {
                // Called from the event sink: only request the stop.  Joining
                // ourselves would deadlock; the run thread unwinds after the
                // current callback returns.
                return;
            }
            runThread.join();
        }
        running.store(false);
        state.store(RpsState::kDisconnected);
        DXH_LOG_INFO("rps: stopped");
    }

    bool IsRunning() const noexcept { return running.load(); }

    bool IsBound() const noexcept { return state.load() == RpsState::kBound; }

    RpsState State() const noexcept { return state.load(); }

    void Run()
    {
        RpsEvent failure;
        bool failed = false;
        try
        {
            failed = RunConnection(failure);
        }
        catch (const std::exception & e)
        {
            failure = MakeFailure(std::string("RPS client internal error: ") + e.what());
            failed = true;
        }
        catch (...)
        {
            failure = MakeFailure("RPS client internal error");
            failed = true;
        }

        // Wake and join the receive helper; closing here also covers a failure
        // path where the reader is still blocked in ReceiveMessage().
        socket.Close();
        if (readerThread.joinable())
        {
            readerThread.join();
        }

        state.store(RpsState::kDisconnected);

        if (failed && !stopRequested.load())
        {
            const std::optional<std::string> detail = failure.detail;
            Emit(std::move(failure));
            RpsEvent disconnected;
            disconnected.type = RpsEventType::kDisconnected;
            disconnected.detail = detail;
            Emit(std::move(disconnected));
        }

        running.store(false);
    }

    /// Runs one connection attempt.  Returns false on an orderly Stop() and
    /// true with a populated |failure| event on every abnormal end.
    bool RunConnection(RpsEvent & failure)
    {
        duwi::TransportError error = socket.Connect(options.url);
        if (!error.ok())
        {
            failure = MakeFailure("websocket connect failed: " + error.ToString());
            return true;
        }
        if (stopRequested.load())
        {
            return false;
        }

        try
        {
            readerThread = std::thread(&Impl::ReaderLoop, this);
        }
        catch (const std::exception & e)
        {
            failure = MakeFailure(std::string("cannot start receive thread: ") + e.what());
            return true;
        }

        {
            RpsEvent connected;
            connected.type = RpsEventType::kConnected;
            connected.detail = "websocket connected; sending LINK";
            Emit(std::move(connected));
        }
        if (stopRequested.load())
        {
            return false;
        }

        std::string clientId;
        std::string randomError;
        if (!GenerateClientId(clientId, randomError))
        {
            failure = MakeFailure("cannot generate RPS clientID: " + randomError);
            return true;
        }

        std::int64_t nowMs = 0;
        try
        {
            nowMs = options.nowMs ? options.nowMs() : DefaultNowMs();
        }
        catch (const std::exception & e)
        {
            failure = MakeFailure(std::string("RPS time provider threw: ") + e.what());
            return true;
        }
        catch (...)
        {
            failure = MakeFailure("RPS time provider threw");
            return true;
        }

        const std::string timeText = std::to_string(nowMs);
        const std::string linkText = duwi::RpsLinkMessage(clientId, options.appKey, timeText, options.secretKey);

        state.store(RpsState::kLinking);
        error = socket.SendText(linkText);
        if (!error.ok())
        {
            if (TakeReaderTerminal(kReaderTerminalGrace, failure))
            {
                return true;
            }
            failure = MakeFailure("send LINK failed: " + error.ToString());
            return true;
        }

        const bool heartbeatEnabled = options.keepAliveInterval.count() > 0;
        SteadyClock::time_point nextKeepAlive = SteadyClock::now() + options.keepAliveInterval;

        for (;;)
        {
            if (stopRequested.load())
            {
                return false;
            }

            // Drain everything the reader has posted before waiting again.
            for (;;)
            {
                InboundFrame frame;
                {
                    std::lock_guard<std::mutex> lock(inboxMutex);
                    if (inbox.empty())
                    {
                        break;
                    }
                    frame = std::move(inbox.front());
                    inbox.pop_front();
                }
                if (HandleInbound(frame, failure))
                {
                    return true;
                }
                if (stopRequested.load())
                {
                    return false;
                }
            }

            if (heartbeatEnabled && SteadyClock::now() >= nextKeepAlive)
            {
                error = socket.SendText(duwi::kRpsKeepAliveMessage);
                if (!error.ok())
                {
                    if (TakeReaderTerminal(kReaderTerminalGrace, failure))
                    {
                        return true;
                    }
                    failure = MakeFailure("send KEEPALIVE failed: " + error.ToString());
                    return true;
                }
                // Fixed-rate ticks like Go's time.Ticker: advance from the
                // previous deadline instead of drifting by scheduling latency.
                // Skip catch-up ticks after a long pause.
                nextKeepAlive += options.keepAliveInterval;
                const SteadyClock::time_point afterSend = SteadyClock::now();
                if (nextKeepAlive <= afterSend)
                {
                    nextKeepAlive = afterSend + options.keepAliveInterval;
                }
            }

            std::unique_lock<std::mutex> lock(inboxMutex);
            if (!inbox.empty() || stopRequested.load())
            {
                continue;
            }
            if (heartbeatEnabled)
            {
                inboxCv.wait_until(lock, nextKeepAlive, [this] {
                    return !inbox.empty() || stopRequested.load();
                });
            }
            else
            {
                inboxCv.wait(lock, [this] { return !inbox.empty() || stopRequested.load(); });
            }
        }
    }

    /// Socket reader helper thread: only moves ReceiveMessage() results into
    /// the inbox.  It never touches state and never invokes user callbacks.
    void ReaderLoop()
    {
        for (;;)
        {
            duwi::WebSocketReceiveResult result = socket.ReceiveMessage();
            InboundFrame frame;
            bool terminal = false;
            switch (result.status)
            {
            case duwi::WebSocketReceiveStatus::Message:
                frame.kind = result.message.type == duwi::WebSocketMessageType::Text
                    ? InboundFrame::Kind::kText
                    : InboundFrame::Kind::kBinary;
                frame.text = std::move(result.message.data);
                break;
            case duwi::WebSocketReceiveStatus::Closed:
                frame.kind = InboundFrame::Kind::kClosed;
                frame.closeCode = result.closeCode;
                frame.closeReason = std::move(result.closeReason);
                terminal = true;
                break;
            case duwi::WebSocketReceiveStatus::Timeout:
                frame.kind = InboundFrame::Kind::kTimeout;
                frame.errorDetail = result.error.ToString();
                terminal = true;
                break;
            case duwi::WebSocketReceiveStatus::Error:
                frame.kind = InboundFrame::Kind::kError;
                frame.errorDetail = result.error.ToString();
                terminal = true;
                break;
            }
            {
                std::lock_guard<std::mutex> lock(inboxMutex);
                inbox.push_back(std::move(frame));
            }
            inboxCv.notify_all();
            if (terminal)
            {
                break;
            }
        }
    }

    /// Handles one reader result on the run thread.  Returns true when the
    /// connection must end and |failure| has been filled.
    bool HandleInbound(const InboundFrame & frame, RpsEvent & failure)
    {
        switch (frame.kind)
        {
        case InboundFrame::Kind::kText:
            return HandleText(frame.text, failure);
        case InboundFrame::Kind::kBinary:
            EmitWarning("ignored binary websocket message (RPS frames are text)", std::nullopt, std::nullopt,
                        std::nullopt, std::nullopt);
            return false;
        case InboundFrame::Kind::kClosed:
        {
            std::string detail = "websocket closed by peer";
            if (frame.closeCode != 0)
            {
                detail += " (code ";
                detail += std::to_string(frame.closeCode);
                if (!frame.closeReason.empty())
                {
                    detail += ": ";
                    detail += frame.closeReason;
                }
                detail += ')';
            }
            failure = MakeFailure(std::move(detail));
            return true;
        }
        case InboundFrame::Kind::kTimeout:
            failure = MakeFailure("websocket read timeout after " +
                                  std::to_string(options.webSocketOptions.readTimeout.count()) + " ms");
            return true;
        case InboundFrame::Kind::kError:
            failure = MakeFailure("websocket receive error: " + frame.errorDetail);
            return true;
        }
        return false;
    }

    static bool IsTerminalInbound(const InboundFrame & frame)
    {
        return frame.kind == InboundFrame::Kind::kClosed || frame.kind == InboundFrame::Kind::kTimeout ||
            frame.kind == InboundFrame::Kind::kError;
    }

    /// A send may fail because the reader thread concurrently declared the
    /// connection unusable (typically its read deadline expired) and has not
    /// queued its terminal frame yet.  Prefer that causal reader result over
    /// the derived "send ... failed" error.  Returns true with |failure|
    /// filled when a terminal reader frame arrives within |grace|.
    bool TakeReaderTerminal(std::chrono::milliseconds grace, RpsEvent & failure)
    {
        InboundFrame terminal;
        bool found = false;
        {
            std::unique_lock<std::mutex> lock(inboxMutex);
            found = inboxCv.wait_for(lock, grace, [this] {
                for (const InboundFrame & frame : inbox)
                {
                    if (IsTerminalInbound(frame))
                    {
                        return true;
                    }
                }
                return false;
            });
            if (found)
            {
                while (!inbox.empty())
                {
                    InboundFrame frame = std::move(inbox.front());
                    inbox.pop_front();
                    if (IsTerminalInbound(frame))
                    {
                        terminal = std::move(frame);
                        break;
                    }
                }
            }
        }
        if (!found || !IsTerminalInbound(terminal))
        {
            return false;
        }
        return HandleInbound(terminal, failure);
    }

    /// Parses and dispatches one text frame.  Returns true when the connection
    /// must end and |failure| has been filled.
    bool HandleText(const std::string & text, RpsEvent & failure)
    {
        if (text == duwi::kRpsKeepAliveMessage)
        {
            return false; // exact "KEEPALIVE" text; read deadline was re-armed
        }

        const std::string cleaned = RemoveExcision(text);
        std::string parseError;
        const std::optional<duwi::JsonValue> parsed = duwi::JsonValue::Parse(cleaned, &parseError);
        if (!parsed)
        {
            EmitWarning("invalid JSON: " + parseError, std::nullopt, std::nullopt, std::nullopt, text);
            return false;
        }
        if (!parsed->IsObject())
        {
            EmitWarning("RPS message is not a JSON object", std::nullopt, std::nullopt, std::nullopt, text);
            return false;
        }

        const duwi::JsonValue * namespaceValue = parsed->Find("namespace");
        if (namespaceValue == nullptr || !namespaceValue->IsString())
        {
            EmitWarning("RPS message has no string namespace", std::nullopt, std::nullopt, std::nullopt, text);
            return false;
        }
        const std::string nameSpace = namespaceValue->AsString();

        const duwi::JsonValue * resultValue = parsed->Find("result");
        const duwi::JsonValue * codeValue = nullptr;
        const duwi::JsonValue * msgValue = nullptr;
        if (resultValue != nullptr && !resultValue->IsNull())
        {
            if (!resultValue->IsObject())
            {
                // Go: json.Unmarshal into the result struct fails, the error is
                // logged and the receive loop continues with the same state.
                EmitWarning("RPS message result is not a JSON object", nameSpace, std::nullopt, std::nullopt, text);
                return false;
            }
            codeValue = resultValue->Find("code");
            msgValue = resultValue->Find("msg");
        }

        std::optional<std::string> code;
        if (codeValue != nullptr && !codeValue->IsNull())
        {
            if (!codeValue->IsString())
            {
                // Go: a non-string/bool/number code is a json.Unmarshal type
                // error (same non-fatal "log and continue" treatment).
                EmitWarning("RPS message result.code is not a JSON string", nameSpace, std::nullopt, std::nullopt, text);
                return false;
            }
            code = codeValue->AsString();
        }
        std::optional<duwi::JsonValue> msg;
        if (msgValue != nullptr)
        {
            msg = *msgValue;
        }

        const RpsState current = state.load();

        if (nameSpace == "Duwi.RPS.Link")
        {
            if (current != RpsState::kLinking)
            {
                EmitWarning("unexpected Duwi.RPS.Link response in state " + std::string(RpsStateName(current)),
                            nameSpace, code, msg, text);
                return false;
            }
            if (!code || *code != "success")
            {
                failure = MakeFailure("Duwi.RPS.Link failed", nameSpace, code, msg, text);
                return true;
            }

            {
                RpsEvent accepted;
                accepted.type = RpsEventType::kLinkAccepted;
                accepted.nameSpace = nameSpace;
                accepted.code = code;
                accepted.msg = msg;
                Emit(std::move(accepted));
            }
            if (stopRequested.load())
            {
                return false;
            }

            RpsBindCredentials credentials;
            std::string credentialDetail;
            if (!ResolveBindCredentials(credentials, credentialDetail))
            {
                failure = MakeFailure("cannot send BIND: " + credentialDetail, nameSpace, code, msg, text);
                return true;
            }

            const std::string bindText = duwi::RpsBindMessage(credentials.accessToken, credentials.houseNo);
            state.store(RpsState::kBinding);
            const duwi::TransportError sendError = socket.SendText(bindText);
            if (!sendError.ok())
            {
                if (TakeReaderTerminal(kReaderTerminalGrace, failure))
                {
                    return true;
                }
                failure = MakeFailure("send BIND failed: " + sendError.ToString(), nameSpace, code, msg, text);
                return true;
            }
            return false;
        }

        if (nameSpace == "Duwi.RPS.Bind")
        {
            if (current != RpsState::kBinding)
            {
                EmitWarning("unexpected Duwi.RPS.Bind response in state " + std::string(RpsStateName(current)),
                            nameSpace, code, msg, text);
                return false;
            }
            if (!code || *code != "success")
            {
                failure = MakeFailure("Duwi.RPS.Bind failed", nameSpace, code, msg, text);
                return true;
            }

            state.store(RpsState::kBound);
            RpsEvent bound;
            bound.type = RpsEventType::kBound;
            bound.nameSpace = nameSpace;
            bound.code = code;
            bound.msg = msg;
            Emit(std::move(bound));
            return false;
        }

        if (nameSpace == "Duwi.RPS.DeviceValue" || nameSpace == "Duwi.RPS.DeviceGroupValue")
        {
            const bool isGroup = nameSpace == "Duwi.RPS.DeviceGroupValue";
            if (current != RpsState::kBound)
            {
                EmitWarning("ignored " + nameSpace + " in state " + std::string(RpsStateName(current)) +
                                " (not bound)",
                            nameSpace, code, msg, text);
                return false;
            }
            if (!code || *code != "success")
            {
                EmitWarning("ignored " + nameSpace + " with non-success code", nameSpace, code, msg, text);
                return false;
            }
            if (!msg || msg->IsNull())
            {
                // Go baseline: result.Msg is interface{} and a missing or null
                // value is nil, so the value event is not published.
                EmitWarning("ignored " + nameSpace + ": success without a non-null msg", nameSpace, code, msg, text);
                return false;
            }

            RpsEvent value;
            value.type = isGroup ? RpsEventType::kDeviceGroupValue : RpsEventType::kDeviceValue;
            value.nameSpace = nameSpace;
            value.code = code;
            value.msg = msg;
            Emit(std::move(value));
            return false;
        }

        EmitWarning("ignored unknown namespace " + nameSpace, nameSpace, code, msg, text);
        return false;
    }

    bool ResolveBindCredentials(RpsBindCredentials & credentials, std::string & detail)
    {
        if (!options.bindCredentials)
        {
            detail = "no bind credentials provider";
            return false;
        }
        std::optional<RpsBindCredentials> value;
        try
        {
            value = options.bindCredentials();
        }
        catch (const std::exception & e)
        {
            detail = std::string("bind credentials provider threw: ") + e.what();
            return false;
        }
        catch (...)
        {
            detail = "bind credentials provider threw";
            return false;
        }
        if (!value)
        {
            detail = "bind credentials provider returned no value";
            return false;
        }
        if (value->accessToken.empty() || value->houseNo.empty())
        {
            detail = "accessToken or houseNo is empty";
            return false;
        }
        credentials = std::move(*value);
        return true;
    }

    bool GenerateClientId(std::string & clientId, std::string & error)
    {
        unsigned char bytes[16] = {};
        bool ok = false;
        try
        {
            if (options.randomBytes)
            {
                ok = options.randomBytes(bytes, sizeof(bytes), &error);
            }
            else
            {
                ok = DefaultRandomBytes(bytes, sizeof(bytes), &error);
            }
        }
        catch (const std::exception & e)
        {
            error = std::string("random source threw: ") + e.what();
            return false;
        }
        catch (...)
        {
            error = "random source threw";
            return false;
        }
        if (!ok)
        {
            if (error.empty())
            {
                error = "random source failed";
            }
            return false;
        }
        bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
        bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
        clientId = FormatUuid(bytes);
        return true;
    }

    void Emit(RpsEvent event)
    {
        if (event.type == RpsEventType::kFailure)
        {
            DXH_LOG_ERROR("rps: failure: %s", event.detail.value_or("unknown error").c_str());
        }
        else if (event.type == RpsEventType::kProtocolWarning)
        {
            DXH_LOG_WARN("rps: warning: %s", event.detail.value_or("unknown warning").c_str());
        }
        else if (event.type == RpsEventType::kConnected || event.type == RpsEventType::kLinkAccepted ||
                 event.type == RpsEventType::kBound || event.type == RpsEventType::kDisconnected)
        {
            DXH_LOG_INFO("rps: event %s", RpsEventTypeName(event.type));
        }
        if (stopRequested.load() || !options.onEvent)
        {
            return;
        }
        try
        {
            options.onEvent(event);
        }
        catch (...)
        {
            // A sink must not kill the client thread.
        }
    }

    void EmitWarning(std::string detail, std::optional<std::string> nameSpace, std::optional<std::string> code,
                     std::optional<duwi::JsonValue> msg, std::optional<std::string> raw)
    {
        RpsEvent event;
        event.type = RpsEventType::kProtocolWarning;
        event.detail = std::move(detail);
        event.nameSpace = std::move(nameSpace);
        event.code = std::move(code);
        event.msg = std::move(msg);
        event.raw = std::move(raw);
        Emit(std::move(event));
    }

    static RpsEvent MakeFailure(std::string detail, std::optional<std::string> nameSpace = std::nullopt,
                                std::optional<std::string> code = std::nullopt,
                                std::optional<duwi::JsonValue> msg = std::nullopt,
                                std::optional<std::string> raw = std::nullopt)
    {
        RpsEvent event;
        event.type = RpsEventType::kFailure;
        event.detail = std::move(detail);
        event.nameSpace = std::move(nameSpace);
        event.code = std::move(code);
        event.msg = std::move(msg);
        event.raw = std::move(raw);
        return event;
    }
};

RpsClient::RpsClient(RpsClientOptions options) : mImpl(std::make_unique<Impl>(std::move(options))) {}

RpsClient::~RpsClient()
{
    if (mImpl != nullptr)
    {
        mImpl->Stop();
    }
}

bool RpsClient::Start()
{
    return mImpl->Start();
}

void RpsClient::Stop()
{
    mImpl->Stop();
}

bool RpsClient::IsRunning() const noexcept
{
    return mImpl->IsRunning();
}

bool RpsClient::IsBound() const noexcept
{
    return mImpl->IsBound();
}

RpsState RpsClient::State() const noexcept
{
    return mImpl->State();
}

} // namespace dxh::host
