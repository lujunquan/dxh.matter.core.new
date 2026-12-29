/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Small single-worker FIFO event queue used by HostRuntime. It owns one
 * thread and guarantees that queued host-state mutations are executed
 * serially, so threaded network clients can post work without touching
 * host state directly.
 */

#pragma once

#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace dxh::host {

class EventQueue
{
public:
    explicit EventQueue(std::size_t capacity = 4096);
    ~EventQueue();

    EventQueue(const EventQueue &) = delete;
    EventQueue & operator=(const EventQueue &) = delete;

    /// Starts the worker. Idempotent. Returns false only if a thread could
    /// not be started.
    bool Start();

    /// Drains already-queued events, then stops and joins the worker.
    /// Calling Stop() when not running is harmless. Stop() must not be
    /// called from the worker thread itself.
    void Stop();

    /// Posts an event. Events are executed in FIFO order on the worker.
    /// Returns false when the queue is not started or is stopping.
    bool Post(std::function<void()> event);

    bool IsRunning() const;
    std::size_t PendingCount() const;
    std::size_t Capacity() const { return mCapacity; }

    /// For tests/tooling: waits until the queue has drained. Does not
    /// require the queue to be running. Returns false on timeout.
    bool WaitForIdle(std::chrono::milliseconds timeout);

private:
    void WorkerLoop();

    mutable std::mutex mMutex;
    std::condition_variable mWake;
    std::condition_variable mIdle;
    std::deque<std::function<void()>> mEvents;
    std::thread mWorker;
    bool mRunning = false;
    bool mStopRequested = false;
    bool mExecuting = false;
    std::size_t mCapacity = 4096;
};

} // namespace dxh::host
