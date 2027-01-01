#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>

#include "deadline.hpp"
#include "minimal/common/periodic_task.hpp"

using minimal::common::PeriodicTask;
using namespace std::chrono_literals;

TEST_CASE("a throwing tick is logged and the task keeps ticking", "[periodic_task][invariant]") {
    std::atomic<int> ticks{0};
    PeriodicTask task([] { return 1ms; }, [&] {
        ++ticks;
        throw std::runtime_error("boom");
    });
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (ticks.load() < 3 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK(ticks.load() >= 3);
}

TEST_CASE("a tick may stop its own task", "[periodic_task]") {
    std::atomic<int> ticks{0};
    std::atomic<PeriodicTask*> self{nullptr};
    PeriodicTask task([] { return 1ms; }, [&] {
        PeriodicTask* const me = self.load();
        if (me == nullptr) return;  // ticked before the test published the pointer
        ++ticks;
        me->Stop();  // signals only; the destructor below joins
    });
    self = &task;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (ticks.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(20ms);
    CHECK(ticks.load() == 1);
}

TEST_CASE("concurrent Stops from other threads all return with the task stopped",
          "[periodic_task]") {
    // Stop() read thread_'s id while another Stop() joined it -- a data race
    // on the std::thread (the id now lives in an atomic the worker owns).
    // Here two callers race to stop and both must return; the race itself
    // is a thread-sanitizer build's to see.
    // Shared, not on this stack: a Stop that regressed into a deadlock fails
    // the bounded wait below while the stoppers still hold the task.
    auto task = std::make_shared<PeriodicTask>([] { return 1ms; }, [] {});
    auto go = std::make_shared<std::atomic<bool>>(false);
    const auto stopper = [task, go] {
        while (!go->load()) std::this_thread::yield();
        task->Stop();
        return true;
    };
    auto first = minimal::testing::RunInBackground(stopper);
    auto second = minimal::testing::RunInBackground(stopper);
    *go = true;
    REQUIRE(first.Ready());
    REQUIRE(second.Ready());
    // Get() rethrows what a Stop threw (a join raced into a system_error).
    CHECK(first.Get());
    CHECK(second.Get());
    // Idempotent: the worker is joined, nothing left to wait on -- bounded
    // all the same.
    auto again = minimal::testing::RunInBackground([task] {
        task->Stop();
        return true;
    });
    REQUIRE(again.Ready());
    CHECK(again.Get());
}

TEST_CASE("a task stopped by its tick asks its interval no more", "[periodic_task][regression]") {
    // The loop asked interval() once more before it saw the stop.
    std::atomic<int> asked{0};
    std::atomic<int> asked_at_stop{-1};
    std::atomic<PeriodicTask*> self{nullptr};
    {
        PeriodicTask task(
            [&] {
                ++asked;
                return 1ms;
            },
            [&] {
                PeriodicTask* const me = self.load();
                if (me == nullptr || asked_at_stop.load() >= 0) return;
                asked_at_stop = asked.load();
                me->Stop();
            });
        self = &task;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (asked_at_stop.load() < 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(asked_at_stop.load() >= 0);
    }  // joins: the thread has finished whatever it was going to ask
    CHECK(asked.load() == asked_at_stop.load());
}
