#pragma once

// One thread that calls `tick` every `interval()`, until stopped.
//
// `interval` is asked before every wait, so a caller whose period depends on
// runtime configuration (the session reaper's attach guard) picks up a change
// on the next cycle. Stop() wakes the wait immediately and joins; a tick in
// progress completes first. The tick runs with no lock of this class held.
//
// A throwing `tick` or `interval` is logged and the loop carries on (with the
// last good interval); it never takes the process down. An interval that is
// not positive waits kPeriodicTaskFallbackInterval instead. The task must not be
// destroyed from inside its own tick: the thread cannot join itself.

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#include "minimal/common/logger.hpp"
#include "minimal/common/policy.hpp"

namespace minimal::common {

class PeriodicTask {
public:
    PeriodicTask(std::function<std::chrono::milliseconds()> interval, std::function<void()> tick)
        : interval_(std::move(interval)), tick_(std::move(tick)), thread_([this] { Run(); }) {}
    ~PeriodicTask() {
        assert(worker_id_.load() != std::this_thread::get_id() &&
               "PeriodicTask destroyed from its own tick");
        Stop();
    }

    PeriodicTask(const PeriodicTask&) = delete;
    PeriodicTask& operator=(const PeriodicTask&) = delete;

    // Idempotent. From inside a tick it only signals; the destructor joins.
    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();
        // Not thread_.get_id(): another caller's join() below writes thread_
        // while this one reads it.
        if (worker_id_.load() == std::this_thread::get_id()) return;
        // Two callers must not both see joinable() and join the same thread.
        std::lock_guard<std::mutex> join_lock(join_mutex_);
        if (thread_.joinable()) thread_.join();
    }

private:
    void Run() {
        // Set and cleared by the worker itself, as SerialExecutor's is: the
        // id is only ever a running worker's.
        worker_id_.store(std::this_thread::get_id());
        RunLoop();
        worker_id_.store(std::thread::id{});
    }

    void RunLoop() {
        std::chrono::milliseconds interval = kPeriodicTaskFallbackInterval;
        while (true) {
            {
                // Before asking: a Stop during the tick (the tick's own
                // included) must not run interval() once more.
                std::lock_guard<std::mutex> lock(mutex_);
                if (stopping_) return;
            }
            Guarded("interval", [&] {
                // Not positive: no period at all, and waiting it would spin.
                const auto asked = interval_();
                interval = asked > std::chrono::milliseconds::zero() ? asked
                                                                     : kPeriodicTaskFallbackInterval;
            });
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait_for(lock, interval, [this] { return stopping_; });
                if (stopping_) return;
            }
            Guarded("tick", tick_);
        }
    }

    template <typename F>
    static void Guarded(const char* what, F&& f) {
        try {
            f();
        } catch (const std::exception& error) {
            DefaultLogger().warn("periodic task {} threw: {}", what, error.what());
        } catch (...) {
            DefaultLogger().warn("periodic task {} threw a non-standard exception", what);
        }
    }

    std::function<std::chrono::milliseconds()> interval_;
    std::function<void()> tick_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
    std::mutex join_mutex_;  // serializes concurrent Stop() joins
    std::atomic<std::thread::id> worker_id_;
    std::thread thread_;  // last: starts running once everything above exists
};

}  // namespace minimal::common
