// Unit tier for OwnTurnScope: which of a shared session's events are one
// headless run's own. Pure state, fed the events a live session's stream
// carries in the order the server sends them.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "minimal/client/own_turn_scope.hpp"

using namespace minimal;
using minimal::client::OwnTurnScope;

namespace {

v1::ServerEvent Queued(std::uint64_t id, const std::string& request_id) {
    v1::ServerEvent event;
    event.mutable_turn_queued()->set_turn_id(id);
    event.mutable_turn_queued()->set_request_id(request_id);
    return event;
}

v1::ServerEvent Started(std::uint64_t id) {
    v1::ServerEvent event;
    event.mutable_turn_started()->set_turn_id(id);
    return event;
}

v1::ServerEvent Completed() {
    v1::ServerEvent event;
    event.mutable_turn_completed()->set_stop_reason(v1::STOP_REASON_END_TURN);
    return event;
}

v1::ServerEvent Delta(const std::string& text) {
    v1::ServerEvent event;
    event.mutable_stream_event()->mutable_text_delta()->set_text(text);
    return event;
}

v1::ServerEvent Prompt() {
    v1::ServerEvent event;
    event.mutable_permission_request()->set_request_id("p-1");
    return event;
}

v1::ServerEvent Error(const std::string& request_id = "") {
    v1::ServerEvent event;
    event.mutable_error()->set_message("boom");
    event.mutable_error()->set_request_id(request_id);
    return event;
}

v1::ServerEvent Idle() {
    v1::ServerEvent event;
    event.mutable_session_idle();
    return event;
}

v1::ServerEvent TaskStarted(const std::string& tool_use_id = "call-1") {
    v1::ServerEvent event;
    event.mutable_background_task()->set_tool_use_id(tool_use_id);
    event.mutable_background_task()->set_state(v1::BackgroundTaskEvent::STARTED);
    return event;
}

v1::ServerEvent TaskEnded(const std::string& tool_use_id = "call-1") {
    v1::ServerEvent event;
    event.mutable_background_task()->set_tool_use_id(tool_use_id);
    event.mutable_background_task()->set_state(v1::BackgroundTaskEvent::COMPLETED);
    return event;
}

v1::ServerEvent Launched(const std::string& id, const std::string& by, bool owned = true) {
    v1::ServerEvent event;
    event.mutable_session_launched()->set_session_id(id);
    event.mutable_session_launched()->set_launched_by_session_id(by);
    event.mutable_session_launched()->set_owned(owned);
    return event;
}

v1::ServerEvent LaunchEnded(const std::string& id, const std::string& by) {
    v1::ServerEvent event;
    event.mutable_session_launch_ended()->set_session_id(id);
    event.mutable_session_launch_ended()->set_launched_by_session_id(by);
    return event;
}

v1::ServerEvent Resync(const std::string& reason) {
    v1::ServerEvent event;
    event.mutable_resync_required()->set_reason(reason);
    return event;
}

}  // namespace

TEST_CASE("only the run's own turn is its: another client's turn, before and after, is not",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine");
    // Attached behind another client: its notice, the turn it is running.
    CHECK_FALSE(scope.Observe(Resync("late_attach")));
    CHECK_FALSE(scope.Observe(Delta("theirs")));
    CHECK_FALSE(scope.Observe(Prompt()));
    CHECK_FALSE(scope.in_own_turn());
    // Someone else queued a turn too; then the run's own is accepted.
    CHECK_FALSE(scope.Observe(Queued(4, "theirs")));
    CHECK(scope.Observe(Queued(5, "mine")));
    CHECK(scope.turn_id() == 5U);
    CHECK_FALSE(scope.Observe(Error()));   // the running turn's, not the run's
    CHECK_FALSE(scope.Observe(Completed()));
    // Theirs runs first (FIFO), then the run's.
    CHECK_FALSE(scope.Observe(Started(4)));
    CHECK_FALSE(scope.Observe(Delta("theirs again")));
    CHECK_FALSE(scope.Observe(Completed()));
    CHECK(scope.Observe(Started(5)));
    CHECK(scope.in_own_turn());
    // What its cancel names: its own turn, never the one running after it.
    CHECK(scope.running_turn_id() == 5U);
    CHECK(scope.Observe(Delta("mine")));
    CHECK(scope.Observe(Prompt()));   // the run's to answer
    CHECK(scope.Observe(Error()));
    CHECK(scope.Observe(Completed()));
    CHECK_FALSE(scope.in_own_turn());
    // A later turn, and the session's settle, without detached work: not its.
    CHECK_FALSE(scope.Observe(Started(0)));
    CHECK_FALSE(scope.Observe(Delta("a wake for someone else")));
    CHECK_FALSE(scope.Observe(Completed()));
    CHECK_FALSE(scope.finished());
}

TEST_CASE("a run whose turn started detached work follows the wake turns and the settle",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine");
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    CHECK(scope.running_turn_id() == 1U);
    CHECK(scope.Observe(TaskStarted()));
    REQUIRE(scope.Observe(Completed()));
    // Another client's turn in between is still not the run's.
    CHECK_FALSE(scope.Observe(Started(2)));
    CHECK_FALSE(scope.Observe(Delta("theirs")));
    CHECK_FALSE(scope.Observe(Completed()));
    // Its task ends (the server says so before the result wakes anyone)...
    CHECK(scope.Observe(TaskEnded()));
    // ...and the wake turn it brings is the run's, a cancel now naming it
    // (0: the server's).
    CHECK(scope.Observe(Started(0)));
    CHECK(scope.running_turn_id() == 0U);
    CHECK(scope.Observe(Delta("woken")));
    CHECK(scope.Observe(Completed()));
    CHECK(scope.Observe(Idle()));
}

TEST_CASE("a refused, withdrawn or ended turn finishes the run; switch results are its",
          "[own_turn_scope]") {
    SECTION("refused by its request id") {
        OwnTurnScope scope("mine");
        CHECK_FALSE(scope.Observe(Error("theirs")));
        CHECK_FALSE(scope.finished());
        CHECK(scope.Observe(Error("mine")));
        CHECK(scope.finished());
    }
    SECTION("withdrawn from the queue before it ran") {
        OwnTurnScope scope("mine");
        REQUIRE(scope.Observe(Queued(3, "mine")));
        v1::ServerEvent other;
        other.mutable_turn_canceled()->set_turn_id(2);
        other.mutable_turn_canceled()->set_removed(true);
        CHECK_FALSE(scope.Observe(other));
        v1::ServerEvent canceled;
        canceled.mutable_turn_canceled()->set_turn_id(3);
        canceled.mutable_turn_canceled()->set_removed(true);
        CHECK(scope.Observe(canceled));
        CHECK(scope.withdrawn());
        CHECK(scope.finished());
    }
    SECTION("the session ended") {
        OwnTurnScope scope("mine");
        v1::ServerEvent ended;
        ended.mutable_session_ended();
        CHECK(scope.Observe(ended));
        CHECK(scope.finished());
    }
    SECTION("the switches' results") {
        OwnTurnScope scope("mine");
        scope.ExpectResult("agent-1");
        v1::ServerEvent result;
        result.mutable_command_result()->set_request_id("agent-1");
        CHECK(scope.Observe(result));
        result.mutable_command_result()->set_request_id("cmd-1");
        CHECK_FALSE(scope.Observe(result));
    }
}

namespace {

v1::ServerEvent Gap(bool turn_in_flight, std::uint64_t running = 0,
                    const std::vector<std::pair<std::uint64_t, std::string>>& queued = {}) {
    auto event = Resync("overflow");
    auto* resync = event.mutable_resync_required();
    resync->set_turn_in_flight(turn_in_flight);
    resync->set_running_turn_id(running);
    for (const auto& [id, request] : queued) {
        auto* turn = resync->mutable_snapshot()->add_queued_turns();
        turn->set_turn_id(id);
        turn->set_request_id(request);
    }
    return event;
}

}  // namespace

TEST_CASE("a gap before the run's turn ended ends the run; it never guesses",
          "[own_turn_scope]") {
    SECTION("queued, another client's turn running") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        REQUIRE(scope.Observe(Queued(7, "mine")));
        CHECK(scope.Observe(Gap(true, 6)));
        CHECK(scope.ended_in_gap());
        CHECK(scope.finished());
        CHECK_FALSE(scope.in_own_turn());
    }
    SECTION("its acceptance not seen yet") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        CHECK(scope.Observe(Gap(true, 2)));
        CHECK(scope.finished());
    }
    SECTION("inside its own turn") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        REQUIRE(scope.Observe(Queued(7, "mine")));
        REQUIRE(scope.Observe(Started(7)));
        CHECK(scope.Observe(Gap(true, 7)));
        CHECK(scope.finished());
        CHECK_FALSE(scope.in_own_turn());
    }
    SECTION("before its turn went out, a gap is no one's") {
        OwnTurnScope scope("mine");
        CHECK(scope.Observe(Gap(false)));
        CHECK_FALSE(scope.finished());
    }
}

TEST_CASE("a gap after the run's turn ended only says whether a wake turn of its runs",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine");
    scope.Submitted();
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    REQUIRE(scope.Observe(TaskStarted()));
    REQUIRE(scope.Observe(Completed()));
    // A wake turn started inside the gap: the run's.
    CHECK(scope.Observe(Gap(true, 0)));
    CHECK_FALSE(scope.finished());
    CHECK(scope.in_own_turn());
    CHECK(scope.Observe(Delta("woken")));
    // It ended inside the next one: the settle is still the run's to wait for.
    CHECK(scope.Observe(Gap(false)));
    CHECK_FALSE(scope.in_own_turn());
    CHECK(scope.Observe(Idle()));
    // Another client's turn running at a gap is not the run's.
    CHECK(scope.Observe(Gap(true, 9)));
    CHECK_FALSE(scope.in_own_turn());
    CHECK_FALSE(scope.finished());
}

TEST_CASE("a wake turn is the run's only when its own work brought it",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine");
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    REQUIRE(scope.Observe(TaskStarted("mine-task")));
    REQUIRE(scope.Observe(Completed()));
    // Another client's turn starts work of its own; its end, and the wake
    // it brings, are not the run's.
    CHECK_FALSE(scope.Observe(Started(2)));
    CHECK_FALSE(scope.Observe(TaskStarted("their-task")));
    CHECK_FALSE(scope.Observe(Completed()));
    CHECK_FALSE(scope.Observe(TaskEnded("their-task")));
    CHECK_FALSE(scope.Observe(Started(0)));
    CHECK_FALSE(scope.Observe(Delta("their wake")));
    CHECK_FALSE(scope.Observe(Completed()));
    // The run's task ends while another client's turn is queued: that turn
    // takes the result with it, and owes the run no wake after it.
    CHECK(scope.Observe(TaskEnded("mine-task")));
    CHECK_FALSE(scope.Observe(Started(3)));
    CHECK_FALSE(scope.Observe(Completed()));
    CHECK_FALSE(scope.Observe(Started(0)));
    CHECK_FALSE(scope.Observe(Completed()));
}

TEST_CASE("the run follows its owned runs' ends and the rewake of its failed wake turn",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine");
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    CHECK(scope.Observe(Launched("child", "root")));
    REQUIRE(scope.Observe(Completed()));
    // The child's own run is the run's to hear of; its end wakes the child,
    // not this session.
    CHECK(scope.Observe(Launched("grandchild", "child")));
    CHECK(scope.Observe(LaunchEnded("grandchild", "child")));
    CHECK_FALSE(scope.Observe(Started(0)));
    CHECK_FALSE(scope.Observe(Completed()));
    // Another client's child is not the run's.
    CHECK_FALSE(scope.Observe(Started(2)));
    CHECK_FALSE(scope.Observe(Launched("theirs", "root")));
    CHECK_FALSE(scope.Observe(Completed()));
    CHECK_FALSE(scope.Observe(LaunchEnded("theirs", "root")));
    // The run's child ends: its wake is the run's; it fails, and the
    // server's rewake is the run's too.
    CHECK(scope.Observe(LaunchEnded("child", "root")));
    CHECK(scope.Observe(Started(0)));
    CHECK(scope.Observe(Error()));
    CHECK(scope.Observe(Completed()));
    CHECK(scope.Observe(Started(0)));
    CHECK(scope.Observe(Delta("recovered")));
    CHECK(scope.Observe(Completed()));
    CHECK(scope.Observe(Idle()));
}

TEST_CASE("on a session of its own the run has what no other client's turn brings",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine", OwnTurnScope::Session::kOwner);
    scope.Submitted();
    // Before its turn: the session's own notices are the run's.
    CHECK(scope.Observe(Delta("a notice-like event outside any turn")));
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    REQUIRE(scope.Observe(TaskStarted("mine-task")));
    REQUIRE(scope.Observe(Completed()));
    CHECK(scope.Observe(Prompt()));   // outside any turn: the run's to answer
    // A client joined and ran a turn: not the run's, nor its prompts.
    CHECK_FALSE(scope.Observe(Queued(2, "theirs")));
    CHECK_FALSE(scope.Observe(Started(2)));
    CHECK_FALSE(scope.Observe(Delta("BRAVO")));
    CHECK_FALSE(scope.Observe(Prompt()));
    CHECK_FALSE(scope.Observe(Error()));
    CHECK_FALSE(scope.Observe(Completed()));
    // A wake nothing of another client's brought (a signal the run
    // subscribed to) is the run's on its own session.
    CHECK(scope.Observe(Started(0)));
    CHECK(scope.Observe(Completed()));
    // One another client's work brought is not.
    CHECK_FALSE(scope.Observe(Started(3)));
    CHECK_FALSE(scope.Observe(TaskStarted("their-task")));
    CHECK_FALSE(scope.Observe(Completed()));
    CHECK_FALSE(scope.Observe(TaskEnded("their-task")));
    CHECK_FALSE(scope.Observe(Started(0)));
    CHECK_FALSE(scope.Observe(Completed()));
    // The run's own task ending brings its wake back.
    CHECK(scope.Observe(TaskEnded("mine-task")));
    CHECK(scope.Observe(Started(0)));
    CHECK(scope.Observe(Delta("woken")));
    CHECK(scope.Observe(Completed()));
    CHECK(scope.Observe(Idle()));
}

TEST_CASE("another client's work stays theirs when it ends or grows during the run's turn",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine", OwnTurnScope::Session::kOwner);
    scope.Submitted();
    // Another client's turn first: a task and an owned child of theirs.
    CHECK_FALSE(scope.Observe(Started(7)));
    CHECK_FALSE(scope.Observe(TaskStarted("their-task")));
    CHECK_FALSE(scope.Observe(Launched("their-child", "root")));
    CHECK_FALSE(scope.Observe(Completed()));
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    // Inside the run's turn: their task ends, their child launches its
    // own -- neither is the run's.
    CHECK_FALSE(scope.Observe(TaskEnded("their-task")));
    CHECK_FALSE(scope.Observe(Launched("their-grandchild", "their-child")));
    REQUIRE(scope.Observe(Completed()));
    CHECK_FALSE(scope.Observe(LaunchEnded("their-grandchild", "their-child")));
    // Their task's result wakes the session for them, after the run's turn.
    CHECK_FALSE(scope.Observe(TaskEnded("their-task")));   // a repeat: still theirs
    CHECK_FALSE(scope.Observe(LaunchEnded("their-child", "root")));
    CHECK_FALSE(scope.Observe(Started(0)));
    CHECK_FALSE(scope.Observe(Completed()));
}

TEST_CASE("a run launched outside any turn of a session the run owns is the run's; an unowned "
          "one's end wakes nothing",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine", OwnTurnScope::Session::kOwner);
    scope.Submitted();
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    // A run its process launched (not owned): shown, but it hands back no
    // result, so its end owes no wake.
    CHECK(scope.Observe(Launched("process-run", "root", /*owned=*/false)));
    REQUIRE(scope.Observe(Completed()));
    CHECK(scope.Observe(LaunchEnded("process-run", "root")));
    // A wake nothing of the run's brought is still the run's on its own
    // session (nobody else's work is pending) -- but no more than that one.
    CHECK(scope.Observe(Launched("later", "root")));   // outside any turn: the run's
    CHECK(scope.Observe(LaunchEnded("later", "root")));
    CHECK(scope.Observe(Started(0)));
    CHECK(scope.Observe(Completed()));

    // Attached to another's session, where a wake is the run's only when its
    // work brought it: an unowned run's end brings none.
    OwnTurnScope guest("mine");
    REQUIRE(guest.Observe(Queued(1, "mine")));
    REQUIRE(guest.Observe(Started(1)));
    CHECK(guest.Observe(Launched("process-run", "root", /*owned=*/false)));
    REQUIRE(guest.Observe(Completed()));
    CHECK(guest.Observe(LaunchEnded("process-run", "root")));
    CHECK_FALSE(guest.Observe(Started(0)));
    CHECK_FALSE(guest.Observe(Completed()));
}

TEST_CASE("a failed submitted turn owes no rewake, and a task the run never saw start is not its",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine", OwnTurnScope::Session::kOwner);
    scope.Submitted();
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    REQUIRE(scope.Observe(TaskStarted("mine-task")));
    // A task from before (no start seen here) ends inside the run's turn.
    CHECK_FALSE(scope.Observe(TaskEnded("unseen")));
    REQUIRE(scope.Observe(Error()));       // the run's turn fails...
    REQUIRE(scope.Observe(Completed()));
    // ...holding no results, so the server owes it no rewake: the next wake
    // the unseen task's result brings is not the run's.
    CHECK_FALSE(scope.Observe(Started(0)));
    CHECK_FALSE(scope.Observe(Completed()));
    // Its own task's wake is.
    CHECK(scope.Observe(TaskEnded("mine-task")));
    CHECK(scope.Observe(Started(0)));
    CHECK(scope.Observe(Completed()));
}

TEST_CASE("a turn already running when the run attached is another client's",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine", OwnTurnScope::Session::kOwner);
    auto late = Resync("late_attach");
    late.mutable_resync_required()->set_turn_in_flight(true);
    late.mutable_resync_required()->set_running_turn_id(9);
    CHECK_FALSE(scope.Observe(late));
    // No start of it follows: its output, prompts and errors are not the
    // run's, nor is the work it starts.
    CHECK_FALSE(scope.Observe(Delta("theirs")));
    CHECK_FALSE(scope.Observe(Prompt()));
    CHECK_FALSE(scope.Observe(TaskStarted("their-task")));
    CHECK_FALSE(scope.Observe(Completed()));
    scope.Submitted();
    REQUIRE(scope.Observe(Queued(10, "mine")));
    REQUIRE(scope.Observe(Started(10)));
    REQUIRE(scope.Observe(Completed()));
    CHECK_FALSE(scope.Observe(TaskEnded("their-task")));
    CHECK_FALSE(scope.Observe(Started(0)));
}

TEST_CASE("the run's turn started ahead of its acceptance is still the run's",
          "[own_turn_scope]") {
    // The server announces TurnQueued after it lets the turn go: an idle
    // worker can start it first. The start went by unclaimed, and the run
    // waited for one that had already come -- never finishing.
    OwnTurnScope scope("mine", OwnTurnScope::Session::kGuest);
    scope.Submitted();
    CHECK_FALSE(scope.Observe(Started(7)));
    CHECK(scope.Observe(Queued(7, "mine")));
    CHECK(scope.in_own_turn());
    CHECK(scope.started());
    CHECK(scope.Observe(Delta("mine")));
    CHECK(scope.Observe(Completed()));
    CHECK_FALSE(scope.in_own_turn());
    CHECK(scope.Observe(Idle()));   // the settle is the run's: its turn ended

    // A start that was not the run's stays another client's.
    OwnTurnScope other("mine", OwnTurnScope::Session::kGuest);
    other.Submitted();
    CHECK_FALSE(other.Observe(Started(3)));
    CHECK(other.Observe(Queued(4, "mine")));
    CHECK_FALSE(other.in_own_turn());
    CHECK_FALSE(other.Observe(Delta("theirs")));
    CHECK_FALSE(other.Observe(Completed()));
    CHECK(other.Observe(Started(4)));
    CHECK(other.in_own_turn());
}

TEST_CASE("the run's turn run whole before its acceptance is done, not waited on",
          "[own_turn_scope]") {
    // One slot, reset by any end: a turn that started and ended before its
    // TurnQueued was forgotten, and the run waited on an end already come.
    OwnTurnScope scope("mine", OwnTurnScope::Session::kGuest);
    scope.Submitted();
    CHECK_FALSE(scope.Observe(Started(7)));
    CHECK_FALSE(scope.Observe(Completed()));
    CHECK(scope.Observe(Queued(7, "mine")));
    CHECK(scope.started());
    CHECK_FALSE(scope.in_own_turn());
    CHECK(scope.Observe(Idle()));   // its settle: the run is over

    // Two starts before the announcement: the one it names is the run's.
    OwnTurnScope two("mine", OwnTurnScope::Session::kGuest);
    two.Submitted();
    CHECK_FALSE(two.Observe(Started(3)));
    CHECK_FALSE(two.Observe(Completed()));
    CHECK_FALSE(two.Observe(Started(4)));
    CHECK(two.Observe(Queued(4, "mine")));
    CHECK(two.in_own_turn());
}

TEST_CASE("a gap after a refused or withdrawn end leaves that end as it was",
          "[own_turn_scope]") {
    SECTION("refused") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        REQUIRE(scope.Observe(Error("mine")));
        scope.Observe(Gap(true, 2));
        CHECK(scope.finished());
        CHECK_FALSE(scope.ended_in_gap());
    }
    SECTION("withdrawn") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        REQUIRE(scope.Observe(Queued(3, "mine")));
        v1::ServerEvent canceled;
        canceled.mutable_turn_canceled()->set_turn_id(3);
        canceled.mutable_turn_canceled()->set_removed(true);
        REQUIRE(scope.Observe(canceled));
        scope.Observe(Gap(false));
        CHECK(scope.withdrawn());
        CHECK_FALSE(scope.ended_in_gap());
    }
    SECTION("the session ended") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        v1::ServerEvent ended;
        ended.mutable_session_ended();
        REQUIRE(scope.Observe(ended));
        scope.Observe(Gap(false));
        CHECK_FALSE(scope.ended_in_gap());
    }
}

TEST_CASE("claiming a turn run whole before its acceptance leaves a later turn another client's",
          "[own_turn_scope][regression]") {
    OwnTurnScope scope("mine", OwnTurnScope::Session::kOwner);
    scope.Submitted();
    CHECK_FALSE(scope.Observe(Started(7)));
    CHECK_FALSE(scope.Observe(Completed()));
    CHECK_FALSE(scope.Observe(Started(8)));   // another client's, still running
    CHECK(scope.Observe(Queued(7, "mine")));
    CHECK_FALSE(scope.in_own_turn());
    // Turn 8's output and prompts are not the run's.
    CHECK_FALSE(scope.Observe(Delta("theirs")));
    CHECK_FALSE(scope.Observe(Prompt()));
}

TEST_CASE("the run's own command's confirmation is its while another client's turn runs",
          "[own_turn_scope][regression]") {
    OwnTurnScope scope("cmd-1", OwnTurnScope::Session::kOwner);
    scope.ExpectResult("cmd-1");
    scope.Submitted();
    CHECK_FALSE(scope.Observe(Started(4)));   // another client's turn
    v1::ServerEvent ask;
    ask.mutable_confirmation_request()->set_request_id("c-1");
    ask.mutable_confirmation_request()->set_command_request_id("cmd-1");
    CHECK(scope.Observe(ask));
    ask.mutable_confirmation_request()->set_command_request_id("cmd-theirs");
    CHECK_FALSE(scope.Observe(ask));
}

TEST_CASE("a gap while a switch's result is awaited ends the run",
          "[own_turn_scope][regression]") {
    OwnTurnScope scope("mine");
    scope.ExpectResult("agent-1");
    CHECK(scope.Observe(Gap(false)));
    CHECK(scope.ended_in_gap());
    // Answered before the gap: nothing of the run's was out.
    OwnTurnScope answered("mine");
    answered.ExpectResult("agent-1");
    v1::ServerEvent result;
    result.mutable_command_result()->set_request_id("agent-1");
    REQUIRE(answered.Observe(result));
    CHECK(answered.Observe(Gap(false)));
    CHECK_FALSE(answered.finished());
}

TEST_CASE("a task end no turn of the run's started is another's wake, outside a turn too",
          "[own_turn_scope][regression]") {
    OwnTurnScope scope("mine", OwnTurnScope::Session::kOwner);
    scope.Submitted();
    REQUIRE(scope.Observe(Queued(1, "mine")));
    REQUIRE(scope.Observe(Started(1)));
    REQUIRE(scope.Observe(Completed()));
    CHECK_FALSE(scope.Observe(TaskEnded("unseen")));
    CHECK_FALSE(scope.Observe(Started(0)));
    CHECK_FALSE(scope.Observe(Delta("their wake")));
}

TEST_CASE("a gap keeps the run's wake: running, or still owed",
          "[own_turn_scope][regression]") {
    SECTION("its wake turn running at the gap, no work left out") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        REQUIRE(scope.Observe(Queued(1, "mine")));
        REQUIRE(scope.Observe(Started(1)));
        REQUIRE(scope.Observe(TaskStarted()));
        REQUIRE(scope.Observe(Completed()));
        REQUIRE(scope.Observe(TaskEnded()));
        REQUIRE(scope.Observe(Started(0)));
        CHECK(scope.Observe(Gap(true, 0)));
        CHECK(scope.in_own_turn());
        CHECK(scope.Observe(Completed()));
    }
    SECTION("owed, with no turn running at the gap") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        REQUIRE(scope.Observe(Queued(1, "mine")));
        REQUIRE(scope.Observe(Started(1)));
        REQUIRE(scope.Observe(TaskStarted()));
        REQUIRE(scope.Observe(Completed()));
        REQUIRE(scope.Observe(TaskEnded()));
        CHECK(scope.Observe(Gap(false)));
        CHECK(scope.Observe(Started(0)));
        CHECK(scope.in_own_turn());
    }
    SECTION("work merely still out owes no wake: another client's is not claimed") {
        OwnTurnScope scope("mine");
        scope.Submitted();
        REQUIRE(scope.Observe(Queued(1, "mine")));
        REQUIRE(scope.Observe(Started(1)));
        REQUIRE(scope.Observe(TaskStarted()));
        REQUIRE(scope.Observe(Completed()));
        CHECK(scope.Observe(Gap(false)));
        CHECK_FALSE(scope.Observe(TaskEnded("theirs")));
        CHECK_FALSE(scope.Observe(Started(0)));
        CHECK_FALSE(scope.in_own_turn());
    }
}
