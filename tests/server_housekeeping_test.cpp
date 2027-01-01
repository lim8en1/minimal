// ServerHousekeeping's idle exit, and the CallGate it drains through. Every
// Tick is the test's, at a time the test names; the racy moments of the
// drain are reached through its seams (on_drain_begun / on_drain_committed),
// never by sleeping.

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include "minimal/common/server_handover.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/rpc/call_gate.hpp"
#include "minimal/rpc/server_housekeeping.hpp"
#include "minimal/testing/temp_dir.hpp"

using minimal::lifetime::PendingTasks;
using minimal::rpc::CallGate;
using minimal::rpc::ServerHousekeeping;
using namespace std::chrono_literals;

namespace {

// A housekeeping instance whose own thread never ticks during the test.
struct Harness {
    CallGate gate;
    PendingTasks tasks;
    bool holds = false;
    int exits = 0;
    int checkpoints = 0;
    // The first-client wait runs on the real clock from construction, so
    // the test's ticks count from (just before) then too.
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    ServerHousekeeping::Config Config(bool with_tasks = false) {
        ServerHousekeeping::Config config;
        config.idle_grace = 1s;
        config.gate = &gate;
        config.tasks = with_tasks ? &tasks : nullptr;
        config.first_client_wait = 30s;
        config.holds = [this] { return holds; };
        config.on_exit = [this] { ++exits; };
        config.periodic_checkpoint = [this] { ++checkpoints; };
        config.tick = std::chrono::hours(1);
        return config;
    }

    std::chrono::steady_clock::time_point At(std::chrono::milliseconds offset) const {
        return start + offset;
    }
};

bool IsDraining(const grpc::Status& status) {
    return status.error_code() == grpc::StatusCode::UNAVAILABLE &&
           status.error_details() == minimal::common::kServerDrainingDetail;
}

}  // namespace

TEST_CASE("the idle exit fires idle_grace after the server went quiet, and closes the gate",
          "[server_housekeeping]") {
    Harness h;
    ServerHousekeeping housekeeping(h.Config());
    housekeeping.Tick(h.At(0ms));
    housekeeping.Tick(h.At(900ms));
    CHECK(h.exits == 0);
    housekeeping.Tick(h.At(1100ms));
    CHECK(h.exits == 1);
    CHECK(housekeeping.exiting());
    CHECK(h.gate.state() == CallGate::State::kClosed);
    // Once: a committed exit is not committed again.
    housekeeping.Tick(h.At(5s));
    CHECK(h.exits == 1);

    // Too late for anyone: refused as draining, so a client knows to reach
    // the next server rather than report a failure.
    const auto late = h.gate.Admit();
    CHECK_FALSE(late.ok());
    CHECK(IsDraining(late.status()));
    CHECK(h.gate.refused() == 1);
}

TEST_CASE("a call in flight, an attached client or a holding session keeps the server",
          "[server_housekeeping]") {
    Harness h;
    ServerHousekeeping housekeeping(h.Config());
    {
        const auto call = h.gate.Admit();  // a client's presence, say
        REQUIRE(call.ok());
        for (int i = 0; i < 10; ++i) housekeeping.Tick(h.At(i * 1s));
        CHECK(h.exits == 0);
    }
    h.holds = true;  // a detached session still working
    housekeeping.Tick(h.At(10s));
    housekeeping.Tick(h.At(20s));
    CHECK(h.exits == 0);
    h.holds = false;
    housekeeping.Tick(h.At(21s));
    housekeeping.Tick(h.At(21900ms));
    CHECK(h.exits == 0);
    housekeeping.Tick(h.At(22100ms));
    CHECK(h.exits == 1);
}

TEST_CASE("a client returning within the grace reuses the server: any call restarts it",
          "[server_housekeeping]") {
    // Back-to-back headless runs: one ends, the next connects before the
    // grace is out -- even between two ticks, which see no call in flight.
    Harness h;
    ServerHousekeeping housekeeping(h.Config());
    housekeeping.Tick(h.At(0ms));  // quiet from here
    { const auto next_run = h.gate.Admit(); }  // came and went between ticks
    housekeeping.Tick(h.At(900ms));            // sees it: the grace restarts here
    housekeeping.Tick(h.At(1800ms));
    CHECK(h.exits == 0);
    housekeeping.Tick(h.At(2000ms));
    CHECK(h.exits == 1);
}

TEST_CASE("a pending task keeps the server alive until its handle goes",
          "[server_housekeeping][pending_tasks]") {
    Harness h;
    ServerHousekeeping housekeeping(h.Config(/*with_tasks=*/true));
    { const auto first = h.gate.Admit(); }  // the first client came
    housekeeping.Tick(h.At(0ms));
    auto work = h.tasks.Begin("test: background work");
    for (int i = 1; i <= 10; ++i) housekeeping.Tick(h.At(i * 1s));
    CHECK(h.exits == 0);
    work.reset();
    housekeeping.Tick(h.At(11s));
    housekeeping.Tick(h.At(11900ms));
    CHECK(h.exits == 0);
    housekeeping.Tick(h.At(12100ms));
    CHECK(h.exits == 1);
}

TEST_CASE("a starting server awaits its first client, and ends the wait when it calls",
          "[server_housekeeping][pending_tasks]") {
    Harness h;
    ServerHousekeeping housekeeping(h.Config(/*with_tasks=*/true));
    // Registered at construction, visible like any task.
    REQUIRE(h.tasks.Count() == 1);
    CHECK(h.tasks.Snapshot().front().name == minimal::rpc::kAwaitingFirstClientTask);
    for (int i = 0; i < 20; ++i) housekeeping.Tick(h.At(i * 1s));
    CHECK(h.exits == 0);

    { const auto first = h.gate.Admit(); }
    housekeeping.Tick(h.At(20s));
    CHECK(h.tasks.Count() == 0);
    housekeeping.Tick(h.At(21s));
    housekeeping.Tick(h.At(22100ms));
    CHECK(h.exits == 1);
}

TEST_CASE("awaiting first client times out, and the server then exits once idle",
          "[server_housekeeping][pending_tasks]") {
    Harness h;
    ServerHousekeeping housekeeping(h.Config(/*with_tasks=*/true));
    housekeeping.Tick(h.At(29s));
    CHECK(h.tasks.Count() == 1);
    CHECK(h.exits == 0);
    // The construction happened after `start`: past the wait by a margin.
    housekeeping.Tick(h.At(31s));
    CHECK(h.tasks.Count() == 0);
    CHECK(h.exits == 0);  // the grace starts now
    housekeeping.Tick(h.At(32100ms));
    CHECK(h.exits == 1);
}

TEST_CASE("a model-metadata fetch does not keep the server once its client quit",
          "[server_housekeeping][pending_tasks]") {
    // The bug: a client's start asks for a background discovery refresh,
    // the client quits at once, and the refresh -- every stale listing and
    // each listed model's metadata lookups -- held the server for as long
    // as it took, minutes on a slow catalog. It is a cache refresh: the exit
    // goes ahead, and its teardown cancels it.
    Harness h;
    ServerHousekeeping housekeeping(h.Config(/*with_tasks=*/true));
    auto refresh = h.tasks.Begin("discovery: model list refresh",
                                 minimal::lifetime::PendingTaskKind::kModelMetadata);
    { const auto quick = h.gate.Admit(); }  // the client came, asked, and quit
    housekeeping.Tick(h.At(0ms));           // sees the call: the grace starts here
    housekeeping.Tick(h.At(900ms));
    CHECK(h.exits == 0);
    housekeeping.Tick(h.At(1100ms));
    CHECK(h.exits == 1);
    CHECK(h.tasks.Count() == 1);  // still running; the teardown cancels it
}

TEST_CASE("a spawner gone before its first call ends the first-client wait",
          "[server_housekeeping][pending_tasks]") {
    // The client that started the server quit before it called (ctrl+c
    // while the server was still starting): the wait for it held the
    // server kFirstClientWait.
    Harness h;
    bool spawner_gone = false;
    auto config = h.Config(/*with_tasks=*/true);
    config.spawner_gone = [&] { return spawner_gone; };
    ServerHousekeeping housekeeping(std::move(config));
    housekeeping.Tick(h.At(0ms));
    CHECK(h.tasks.Count() == 1);  // the spawner is still on its way
    spawner_gone = true;
    housekeeping.Tick(h.At(500ms));
    CHECK(h.tasks.Count() == 0);
    CHECK(h.exits == 0);  // the grace starts now
    housekeeping.Tick(h.At(1600ms));
    CHECK(h.exits == 1);
}

TEST_CASE("a spawner that lets go once its hold is in leaves the server to the hold",
          "[server_housekeeping][pending_tasks]") {
    Harness h;
    bool spawner_gone = false;
    auto config = h.Config(/*with_tasks=*/true);
    config.spawner_gone = [&] { return spawner_gone; };
    ServerHousekeeping housekeeping(std::move(config));
    {
        const auto presence = h.gate.Admit();  // the spawner's hold
        REQUIRE(presence.ok());
        spawner_gone = true;  // its end of the pipe closes after that
        for (int i = 0; i < 10; ++i) housekeeping.Tick(h.At(i * 1s));
        CHECK(h.tasks.Count() == 0);
        CHECK(h.exits == 0);
    }
    housekeeping.Tick(h.At(10s));
    housekeeping.Tick(h.At(11100ms));
    CHECK(h.exits == 1);
}

TEST_CASE("the liveness pipe tells a spawner gone by its read end closing",
          "[server_housekeeping]") {
    int fds[2] = {-1, -1};
    REQUIRE(::pipe(fds) == 0);
    CHECK_FALSE(minimal::common::PipeReaderClosed(fds[1]));  // the spawner holds it
    ::close(fds[0]);
    CHECK(minimal::common::PipeReaderClosed(fds[1]));
    ::close(fds[1]);
}

TEST_CASE("a call arriving once the drain has begun cancels it and is served",
          "[server_housekeeping][drain]") {
    Harness h;
    auto config = h.Config();
    std::optional<CallGate::Admission> arrived;
    bool raced = false;
    config.on_drain_begun = [&] {
        CHECK(h.gate.state() == CallGate::State::kDraining);
        if (raced) return;  // the next drain is left alone
        raced = true;
        arrived.emplace(h.gate.Admit());  // reached the listener in time
    };
    ServerHousekeeping housekeeping(std::move(config));
    housekeeping.Tick(h.At(0ms));
    housekeeping.Tick(h.At(1100ms));  // the drain begins, and is cancelled
    REQUIRE(arrived);
    CHECK(arrived->ok());
    CHECK(h.exits == 0);
    CHECK(h.gate.state() == CallGate::State::kServing);

    // That client is served; once it is gone, a full grace again.
    arrived.reset();
    housekeeping.Tick(h.At(1200ms));  // sees the call: the grace restarts here
    housekeeping.Tick(h.At(2100ms));
    CHECK(h.exits == 0);
    housekeeping.Tick(h.At(2300ms));
    CHECK(h.exits == 1);
}

TEST_CASE("a call arriving once the exit committed is refused as draining",
          "[server_housekeeping][drain]") {
    Harness h;
    auto config = h.Config();
    std::optional<grpc::Status> refusal;
    config.on_drain_committed = [&] {
        const auto late = h.gate.Admit();
        refusal = late.status();
    };
    ServerHousekeeping housekeeping(std::move(config));
    housekeeping.Tick(h.At(0ms));
    housekeeping.Tick(h.At(1100ms));
    CHECK(h.exits == 1);
    REQUIRE(refusal);
    CHECK(IsDraining(*refusal));
}

TEST_CASE("a shutdown by signal during the drain keeps the spawn lock the drain took",
          "[server_housekeeping][drain]") {
    // The drain and the signal share one lock (one open file description):
    // a drain giving up must not release what the exiting server relies on
    // to keep the next one off its stores.
    minimal::testing::TempDir dir;
    const auto socket = dir.path() / "s.sock";
    minimal::common::SpawnLock lock(socket);
    Harness h;
    auto config = h.Config();
    config.take_spawn_lock = [&lock] { return lock.TryAcquire(); };
    config.release_spawn_lock = [&lock] { lock.Release(); };
    config.on_drain_begun = [&] {
        CHECK(lock.HoldUntilExit());  // the signal watcher, mid-drain
        h.gate.Close();               // ... and its RequestShutdown
    };
    ServerHousekeeping housekeeping(std::move(config));
    housekeeping.Tick(h.At(0ms));
    housekeeping.Tick(h.At(1100ms));
    CHECK(h.exits == 0);  // the drain did not commit: the signal owns the exit
    minimal::common::SpawnLock other(socket);
    CHECK_FALSE(other.TryAcquire());
}

TEST_CASE("a shutdown by signal waits, boundedly, for a client holding the spawn lock",
          "[server_housekeeping][drain]") {
    // The signal path takes the lock before its gate closes, as the idle
    // exit does: a client mid-probe lets go within a handshake, and the
    // exiting server then keeps it until it is gone. A client that never
    // lets go does not hang the shutdown.
    minimal::testing::TempDir dir;
    const auto socket = dir.path() / "s.sock";
    minimal::common::SpawnLock exiting(socket);

    SECTION("a client letting go hands the lock over") {
        auto client = std::make_shared<minimal::common::SpawnLock>(socket);
        REQUIRE(client->TryAcquire());
        std::thread release([client] {
            std::this_thread::sleep_for(100ms);
            client->Release();
        });
        CHECK(exiting.HoldUntilExit(std::chrono::steady_clock::now() + 60s, 10ms));
        release.join();
        exiting.Release();  // latched: a no-op
        minimal::common::SpawnLock next(socket);
        CHECK_FALSE(next.TryAcquire());
    }
    SECTION("a client that keeps it is waited for only until the deadline") {
        minimal::common::SpawnLock client(socket);
        REQUIRE(client.TryAcquire());
        const auto started = std::chrono::steady_clock::now();
        CHECK_FALSE(exiting.HoldUntilExit(started + 100ms, 10ms));
        CHECK(std::chrono::steady_clock::now() - started >= 100ms);
    }
}

TEST_CASE("a spawn lock taken but never let go is refused at construction",
          "[server_housekeeping][drain]") {
    Harness h;
    auto take_only = h.Config();
    take_only.take_spawn_lock = [] { return true; };
    CHECK_THROWS_AS(ServerHousekeeping(std::move(take_only)), std::invalid_argument);
    auto release_only = h.Config();
    release_only.release_spawn_lock = [] {};
    CHECK_THROWS_AS(ServerHousekeeping(std::move(release_only)), std::invalid_argument);
}

TEST_CASE("once the exit committed, a tick does nothing", "[server_housekeeping]") {
    Harness h;
    ServerHousekeeping housekeeping(h.Config());
    housekeeping.Tick(h.At(0ms));
    const int checkpoints = h.checkpoints;
    housekeeping.Tick(h.At(1100ms));  // commits: no checkpoint after it either
    REQUIRE(housekeeping.exiting());
    CHECK(h.checkpoints == checkpoints);
    housekeeping.Tick(h.At(2s));
    housekeeping.Tick(h.At(3s));
    CHECK(h.checkpoints == checkpoints);
    CHECK(h.exits == 1);
}

TEST_CASE("a committed exit runs on_exit even when on_drain_committed throws",
          "[server_housekeeping][drain]") {
    // The gate is closed by then: without on_exit the server would refuse
    // every call and never go. The throw is not swallowed -- a test's failed
    // assertion in the seam must reach the test -- only deferred.
    Harness h;
    auto config = h.Config();
    config.on_drain_committed = [] { throw std::runtime_error("seam failed"); };
    ServerHousekeeping housekeeping(std::move(config));
    housekeeping.Tick(h.At(0ms));
    CHECK_THROWS_AS(housekeeping.Tick(h.At(1100ms)), std::runtime_error);
    CHECK(h.gate.state() == CallGate::State::kClosed);
    CHECK(h.exits == 1);
}

TEST_CASE("an on_exit that throws is asked again on the next tick",
          "[server_housekeeping][drain]") {
    Harness h;
    auto config = h.Config();
    int attempts = 0;
    config.on_exit = [&] {
        if (++attempts == 1) throw std::runtime_error("shutdown request failed");
        ++h.exits;
    };
    ServerHousekeeping housekeeping(std::move(config));
    housekeeping.Tick(h.At(0ms));
    housekeeping.Tick(h.At(1100ms));
    REQUIRE(housekeeping.exiting());
    CHECK(h.exits == 0);
    housekeeping.Tick(h.At(1350ms));
    CHECK(h.exits == 1);
    housekeeping.Tick(h.At(1600ms));  // asked once it went through, not again
    CHECK(attempts == 2);
}

TEST_CASE("a throw before the drain commits gives it up: gate serving, spawn lock let go",
          "[server_housekeeping][drain]") {
    // Left draining, no later idle exit could begin; left holding the lock,
    // no client could reach or start a server while this one serves on.
    minimal::testing::TempDir dir;
    const auto socket = dir.path() / "s.sock";
    minimal::common::SpawnLock lock(socket);
    Harness h;
    auto config = h.Config();
    config.take_spawn_lock = [&lock] { return lock.TryAcquire(); };
    config.release_spawn_lock = [&lock] { lock.Release(); };
    bool holds_throws = false;
    config.holds = [&] {
        if (holds_throws) throw std::runtime_error("holds failed");
        return false;
    };

    SECTION("still_idle, under the gate's lock") {
        // `holds` answers the idle check, and throws only in the commit.
        config.on_drain_begun = [&] { holds_throws = true; };
    }
    SECTION("the drain-begun seam") {
        config.on_drain_begun = [] { throw std::runtime_error("seam failed"); };
    }
    SECTION("taking the spawn lock") {
        config.take_spawn_lock = []() -> bool { throw std::runtime_error("lock failed"); };
    }
    ServerHousekeeping housekeeping(std::move(config));
    housekeeping.Tick(h.At(0ms));
    CHECK_THROWS_AS(housekeeping.Tick(h.At(1100ms)), std::runtime_error);
    CHECK_FALSE(housekeeping.exiting());
    CHECK(h.exits == 0);
    CHECK(h.gate.state() == CallGate::State::kServing);
    minimal::common::SpawnLock other(socket);
    CHECK(other.TryAcquire());
    other.Release();
    // ... so a later drain can begin.
    CHECK(h.gate.BeginDrain(h.gate.admitted()));
    h.gate.AbortDrain();
}

TEST_CASE("a throwing still_idle leaves the gate serving, not stuck draining",
          "[server_housekeeping][drain]") {
    CallGate gate;
    REQUIRE(gate.BeginDrain(gate.admitted()));
    CHECK_THROWS(gate.CommitDrain([]() -> bool { throw std::runtime_error("holds failed"); }));
    CHECK(gate.state() == CallGate::State::kServing);
    // ... so the next idle exit can begin.
    CHECK(gate.BeginDrain(gate.admitted()));
}

TEST_CASE("something that starts to hold during the drain stops the commit",
          "[server_housekeeping][drain]") {
    Harness h;
    auto config = h.Config(/*with_tasks=*/true);
    std::unique_ptr<minimal::lifetime::PendingTask> late_task;
    config.on_drain_begun = [&] {
        if (!late_task) late_task = h.tasks.Begin("test: begun mid-drain");
    };
    ServerHousekeeping housekeeping(std::move(config));
    { const auto first = h.gate.Admit(); }
    housekeeping.Tick(h.At(0ms));    // the first client ends the wait
    housekeeping.Tick(h.At(100ms));  // quiet from here
    housekeeping.Tick(h.At(1200ms));
    CHECK(h.exits == 0);
    CHECK(h.gate.state() == CallGate::State::kServing);
}

TEST_CASE("idle_grace 0 never exits, and the checkpoint runs every tick",
          "[server_housekeeping]") {
    Harness h;
    auto config = h.Config(/*with_tasks=*/true);
    config.idle_grace = 0ms;
    ServerHousekeeping housekeeping(std::move(config));
    // A daemon has no first client to wait for.
    CHECK(h.tasks.Count() == 0);
    for (int i = 0; i < 5; ++i) housekeeping.Tick(h.At(i * 10s));
    CHECK(h.exits == 0);
    CHECK(h.checkpoints == 5);
}

TEST_CASE("the gate counts admitted calls in flight", "[server_housekeeping][drain]") {
    CallGate gate;
    {
        const auto admission = gate.Admit();
        CHECK(gate.in_flight() == 1);
        CHECK_FALSE(gate.BeginDrain(gate.admitted()));  // never with a call in flight
    }
    CHECK(gate.in_flight() == 0);
    CHECK(gate.admitted() == 1);
    // No drain after a call that came and went since the caller last looked.
    const auto seen = gate.admitted();
    { const auto brief = gate.Admit(); }
    CHECK_FALSE(gate.BeginDrain(seen));
    // A drain that gives up on its own returns to serving.
    REQUIRE(gate.BeginDrain(gate.admitted()));
    gate.AbortDrain();
    CHECK(gate.state() == CallGate::State::kServing);
    // Close is final, whatever the state, and wakes a waiter.
    std::atomic<bool> woke{false};
    std::thread waiter([&gate, &woke] { woke = gate.WaitClosed(std::chrono::hours(1)); });
    gate.Close();
    waiter.join();
    CHECK(woke);
    CHECK_FALSE(gate.BeginDrain(gate.admitted()));
    CHECK_FALSE(gate.Admit().ok());
}

TEST_CASE("the housekeeping thread ticks on its own until stopped", "[server_housekeeping]") {
    std::atomic<int> ticks{0};
    ServerHousekeeping::Config config;
    config.periodic_checkpoint = [&ticks] { ticks.fetch_add(1); };
    config.tick = 10ms;
    ServerHousekeeping housekeeping(std::move(config));
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (ticks.load() < 3 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    housekeeping.Stop();
    const int after_stop = ticks.load();
    CHECK(after_stop >= 3);
    std::this_thread::sleep_for(50ms);
    CHECK(ticks.load() == after_stop);
}
