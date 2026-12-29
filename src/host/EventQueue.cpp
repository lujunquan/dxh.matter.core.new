/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "host/EventQueue.h"

#include <exception>
#include <stdexcept>
#include <utility>

namespace dxh::host {

EventQueue::EventQueue(std::size_t capacity) : mCapacity(capacity)
{
    if (capacity == 0)
    {
        throw std::invalid_argument("EventQueue capacity must be greater than zero");
    }
}

EventQueue::~EventQueue()
{
    Stop();
}

bool EventQueue::Start()
{
    std::lock_guard<std::mutex> lock(mMutex);
    if (mRunning)
    {
        return true;
    }
    mStopRequested = false;
    mExecuting = false;
    try
    {
        mRunning = true;
        mWorker  = std::thread(&EventQueue::WorkerLoop, this);
    }
    catch (...)
    {
        mRunning = false;
        return false;
    }
    return true;
}

void EventQueue::Stop()
{
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mRunning)
        {
            return;
        }
        mStopRequested = true;
        worker = std::move(mWorker);
    }

    mWake.notify_all();
    if (worker.joinable())
    {
        worker.join();
    }

    {
        std::lock_guard<std::mutex> lock(mMutex);
        mRunning = false;
        mStopRequested = false;
        mExecuting = false;
    }
    mIdle.notify_all();
}

bool EventQueue::Post(std::function<void()> event)
{
    if (!event)
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mRunning || mStopRequested)
    {
        return false;
    }
    if (mEvents.size() >= mCapacity)
    {
        return false;
    }
    mEvents.emplace_back(std::move(event));
    mWake.notify_one();
    return true;
}

bool EventQueue::IsRunning() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mRunning;
}

std::size_t EventQueue::PendingCount() const
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mEvents.size();
}

bool EventQueue::WaitForIdle(std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(mMutex);
    return mIdle.wait_for(lock, timeout, [this] { return mEvents.empty() && !mExecuting; });
}

void EventQueue::WorkerLoop()
{
    for (;;)
    {
        std::function<void()> event;
        {
            std::unique_lock<std::mutex> lock(mMutex);
            mWake.wait(lock, [this] { return mStopRequested || !mEvents.empty(); });
            if (mEvents.empty())
            {
                if (mStopRequested)
                {
                    break;
                }
                continue;
            }
            event = std::move(mEvents.front());
            mEvents.pop_front();
            mExecuting = true;
        }

        try
        {
            event();
        }
        catch (...)
        {
            // One bad event must not kill the host loop. Errors are reported
            // by the event itself when it has logging/health context.
        }

        {
            std::lock_guard<std::mutex> lock(mMutex);
            mExecuting = false;
            if (mEvents.empty())
            {
                mIdle.notify_all();
            }
        }
    }
}

} // namespace dxh::host
