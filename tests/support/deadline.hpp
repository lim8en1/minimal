#pragma once

// Running blocking code under a hard deadline, for tests where A HANG IS THE
// FAILURE MODE UNDER TEST.
//
// std::async is unusable for this. The future it returns blocks in its
// destructor until the task completes, so a wedged worker takes the whole suite
// down with it -- and reports nothing about which invariant broke. That is
// exactly backwards for a test whose purpose is to catch a hang.
//
// So the worker runs DETACHED, and everything it touches is refcounted into the
// callable. A thread that never finishes is leaked along with whatever it
// holds. That is the honest trade: leaking a thread in an already-failing run
// costs nothing, and the alternative is a suite that stops reporting.
//
// CALLER OBLIGATION: the callable must own (by value or shared_ptr) every object
// it touches. Capturing a stack object by reference reintroduces the crash this
// design exists to avoid -- the test returns, the stack dies, the wedged thread
// keeps using it.
//
// Lives in tests/support (minimal::test_support, linked by the in-tree suites;
// neither installed nor exported) because any plugin with a blocking interface
// needs this same shape to test it.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace minimal::testing {

inline constexpr std::chrono::milliseconds kDefaultDeadline{2000};

// A result computed on a detached thread, pollable more than once so a test can
// assert "still blocked", then act, then assert "now finished".
template <typename T>
class BackgroundResult {
public:
    template <typename F>
    explicit BackgroundResult(F body) {
        auto promise = std::make_shared<std::promise<T>>();
        future_ = promise->get_future();
        // A throwing body settles the future with its exception: uncaught on
        // a detached thread it would std::terminate the whole run instead.
        std::thread([promise, body = std::move(body)]() mutable {
            try {
                promise->set_value(body());
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        }).detach();
    }

    BackgroundResult(BackgroundResult&&) noexcept = default;
    BackgroundResult& operator=(BackgroundResult&&) noexcept = default;
    BackgroundResult(const BackgroundResult&) = delete;
    BackgroundResult& operator=(const BackgroundResult&) = delete;

    bool WaitFor(std::chrono::milliseconds timeout) const {
        return future_.wait_for(timeout) == std::future_status::ready;
    }

    bool Ready() const { return WaitFor(kDefaultDeadline); }

    // Precondition: Ready()/WaitFor() returned true. Safe to call because the
    // future is shared -- an abandoned one is simply never read.
    T Get() const { return future_.get(); }

private:
    std::shared_future<T> future_;
};

template <typename F>
auto RunInBackground(F body) {
    return BackgroundResult<decltype(body())>(std::move(body));
}

// Poll `done` until it flips or the budget expires. For asserting something a
// DETACHED thread does: that thread races the test (it can be descheduled for
// seconds under a parallel ctest), so its effect must be waited for, never
// asserted synchronously after some other wait happens to return. One final
// check runs after the loop so a `done` that flipped between the last sleep
// and the deadline check is still observed.
template <typename Done>
bool WaitForDeadline(std::chrono::milliseconds budget, Done&& done,
                     std::chrono::milliseconds slice = std::chrono::milliseconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(slice);
    }
    return done();
}

// For a blocking call that has no deadline of its own, by design -- a
// streaming RPC whose turn may legitimately run for hours -- and whose test
// must still not hang the suite when a regression never ends it. Unlike
// BackgroundResult the call stays on the test's thread (its callbacks may use
// the test's stack and its assertions); the watchdog instead BREAKS the wait:
// if it is still armed after `budget`, it runs `on_expiry` once, on its own
// thread -- shut the server down, close the socket -- and the call returns
// with an error the test then fails on. fired() says it was the watchdog.
//
// Scoped: destruction disarms and joins. `on_expiry` must itself return in
// bounded time, or the join waits on it.
class Watchdog {
public:
    Watchdog(std::chrono::milliseconds budget, std::function<void()> on_expiry)
        : thread_([this, budget, on_expiry = std::move(on_expiry)] {
              std::unique_lock<std::mutex> lock(mutex_);
              if (cv_.wait_for(lock, budget, [this] { return disarmed_; })) return;
              fired_.store(true);
              lock.unlock();
              on_expiry();
          }) {}

    ~Watchdog() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            disarmed_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    bool fired() const { return fired_.load(); }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool disarmed_ = false;
    std::atomic<bool> fired_{false};
    // Last: started once every member it reads exists.
    std::thread thread_;
};

}  // namespace minimal::testing
