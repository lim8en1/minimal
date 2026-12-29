#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "deadline.hpp"
#include "minimal/rpc/command_executor.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// Declared AFTER the pool: destroyed first, so a failed REQUIRE that unwinds
// the test still frees every blocker before ~CommandExecutor joins it, instead
// of joining a worker that spins forever.
struct ReleaseOnExit {
    std::atomic<bool>& release;
    ~ReleaseOnExit() { release = true; }
};

}  // namespace

TEST_CASE("posted tasks run", "[command_executor]") {
    std::atomic<int> ran{0};  // before the pool: it outlives the workers writing it
    rpc::CommandExecutor pool(/*threads=*/2, /*max_backlog=*/8);
    // Fewer posts than the backlog: TryPost may legally refuse when workers
    // have not drained yet, and this case is about execution, not the bound
    // (which the next case tests directly).
    for (int i = 0; i < 6; ++i) {
        REQUIRE(pool.TryPost([&ran] { ++ran; }));
    }
    REQUIRE(testing::WaitForDeadline(30s, [&] { return ran.load() >= 6; }));
    CHECK(ran.load() == 6);
}

TEST_CASE("TryPost refuses past the backlog instead of queueing unboundedly",
          "[command_executor][invariant]") {
    // The pool exists because detached per-command threads made a flood of
    // beside-turn commands an unbounded pile. Unbounding the backlog here would
    // restore exactly that, one layer down.
    //
    // `release` is declared BEFORE the pool on purpose: members are destroyed
    // in reverse order, and the pool's destructor joins a worker that may still
    // be inside the blocker's sleep-then-poll loop. The other order -- which
    // this test once had -- destroyed `release` first, and ASan caught the
    // worker reading a dead atomic on its wake-up.
    std::atomic<bool> release{false};
    std::atomic<bool> started{false};
    rpc::CommandExecutor pool(/*threads=*/1, /*max_backlog=*/2);
    ReleaseOnExit guard{release};

    // Park the only worker; nothing drains while it is blocked. Wait until it
    // has the blocker: until then the blocker itself holds a backlog slot.
    REQUIRE(pool.TryPost([&release, &started] {
        started = true;
        while (!release.load()) std::this_thread::sleep_for(1ms);
    }));
    REQUIRE(testing::WaitForDeadline(30s, [&] { return started.load(); }));

    REQUIRE(pool.TryPost([] {}));
    REQUIRE(pool.TryPost([] {}));
    CHECK_FALSE(pool.TryPost([] {}));  // backlog full: refusal, not a third slot
    CHECK_FALSE(pool.TryPost([] {}));

    release = true;
}

TEST_CASE("destruction joins a running task rather than leaking it",
          "[command_executor]") {
    // A detached thread used to outlive the service here, holding shared_ptrs
    // into registries that were being destroyed. If this join hangs or the
    // task's writes race the test's read, the lifetime contract is broken.
    std::atomic<int> ran{0};
    std::atomic<bool> started{false};
    {
        rpc::CommandExecutor pool(/*threads=*/1, /*max_backlog=*/4);
        REQUIRE(pool.TryPost([&ran, &started] {
            started = true;
            std::this_thread::sleep_for(20ms);
            ++ran;
        }));
        // Running, not merely queued: a queued task is dropped at shutdown.
        REQUIRE(testing::WaitForDeadline(30s, [&] { return started.load(); }));
    }
    CHECK(ran.load() == 1);
}

TEST_CASE("destruction drops queued tasks instead of running them",
          "[command_executor][regression]") {
    // The pool stops when its service is torn down, after the sessions and
    // plugins its commands reach: the drain ran every queued command then.
    std::atomic<int> late{0};
    std::atomic<bool> release{false};
    std::atomic<bool> started{false};
    std::thread destroyer;
    {
        auto pool = std::make_unique<rpc::CommandExecutor>(/*threads=*/1, /*max_backlog=*/100000);
        ReleaseOnExit guard{release};
        REQUIRE(pool->TryPost([&release, &started] {
            started = true;
            while (!release.load()) std::this_thread::sleep_for(1ms);
        }));
        REQUIRE(testing::WaitForDeadline(30s, [&] { return started.load(); }));
        REQUIRE(pool->TryPost([&late] { ++late; }));
        auto* raw = pool.get();
        destroyer = std::thread([pool = std::move(pool)]() mutable { pool.reset(); });
        // The destructor's first step refuses new work: once a post is
        // refused it is stopping, and the parked worker may return.
        while (raw->TryPost([&late] { ++late; })) std::this_thread::sleep_for(1ms);
        release = true;
    }
    destroyer.join();
    CHECK(late.load() == 0);
}

TEST_CASE("one key cannot hold more than its share of the pool", "[command_executor]") {
    std::atomic<bool> release{false};
    rpc::CommandExecutor pool(/*threads=*/4, /*max_backlog=*/16,
                              rpc::CommandExecutor::Options{.max_per_key = 2, .deadline = 0ms});
    ReleaseOnExit guard{release};
    const auto blocker = [&release] {
        while (!release.load()) std::this_thread::sleep_for(1ms);
    };

    CHECK(pool.TryPost(blocker, "session-a"));
    CHECK(pool.TryPost(blocker, "session-a"));
    CHECK_FALSE(pool.TryPost(blocker, "session-a"));  // a's share is used up
    CHECK(pool.TryPost(blocker, "session-b"));        // another session still gets in

    release = true;
}

TEST_CASE("a task past the deadline is answered and its worker replaced",
          "[command_executor]") {
    std::atomic<bool> release{false};
    std::atomic<bool> timed_out{false};
    std::atomic<int> later_ran{0};
    {
        rpc::CommandExecutor pool(
            /*threads=*/1, /*max_backlog=*/8,
            rpc::CommandExecutor::Options{.max_per_key = 2, .deadline = 40ms, .max_abandoned = 2});
        ReleaseOnExit guard{release};

        REQUIRE(pool.TryPost(
            [&release] {
                while (!release.load()) std::this_thread::sleep_for(1ms);
            },
            "s", [&timed_out] { timed_out = true; }));

        REQUIRE(testing::WaitForDeadline(30s, [&] { return timed_out.load(); }));

        // The only worker is stuck, yet new work still runs: it was replaced.
        REQUIRE(pool.TryPost([&later_ran] { ++later_ran; }, "s"));
        CHECK(testing::WaitForDeadline(30s, [&] { return later_ran.load() != 0; }));
        release = true;
    }
    CHECK(later_ran.load() == 1);
}

TEST_CASE("too many stuck threads make the pool refuse new work", "[command_executor]") {
    std::atomic<bool> release{false};
    std::atomic<int> timeouts{0};
    rpc::CommandExecutor pool(
        /*threads=*/1, /*max_backlog=*/8,
        rpc::CommandExecutor::Options{.max_per_key = 8, .deadline = 40ms, .max_abandoned = 1});
    ReleaseOnExit guard{release};
    const auto stuck = [&release] {
        while (!release.load()) std::this_thread::sleep_for(1ms);
    };

    REQUIRE(pool.TryPost(stuck, "s", [&timeouts] { ++timeouts; }));
    REQUIRE(testing::WaitForDeadline(30s, [&] { return timeouts.load() != 0; }));

    CHECK_FALSE(pool.TryPost([] {}, "s"));  // one thread stuck == the cap
    release = true;
}

TEST_CASE("work admitted before the cap does not grow the pool past it",
          "[command_executor]") {
    // max_abandoned bounded only admission: tasks already queued could time
    // out one after another, each spawning a replacement, so the pool grew
    // past the cap. Two stuck tasks with a cap of one: the first is
    // replaced, the second is not, and the third waits for a stuck thread
    // to come back instead of running on a third thread.
    std::atomic<bool> release{false};
    std::atomic<int> timeouts{0};
    std::atomic<int> started{0};
    std::atomic<bool> third_ran{false};
    // A deadline long enough that all three posts are admitted before the
    // first task times out, even on a slow runner: past the cap TryPost
    // refuses, which is not what this case is about.
    rpc::CommandExecutor pool(
        /*threads=*/1, /*max_backlog=*/8,
        rpc::CommandExecutor::Options{.max_per_key = 8, .deadline = 1s, .max_abandoned = 1});
    ReleaseOnExit guard{release};
    const auto stuck = [&release, &started] {
        ++started;
        while (!release.load()) std::this_thread::sleep_for(1ms);
    };
    const auto count = [&timeouts] { ++timeouts; };

    REQUIRE(pool.TryPost(stuck, "s", count));
    REQUIRE(pool.TryPost(stuck, "s", count));
    REQUIRE(pool.TryPost([&third_ran] { third_ran = true; }, "s"));

    REQUIRE(testing::WaitForDeadline(30s, [&] { return timeouts.load() >= 2; }));
    // Several watchdog ticks: an over-cap replacement would have run it.
    // (Both tasks started: a task times out only once it runs.)
    std::this_thread::sleep_for(500ms);
    CHECK(started.load() == 2);
    CHECK_FALSE(third_ran.load());

    // A stuck thread coming back rejoins the pool and drains the queue.
    release = true;
    CHECK(testing::WaitForDeadline(30s, [&] { return third_ran.load(); }));
}

TEST_CASE("a pool tolerating no stuck thread still takes work while none is stuck",
          "[command_executor]") {
    // max_abandoned 0 refused every post: 0 stuck >= a cap of 0.
    std::atomic<bool> ran{false};
    rpc::CommandExecutor pool(/*threads=*/1, /*max_backlog=*/4,
                              rpc::CommandExecutor::Options{.max_abandoned = 0});
    REQUIRE(pool.TryPost([&ran] { ran = true; }));
    CHECK(testing::WaitForDeadline(30s, [&] { return ran.load(); }));
}
