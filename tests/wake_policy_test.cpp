#include <catch2/catch_test_macros.hpp>

#include "minimal/agent/wake_policy.hpp"
#include "minimal/agent/work_queue.hpp"

using minimal::agent::QueuedCommand;
using minimal::agent::QueuedResume;
using minimal::agent::QueuedRewind;
using minimal::agent::QueuedTurn;
using minimal::agent::TurnSender;
using minimal::agent::WakeInputs;
using minimal::agent::WorkQueue;
using minimal::agent::WorkerShouldProceed;

TEST_CASE("an idle worker with nothing to do keeps waiting", "[session][wake_policy]") {
    CHECK_FALSE(WorkerShouldProceed(WakeInputs{}));
}

TEST_CASE("termination always wakes", "[session][wake_policy]") {
    WakeInputs in;
    in.terminated = true;
    in.paused = true;
    CHECK(WorkerShouldProceed(in));
}

TEST_CASE("queued work runs unless the pause holds every item", "[session][wake_policy]") {
    WakeInputs in;
    in.queue_empty = false;
    in.queue_has_runnable = true;
    CHECK(WorkerShouldProceed(in));
    in.queue_has_runnable = false;  // paused with only turns queued
    in.paused = true;
    CHECK_FALSE(WorkerShouldProceed(in));
    // Held turns must not fall through to a wake path.
    in.injections_have_user_text = true;
    in.continuation_pending = true;
    CHECK_FALSE(WorkerShouldProceed(in));
}

TEST_CASE("a paused idle session wakes only to write down what arrived",
          "[session][wake_policy][pause]") {
    WakeInputs in;
    in.paused = true;
    in.wake_on_injection = true;
    in.injections_have_user_text = true;
    in.unanswered_after_natural_turn = true;
    in.notice_unanswered_after_natural_turn = true;
    in.notice_unanswered_after_failed_turn = true;
    in.continuation_pending = true;
    CHECK_FALSE(WorkerShouldProceed(in));   // no wake turn, whatever is owed
    // Something staged: the flush-only item, whatever background_wake says
    // (Session decides what it owes).
    in.injections_pending = true;
    CHECK(WorkerShouldProceed(in));
    in.wake_on_injection = false;
    CHECK(WorkerShouldProceed(in));
    // Beside held turns too: they stay held, what arrived is written down.
    in.queue_empty = false;
    CHECK(WorkerShouldProceed(in));
    // Only an idle worker takes it: a busy one flushes at its own boundary.
    in.worker_idle = false;
    CHECK_FALSE(WorkerShouldProceed(in));
    // A runnable item (a command, a rewind) runs whatever else is staged.
    in.queue_has_runnable = true;
    CHECK(WorkerShouldProceed(in));
}

TEST_CASE("an unsaved pause wakes the worker, paused or not, held work or none",
          "[session][wake_policy][pause]") {
    // The wake is for the store's write alone: Session's worker writes and
    // waits again, taking no item, so what the pause holds stays held.
    WakeInputs in;
    in.pause_unsaved = true;
    CHECK(WorkerShouldProceed(in));
    in.paused = true;
    CHECK(WorkerShouldProceed(in));
    in.queue_empty = false;   // a held turn
    CHECK(WorkerShouldProceed(in));
    // Written: the held turn holds again...
    in.pause_unsaved = false;
    CHECK_FALSE(WorkerShouldProceed(in));
    // ...and so does every wake of an idle paused worker.
    in.queue_empty = true;
    in.continuation_pending = true;
    in.injections_have_user_text = true;
    CHECK_FALSE(WorkerShouldProceed(in));
}

TEST_CASE("an injection wakes only when the setting is on and the worker is idle",
          "[session][wake_policy]") {
    WakeInputs in;
    in.injections_pending = true;
    CHECK_FALSE(WorkerShouldProceed(in));
    in.wake_on_injection = true;
    CHECK(WorkerShouldProceed(in));
    in.worker_idle = false;
    CHECK_FALSE(WorkerShouldProceed(in));
}

TEST_CASE("a result the final flush left unanswered wakes like a queued one",
          "[session][wake_policy]") {
    WakeInputs in;
    in.notice_unanswered_after_natural_turn = true;
    CHECK_FALSE(WorkerShouldProceed(in));  // the setting is off: it waits for a user turn
    in.wake_on_injection = true;
    CHECK(WorkerShouldProceed(in));
    in.worker_idle = false;
    CHECK_FALSE(WorkerShouldProceed(in));
    in.worker_idle = true;
    in.paused = true;
    CHECK_FALSE(WorkerShouldProceed(in));
}

TEST_CASE("a result a failed turn left unanswered wakes like one a natural turn left",
          "[session][wake_policy][failed_turn]") {
    WakeInputs in;
    in.notice_unanswered_after_failed_turn = true;
    CHECK_FALSE(WorkerShouldProceed(in));  // the setting is off: it waits for a user turn
    in.wake_on_injection = true;
    CHECK(WorkerShouldProceed(in));
    in.paused = true;
    CHECK_FALSE(WorkerShouldProceed(in));
}

TEST_CASE("steered user text wakes regardless of wake_on_injection", "[session][wake_policy]") {
    WakeInputs in;
    in.injections_have_user_text = true;
    CHECK(WorkerShouldProceed(in));
    in = {};
    in.unanswered_after_natural_turn = true;
    CHECK(WorkerShouldProceed(in));
}

TEST_CASE("an owed continuation wakes the idle unpaused worker", "[session][wake_policy]") {
    WakeInputs in;
    in.continuation_pending = true;
    CHECK(WorkerShouldProceed(in));
}

TEST_CASE("WorkQueue is bounded and refuses without queueing", "[session][work_queue]") {
    WorkQueue queue;
    for (std::size_t i = 0; i < minimal::agent::kMaxQueuedWorkItems; ++i) REQUIRE(queue.TryPush(QueuedCommand{}));
    CHECK(queue.full());
    CHECK_FALSE(queue.TryPush(QueuedCommand{}));
    CHECK(queue.size() == minimal::agent::kMaxQueuedWorkItems);
}

TEST_CASE("WorkQueue pause hold leaves turns in place and runs non-turn work",
          "[session][work_queue]") {
    WorkQueue queue;
    QueuedTurn first;
    first.turn_id = 1;
    QueuedTurn second;
    second.turn_id = 2;
    queue.TryPush(first);
    queue.TryPush(QueuedCommand{"r1", "model", {}});
    queue.TryPush(second);
    queue.TryPush(QueuedRewind{});

    CHECK(queue.HasRunnable(true));
    auto popped = queue.PopRunnable(true);
    REQUIRE(popped);
    CHECK(std::holds_alternative<QueuedCommand>(*popped));
    popped = queue.PopRunnable(true);
    REQUIRE(popped);
    CHECK(std::holds_alternative<QueuedRewind>(*popped));
    CHECK_FALSE(queue.HasRunnable(true));
    CHECK_FALSE(queue.PopRunnable(true));
    REQUIRE(queue.size() == 2);

    // Unpaused: strict queue order.
    popped = queue.PopRunnable(false);
    REQUIRE(popped);
    CHECK(std::get<QueuedTurn>(*popped).turn_id == 1);
}

TEST_CASE("WorkQueue pause hold holds the resume kick too", "[session][work_queue]") {
    // A pause landing after the unpause that queued the kick: the kick is
    // a turn, and a paused session runs none.
    WorkQueue queue;
    queue.TryPush(QueuedResume{});
    CHECK_FALSE(queue.HasRunnable(true));
    CHECK_FALSE(queue.PopRunnable(true));
    auto popped = queue.PopRunnable(false);
    REQUIRE(popped);
    CHECK(std::holds_alternative<QueuedResume>(*popped));
}

TEST_CASE("WorkQueue removes turns by id and in bulk, keeping commands", "[session][work_queue]") {
    WorkQueue queue;
    QueuedTurn a, b;
    a.turn_id = 1;
    b.turn_id = 2;
    queue.TryPush(a);
    queue.TryPush(QueuedCommand{});
    queue.TryPush(b);

    CHECK_FALSE(queue.RemoveTurn(9));
    CHECK(queue.RemoveTurn(1));
    CHECK(queue.RemoveAllTurns(minimal::agent::kNoSender) == std::vector<std::uint64_t>{2});
    CHECK(queue.size() == 1);
}

TEST_CASE("WorkQueue's bulk removal for a sender takes its own turns and no-sender ones",
          "[session][work_queue]") {
    // Two clients' turns, and one the server queued itself. A flush one
    // client asked for leaves the other client's; one nobody asked for
    // (teardown) takes every turn.
    constexpr TurnSender kMine = 1;
    constexpr TurnSender kTheirs = 2;
    WorkQueue queue;
    QueuedTurn mine, theirs, servers, mine_too;
    mine.turn_id = 1;
    mine.sender = kMine;
    theirs.turn_id = 2;
    theirs.sender = kTheirs;
    servers.turn_id = 3;
    mine_too.turn_id = 4;
    mine_too.sender = kMine;
    for (const auto& turn : {mine, theirs, servers, mine_too}) queue.TryPush(turn);

    CHECK(queue.RemoveAllTurns(kMine) == std::vector<std::uint64_t>{1, 3, 4});
    CHECK(queue.RemoveAllTurns(kMine).empty());
    CHECK(queue.RemoveAllTurns(minimal::agent::kNoSender) == std::vector<std::uint64_t>{2});
}
