// lifetime::PendingTasks: the background work that holds the server up.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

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

TEST_CASE("cancel reaches every pending task, ends a pause, and reaches every later one",
          "[pending_tasks]") {
    PendingTasks tasks;
    auto before = tasks.Begin("before");
    CHECK_FALSE(before->cancel_requested());
    CHECK_FALSE(before->WaitForCancel(0ms));

    // A worker pausing between steps: the pause ends when the signal rises,
    // however long it asked for -- the join below would hang otherwise.
    std::atomic<bool> woke{false};
    std::thread worker([&before, &woke] { woke = before->WaitForCancel(std::chrono::hours(1)); });
    tasks.CancelAll();
    worker.join();
    CHECK(woke);
    CHECK(before->cancel_requested());
    CHECK(tasks.Snapshot().front().state == PendingTasks::State::kCancelling);

    // Begun after shutdown started: born cancelled, still counted until done.
    auto after = tasks.Begin("after");
    CHECK(after->cancel_requested());
    CHECK(tasks.Count() == 2);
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
