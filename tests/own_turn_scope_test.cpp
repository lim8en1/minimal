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
    // The result's wake turn is, and a cancel now names it (0: the server's).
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
