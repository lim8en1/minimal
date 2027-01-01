// SessionState rules that had no test before the component split (state.hpp:
// PendingPrompts / ToolRunTracker / ScrollbackWindow / LiveTurnBuffer). Each
// pins CURRENT behaviour, so a behaviour-neutral extraction has to keep it --
// including one asymmetry recorded as-is (a thinking delta does not clear a
// pending prompt; a text delta does).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <utility>
#include <string>
#include <vector>

#include "minimal/client/state.hpp"
#include "minimal/client/session_state_policy.hpp"

using namespace minimal::client;
namespace v1 = minimal::v1;

namespace {

v1::ToolExecutionEvent StartTool(const std::string& id) {
    v1::ToolExecutionEvent evt;
    evt.set_tool_use_id(id);
    evt.set_tool_name("bash");
    evt.set_started(true);
    return evt;
}

v1::ToolExecutionEvent FinishTool() {
    v1::ToolExecutionEvent evt;
    evt.set_started(false);
    return evt;
}

v1::BackgroundTaskEvent Background(const std::string& id, v1::BackgroundTaskEvent::State state) {
    v1::BackgroundTaskEvent evt;
    evt.set_tool_use_id(id);
    evt.set_state(state);
    evt.set_command("make");
    return evt;
}

// A page row: `seq`, a role, and at most one block of each kind given.
struct Row {
    std::int64_t seq{};
    v1::Role role = v1::ROLE_USER;
    std::string text{};
    std::string thinking{};
    std::string tool_result_for{};
};

v1::GetMessagesResponse Page(const std::vector<Row>& rows, bool has_more = false) {
    v1::GetMessagesResponse resp;
    for (const auto& row : rows) {
        auto* stored = resp.add_messages();
        stored->set_seq(row.seq);
        stored->mutable_message()->set_role(row.role);
        if (!row.text.empty()) {
            stored->mutable_message()->add_content()->mutable_text()->set_text(row.text);
        }
        if (!row.thinking.empty()) {
            stored->mutable_message()->add_content()->mutable_thinking()->set_text(row.thinking);
        }
        if (!row.tool_result_for.empty()) {
            stored->mutable_message()->add_content()->mutable_tool_result()->set_tool_use_id(
                row.tool_result_for);
        }
    }
    resp.set_has_more(has_more);
    return resp;
}

std::unique_ptr<PendingPermission> Permission(const std::string& request_id) {
    auto req = std::make_unique<PendingPermission>();
    req->request_id = request_id;
    return req;
}

}  // namespace

// --- turn opening -------------------------------------------------------------

TEST_CASE("a tool call can open a turn: turn_seq, both flat buffers, a sticky Error",
          "[session_state][invariants]") {
    SessionState state("s");
    state.AppendStreamingThinking("old thinking");
    state.AppendStreamingText("old text");
    state.OnError("boom");   // ends the turn, Error is sticky
    const auto before = state.TakeSnapshot();
    REQUIRE(before.state == SessionStateKind::Error);
    REQUIRE(state.FlatStreamingText() == "old text");   // a turn end does not clear them

    state.OnToolStarted(StartTool("t1"));
    const auto after = state.TakeSnapshot();
    CHECK(after.turn_seq == before.turn_seq + 1);
    CHECK(state.FlatStreamingText().empty());
    CHECK(state.FlatThinkingText().empty());
    CHECK(after.state == SessionStateKind::Working);   // the new turn clears Error
    CHECK(after.turn_in_flight);
}

TEST_CASE("a redelivered tool start is ignored, running or finished",
          "[session_state][invariants]") {
    SessionState state("s");
    state.OnToolStarted(StartTool("t1"));
    const auto version = state.ToolsVersion();
    const auto segments = state.TakeSnapshot().live_segments.size();

    state.OnToolStarted(StartTool("t1"));
    CHECK(state.TakeSnapshot().tools.size() == 1);
    CHECK(state.TakeSnapshot().live_segments.size() == segments);
    CHECK(state.ToolsVersion() == version);

    state.OnToolFinished("t1", FinishTool());
    state.OnToolStarted(StartTool("t1"));
    CHECK(state.TakeSnapshot().tools.size() == 1);
    CHECK_FALSE(state.TakeSnapshot().tools.front().started);
}

// --- ToolsVersion ----------------------------------------------------------------

TEST_CASE("ToolsVersion bumps on every panel-visible change, and only those",
          "[session_state][invariants]") {
    SessionState state("s");
    auto version = state.ToolsVersion();
    const auto bumped = [&] {
        const bool moved = state.ToolsVersion() != version;
        version = state.ToolsVersion();
        return moved;
    };

    state.SeedDisplayNameIfUnset("first");
    CHECK(bumped());
    state.SeedDisplayNameIfUnset("second");   // already named: no-op
    CHECK_FALSE(bumped());

    v1::SessionMetadataEvent rename;
    rename.set_name("renamed");
    state.OnSessionMetadata(rename);
    CHECK(bumped());
    state.OnSessionMetadata(rename);   // same name
    CHECK_FALSE(bumped());

    state.AppendStreamingText("text deltas are not panel content");
    CHECK_FALSE(bumped());

    // Background promote, then the launching call's finish: the row bumps
    // (its status changed) but the transcript does not -- a background ack
    // retires nothing.
    state.OnToolStarted(StartTool("bg"));
    CHECK(bumped());
    state.OnBackgroundTask(Background("bg", v1::BackgroundTaskEvent::STARTED));
    CHECK(bumped());
    const auto counters = state.TakeSnapshot();
    state.OnToolFinished("bg", FinishTool());
    CHECK(bumped());
    CHECK(state.TakeSnapshot().transcript_version == counters.transcript_version);
    CHECK(state.TakeSnapshot().fetch_generation == counters.fetch_generation);
    CHECK(state.TakeSnapshot().tools.front().started);   // still running: only its terminal event ends it

    // Turn end: the live background row survives, nothing swept, no bump.
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    CHECK_FALSE(bumped());
    CHECK(state.TakeSnapshot().tools.size() == 1);

    // A reopen of a swept row.
    state.OnBackgroundTask(Background("gone", v1::BackgroundTaskEvent::COMPLETED));
    CHECK(bumped());

    // The resync sweep drops running FOREGROUND rows only.
    state.OnToolStarted(StartTool("fg"));
    CHECK(bumped());
    state.OnResyncRequired("gap");
    CHECK(bumped());
    const auto tools = state.TakeSnapshot().tools;
    CHECK(std::none_of(tools.begin(), tools.end(),
                       [](const ToolExecutionState& t) { return t.tool_use_id == "fg"; }));
    state.OnResyncRequired("again");   // nothing left to sweep
    CHECK_FALSE(bumped());
}

// --- live-segment retirement ------------------------------------------------------

TEST_CASE("retirement that leaves a tool marker last closes the open block",
          "[session_state][invariants]") {
    SessionState state("s");
    state.AppendStreamingText("first");
    state.FinalizeStreamingText();
    state.OnToolStarted(StartTool("t1"));
    state.OnToolFinished("t1", FinishTool());
    state.AppendStreamingText("second");   // open block, after the marker
    REQUIRE_FALSE(state.TakeSnapshot().is_streaming_finalized);

    // The page covers "second" (and not t1): the survivors end on t1's marker.
    state.ApplyScrollbackPage(Page({{1, v1::ROLE_ASSISTANT, "second"}}));
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 2);
    CHECK(snap.live_segments.back().kind == LiveTurnSegment::Kind::Tool);
    CHECK(snap.is_streaming_finalized);

    // So the next delta opens a fresh segment instead of fusing onto a
    // retired one.
    state.AppendStreamingText("third");
    snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 3);
    CHECK(*snap.live_segments.back().text_view == "third");
}

TEST_CASE("a persisted thinking block retires its live segment", "[session_state][invariants]") {
    SessionState state("s");
    state.AppendStreamingThinking("pondering");
    state.AppendStreamingText("answer");
    state.ApplyScrollbackPage(Page({{1, v1::ROLE_ASSISTANT, "", "pondering"}}));
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    CHECK(snap.live_segments.front().kind == LiveTurnSegment::Kind::Text);
    CHECK(state.FlatThinkingText().empty());
    CHECK(state.FlatStreamingText() == "answer");
}

TEST_CASE("the turn-aware clear keeps a newer turn's thinking", "[session_state][invariants]") {
    SessionState state("s");
    state.AppendStreamingText("turn one");
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    const auto covered_turn = state.CurrentTurnSeq();
    state.AppendStreamingThinking("turn two thinking");

    state.ClearStreamingIfCurrentTurn(covered_turn);
    CHECK(state.FlatThinkingText() == "turn two thinking");
    CHECK(state.FlatStreamingText().empty());
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    CHECK(snap.live_segments.front().kind == LiveTurnSegment::Kind::Thinking);
}

// --- scrollback window ------------------------------------------------------------

TEST_CASE("a delta apply that evicts the oldest rows re-enables load-older",
          "[session_state][invariants]") {
    SessionState state("s");
    state.SetBounds(3, minimal::client::kDefaultToolOutputBufferBytes);
    state.ApplyScrollbackPage(Page({{3}, {2}, {1}}, /*has_more=*/false));
    REQUIRE_FALSE(state.CanLoadMore());
    CHECK(state.NewestScrollbackSeq() == 3);

    state.ApplyScrollbackPage(Page({{4}, {5}}, /*has_more=*/false), /*delta=*/true);
    CHECK(state.TakeSnapshot().scrollback_page->size() == 3);
    CHECK(state.NewestScrollbackSeq() == 5);
    CHECK(state.CanLoadMore());
}

TEST_CASE("a delta apply that catches up clears the trimmed marker, a hole sets the gap",
          "[session_state][invariants]") {
    SessionState state("s");
    state.SetBounds(3, minimal::client::kDefaultToolOutputBufferBytes);
    state.ApplyScrollbackPage(Page({{6}, {5}, {4}}, /*has_more=*/true));
    state.ApplyScrollbackPage(Page({{3}, {2}}, /*has_more=*/true));   // older: evicts 6, 5
    REQUIRE(state.TakeSnapshot().scrollback_trimmed);
    REQUIRE(state.NewestScrollbackSeq() == 4);

    state.ApplyScrollbackPage(Page({{7}}, /*has_more=*/false), /*delta=*/true);   // 5, 6 missing
    const auto snap = state.TakeSnapshot();
    CHECK_FALSE(snap.scrollback_trimmed);
    CHECK(snap.scrollback_gap);
}

TEST_CASE("a rewind resets the gap and bumps the fetch, leaving prompts, tools and state",
          "[session_state][invariants]") {
    SessionState state("s");
    state.ApplyScrollbackPage(Page({{5}, {4}}));
    state.ApplyScrollbackPage(Page({{2}}));   // 3 missing: a gap
    REQUIRE(state.TakeSnapshot().scrollback_gap);
    state.OnToolStarted(StartTool("t1"));
    state.SetPermissionRequest(Permission("r1"));
    const auto before = state.TakeSnapshot();
    REQUIRE(before.state == SessionStateKind::Waiting);

    state.OnSessionRewound(/*truncated_to_seq=*/5, /*active_last_seq=*/4);
    const auto after = state.TakeSnapshot();
    CHECK_FALSE(after.scrollback_gap);
    CHECK(after.fetch_generation == before.fetch_generation + 1);
    CHECK(after.rewind_epoch == before.rewind_epoch + 1);
    CHECK(after.pending_permission.has_value());
    CHECK(after.tools.size() == 1);
    CHECK(after.state == SessionStateKind::Waiting);
    CHECK(state.NewestScrollbackSeq() == 4);
}

TEST_CASE("a rewind that cuts the evicted rows clears the trimmed marker",
          "[session_state][invariants]") {
    const auto trimmed_window = [](SessionState& state) {
        state.SetBounds(3, minimal::client::kDefaultToolOutputBufferBytes);
        state.ApplyScrollbackPage(Page({{6}, {5}, {4}}, /*has_more=*/true));
        state.ApplyScrollbackPage(Page({{3}, {2}}, /*has_more=*/true));   // evicts 6, 5
        REQUIRE(state.TakeSnapshot().scrollback_trimmed);
    };
    SECTION("the cut reaches into the window: everything evicted is gone") {
        SessionState state("s");
        trimmed_window(state);
        state.OnSessionRewound(/*truncated_to_seq=*/3, /*active_last_seq=*/2);
        CHECK_FALSE(state.TakeSnapshot().scrollback_trimmed);
    }
    SECTION("a redo clears the window") {
        SessionState state("s");
        trimmed_window(state);
        state.OnSessionRewound(/*truncated_to_seq=*/-1, /*active_last_seq=*/6);
        CHECK_FALSE(state.TakeSnapshot().scrollback_trimmed);
    }
    SECTION("an evicted row survives the cut: still marked") {
        SessionState state("s");
        trimmed_window(state);
        state.OnSessionRewound(/*truncated_to_seq=*/6, /*active_last_seq=*/5);
        CHECK(state.TakeSnapshot().scrollback_trimmed);
    }
}

namespace {

std::vector<std::int64_t> Seqs(const std::vector<v1::StoredMessage>& rows) {
    std::vector<std::int64_t> seqs;
    for (const auto& row : rows) seqs.push_back(row.seq());
    return seqs;
}

using SeqList = std::vector<std::int64_t>;

}  // namespace

TEST_CASE("the window's rows a snapshot holds never change under it, whatever applies",
          "[session_state][invariants]") {
    SessionState state("s");
    state.SetBounds(4, minimal::client::kDefaultToolOutputBufferBytes);
    state.ApplyScrollbackPage(Page({{6}, {5}, {4}}, /*has_more=*/true));
    const auto rows_now = [&state] { return Seqs(*state.TakeSnapshot().scrollback_page); };

    const auto before_delta = state.TakeSnapshot().scrollback_page;   // a frame still drawing
    state.ApplyScrollbackPage(Page({{7}}), /*delta=*/true);
    CHECK(Seqs(*before_delta) == SeqList{6, 5, 4});
    CHECK(rows_now() == SeqList{7, 6, 5, 4});

    const auto before_older = state.TakeSnapshot().scrollback_page;
    state.ApplyScrollbackPage(Page({{3}, {2}}, /*has_more=*/true));   // the cap evicts 7, 6
    CHECK(Seqs(*before_older) == SeqList{7, 6, 5, 4});
    CHECK(rows_now() == SeqList{5, 4, 3, 2});

    const auto before_rewind = state.TakeSnapshot().scrollback_page;
    state.OnSessionRewound(/*truncated_to_seq=*/4, /*active_last_seq=*/3);
    CHECK(Seqs(*before_rewind) == SeqList{5, 4, 3, 2});
    CHECK(rows_now() == SeqList{3, 2});

    const auto before_newest = state.TakeSnapshot().scrollback_page;
    state.ApplyScrollbackPage(Page({{9}, {8}}, /*has_more=*/true));
    CHECK(Seqs(*before_newest) == SeqList{3, 2});
    CHECK(rows_now() == SeqList{9, 8});
    CHECK(before_delta != before_older);
    CHECK(before_newest != state.TakeSnapshot().scrollback_page);

    // A page that adds nothing (a duplicate load-older) changes nothing: the
    // held rows stay the current ones, uncopied.
    const auto before_duplicate = state.TakeSnapshot().scrollback_page;
    state.ApplyScrollbackPage(Page({{9}, {8}}, /*has_more=*/true));
    CHECK(state.TakeSnapshot().scrollback_page == before_duplicate);
}

TEST_CASE("the window's rows no snapshot holds change in place, never copied",
          "[session_state][invariants]") {
    // An unfocused tab's window: nothing draws it, so its applies have no
    // reader to keep the old rows for. Before, every apply copied the window
    // whole, and the window kept a second copy of its own.
    SessionState state("s");
    state.ApplyScrollbackPage(Page({{3}, {2}, {1}}, /*has_more=*/true));
    const auto* rows = state.TakeSnapshot().scrollback_page.get();   // the snapshot is gone
    state.ApplyScrollbackPage(Page({{4}}), /*delta=*/true);
    state.ApplyScrollbackPage(Page({{0}}));   // an older page
    state.OnSessionRewound(/*truncated_to_seq=*/4, /*active_last_seq=*/3);
    const auto now = state.TakeSnapshot().scrollback_page;
    CHECK(now.get() == rows);
    CHECK(Seqs(*now) == SeqList{3, 2, 1, 0});
}

TEST_CASE("the window keeps no more than its byte budget, and older rows still load",
          "[session_state][invariants]") {
    // Three of these pass the budget, two do not: the window holds two.
    const std::string big(minimal::client::kScrollbackWindowMaxBytes / 3, 'x');
    const auto row = [&big](std::int64_t seq) { return Row{seq, v1::ROLE_USER, big}; };
    SessionState state("s");
    const auto rows_now = [&state] { return Seqs(*state.TakeSnapshot().scrollback_page); };

    // The newest page: its newest rows kept, and the rest are earlier pages
    // to load -- even though the server says it sent everything.
    state.ApplyScrollbackPage(Page({row(8), row(7), row(6), row(5)}, /*has_more=*/false));
    CHECK(rows_now() == SeqList{8, 7});
    CHECK(state.CanLoadMore());

    // A delta lands at the newest end; the oldest row goes to hold the budget.
    state.ApplyScrollbackPage(Page({row(9)}), /*delta=*/true);
    CHECK(rows_now() == SeqList{9, 8});
    CHECK(state.CanLoadMore());

    // Scrolling back loads the older rows: the newest go instead, marked.
    REQUIRE(state.TryBeginOlderFetch());
    state.ApplyScrollbackPage(Page({row(7), row(6)}, /*has_more=*/true));
    state.EndOlderFetch();
    CHECK(rows_now() == SeqList{7, 6});
    CHECK(state.TakeSnapshot().scrollback_trimmed);
    CHECK(state.CanLoadMore());

    // One row past the budget on its own still shows.
    SessionState huge("h");
    const std::string past(minimal::client::kScrollbackWindowMaxBytes + 1, 'y');
    huge.ApplyScrollbackPage(Page({{2, v1::ROLE_USER, past}, row(1)}));
    CHECK(Seqs(*huge.TakeSnapshot().scrollback_page) == SeqList{2});
}

TEST_CASE("a resync bumps both counters and keeps the pending prompt",
          "[session_state][invariants]") {
    SessionState state("s");
    state.SetPermissionRequest(Permission("r1"));
    const auto before = state.TakeSnapshot();
    state.OnResyncRequired("hole");
    const auto after = state.TakeSnapshot();
    CHECK(after.transcript_version == before.transcript_version + 1);
    CHECK(after.fetch_generation == before.fetch_generation + 1);
    CHECK(after.pending_permission.has_value());
}

TEST_CASE("a compaction bumps both counters", "[session_state][invariants]") {
    SessionState state("s");
    const auto before = state.TakeSnapshot();
    v1::CompactionEvent evt;
    evt.set_at_seq(3);
    evt.set_tokens_after(1000);
    state.OnCompaction(evt);
    const auto after = state.TakeSnapshot();
    CHECK(after.transcript_version == before.transcript_version + 1);
    CHECK(after.fetch_generation == before.fetch_generation + 1);
    CHECK(after.context_tokens == 1000);
    REQUIRE(after.compactions->size() == 1);
}

TEST_CASE("refresh failures surface once per streak; a success ends the streak",
          "[session_state][invariants]") {
    SessionState state("s");
    const auto failures_until_notice = minimal::client::kScrollbackFailureNoticeAfter;
    for (int i = 1; i < failures_until_notice; ++i) state.NoteRefreshFailed("x");
    CHECK_FALSE(state.TakeSnapshot().latest_notice.has_value());
    state.NoteRefreshFailed("x");
    REQUIRE(state.TakeSnapshot().latest_notice.has_value());
    CHECK(state.TakeSnapshot().latest_notice->is_error);
    const auto notice_seq = state.TakeSnapshot().notice_seq;
    state.NoteRefreshFailed("x");   // past the threshold: no repeat
    CHECK(state.TakeSnapshot().notice_seq == notice_seq);
    CHECK_FALSE(state.TakeSnapshot().refresh_succeeded);

    state.ApplyScrollbackPage(Page({}));   // a success, even empty
    CHECK(state.TakeSnapshot().refresh_succeeded);
    state.ClearNotice();
    for (int i = 1; i < failures_until_notice; ++i) state.NoteRefreshFailed("y");
    CHECK_FALSE(state.TakeSnapshot().latest_notice.has_value());
    state.NoteRefreshFailed("y");
    CHECK(state.TakeSnapshot().latest_notice.has_value());
}

TEST_CASE("an older page answering does not end the newest refresh's failure streak",
          "[session_state][invariants]") {
    // Only the newest-slice refresh retries per frame and carries the
    // notice; a load-older success inside its streak reset it, and a dead
    // newest refresh then never said so.
    SessionState state("s");
    const auto failures_until_notice = minimal::client::kScrollbackFailureNoticeAfter;
    for (int i = 1; i < failures_until_notice; ++i) state.NoteRefreshFailed("x");
    state.ApplyScrollbackPage(Page({}), /*delta=*/false, /*newest=*/false);
    CHECK_FALSE(state.TakeSnapshot().latest_notice.has_value());
    state.NoteRefreshFailed("x");
    CHECK(state.TakeSnapshot().latest_notice.has_value());
}

TEST_CASE("the load-older latch admits one fetch at a time", "[session_state][invariants]") {
    SessionState state("s");
    CHECK(state.NewestScrollbackSeq() == -1);
    CHECK(state.TryBeginOlderFetch());
    CHECK_FALSE(state.TryBeginOlderFetch());
    state.EndOlderFetch();
    CHECK(state.TryBeginOlderFetch());
}

// --- pending prompts ----------------------------------------------------------------

TEST_CASE("a text delta clears a pending prompt; a thinking delta does not",
          "[session_state][invariants]") {
    SessionState thinking("s");
    thinking.SetPermissionRequest(Permission("r1"));
    thinking.AppendStreamingThinking("hmm");
    CHECK(thinking.TakeSnapshot().pending_permission.has_value());

    SessionState text("s");
    text.SetPermissionRequest(Permission("r1"));
    text.AppendStreamingText("hi");
    CHECK_FALSE(text.TakeSnapshot().pending_permission.has_value());
}

TEST_CASE("a second prompt waits behind the one shown instead of dropping it",
          "[session_state][invariants]") {
    // Every Set* cleared the others first: a prompt arriving while another
    // was shown dropped it unanswered, and the worker parked on it waited
    // forever (a parallel-safe tool may prompt from the pool).
    SessionState state("s");
    state.SetPermissionRequest(Permission("r1"));
    auto confirmation = std::make_unique<minimal::client::PendingConfirmation>();
    confirmation->request_id = "c1";
    state.SetConfirmationRequest(std::move(confirmation));
    state.SetPermissionRequest(Permission("r2"));

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.pending_permission.has_value());
    CHECK(snap.pending_permission->request_id == "r1");   // one at a time, FIFO
    CHECK_FALSE(snap.pending_confirmation.has_value());

    // A replay of the shown request replaces it in place, not a second copy.
    auto replay = Permission("r1");
    replay->summary = "replayed";
    state.SetPermissionRequest(std::move(replay));
    CHECK(state.TakeSnapshot().pending_permission->summary == "replayed");

    REQUIRE(state.ClearPendingFor("r1"));
    state.OnPendingResolved();
    snap = state.TakeSnapshot();
    CHECK_FALSE(snap.pending_permission.has_value());
    REQUIRE(snap.pending_confirmation.has_value());
    CHECK(snap.pending_confirmation->request_id == "c1");
    CHECK(snap.state == SessionStateKind::Waiting);   // still parked on the next

    REQUIRE(state.ClearPendingFor("c1"));
    state.OnPendingResolved();
    snap = state.TakeSnapshot();
    REQUIRE(snap.pending_permission.has_value());
    CHECK(snap.pending_permission->request_id == "r2");

    REQUIRE(state.ClearPendingFor("r2"));
    state.OnPendingResolved();
    CHECK(state.TakeSnapshot().state != SessionStateKind::Waiting);
}

namespace {

v1::ResyncSnapshot Snapshot(std::vector<std::string> commands,
                            std::vector<std::pair<std::uint64_t, std::string>> queued,
                            std::vector<std::string> prompts, std::int64_t last_seq = -1) {
    v1::ResyncSnapshot snapshot;
    snapshot.set_last_seq(last_seq);
    for (auto& id : commands) snapshot.add_commands_in_flight(std::move(id));
    for (auto& [turn_id, text] : queued) {
        auto* turn = snapshot.add_queued_turns();
        turn->set_turn_id(turn_id);
        turn->set_text(std::move(text));
    }
    for (auto& id : prompts) snapshot.add_open_prompts(std::move(id));
    return snapshot;
}

std::vector<std::string> EchoTexts(SessionState& state) {
    std::vector<std::string> texts;
    for (const auto& echo : state.TakeSnapshot().pending_user_messages) texts.push_back(echo.text);
    return texts;
}

}  // namespace

TEST_CASE("a resync replaces the commands in flight, the echoes and the prompts from its snapshot",
          "[session_state][resync]") {
    SessionState state("s");
    // Two commands sent; c1's CommandResult is among the events the gap ate.
    state.OnCommandSent("c1");
    state.OnCommandSent("c2");
    // Echoes: "a" ran (its TurnStarted dropped), "b" was cancelled (its
    // TurnCanceled dropped), "c" still waits, "d" and "e" are not acked yet
    // (d's ack is behind the notice).
    for (const auto* text : {"a", "b", "c", "d", "e"}) state.OnChatSubmitted(text);
    state.OnTurnQueued(1, "a", false);
    state.OnTurnQueued(2, "b", false);
    state.OnTurnQueued(3, "c", false);
    // Two prompts shown; p1 was answered elsewhere and its dismissal lost.
    state.SetPermissionRequest(Permission("p1"));
    state.SetPermissionRequest(Permission("p2"));

    const auto snapshot = Snapshot({"c2"}, {{3, "c"}, {4, "d"}}, {"p2"});
    state.OnResyncRequired("overflow", true, &snapshot);

    CHECK(EchoTexts(state) == std::vector<std::string>{"c", "d", "e"});
    const auto echoes = state.TakeSnapshot().pending_user_messages;
    CHECK(echoes[0].turn_id == 3U);
    // Not matched by text: with no acked echo after it, a listed "d" may be
    // another client's. Its own ack is still coming.
    CHECK(echoes[1].turn_id == 0U);
    CHECK(echoes[2].turn_id == 0U);
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.pending_permission.has_value());
    CHECK(snap.pending_permission->request_id == "p2");

    // The ack queued behind the notice lands on d, not on e.
    state.OnTurnQueued(4, "d", false);
    CHECK(state.TakeSnapshot().pending_user_messages[1].turn_id == 4U);
    CHECK(state.TakeSnapshot().pending_user_messages[2].turn_id == 0U);

    // The turn the server says runs, then ends; only c2's answer is owed.
    v1::TurnCompletedEvent completed;
    state.OnTurnCompleted(completed);
    CHECK(state.TakeSnapshot().turn_in_flight);   // c2 still owed
    v1::CommandResult result;
    result.set_request_id("c2");
    result.set_status(v1::COMMAND_STATUS_OK);
    state.OnCommandResult(result);
    // c1's dropped result no longer pins the tab busy.
    CHECK_FALSE(state.TakeSnapshot().turn_in_flight);
}

TEST_CASE("an unacknowledged echo older than a queued one ran inside the gap",
          "[session_state][resync]") {
    SessionState state("s");
    state.OnChatSubmitted("first");    // its ack and its end both lost
    state.OnChatSubmitted("second");
    state.OnTurnQueued(2, "second", false);
    const auto snapshot = Snapshot({}, {{2, "second"}}, {});
    state.OnResyncRequired("overflow", false, &snapshot);
    CHECK(EchoTexts(state) == std::vector<std::string>{"second"});
}

TEST_CASE("an unacknowledged echo is matched only inside its own acks' range",
          "[session_state][resync]") {
    // Another client's turns are in the snapshot too: a same-text turn
    // outside the range this client's acks leave for an echo is not its own.
    SessionState state("s");
    for (const auto* text : {"p", "x", "y", "z"}) state.OnChatSubmitted(text);
    state.OnTurnQueued(3, "p", false);
    state.OnTurnQueued(6, "y", false);   // x's ack (5) was lost
    const auto snapshot =
        Snapshot({}, {{2, "x"}, {3, "p"}, {5, "x"}, {6, "y"}, {7, "x"}, {8, "z"}}, {});
    state.OnResyncRequired("overflow", true, &snapshot);
    const auto echoes = state.TakeSnapshot().pending_user_messages;
    REQUIRE(echoes.size() == 4);
    CHECK(echoes[1].text == "x");
    CHECK(echoes[1].turn_id == 5U);   // between p (3) and y (6)
    CHECK(echoes[3].text == "z");
    CHECK(echoes[3].turn_id == 0U);   // nothing acked after it: its ack is still coming
}

TEST_CASE("an echo the snapshot listed queued is retired by the replacing page that carries "
          "its row",
          "[session_state][resync]") {
    // The snapshot is taken when the notice is written; the replacing fetch
    // runs later, by when the listed turn may have run and persisted its row.
    SessionState state("s");
    state.ApplyScrollbackPage(Page({{1, v1::ROLE_ASSISTANT, "one", "", ""},
                                    {0, v1::ROLE_USER, "zero", "", ""}}),
                              /*delta=*/false);
    state.OnChatSubmitted("next");
    state.OnTurnQueued(4, "next", false);
    const auto snapshot = Snapshot({}, {{4, "next"}}, {}, /*last_seq=*/1);
    state.OnResyncRequired("overflow", true, &snapshot);
    REQUIRE(EchoTexts(state) == std::vector<std::string>{"next"});
    state.ApplyScrollbackPage(Page({{2, v1::ROLE_USER, "next", "", ""},
                                    {1, v1::ROLE_ASSISTANT, "one", "", ""},
                                    {0, v1::ROLE_USER, "zero", "", ""}}),
                              /*delta=*/false);
    CHECK(EchoTexts(state).empty());
}

TEST_CASE("a resync whose replacing page is empty empties the window, and says so",
          "[session_state][resync]") {
    SessionState state("s");
    state.ApplyScrollbackPage(Page({{0, v1::ROLE_USER, "zero", "", ""}}), /*delta=*/false);
    state.OnResyncRequired("overflow", false, nullptr);
    const auto before = state.TakeSnapshot().transcript_version;
    state.ApplyScrollbackPage(Page({}), /*delta=*/false);
    const auto after = state.TakeSnapshot();
    CHECK(after.scrollback_page->empty());
    CHECK(after.transcript_version == before + 1);
}

TEST_CASE("a rewind the gap swallowed: the resync replaces the window, never extends it",
          "[session_state][resync]") {
    // M13: the server rewound to seq 2 and appended new rows that REUSE seqs
    // 3 and 4; the SessionRewoundEvent was dropped. A delta from the held
    // newest (5) would fetch nothing and keep the cut rows 3..5 on screen.
    SessionState state("s");
    state.ApplyScrollbackPage(Page({{5, v1::ROLE_ASSISTANT, "old five", "", ""},
                                    {4, v1::ROLE_USER, "old four", "", ""},
                                    {3, v1::ROLE_ASSISTANT, "old three", "", ""},
                                    {2, v1::ROLE_USER, "two", "", ""},
                                    {1, v1::ROLE_ASSISTANT, "one", "", ""},
                                    {0, v1::ROLE_USER, "zero", "", ""}}),
                              /*delta=*/false);
    REQUIRE(state.ScrollbackDeltaCursor() == 5);
    // A message the user sent after the rewind, still queued at the notice.
    state.OnChatSubmitted("again");
    state.OnTurnQueued(9, "again", false);
    const auto epoch = state.CurrentRewindEpoch();

    const auto snapshot = Snapshot({}, {{9, "again"}}, {}, /*last_seq=*/4);
    state.OnResyncRequired("overflow", false, &snapshot);
    // The next newest fetch is a plain newest page, and anything in flight
    // across the notice is stale.
    CHECK(state.ScrollbackDeltaCursor() == -1);
    CHECK(state.CurrentRewindEpoch() != epoch);

    state.ApplyScrollbackPage(Page({{4, v1::ROLE_ASSISTANT, "new four", "", ""},
                                    {3, v1::ROLE_USER, "new three", "", ""},
                                    {2, v1::ROLE_USER, "two", "", ""},
                                    {1, v1::ROLE_ASSISTANT, "one", "", ""},
                                    {0, v1::ROLE_USER, "zero", "", ""}}),
                              /*delta=*/false);
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 5);
    CHECK(snap.scrollback_page->front().seq() == 4);
    CHECK(snap.scrollback_page->front().message().content(0).text().text() == "new four");
    CHECK(state.ScrollbackDeltaCursor() == 4);   // deltas resume from the new window
    // The queued echo measures from the snapshot's last_seq: "new three" is
    // not its row, and its own row (seq 5) retires it.
    CHECK(EchoTexts(state) == std::vector<std::string>{"again"});
    state.ApplyScrollbackPage(Page({{5, v1::ROLE_USER, "again", "", ""}}), /*delta=*/true);
    CHECK(EchoTexts(state).empty());
}

TEST_CASE("a resync replace drops compactions the gap's rewind cut",
          "[session_state][resync]") {
    SessionState state("s");
    auto page = Page({{6, v1::ROLE_ASSISTANT, "six", "", ""}, {5, v1::ROLE_USER, "five", "", ""}});
    auto* compaction = page.add_compactions();
    compaction->set_at_seq(6);
    compaction->set_created_at_unix_ms(1);
    state.ApplyScrollbackPage(page, /*delta=*/false);
    REQUIRE(state.TakeSnapshot().compactions->size() == 1);

    state.OnResyncRequired("overflow", false, nullptr);
    state.ApplyScrollbackPage(Page({{2, v1::ROLE_USER, "two", "", ""}}), /*delta=*/false);
    const auto snap = state.TakeSnapshot();
    CHECK(snap.compactions->empty());
    REQUIRE(snap.scrollback_page->size() == 1);
    CHECK(snap.scrollback_page->front().seq() == 2);
}

TEST_CASE("LiveTurnBuffer: a marker pushed between turns outlives the ended turn's clear",
          "[session_state_invariants][regression]") {
    minimal::client::LiveTurnBuffer live;
    live.AppendText("done");
    const std::uint64_t ended = live.turn_seq();
    live.EndTurn();
    // A background row reopened after the turn: live content for what comes next.
    live.PushToolMarker("bg-1");
    live.ClearIfTurn(ended);
    const auto segments = live.CopySegments();
    REQUIRE(segments.size() == 1);
    CHECK(segments[0].tool_use_id == "bg-1");
}
