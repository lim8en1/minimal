// Unit tier for the async unary RPC queue (T2): a bounded job queue with one
// worker thread, standing in for the unary gRPC calls the TUI used to make on
// the loop thread (see app.cpp's frame-assembly comment and RunTui's
// teardown, where the real queue is joined right after the pump thread).
// These tests exercise only the queue's own contract -- FIFO order, bounded
// drop-oldest backlog, and a clean Stop()/~RpcQueue() -- with no gRPC, no
// AppState, no FTXUI.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "deadline.hpp"
#include "minimal/client/rpc_queue.hpp"

using minimal::client::RpcQueue;
using minimal::testing::WaitForDeadline;
using namespace std::chrono_literals;

namespace {

// A small rendezvous so a test can block a job in flight, deterministically,
// instead of racing a sleep against the worker thread.
class Gate {
public:
    void Wait() {
        std::unique_lock lk(mtx_);
        cv_.wait(lk, [this] { return open_; });
    }
    // Wait() with a bound: false when the gate stayed shut.
    bool WaitFor(std::chrono::milliseconds bound) {
        std::unique_lock lk(mtx_);
        return cv_.wait_for(lk, bound, [this] { return open_; });
    }
    void Open() {
        {
            std::lock_guard lk(mtx_);
            open_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    bool open_ = false;
};

// Opens a gate on scope exit. Declared AFTER the queue, so it runs first when
// a failed REQUIRE unwinds: the queue's destructor joins a worker parked in
// Gate::Wait, and with the gate still shut that join would never return.
struct OpenOnExit {
    Gate& gate;
    ~OpenOnExit() { gate.Open(); }
};

// The size of `ran`, read under its lock.
std::size_t SizeOf(std::mutex& mtx, const std::vector<int>& ran) {
    std::lock_guard lk(mtx);
    return ran.size();
}

}  // namespace

TEST_CASE("RpcQueue: jobs run in FIFO order") {
    RpcQueue queue;
    std::mutex mtx;
    std::vector<int> order;
    std::atomic<int> remaining{5};

    for (int i = 0; i < 5; ++i) {
        queue.Submit([&mtx, &order, &remaining, i] {
            {
                std::lock_guard lk(mtx);
                order.push_back(i);
            }
            --remaining;
        });
    }
    REQUIRE(WaitForDeadline(30s, [&remaining] { return remaining.load() == 0; }));

    std::lock_guard lk(mtx);
    REQUIRE(order == std::vector<int>{0, 1, 2, 3, 4});
}

TEST_CASE("RpcQueue: a full queue drops the OLDEST pending job, not the newest submit") {
    Gate release;
    std::mutex mtx;
    std::vector<int> ran;
    // Before the queue: the worker's job writes it until the queue joins.
    std::atomic<bool> job0_started{false};
    RpcQueue queue(/*capacity=*/2);
    const OpenOnExit open_on_exit{release};

    // Job 0 occupies the worker so jobs 1..3 pile up in the backlog while
    // capacity is exercised deterministically.
    queue.Submit([&] {
        job0_started = true;
        release.Wait();
    });
    REQUIRE(WaitForDeadline(30s, [&job0_started] { return job0_started.load(); }));

    // Backlog capacity is 2: submitting 1, 2, 3 in that order must drop 1
    // (the oldest queued, not yet running) and keep 2, 3.
    queue.Submit([&] {
        std::lock_guard lk(mtx);
        ran.push_back(1);
    });
    queue.Submit([&] {
        std::lock_guard lk(mtx);
        ran.push_back(2);
    });
    queue.Submit([&] {
        std::lock_guard lk(mtx);
        ran.push_back(3);
    });

    release.Open();
    // Drain: Stop() joins the worker after it finishes whatever it already
    // popped, but queued-and-not-yet-run jobs are discarded by Stop() (see
    // the header) -- so wait for the expected count directly instead.
    CHECK(WaitForDeadline(30s, [&] { return SizeOf(mtx, ran) >= 2; }));

    std::lock_guard lk(mtx);
    REQUIRE(ran == std::vector<int>{2, 3});
}

TEST_CASE("RpcQueue: eviction skips a must-run job and drops the oldest droppable one",
          "[rpc_queue]") {
    // A must-run job resolves a latch nothing else clears: evicting it strands
    // the latch for good. Full, the queue drops past it to the oldest job
    // that may go.
    Gate release;
    std::mutex mtx;
    std::vector<int> ran;
    // Before the queue: the worker's job writes it until the queue joins.
    std::atomic<bool> job0_started{false};
    RpcQueue queue(/*capacity=*/2);
    const OpenOnExit open_on_exit{release};
    queue.Submit([&] {
        job0_started = true;
        release.Wait();
    });
    REQUIRE(WaitForDeadline(30s, [&job0_started] { return job0_started.load(); }));

    const auto record = [&mtx, &ran](int id) {
        return [&mtx, &ran, id] {
            std::lock_guard lk(mtx);
            ran.push_back(id);
        };
    };
    REQUIRE(queue.Submit(record(1), /*must_run=*/true));
    REQUIRE(queue.Submit(record(2)));
    REQUIRE(queue.Submit(record(3)));  // full: 2 goes, not the older must-run 1

    release.Open();
    CHECK(WaitForDeadline(30s, [&] { return SizeOf(mtx, ran) >= 2; }));
    std::lock_guard lk(mtx);
    REQUIRE(ran == std::vector<int>{1, 3});
}

TEST_CASE("RpcQueue: a queue full of must-run jobs overruns its capacity rather than drop one",
          "[rpc_queue]") {
    Gate release;
    std::mutex mtx;
    std::vector<int> ran;
    // Before the queue: the worker's job writes it until the queue joins.
    std::atomic<bool> job0_started{false};
    RpcQueue queue(/*capacity=*/2);
    const OpenOnExit open_on_exit{release};
    queue.Submit([&] {
        job0_started = true;
        release.Wait();
    });
    REQUIRE(WaitForDeadline(30s, [&job0_started] { return job0_started.load(); }));

    for (int id = 1; id <= 3; ++id) {
        REQUIRE(queue.Submit(
            [&mtx, &ran, id] {
                std::lock_guard lk(mtx);
                ran.push_back(id);
            },
            /*must_run=*/true));
    }

    release.Open();
    CHECK(WaitForDeadline(30s, [&] { return SizeOf(mtx, ran) >= 3; }));
    std::lock_guard lk(mtx);
    REQUIRE(ran == std::vector<int>{1, 2, 3});  // all three, in order
}

TEST_CASE("RpcQueue: Submit after Stop() is a silent no-op") {
    RpcQueue queue;
    queue.Stop();

    std::atomic<bool> ran{false};
    queue.Submit([&] { ran = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE_FALSE(ran.load());
}

TEST_CASE("RpcQueue: a throwing job doesn't take the worker down with it") {
    // Nothing caught this before: an uncaught exception escapes the thread
    // function and calls std::terminate, killing the whole client over a
    // single bad job (ConnectSlot, a scrollback fetch, a sessionless
    // command are all real jobs running arbitrary downstream code).
    RpcQueue queue;
    std::atomic<bool> threw{false};
    std::atomic<bool> after_ran{false};

    queue.Submit([&] {
        threw = true;
        throw std::runtime_error("boom");
    });
    queue.Submit([&] { after_ran = true; });

    (void)WaitForDeadline(30s, [&after_ran] { return after_ran.load(); });
    REQUIRE(threw.load());
    // The worker survived the throw and kept processing the queue -- this
    // line is only reached at all if it did (a dead worker never runs the
    // second job, and REQUIRE above would already have failed the wait).
    REQUIRE(after_ran.load());
}

TEST_CASE("RpcQueue: destruction joins the worker without hanging") {
    std::atomic<int> completed{0};
    {
        RpcQueue queue;
        for (int i = 0; i < 3; ++i) {
            queue.Submit([&completed] { ++completed; });
        }
        // ~RpcQueue runs here; it must return (the test times out in the
        // harness otherwise) whether or not every job above finished first --
        // Stop() only guarantees the worker itself is joined.
    }
    SUCCEED("RpcQueue destructor returned");
}

TEST_CASE("RpcQueue: a second Stop() waits for the worker too", "[rpc_queue]") {
    // It returned at once when another caller had set stopping_, before that
    // caller's join -- the queue could be destroyed with a job still running.
    Gate gate;
    std::atomic<bool> running{false};
    std::atomic<bool> second_returned{false};
    std::thread first;
    std::thread second;
    {
        RpcQueue queue;
        // Unwinding from a failed REQUIRE: the gate opens, then the helpers
        // are joined (their Stop() returns), then the queue goes -- never a
        // joinable thread destroyed, nor a queue a helper still calls.
        struct JoinOnExit {
            std::thread& a;
            std::thread& b;
            ~JoinOnExit() {
                if (a.joinable()) a.join();
                if (b.joinable()) b.join();
            }
        } joined{first, second};
        OpenOnExit open{gate};
        queue.Submit([&] {
            running = true;
            gate.Wait();
        });
        REQUIRE(WaitForDeadline(2s, [&] { return running.load(); }));
        first = std::thread([&queue] { queue.Stop(); });
        // Stopping once Submit is refused: the first Stop() is in.
        REQUIRE(WaitForDeadline(2s, [&queue] { return !queue.Submit([] {}); }));
        second = std::thread([&] {
            queue.Stop();
            second_returned = true;
        });
        // With the job still held, the second Stop() has not returned.
        CHECK_FALSE(WaitForDeadline(200ms, [&] { return second_returned.load(); }));
        gate.Open();
        first.join();
        second.join();
        CHECK(second_returned.load());
    }
}

TEST_CASE("a draining queue runs every queued job on Stop, then refuses more",
          "[rpc_queue]") {
    RpcQueue queue(16, /*drain_on_stop=*/true);
    Gate gate;
    std::atomic<int> ran{0};
    REQUIRE(queue.Submit([&] {
        gate.Wait();
        ++ran;
    }));
    for (int i = 0; i < 5; ++i) REQUIRE(queue.Submit([&] { ++ran; }, /*must_run=*/true));
    std::thread opener([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        gate.Open();
    });
    queue.Stop();   // joins only after the backlog ran
    opener.join();
    CHECK(ran.load() == 6);
    CHECK_FALSE(queue.Submit([&] { ++ran; }));   // refused: stopped
    CHECK(ran.load() == 6);
}

TEST_CASE("RpcQueue: a running job sees Stopping() once Stop() begins", "[rpc_queue][regression]") {
    // The multi-page scrollback refresh checks it between pages, so a quit
    // waits out one page's deadline rather than fifty.
    RpcQueue queue;
    Gate started;
    Gate proceed;
    OpenOnExit open_proceed{proceed};
    std::atomic<bool> before{true};
    std::atomic<bool> after{false};
    queue.Submit([&] {
        before = queue.Stopping();
        started.Open();
        proceed.Wait();
        after = queue.Stopping();
    });
    REQUIRE(started.WaitFor(30s));
    std::thread stopper([&queue] { queue.Stop(); });
    CHECK(WaitForDeadline(30s, [&queue] { return queue.Stopping(); }));
    proceed.Open();
    stopper.join();
    CHECK_FALSE(before.load());
    CHECK(after.load());
}
