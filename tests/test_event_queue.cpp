/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Host-only tests for the single-worker HostRuntime event queue.
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

#include "host/EventQueue.h"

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

#define CHECK(expr) Check((expr), #expr, __FILE__, __LINE__)

void TestFifoAndThreadOwnership()
{
    dxh::host::EventQueue queue;
    CHECK(!queue.IsRunning());
    CHECK(!queue.Post([] {}));

    CHECK(queue.Start());
    CHECK(queue.IsRunning());

    std::vector<int> order;
    std::atomic<bool> onOtherThread{ false };
    std::promise<void> done;
    auto future = done.get_future();
    const auto callerThread = std::this_thread::get_id();

    for (int i = 0; i < 3; ++i)
    {
        CHECK(queue.Post([&, i] {
            order.push_back(i);
            if (std::this_thread::get_id() != callerThread)
            {
                onOtherThread = true;
            }
            if (i == 2)
            {
                done.set_value();
            }
        }));
    }

    CHECK(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(queue.WaitForIdle(std::chrono::seconds(5)));
    CHECK(order == (std::vector<int>{ 0, 1, 2 }));
    CHECK(onOtherThread);

    queue.Stop();
    CHECK(!queue.IsRunning());
    CHECK(!queue.Post([] {}));
}

void TestStopDrainsAndExceptionsDoNotKillWorker()
{
    dxh::host::EventQueue queue;
    CHECK(queue.Start());

    std::atomic<bool> thrown{ false };
    std::promise<void> later;
    auto future = later.get_future();

    CHECK(queue.Post([&] { throw std::runtime_error("expected test exception"); }));
    CHECK(queue.Post([&] {
        thrown = true;
        later.set_value();
    }));
    CHECK(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(thrown);

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    std::atomic<bool> secondRan{ false };
    CHECK(queue.Post([&] {
        entered.set_value();
        releaseFuture.wait();
    }));
    CHECK(queue.Post([&] { secondRan = true; }));
    CHECK(enteredFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);

    std::thread stopper([&] { queue.Stop(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(!queue.Post([] {}));
    release.set_value();
    stopper.join();
    CHECK(secondRan);
    CHECK(!queue.IsRunning());
}

void TestRestart()
{
    dxh::host::EventQueue queue;
    CHECK(queue.Start());
    queue.Stop();
    CHECK(queue.Start());
    std::promise<void> done;
    auto future = done.get_future();
    CHECK(queue.Post([&] { done.set_value(); }));
    CHECK(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    queue.Stop();
}

void TestBoundedCapacity()
{
    dxh::host::EventQueue queue(1);
    CHECK(queue.Capacity() == 1);
    CHECK(queue.Start());

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    bool secondRan = false;
    std::promise<void> secondDone;
    auto secondDoneFuture = secondDone.get_future();

    CHECK(queue.Post([&] {
        entered.set_value();
        releaseFuture.wait();
    }));
    CHECK(enteredFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);

    // The worker is busy; one event fits in the queue, the next must be
    // rejected rather than growing without bound.
    CHECK(queue.Post([&] {
        secondRan = true;
        secondDone.set_value();
    }));
    CHECK(!queue.Post([] {}));

    release.set_value();
    CHECK(secondDoneFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(queue.WaitForIdle(std::chrono::seconds(5)));
    CHECK(secondRan);
    queue.Stop();
}

} // namespace

int main()
{
    TestFifoAndThreadOwnership();
    TestStopDrainsAndExceptionsDoNotKillWorker();
    TestRestart();
    TestBoundedCapacity();

    std::printf("%d checks, %d failure(s)\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
