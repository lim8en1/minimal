// Unit tier for OwnTurnScope: which of a shared session's events are one
// headless run's own. Pure state, fed the events a live session's stream
// carries in the order the server sends them.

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

v1::ServerEvent TaskStarted() {
    v1::ServerEvent event;
    event.mutable_background_task()->set_state(v1::BackgroundTaskEvent::STARTED);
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
    CHECK(scope.Observe(TaskStarted()));
    REQUIRE(scope.Observe(Completed()));
    // Another client's turn in between is still not the run's.
    CHECK_FALSE(scope.Observe(Started(2)));
    CHECK_FALSE(scope.Observe(Delta("theirs")));
    CHECK_FALSE(scope.Observe(Completed()));
    // The result's wake turn is.
    CHECK(scope.Observe(Started(0)));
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

TEST_CASE("a gap in the stream that swallowed the run's turn edges is recovered from the snapshot",
          "[own_turn_scope]") {
    OwnTurnScope scope("mine");
    REQUIRE(scope.Observe(Queued(7, "mine")));
    // Its TurnStartedEvent was evicted: the notice says a turn runs and the
    // run's is no longer queued.
    auto started_in_gap = Resync("overflow");
    started_in_gap.mutable_resync_required()->set_turn_in_flight(true);
    CHECK(scope.Observe(started_in_gap));
    CHECK(scope.in_own_turn());
    CHECK(scope.Observe(Delta("mine")));
    // Then its end was: nothing more of it will come.
    auto ended_in_gap = Resync("overflow");
    ended_in_gap.mutable_resync_required()->set_turn_in_flight(false);
    CHECK(scope.Observe(ended_in_gap));
    CHECK(scope.ended_in_gap());
    CHECK(scope.finished());
}
