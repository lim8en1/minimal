// lifetime::PendingTasks: the background work that holds the server up.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

#include "minimal/lifetime/pending_tasks.hpp"

using minimal::lifetime::PendingTask;
using minimal::lifetime::PendingTasks;
using namespace std::chrono_literals;

TEST_CASE("a task is pending exactly while its handle lives", "[pending_tasks]") {
    PendingTasks tasks;
    CHECK(tasks.Count() == 0);
    auto first = tasks.Begin("first");
    {
        auto second = tasks.Begin("second");
        REQUIRE(tasks.Count() == 2);
        const auto listed = tasks.Snapshot();
        REQUIRE(listed.size() == 2);
        // Oldest first, with what a listing needs.
        CHECK(listed[0].name == "first");
        CHECK(listed[1].name == "second");
        CHECK(listed[0].id < listed[1].id);
        CHECK(listed[0].state == PendingTasks::State::kRunning);
        CHECK(listed[0].started_at.time_since_epoch().count() != 0);
    }
    CHECK(tasks.Count() == 1);
    first.reset();
    CHECK(tasks.Count() == 0);
    CHECK(tasks.Snapshot().empty());
}

TEST_CASE("a model-metadata fetch is pending, but holds nothing up", "[pending_tasks]") {
    // A client asked for a discovery refresh and quit: the refresh is a
    // cache for whoever looks next, not a reason for the server to stay.
    PendingTasks tasks;
    auto refresh = tasks.Begin("discovery: model list refresh",
                               minimal::lifetime::PendingTaskKind::kModelMetadata);
    CHECK(tasks.Count() == 1);  // listed, for the indicator
    CHECK(tasks.HoldingCount() == 0);
    auto work = tasks.Begin("test: other work");
    CHECK(tasks.HoldingCount() == 1);
    work.reset();
    CHECK(tasks.HoldingCount() == 0);
}

TEST_CASE("cancelled() says whether shutdown has begun", "[pending_tasks]") {
    PendingTasks tasks;
    CHECK_FALSE(tasks.cancelled());
    tasks.CancelAll();
    CHECK(tasks.cancelled());
}

TEST_CASE("cancel reaches every pending task, ends a pause, and reaches every later one",
          "[pending_tasks]") {
    PendingTasks tasks;
    // Shared, not on this stack: a worker detached on the failure path below
    // goes on using them after the test returns. (The handle may outlive
    // the registry: the state it reaches is shared too.)
    const std::shared_ptr<PendingTask> before = tasks.Begin("before");
    auto beside = tasks.Begin("beside");
    CHECK_FALSE(before->cancel_requested());
    CHECK_FALSE(before->WaitForCancel(0ms));

    // A worker pausing between steps: the pause ends when the signal rises,
    // however long it asked for. The worker is known to be IN its wait
    // before the cancel: a wait entered after it would return at once
    // whether or not CancelAll wakes waiters, and prove nothing. A lost
    // wakeup fails on the bounded join below, not after the hour.
    struct Flags {
        std::atomic<bool> entering{false};
        std::atomic<bool> woke{false};
    };
    const auto flags = std::make_shared<Flags>();
    std::thread worker([before, flags] {
        flags->entering = true;
        flags->woke = before->WaitForCancel(std::chrono::hours(1));
    });
    while (!flags->entering) std::this_thread::yield();
    // Past the flag the worker blocks in wait_for, or is about to: either
    // way it is parked, not done, until the signal (or the bound) ends it.
    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(flags->woke);
    tasks.CancelAll();
    tasks.CancelAll();  // idempotent: nothing changes, nothing throws
    const auto joined_by = std::chrono::steady_clock::now() + 30s;
    while (!flags->woke && std::chrono::steady_clock::now() < joined_by) {
        std::this_thread::sleep_for(1ms);
    }
    if (!flags->woke) {
        worker.detach();  // parked for the hour: joining would hang the run
        FAIL("CancelAll did not wake a task paused in WaitForCancel");
    }
    worker.join();
    CHECK(before->cancel_requested());
    CHECK(beside->cancel_requested());
    for (const auto& entry : tasks.Snapshot()) {
        CHECK(entry.state == PendingTasks::State::kCancelling);
    }

    // Begun after shutdown started: born cancelled, still counted until done.
    auto after = tasks.Begin("after");
    CHECK(after->cancel_requested());
    CHECK(tasks.Count() == 3);
}

TEST_CASE("concurrent Begins are listed in id order with their start times in order",
          "[pending_tasks]") {
    PendingTasks tasks;
    std::vector<std::unique_ptr<PendingTask>> handles(64);
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < handles.size(); ++i) {
        threads.emplace_back([&tasks, &handles, i] { handles[i] = tasks.Begin("concurrent"); });
    }
    for (auto& thread : threads) thread.join();
    const auto listed = tasks.Snapshot();
    REQUIRE(listed.size() == handles.size());
    for (std::size_t i = 1; i < listed.size(); ++i) {
        CHECK(listed[i - 1].id < listed[i].id);
        CHECK(listed[i - 1].started_at <= listed[i].started_at);
    }
}

TEST_CASE("a handle may outlive the registry", "[pending_tasks]") {
    std::unique_ptr<PendingTask> orphan;
    {
        PendingTasks tasks;
        orphan = tasks.Begin("orphan");
        tasks.CancelAll();
    }
    CHECK(orphan->cancel_requested());
    orphan.reset();  // must not touch the destroyed registry
}

TEST_CASE("a task carries its kind, and the end listener hears each end after the listing",
          "[pending_tasks][fluid_metadata]") {
    using minimal::lifetime::PendingTaskKind;
    PendingTasks tasks;
    std::vector<PendingTaskKind> ended;
    std::vector<std::size_t> listed_at_end;
    tasks.SetEndListener([&](PendingTaskKind kind) {
        ended.push_back(kind);
        // The ended task has left the listing: a reader woken by this sees
        // the fetch gone.
        listed_at_end.push_back(tasks.Count());
    });
    auto fetch = tasks.Begin("catalog download", PendingTaskKind::kModelMetadata);
    auto other = tasks.Begin("something else");
    const auto listed = tasks.Snapshot();
    REQUIRE(listed.size() == 2);
    CHECK(listed[0].kind == PendingTaskKind::kModelMetadata);
    CHECK(listed[1].kind == PendingTaskKind::kOther);
    CHECK(ended.empty());

    fetch.reset();
    other.reset();
    CHECK(ended == std::vector<PendingTaskKind>{PendingTaskKind::kModelMetadata,
                                                PendingTaskKind::kOther});
    CHECK(listed_at_end == std::vector<std::size_t>{1, 0});

    // Removed: nobody hears the next one, and a listener that throws ends
    // nothing for the work dropping its handle.
    tasks.SetEndListener({});
    tasks.Begin("quiet").reset();
    CHECK(ended.size() == 2);
    tasks.SetEndListener([](PendingTaskKind) { throw std::runtime_error("listener"); });
    CHECK_NOTHROW(tasks.Begin("loud").reset());
    CHECK(tasks.Count() == 0);
}
