// Pure-logic tier: no gRPC, no server. Feeds synthetic v1 protos straight into
// SessionState's On* methods and asserts on TakeSnapshot(). Covers Track E2's
// "event demux" and "state-derivation table" test items against the table in
// ARCHITECTURE.md -- Tab states and attention.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#include "minimal/client/state.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/session_state_policy.hpp"
#include "minimal/client/sdk/policy.hpp"

using namespace minimal::client;
namespace v1 = minimal::v1;

namespace {
// Any 0xFFFD reported while walking `text` codepoint-by-codepoint means a
// malformed/split sequence -- none of this file's test inputs contain a
// genuine pre-existing U+FFFD, so this is purely a corruption detector.
bool IsValidUtf8(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
        if (Utf8Decode(text, i) == 0xFFFD) return false;
    }
    return true;
}
}  // namespace

namespace {

v1::ToolExecutionEvent StartTool(const std::string& id, const std::string& name = "bash") {
    v1::ToolExecutionEvent evt;
    evt.set_tool_use_id(id);
    evt.set_tool_name(name);
    evt.set_started(true);
    evt.set_summary("running " + name);
    return evt;
}

v1::ToolExecutionEvent FinishTool(bool is_error = false, std::int64_t duration_ms = 0) {
    v1::ToolExecutionEvent evt;
    evt.set_started(false);
    evt.set_is_error(is_error);
    evt.set_duration_ms(duration_ms);
    return evt;
}

v1::BackgroundTaskEvent BackgroundEvent(const std::string& tool_use_id,
                                        v1::BackgroundTaskEvent::State state,
                                        const std::string& command = "make -j8",
                                        const std::string& tool_name = "bash") {
    v1::BackgroundTaskEvent evt;
    evt.set_tool_use_id(tool_use_id);
    evt.set_tool_name(tool_name);
    evt.set_state(state);
    evt.set_command(command);
    return evt;
}

}  // namespace

TEST_CASE("a fresh SessionState is Idle", "[session_state]") {
    SessionState state("s-1");
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.state == SessionStateKind::Idle);
}

TEST_CASE("TextDelta moves Idle -> Thinking", "[session_state]") {
    SessionState state("s-1");
    state.AppendStreamingText("hello");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Thinking);
    REQUIRE(state.FlatStreamingText() == "hello");
}

// Regression (the ESC-interrupt probe): a message stop with nothing pending
// used to resolve to Idle, but the TURN has not ended -- the next provider
// event (tool round, next text block) can be minutes away when the provider
// goes silent (long prefill, reasoning without deltas). The interrupt probe
// read that Idle as "nothing to cancel": ESC did nothing and ctrl+c quit the
// app. turn_in_flight now outranks the display state until a terminal event.
TEST_CASE("message_stop with nothing pending holds Working while the turn is in flight",
          "[session_state][regression]") {
    SessionState state("s-1");
    state.AppendStreamingText("hi");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Thinking);
    REQUIRE(state.TakeSnapshot().turn_in_flight);   // armed by the turn's first delta
    state.FinalizeStreamingText();   // fired on content_block_stop / message_stop
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);   // NOT Idle
    REQUIRE(state.TakeSnapshot().turn_in_flight);

    state.OnTurnCompleted(v1::TurnCompletedEvent{});   // the real turn terminator
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Idle);
    REQUIRE_FALSE(state.TakeSnapshot().turn_in_flight);
}

// Regression (tool rows vanishing on long chats): OnTurnCompleted sweeps
// finished rows out of tools_, but the turn's live Tool markers stay until
// the post-turn refresh retires them. A marker used to carry only its id, so
// between the sweep and that refresh -- forever, when the refresh was lost --
// the chat view had nothing to render for it.
TEST_CASE("a live tool marker keeps its row's final state past the turn-end sweep",
          "[session_state][regression]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1", "read"));
    state.OnToolFinished("t-1", FinishTool(/*is_error=*/true, /*duration_ms=*/42));
    state.OnTurnCompleted(v1::TurnCompletedEvent{});

    const auto snap = state.TakeSnapshot();
    CHECK(snap.tools.empty());   // swept, as before
    REQUIRE(snap.live_segments.size() == 1);
    const auto& marker = snap.live_segments.front();
    REQUIRE(marker.kind == LiveTurnSegment::Kind::Tool);
    REQUIRE(marker.final_tool != nullptr);
    CHECK(marker.final_tool->tool_use_id == "t-1");
    CHECK(marker.final_tool->tool_name == "read");
    CHECK(marker.final_tool->is_error);
    CHECK(marker.final_tool->duration == std::chrono::milliseconds(42));
    CHECK_FALSE(marker.final_tool->started);
}

TEST_CASE("a foreground call unfinished at the turn's end is not captured as running",
          "[session_state][regression]") {
    // Copied with started=true, the marker showed a spinner and a growing
    // elapsed time until a persisted row landed -- forever when none did.
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1", "bash"));
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    REQUIRE(snap.live_segments.front().final_tool != nullptr);
    CHECK_FALSE(snap.live_segments.front().final_tool->started);
}

TEST_CASE("the turn-end sweep bumps the fetch generation; a page apply does not",
          "[session_state][regression]") {
    SessionState state("s-1");
    const auto start = state.TakeSnapshot().fetch_generation;
    state.OnToolStarted(StartTool("t-1"));
    state.OnToolFinished("t-1", FinishTool());
    CHECK(state.TakeSnapshot().fetch_generation == start + 1);   // round persisted
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    const auto after_turn = state.TakeSnapshot();
    CHECK(after_turn.fetch_generation == start + 2);

    v1::GetMessagesResponse page;
    auto* row = page.add_messages();
    row->set_seq(0);
    row->mutable_message()->set_role(v1::ROLE_USER);
    row->mutable_message()->add_content()->mutable_text()->set_text("hi");
    state.ApplyScrollbackPage(page, /*delta=*/false);
    const auto applied = state.TakeSnapshot();
    CHECK(applied.transcript_version > after_turn.transcript_version);   // re-render
    CHECK(applied.fetch_generation == after_turn.fetch_generation);      // no refetch
}

TEST_CASE("message_stop with an active tool stays Working, not Idle", "[session_state]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);
    state.FinalizeStreamingText();   // a tool-using turn's message_stop between rounds
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);
}

// Regression: MaybeGoIdleLocked used to check only tools_.back().started --
// the LAST-STARTED tool, not "any tool still running". ARCHITECTURE.md "Tool
// dispatch is parallel" makes several tools of one round run at once (width
// 4 by default) and finish in COMPLETION order, not gate order, so the
// last-started tool finishing first is the common case, not an edge case.
// The old check flipped the tab to Idle -- spinner gone, "Working" lost --
// with earlier calls of the same round still executing on the pool.
TEST_CASE("message_stop stays Working while ANY parallel tool is still running, "
          "even the last-started one finishing first",
          "[session_state][regression]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    state.OnToolStarted(StartTool("t-2"));
    state.OnToolStarted(StartTool("t-3"));   // last-started -> tools_.back()
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);

    // t-3 (the last-started, formerly the only one MaybeGoIdleLocked looked
    // at) finishes FIRST -- t-1 and t-2 are still running on the pool.
    state.OnToolFinished("t-3", FinishTool());
    state.FinalizeStreamingText();   // a tool-using turn's message_stop between rounds
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.state == SessionStateKind::Working);   // NOT Idle: two tools still active

    state.OnToolFinished("t-1", FinishTool());
    state.OnToolFinished("t-2", FinishTool());
    state.FinalizeStreamingText();
    // Working, not Idle, here: this turn was opened by OnToolStarted (a
    // tool-first turn), so turn_in_flight_ is armed and outranks the display
    // state until the turn actually completes -- no tool is left ACTIVE, but
    // the turn itself is still live.
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);

    // Idle only once the turn genuinely completes.
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Idle);   // now nothing is active
}

TEST_CASE("message_stop with a pending permission stays Waiting", "[session_state]") {
    SessionState state("s-1");
    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "r-1";
    state.SetPermissionRequest(std::move(pp));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Waiting);
    state.FinalizeStreamingText();
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Waiting);
}

TEST_CASE("ToolExecutionEvent{started:true} moves to Working", "[session_state]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1", "read"));
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.state == SessionStateKind::Working);
    REQUIRE(snap.tools.size() == 1);
    REQUIRE(snap.tools[0].tool_use_id == "t-1");
    REQUIRE(snap.tools[0].started);
}

// --- turn_in_flight: the interrupt probe's signal (Snapshot::turn_in_flight) -

TEST_CASE("turn_in_flight arms on submit and survives silent provider windows",
          "[session_state][regression]") {
    SessionState state("s-1");
    REQUIRE_FALSE(state.TakeSnapshot().turn_in_flight);

    // Armed unconditionally at submit -- before ANY wire event, so the
    // submit-to-first-event gap is covered too.
    state.OnChatSubmitted("interrupt me later");
    REQUIRE(state.TakeSnapshot().turn_in_flight);

    // The silent window: message stop with nothing pending. The DISPLAY
    // holds Working now (MaybeGoIdleLocked), and the probe stays armed --
    // the turn is alive until a terminal event says otherwise.
    state.FinalizeStreamingText();
    {
        const auto snap = state.TakeSnapshot();
        REQUIRE(snap.turn_in_flight);
        REQUIRE(snap.state == SessionStateKind::Working);
    }

    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    REQUIRE_FALSE(state.TakeSnapshot().turn_in_flight);
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Idle);
}

TEST_CASE("turn_in_flight: a first delta arms it without a submit (injected turns)",
          "[session_state]") {
    SessionState state("s-1");
    // A seedless turn triggered by a subagent completion never goes through
    // OnChatSubmitted -- the delta arming branch is its only arm site.
    state.AppendStreamingText("injected turn output");
    REQUIRE(state.TakeSnapshot().turn_in_flight);

    state.OnError("stream died");
    REQUIRE_FALSE(state.TakeSnapshot().turn_in_flight);   // cleared by the error
}

TEST_CASE("a notice shows on the notice line and leaves the turn alone",
          "[session_state][notice]") {
    // The untrusted-directory notice arrived as an error: the tab went to
    // Error and the turn in flight was dropped. A notice is information only.
    SessionState state("s-1");
    state.AppendStreamingText("working");
    state.OnNotice("project-local 1 agent in this directory are ignored");
    const auto snapshot = state.TakeSnapshot();
    CHECK(snapshot.turn_in_flight);
    CHECK(snapshot.state != SessionStateKind::Error);
    REQUIRE(snapshot.latest_notice.has_value());
    CHECK_FALSE(snapshot.latest_notice->is_error);
    CHECK(snapshot.latest_notice->message.find("ignored") != std::string::npos);
}

TEST_CASE("turn_in_flight: thinking-first turns arm it too, cleared by session end",
          "[session_state]") {
    SessionState state("s-1");
    state.AppendStreamingThinking("reasoning");
    REQUIRE(state.TakeSnapshot().turn_in_flight);

    state.OnSessionEnded();
    {
        const auto snap = state.TakeSnapshot();
        REQUIRE_FALSE(snap.turn_in_flight);   // terminal -- never survives the session
        REQUIRE(snap.state == SessionStateKind::Done);
    }
}

TEST_CASE("turn_in_flight: submit after a Done session still arms the probe",
          "[session_state][regression]") {
    SessionState state("s-1");
    state.OnSessionEnded();
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Done);
    REQUIRE_FALSE(state.TakeSnapshot().turn_in_flight);

    // OnChatSubmitted's display transition is Idle-only, but the PROBE must
    // arm regardless: the submit was accepted onto the wire, and a tab that
    // still reads Done is exactly where idle-ctrl+c used to kill the app.
    state.OnChatSubmitted("again");
    {
        const auto snap = state.TakeSnapshot();
        REQUIRE(snap.turn_in_flight);
        REQUIRE(snap.state == SessionStateKind::Done);   // display unchanged
    }

    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    REQUIRE_FALSE(state.TakeSnapshot().turn_in_flight);
}

TEST_CASE("turn_in_flight rides both the light and deep snapshots", "[session_state]") {
    SessionState state("s-1");
    state.OnChatSubmitted("snapshot me");
    REQUIRE(state.TakeLightSnapshot().turn_in_flight);
    REQUIRE(state.TakeSnapshot().turn_in_flight);

    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    REQUIRE_FALSE(state.TakeLightSnapshot().turn_in_flight);
    REQUIRE_FALSE(state.TakeSnapshot().turn_in_flight);
}

// --- desired_permission_mode: the queued shift+tab (ARCHITECTURE.md,
// "A queued switch lands only at a turn boundary") ---------------------------

TEST_CASE("desired permission mode rides both snapshots and is retired by matching metadata",
          "[session_state][run_mode]") {
    SessionState state("s-1");
    REQUIRE(state.TakeSnapshot().desired_permission_mode.empty());

    state.SetDesiredPermissionMode("bypass");
    REQUIRE(state.TakeLightSnapshot().desired_permission_mode == "bypass");
    REQUIRE(state.TakeSnapshot().desired_permission_mode == "bypass");

    // A metadata event carrying a DIFFERENT mode (the first apply of a raced
    // pair) must not retire the pending value -- only the mode the client
    // actually asked for is its confirmation.
    v1::SessionMetadataEvent intermediate;
    intermediate.set_permission_mode("normal");
    state.OnSessionMetadata(intermediate);
    REQUIRE(state.TakeSnapshot().desired_permission_mode == "bypass");

    v1::SessionMetadataEvent confirmed;
    confirmed.set_permission_mode("bypass");
    state.OnSessionMetadata(confirmed);
    REQUIRE(state.TakeSnapshot().desired_permission_mode.empty());
}

TEST_CASE("an error clears a pending desired permission mode", "[session_state][run_mode]") {
    // The queued change may never reach its apply-time metadata event (the
    // stream died, the server refused the queue); the pending marker must not
    // outlive the change it advertised.
    SessionState state("s-1");
    state.SetDesiredPermissionMode("allow-only");
    state.OnError("connection lost");
    CHECK(state.TakeSnapshot().desired_permission_mode.empty());
}

TEST_CASE("desired pause state rides the snapshot until metadata confirms it",
          "[session_state][pause]") {
    SessionState state("s-1");
    REQUIRE_FALSE(state.TakeSnapshot().desired_paused.has_value());
    state.SetDesiredPaused(true);
    CHECK(state.TakeLightSnapshot().desired_paused == std::optional<bool>(true));
    // An emission carrying the old state (a rename between presses) keeps it.
    v1::SessionMetadataEvent stale;
    stale.set_paused(false);
    state.OnSessionMetadata(stale);
    CHECK(state.TakeSnapshot().desired_paused == std::optional<bool>(true));
    v1::SessionMetadataEvent confirmed;
    confirmed.set_paused(true);
    state.OnSessionMetadata(confirmed);
    CHECK_FALSE(state.TakeSnapshot().desired_paused.has_value());
    // The failure path retires it too, as it does the run mode.
    state.SetDesiredPaused(false);
    state.OnError("connection lost");
    CHECK_FALSE(state.TakeSnapshot().desired_paused.has_value());
}

TEST_CASE("permission/confirmation requests set Waiting and are shown one at a time",
          "[session_state]") {
    SessionState state("s-1");

    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    pp->tool_name = "bash";
    state.SetPermissionRequest(std::move(pp));
    {
        auto snap = state.TakeSnapshot();
        REQUIRE(snap.state == SessionStateKind::Waiting);
        REQUIRE(snap.pending_permission.has_value());
        REQUIRE_FALSE(snap.pending_confirmation.has_value());
    }

    auto cp = std::make_unique<PendingConfirmation>();
    cp->request_id = "conf-1";
    state.SetConfirmationRequest(std::move(cp));
    {
        // A second request waits behind the one shown: dropping the shown
        // one left a worker parked on a prompt nothing would answer.
        auto snap = state.TakeSnapshot();
        REQUIRE(snap.pending_permission.has_value());
        REQUIRE_FALSE(snap.pending_confirmation.has_value());
    }

    state.ClearPendingFor("perm-1");
    {
        auto snap = state.TakeSnapshot();
        REQUIRE_FALSE(snap.pending_permission.has_value());
        REQUIRE(snap.pending_confirmation.has_value());
    }
}

TEST_CASE("a fresh assistant turn supersedes an unanswered prompt", "[session_state]") {
    SessionState state("s-1");
    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    state.SetPermissionRequest(std::move(pp));
    REQUIRE(state.TakeSnapshot().pending_permission.has_value());

    state.AppendStreamingText("moving on");
    auto snap = state.TakeSnapshot();
    REQUIRE_FALSE(snap.pending_permission.has_value());
    REQUIRE(snap.state == SessionStateKind::Thinking);
}

TEST_CASE("ClearPendingFor only clears the matching request id", "[session_state]") {
    SessionState state("s-1");
    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    state.SetPermissionRequest(std::move(pp));

    state.ClearPendingFor("some-other-id");
    REQUIRE(state.TakeSnapshot().pending_permission.has_value());

    state.ClearPendingFor("perm-1");
    REQUIRE_FALSE(state.TakeSnapshot().pending_permission.has_value());
}

TEST_CASE("a plugin prompt sets Waiting and queues with the other pending modals",
          "[session_state]") {
    SessionState state("s-1");

    auto ask = std::make_unique<PendingPluginPrompt>();
    ask->request_id = "ask-1";
    ask->kind = "ask";
    ask->payload = nlohmann::json{{"questions", 1}};
    state.SetPluginPrompt(std::move(ask));
    {
        auto snap = state.TakeSnapshot();
        REQUIRE(snap.state == SessionStateKind::Waiting);
        REQUIRE(snap.pending_prompt.has_value());
        CHECK(snap.pending_prompt->kind == "ask");   // verbatim request storage
        CHECK(snap.pending_prompt->payload == nlohmann::json{{"questions", 1}});
        REQUIRE_FALSE(snap.pending_permission.has_value());
        REQUIRE_FALSE(snap.pending_confirmation.has_value());
    }

    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    state.SetPermissionRequest(std::move(pp));
    REQUIRE(state.TakeSnapshot().pending_prompt.has_value());
    REQUIRE_FALSE(state.TakeSnapshot().pending_permission.has_value());

    state.ClearPendingFor("ask-1");
    REQUIRE_FALSE(state.TakeSnapshot().pending_prompt.has_value());
    REQUIRE(state.TakeSnapshot().pending_permission.has_value());
}

TEST_CASE("ClearPendingFor matches an ask by request id and MaybeGoIdle resets Waiting",
          "[session_state]") {
    SessionState state("s-1");
    auto ask = std::make_unique<PendingPluginPrompt>();
    ask->request_id = "ask-1";
    state.SetPluginPrompt(std::move(ask));

    state.ClearPendingFor("ask-other");
    REQUIRE(state.TakeSnapshot().pending_prompt.has_value());
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Waiting);

    state.ClearPendingFor("ask-1");
    REQUIRE_FALSE(state.TakeSnapshot().pending_prompt.has_value());

    state.OnPendingResolved();
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Idle);
}

TEST_CASE("a fresh assistant turn and terminal events clear a pending ask", "[session_state]") {
    SECTION("new turn") {
        SessionState state("s-1");
        auto ask = std::make_unique<PendingPluginPrompt>();
        ask->request_id = "ask-1";
        state.SetPluginPrompt(std::move(ask));
        state.AppendStreamingText("moving on");
        REQUIRE_FALSE(state.TakeSnapshot().pending_prompt.has_value());
    }
    SECTION("error") {
        SessionState state("s-1");
        auto ask = std::make_unique<PendingPluginPrompt>();
        ask->request_id = "ask-1";
        state.SetPluginPrompt(std::move(ask));
        state.OnError("dead");
        REQUIRE_FALSE(state.TakeSnapshot().pending_prompt.has_value());
    }
    SECTION("session ended") {
        SessionState state("s-1");
        auto ask = std::make_unique<PendingPluginPrompt>();
        ask->request_id = "ask-1";
        state.SetPluginPrompt(std::move(ask));
        state.OnSessionEnded();
        REQUIRE_FALSE(state.TakeSnapshot().pending_prompt.has_value());
    }
    SECTION("turn completed (a cancel ends the turn without a message stop)") {
        // OnTurnCompleted already reset pending_permission_/pending_confirmation_
        // for exactly this reason (pending.CancelAll denies a parked prompt on
        // the client's behalf, with no answer ever traveling back through
        // Answer*) -- pending_prompt_ was left out, an inconsistency: ESC during
        // an ask_user tool call left the tab Waiting with a dead ask modal
        // that resolved nothing when answered.
        SessionState state("s-1");
        auto ask = std::make_unique<PendingPluginPrompt>();
        ask->request_id = "ask-1";
        state.SetPluginPrompt(std::move(ask));
        state.OnTurnCompleted(v1::TurnCompletedEvent{});
        REQUIRE_FALSE(state.TakeSnapshot().pending_prompt.has_value());
    }
}

TEST_CASE("OnToolStarted carries the call's input through to the snapshot, "
          "for the live row's SummarizeToolInput",
          "[session_state][tool]") {
    // A tool with no Tool::Summary sends an empty wire summary; the input is
    // then what the live row draws from.
    v1::ToolExecutionEvent evt = StartTool("t-1", "bash");
    (*evt.mutable_input()->mutable_fields())["command"].set_string_value("ls -la");

    SessionState state("s-1");
    state.OnToolStarted(evt);

    const auto snapshot = state.TakeSnapshot();
    REQUIRE(snapshot.tools.size() == 1);
    CHECK(snapshot.tools[0].input->at("command") == "ls -la");

    const auto light = state.TakeLightSnapshot();
    REQUIRE(light.tools.size() == 1);
    CHECK(light.tools[0].input->at("command") == "ls -la");
    // Shared, not deep-copied: every snapshot points at the one parsed input.
    CHECK(light.tools[0].input == snapshot.tools[0].input);
}

TEST_CASE("tool tracking: start -> deltas -> finish, keyed by tool_use_id", "[session_state]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    state.OnToolOutputDelta("t-1", "line one\n");
    state.OnToolOutputDelta("t-1", "line two\n");

    // A delta for an unknown id is dropped, not misattributed to the active tool.
    state.OnToolOutputDelta("t-unknown", "should not appear");

    auto before_finish = state.TakeSnapshot();
    REQUIRE(before_finish.tools.size() == 1);
    // TakeSnapshot carries the output (a focused live tool row shows its
    // tail) as the SAME shared view the light snapshot hands out: no copy.
    REQUIRE(before_finish.tools[0].buffered_output != nullptr);
    REQUIRE(before_finish.tools[0].started);
    CHECK(before_finish.tools[0].buffered_output ==
          state.TakeLightSnapshot(/*include_tool_output=*/true).tools[0].buffered_output);

    auto light = state.TakeLightSnapshot(/*include_tool_output=*/true);
    REQUIRE(light.tools.size() == 1);
    REQUIRE(light.tools[0].buffered_output != nullptr);
    REQUIRE(*light.tools[0].buffered_output == "line one\nline two\n");

    state.OnToolFinished("t-1", FinishTool(/*is_error=*/false));
    auto after_finish = state.TakeSnapshot();
    REQUIRE_FALSE(after_finish.tools[0].started);
    REQUIRE_FALSE(after_finish.tools[0].is_error);

    // A delta arriving after finish for the same id is dropped -- it is no
    // longer the active execution.
    state.OnToolOutputDelta("t-1", "late, must not append");
    REQUIRE(state.TakeLightSnapshot(/*include_tool_output=*/true).tools[0].buffered_output !=
            nullptr);
    REQUIRE(*state.TakeLightSnapshot(/*include_tool_output=*/true).tools[0].buffered_output ==
            "line one\nline two\n");
}

// THE BUG this guards against: the server measured a call's wall time
// (ToolLifecycleEvent::duration) but it never reached the wire, and even the
// timestamp the client DID store went unrendered -- so a live "bash, bash,
// bash" list carried no clock or elapsed time until the whole turn ended.
// This is the storage half: duration_ms lands on the finish event and stays
// off the start event, and HasRunningTool is the pump's tick source while a
// tool is still going.
TEST_CASE("OnToolFinished records duration_ms; HasRunningTool tracks the "
          "in-flight window",
          "[session_state]") {
    SessionState state("s-1");
    REQUIRE_FALSE(state.HasRunningTool());

    state.OnToolStarted(StartTool("t-1"));
    REQUIRE(state.HasRunningTool());
    // duration is meaningless before finish; TakeSnapshot's ToolExecutionState
    // must not show a stale/zero value as if the call had already been timed.
    REQUIRE(state.TakeSnapshot().tools[0].duration.count() < 0);

    state.OnToolFinished("t-1", FinishTool(/*is_error=*/false, /*duration_ms=*/1234));
    REQUIRE_FALSE(state.HasRunningTool());
    REQUIRE(state.TakeSnapshot().tools[0].duration == std::chrono::milliseconds(1234));
}

TEST_CASE("HasRunningTool is true iff ANY parallel tool is still active",
          "[session_state]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    state.OnToolStarted(StartTool("t-2"));
    REQUIRE(state.HasRunningTool());

    state.OnToolFinished("t-1", FinishTool());
    REQUIRE(state.HasRunningTool());   // t-2 is still going

    state.OnToolFinished("t-2", FinishTool());
    REQUIRE_FALSE(state.HasRunningTool());
}

// --- background bash rows (ARCHITECTURE.md "Background bash rows") --------

TEST_CASE("a background task promotes its ToolExecutionEvent row rather than duplicating it",
          "[session_state][background]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));           // the gating ack
    state.OnBackgroundTask(
        BackgroundEvent("t-1", v1::BackgroundTaskEvent::STARTED, "make -j8"));
    // The synchronous call ack: the launching tool call returns quickly even
    // though the detached process keeps running.
    state.OnToolFinished("t-1", FinishTool());

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.tools.size() == 1);   // promoted, not a second row
    CHECK(snap.tools[0].is_background);
    CHECK(snap.tools[0].started);      // the background task is still live
    CHECK(snap.tools[0].summary == "make -j8");
}

TEST_CASE("alt+b counts only running foreground calls whose tool is backgroundable",
          "[session_state][background]") {
    SessionState state("s-1");
    auto bash = StartTool("t-1");
    bash.set_backgroundable(true);
    state.OnToolStarted(bash);
    state.OnToolStarted(StartTool("t-2", "read"));   // not backgroundable
    CHECK(state.BackgroundableToolsRunning() == 1);
    // The snapshot's rows carry it too: Copy dropped the field.
    const auto rows = state.TakeSnapshot().tools;
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].backgroundable);
    CHECK_FALSE(rows[1].backgroundable);

    // Moved: the BackgroundTaskEvent promotes the row, so a second press has
    // nothing left to move.
    state.OnBackgroundTask(
        BackgroundEvent("t-1", v1::BackgroundTaskEvent::STARTED, "make -j8"));
    state.OnToolFinished("t-1", FinishTool());
    CHECK(state.BackgroundableToolsRunning() == 0);
}

TEST_CASE("OnTurnCompleted keeps a LIVE background row but sweeps a finished one",
          "[session_state][background]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    state.OnBackgroundTask(BackgroundEvent("t-1", v1::BackgroundTaskEvent::STARTED));
    state.OnToolFinished("t-1", FinishTool());   // ack; the task itself keeps running

    // The turn that launched it ends while the background task is still
    // running -- its row must survive the panel reset, unlike a foreground
    // tool row.
    state.OnToolStarted(StartTool("t-2"));       // an ordinary foreground tool, same turn
    state.OnToolFinished("t-2", FinishTool());
    state.OnTurnCompleted(v1::TurnCompletedEvent{});

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.tools.size() == 1);
    CHECK(snap.tools[0].tool_use_id == "t-1");   // t-2 (foreground) was swept
    CHECK(snap.tools[0].is_background);
    CHECK(snap.tools[0].started);

    // The background task finishes, possibly turns later. Its terminal event
    // closes the row that has been sitting live since before.
    state.OnBackgroundTask(BackgroundEvent("t-1", v1::BackgroundTaskEvent::COMPLETED));
    auto after_terminal = state.TakeSnapshot();
    REQUIRE(after_terminal.tools.size() == 1);
    CHECK_FALSE(after_terminal.tools[0].started);
    CHECK_FALSE(after_terminal.tools[0].is_error);

    // The NEXT turn boundary sweeps the now-finished background row, same as
    // any other finished row.
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    CHECK(state.TakeSnapshot().tools.empty());
}

TEST_CASE("a background task's terminal event REOPENS a row the panel already swept",
          "[session_state][background]") {
    // The doc's own words: "a client keyed by tool_use_id alone must
    // tolerate a row reopening after its finish event." Simulates the STARTED
    // notice never having reached this client (or the row already having
    // been sitting quiescent past a turn boundary) -- the terminal event is
    // the first this client hears of the task, and must still surface it.
    SessionState state("s-1");
    state.OnBackgroundTask(
        BackgroundEvent("t-9", v1::BackgroundTaskEvent::FAILED, "flaky-build.sh"));

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.tools.size() == 1);
    CHECK(snap.tools[0].is_background);
    CHECK_FALSE(snap.tools[0].started);
    CHECK(snap.tools[0].is_error);
    CHECK(snap.tools[0].summary == "flaky-build.sh");
    CHECK(snap.tools[0].tool_name == "bash");
}

TEST_CASE("a reopened background row is labeled by the event's tool, not assumed to be bash",
          "[session_state][background]") {
    SessionState state("s-1");
    state.OnBackgroundTask(BackgroundEvent("t-py", v1::BackgroundTaskEvent::COMPLETED,
                                           "print(1)", "python_exec"));
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.tools.size() == 1);
    CHECK(snap.tools[0].tool_name == "python_exec");
}

TEST_CASE("a background row's own end carries no earlier error and no ack duration",
          "[session_state][background]") {
    // A STARTED that reopened a failed row left it marked failed, and a
    // finished row showed its launching call's ack (milliseconds) as the
    // task's runtime.
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    state.OnBackgroundTask(BackgroundEvent("t-1", v1::BackgroundTaskEvent::STARTED));
    state.OnToolFinished("t-1", FinishTool(/*is_error=*/false, /*duration_ms=*/5));
    state.OnBackgroundTask(BackgroundEvent("t-1", v1::BackgroundTaskEvent::FAILED));
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.tools.size() == 1);
    CHECK(snap.tools[0].is_error);
    CHECK(snap.tools[0].duration.count() == -1);

    state.OnBackgroundTask(BackgroundEvent("t-1", v1::BackgroundTaskEvent::STARTED));
    snap = state.TakeSnapshot();
    REQUIRE(snap.tools.size() == 1);
    CHECK(snap.tools[0].started);
    CHECK_FALSE(snap.tools[0].is_error);
}

TEST_CASE("OnTurnCompleted records occupancy and clears tools, but does not set Done",
          "[session_state]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    state.OnToolFinished("t-1", FinishTool());
    state.FinalizeStreamingText();   // the message_stop that precedes TurnCompletedEvent
    // Working, not Idle: this is a tool-first turn (OnToolStarted arms
    // turn_in_flight_ the same way a delta would), and the turn has not
    // completed yet -- turn_in_flight_ outranks the display state exactly
    // like the silent-provider-window case does.
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);

    v1::TurnCompletedEvent evt;
    evt.mutable_usage()->set_input_tokens(100);
    evt.mutable_usage()->set_output_tokens(42);
    state.OnTurnCompleted(evt);

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.state == SessionStateKind::Idle);   // NOT Done -- turn end != session end
    REQUIRE(snap.context_tokens == 100);   // what the model received; output is not context
    REQUIRE(snap.tools.empty());
}

TEST_CASE("OnError sets Error and clears pending modals; sticky against OnTurnCompleted",
          "[session_state]") {
    SessionState state("s-1");
    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    state.SetPermissionRequest(std::move(pp));

    state.OnError("provider exploded");
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.state == SessionStateKind::Error);
    REQUIRE_FALSE(snap.pending_permission.has_value());

    v1::TurnCompletedEvent evt;
    state.OnTurnCompleted(evt);
    // The turn's completion bookkeeping must not silently clear an in-flight error.
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Error);
}

TEST_CASE("OnSendFailed surfaces the failure but leaves the pending modal and state_ alone",
          "[session_state]") {
    // Answer*'s own comment is "leave the modal up so the user can retry" on
    // a stream->Send() failure -- calling OnError there (as it used to)
    // directly contradicted that: OnError unconditionally clears every
    // pending_* field and sets state_ = Error, making the very prompt the
    // user was trying to answer vanish with nothing left to retry.
    SessionState state("s-1");
    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    state.SetPermissionRequest(std::move(pp));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Waiting);

    state.OnSendFailed("cannot answer: the stream is closing or stalled");
    auto snap = state.TakeSnapshot();
    CHECK(snap.state == SessionStateKind::Waiting);   // unchanged -- NOT Error
    REQUIRE(snap.pending_permission.has_value());      // the modal survives, retriable
    CHECK(snap.pending_permission->request_id == "perm-1");
    // The failure is still visible, just not destructive.
    REQUIRE(snap.latest_notice.has_value());
    CHECK(snap.latest_notice->is_error);
}

TEST_CASE("a genuinely new turn clears a sticky Error; a stray same-turn delta does not",
          "[session_state]") {
    // The bug: Error was sticky against EVERY later event, including a
    // brand-new turn's own first delta -- once set, a tab stayed Error (no
    // attention glyph, no "cancelling..." on ESC) for the rest of the
    // session, even after the user successfully tried again.
    SessionState state("s-1");
    state.OnError("rate limited");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Error);

    // The turn that just errored ended (OnError sets turn_ended_), so this
    // delta opens a NEW turn (the explicit-submit path and the seedless
    // "injected turn" path both go through the same turn_ended_ detection --
    // see AppendStreamingText).
    state.AppendStreamingText("trying again");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Thinking);

    // Negative case: a stray event that belongs to the SAME (already-ended)
    // turn must not clear Error. FinalizeStreamingText/MaybeGoIdleLocked's
    // Error early-return only holds once nothing has re-armed turn_ended_;
    // simulate that by finalizing straight after OnError with no new delta.
    SessionState state2("s-2");
    state2.OnError("rate limited");
    v1::TurnCompletedEvent stale_completion;
    state2.OnTurnCompleted(stale_completion);   // a stray terminal event for the dead turn
    REQUIRE(state2.TakeSnapshot().state == SessionStateKind::Error);
}

TEST_CASE("a new turn clears Error via thinking too (thinking-first turns)",
          "[session_state]") {
    SessionState state("s-1");
    state.OnError("stream died");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Error);

    state.AppendStreamingThinking("reasoning about the retry");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Thinking);
}

TEST_CASE("OnSessionEnded is the real Done signal, not turn completion", "[session_state]") {
    SessionState state("s-1");
    state.AppendStreamingText("still going");
    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    state.SetPermissionRequest(std::move(pp));

    state.OnSessionEnded();
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.state == SessionStateKind::Done);
    REQUIRE_FALSE(snap.pending_permission.has_value());
}

TEST_CASE("IsEnded latches: nothing after OnSessionEnded un-ends the session",
          "[session_state]") {
    // IsEnded was state_ == Done, and Done is not sticky: the refusal
    // RefuseIfEnded reports goes through OnError (state_ = Error), so the
    // SECOND send into an ended session passed the check and was queued
    // onto a dead stream. A stray late event did the same.
    SessionState state("s-1");
    CHECK_FALSE(state.IsEnded());
    state.OnSessionEnded();
    CHECK(state.IsEnded());
    state.OnError("cannot send: this session has ended");
    CHECK(state.IsEnded());
    state.AppendStreamingText("a late delta");
    CHECK(state.IsEnded());
}

// --- Scrollback paging -------------------------------------------------------

namespace {

v1::StoredMessage MakeMessage(int64_t seq) {
    v1::StoredMessage m;
    m.set_seq(seq);
    return m;
}

v1::GetMessagesResponse PageOf(std::vector<int64_t> seqs_desc, bool has_more) {
    v1::GetMessagesResponse resp;
    for (auto s : seqs_desc) *resp.add_messages() = MakeMessage(s);
    resp.set_has_more(has_more);
    return resp;
}

}  // namespace

TEST_CASE("first scrollback page becomes the window", "[session_state][scrollback]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({20, 19, 18}, /*has_more=*/true));

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 3);
    REQUIRE(snap.scrollback_page->front().seq() == 20);
    REQUIRE(snap.scrollback_page->back().seq() == 18);
    REQUIRE(snap.has_earlier_messages);
    REQUIRE(snap.last_loaded_seq == 18);
    REQUIRE(state.CanLoadMore());
}

// THE RENDER-FREEZE REGRESSION: the persisted user row only reached a page
// through a fetch, and nothing fetched mid-turn, so a submitted message did
// not render until the turn ENDED -- after the assistant's streaming reply.
// OnChatSubmitted echoes the turn optimistically; a page apply past the
// submit-time baseline retires it in favor of the persisted (expanded) row.
TEST_CASE("a submitted turn echoes optimistically until the persisted row lands",
          "[session_state][optimistic]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({10, 9}, /*has_more=*/false));

    state.OnChatSubmitted("hi @test.tar.gz");
    auto snap = state.TakeSnapshot();
    CHECK(snap.pending_user_text == "hi @test.tar.gz");
    CHECK(snap.state == SessionStateKind::Working);   // accepted onto the wire

    SECTION("a page apply with no newer seq keeps the echo") {
        // The server has not persisted anything yet (a raced fetch).
        state.ApplyScrollbackPage(PageOf({10, 9}, /*has_more=*/false));
        CHECK(state.TakeSnapshot().pending_user_text == "hi @test.tar.gz");
    }

    SECTION("a page apply past the baseline retires the echo once ITS row lands") {
        // The user row (seq 11) is now in the page -- and it is the row's own
        // presence (a text-bearing user row past the baseline) that retires
        // the echo, not merely "any newer seq".
        v1::GetMessagesResponse resp;
        *resp.add_messages() = MakeMessage(11);
        resp.mutable_messages(0)->mutable_message()->set_role(v1::ROLE_USER);
        resp.mutable_messages(0)->mutable_message()->add_content()
            ->mutable_text()->set_text("hi @expanded.tar.gz");
        state.ApplyScrollbackPage(resp);
        CHECK(state.TakeSnapshot().pending_user_text.empty());
        CHECK(state.TakeSnapshot().scrollback_page->front().seq() == 11);
    }

    SECTION("a row the server wrote or a signal delivered does not retire the echo") {
        // A task's result and a delivered signal are text-bearing USER rows
        // too; counted, they retired the echo before its own row landed.
        v1::GetMessagesResponse resp;
        for (const auto& [seq, text] :
             std::vector<std::pair<int64_t, std::string>>{
                 {12, "<signal source=\"sessions\" from=\"s-2\">\nping\n</signal>"},
                 {11, "<task-result tool_use_id=\"t\" status=\"ok\">\ndone\n</task-result>"}}) {
            auto* row = resp.add_messages();
            *row = MakeMessage(seq);
            row->mutable_message()->set_role(v1::ROLE_USER);
            row->mutable_message()->add_content()->mutable_text()->set_text(text);
        }
        state.ApplyScrollbackPage(resp);
        CHECK(state.TakeSnapshot().pending_user_text == "hi @test.tar.gz");
    }

    SECTION("the previous turn's OUTPUT does not retire a queued echo") {
        // THE VANISHING-QUEUED-MESSAGE BUG: a second submit while the agent
        // is mid-turn waits in the server's work queue (its user row
        // persists only at pop). The running turn's assistant rows are
        // newer than the baseline, but they are not user rows -- the echo
        // must survive until the queued message's OWN row lands.
        state.OnChatSubmitted("second message");
        v1::GetMessagesResponse resp;
        *resp.add_messages() = MakeMessage(11);
        resp.mutable_messages(0)->mutable_message()->set_role(v1::ROLE_ASSISTANT);
        resp.mutable_messages(0)->mutable_message()->add_content()
            ->mutable_text()->set_text("still working...");
        state.ApplyScrollbackPage(resp);
        const auto after = state.TakeSnapshot();
        REQUIRE(after.pending_user_messages.size() == 2);
        CHECK(after.pending_user_messages[0].text == "hi @test.tar.gz");
        CHECK(after.pending_user_messages[1].text == "second message");

        // The queued turn pops: its user row lands and retires the FIRST
        // echo; the second survives for its own row.
        v1::GetMessagesResponse popped;
        *popped.add_messages() = MakeMessage(12);
        popped.mutable_messages(0)->mutable_message()->set_role(v1::ROLE_USER);
        popped.mutable_messages(0)->mutable_message()->add_content()
            ->mutable_text()->set_text("hi @expanded.tar.gz");
        state.ApplyScrollbackPage(popped);
        const auto paired = state.TakeSnapshot();
        REQUIRE(paired.pending_user_messages.size() == 1);
        CHECK(paired.pending_user_messages[0].text == "second message");
    }

    SECTION("a user row two fetches both return retires one echo, not two") {
        // Two overlapping newest fetches return the same page: the second
        // apply counted the held row again and retired the queued echo
        // whose row had not landed.
        state.OnChatSubmitted("second message");
        v1::GetMessagesResponse resp;
        *resp.add_messages() = MakeMessage(11);
        resp.mutable_messages(0)->mutable_message()->set_role(v1::ROLE_USER);
        resp.mutable_messages(0)->mutable_message()->add_content()
            ->mutable_text()->set_text("hi @expanded.tar.gz");
        state.ApplyScrollbackPage(resp);
        state.ApplyScrollbackPage(resp);
        const auto after = state.TakeSnapshot();
        REQUIRE(after.pending_user_messages.size() == 1);
        CHECK(after.pending_user_messages[0].text == "second message");
    }

    SECTION("an error clears the echo: nothing will retire it otherwise") {
        state.OnError("connection lost");
        CHECK(state.TakeSnapshot().pending_user_text.empty());
    }

    SECTION("a session end clears the echo") {
        state.OnSessionEnded();
        CHECK(state.TakeSnapshot().pending_user_text.empty());
    }

    SECTION("a cancelled queued turn removes its echo") {
        // The server accepted the turn (TurnQueuedEvent), then it was
        // cancelled before it ran: the echo goes -- its row will never land.
        state.OnTurnQueued(7, "hi @test.tar.gz", /*steered=*/false);
        REQUIRE(state.TakeSnapshot().pending_user_messages.front().turn_id == 7);
        state.OnTurnCanceled(7, /*removed=*/true);
        CHECK(state.TakeSnapshot().pending_user_messages.empty());
    }

    SECTION("a queued turn that starts marks its echo running; steered is kept") {
        state.OnTurnQueued(7, "hi @test.tar.gz", /*steered=*/false);
        CHECK_FALSE(state.TakeSnapshot().pending_user_messages.front().started);
        state.OnTurnStarted(7);
        CHECK(state.TakeSnapshot().pending_user_messages.front().started);

        state.OnChatSubmitted("steer me");
        state.OnTurnQueued(8, "steer me", /*steered=*/true);
        const auto snap_after = state.TakeSnapshot();
        REQUIRE(snap_after.pending_user_messages.size() == 2);
        CHECK(snap_after.pending_user_messages[1].steered);
        CHECK_FALSE(snap_after.pending_user_messages[1].started);
    }

    SECTION("a start that beat its own ack still marks the echo running") {
        // The server acks after the push; the worker can pop in between.
        state.OnTurnStarted(7);
        state.OnTurnQueued(7, "hi @test.tar.gz", /*steered=*/false);
        CHECK(state.TakeSnapshot().pending_user_messages.front().started);
    }

    SECTION("a cancel that lost the race keeps the echo and says so") {
        state.OnTurnQueued(7, "hi @test.tar.gz", /*steered=*/false);
        state.OnTurnCanceled(7, /*removed=*/false);
        const auto snap_after = state.TakeSnapshot();
        REQUIRE(snap_after.pending_user_messages.size() == 1);
        CHECK(snap_after.latest_notice.has_value());   // the click is not silent
    }
}

TEST_CASE("snapshots between applies share one page buffer", "[session_state][perf]") {
    // The per-event deep copy: TakeSnapshot used to copy every stored message
    // on EVERY wire event (one call per maintenance pass), which during a
    // busy turn meant a full-window copy per stream delta. The page is now
    // copy-on-apply: successive snapshots between applies are the SAME
    // buffer, and only an apply that changes rows produces a new one.
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({5, 4, 3}, /*has_more=*/false));
    auto first = state.TakeSnapshot();
    auto second = state.TakeSnapshot();
    REQUIRE(first.scrollback_page != nullptr);
    CHECK(first.scrollback_page.get() == second.scrollback_page.get());

    state.ApplyScrollbackPage(PageOf({6, 5, 4, 3}, /*has_more=*/false));
    auto third = state.TakeSnapshot();
    CHECK(third.scrollback_page.get() != first.scrollback_page.get());
    CHECK(third.scrollback_page->front().seq() == 6);
    // The old snapshot's view is untouched by the new apply.
    CHECK(first.scrollback_page->front().seq() == 5);
}

TEST_CASE("an older page prepends, growing the window", "[session_state][scrollback]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({20, 19, 18}, /*has_more=*/true));
    state.ApplyScrollbackPage(PageOf({17, 16}, /*has_more=*/false));

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 5);
    REQUIRE(snap.scrollback_page->front().seq() == 20);
    REQUIRE(snap.scrollback_page->back().seq() == 16);
    REQUIRE(snap.last_loaded_seq == 16);
    REQUIRE_FALSE(snap.has_earlier_messages);
    REQUIRE_FALSE(state.CanLoadMore());
}

TEST_CASE("a page newer than the current window replaces it (bounded memory)",
          "[session_state][scrollback]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({10, 9, 8}, /*has_more=*/true));
    state.ApplyScrollbackPage(PageOf({30, 29}, /*has_more=*/true));   // e.g. a fresh live page

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 2);
    REQUIRE(snap.scrollback_page->front().seq() == 30);
}

TEST_CASE("an empty page still propagates has_more", "[session_state][scrollback]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({}, /*has_more=*/true));
    REQUIRE(state.CanLoadMore());

    state.ApplyScrollbackPage(PageOf({}, /*has_more=*/false));
    REQUIRE_FALSE(state.CanLoadMore());
}

// --- Delta applies (GetMessagesRequest.after_seq) -----------------------------
// The transcript is append-only with immutable rows, so a client holding rows
// through seq N fetches only seq > N, ascending. The merge must grow the
// window at its newest end, never replace it -- and never read has_more
// ("more newer rows") as an older-history affordance.

TEST_CASE("a delta page merges onto the window's newest end, growing it",
          "[session_state][scrollback][delta]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({20, 19, 18}, /*has_more=*/true));
    REQUIRE(state.CanLoadMore());   // older history exists

    v1::GetMessagesResponse delta;   // ascending: [21, 22]
    *delta.add_messages() = MakeMessage(21);
    *delta.add_messages() = MakeMessage(22);
    state.ApplyScrollbackPage(delta, /*delta=*/true);

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 5);   // grown, not replaced
    CHECK(snap.scrollback_page->front().seq() == 22);
    CHECK(snap.scrollback_page->back().seq() == 18);
    CHECK(snap.last_loaded_seq == 18);
    // has_more on an ascending delta says nothing about OLDER pages: the
    // load-older affordance must survive untouched.
    CHECK(state.CanLoadMore());
}

TEST_CASE("a delta page that skips held rows merges the rest; a hole flags the gap",
          "[session_state][scrollback][delta]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({20, 19, 18}, /*has_more=*/true));

    SECTION("overlapping rows are skipped, held rows kept") {
        v1::GetMessagesResponse delta;
        *delta.add_messages() = MakeMessage(21);
        *delta.add_messages() = MakeMessage(20);   // already held
        state.ApplyScrollbackPage(delta, /*delta=*/true);
        const auto snap = state.TakeSnapshot();
        REQUIRE(snap.scrollback_page->size() == 4);
        CHECK(snap.scrollback_page->front().seq() == 21);
        CHECK_FALSE(snap.scrollback_gap);
    }

    SECTION("a seq discontinuity records scrollback_gap") {
        // 21 is missing server-side (discarded): 22 arrives with a hole below it.
        v1::GetMessagesResponse delta;
        *delta.add_messages() = MakeMessage(22);
        state.ApplyScrollbackPage(delta, /*delta=*/true);
        const auto snap = state.TakeSnapshot();
        CHECK(snap.scrollback_page->front().seq() == 22);
        CHECK(snap.scrollback_gap);
    }
}

TEST_CASE("an empty delta page does not touch the load-older affordance",
          "[session_state][scrollback][delta]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({20, 19}, /*has_more=*/true));
    REQUIRE(state.CanLoadMore());

    // Nothing new persisted: the server's after_seq response is empty (and
    // its has_more would be false) -- but older history still exists.
    v1::GetMessagesResponse delta;
    delta.set_has_more(false);
    state.ApplyScrollbackPage(delta, /*delta=*/true);
    CHECK(state.CanLoadMore());
}

// --- Mid-turn content-matched retirement -------------------------------------
// A tool round finishing persists its rows server-side WHILE the turn keeps
// streaming; a mid-turn fetch must be able to swap those in without wiping
// the still-live material (the old coarse clear finalized EVERYTHING -- the
// "collapsible only at turn end or on submit" inconsistency). Retirement is
// keyed to content the applied rows prove persisted.

namespace {

v1::StoredMessage AssistantText(int64_t seq, const std::string& text) {
    v1::StoredMessage m;
    m.set_seq(seq);
    m.mutable_message()->set_role(v1::ROLE_ASSISTANT);
    m.mutable_message()->add_content()->mutable_text()->set_text(text);
    return m;
}

v1::StoredMessage ToolResultRow(int64_t seq, const std::string& tool_use_id) {
    v1::StoredMessage m;
    m.set_seq(seq);
    m.mutable_message()->set_role(v1::ROLE_USER);
    m.mutable_message()->add_content()->mutable_tool_result()->set_tool_use_id(tool_use_id);
    return m;
}

v1::ToolExecutionEvent ToolStart(const std::string& id) {
    v1::ToolExecutionEvent evt;
    evt.set_tool_use_id(id);
    evt.set_tool_name("bash");
    evt.set_started(true);
    return evt;
}

v1::ToolExecutionEvent ToolEnd(const std::string& id) {
    v1::ToolExecutionEvent evt;
    evt.set_tool_use_id(id);
    evt.set_started(false);
    return evt;
}

}  // namespace

TEST_CASE("a mid-turn apply retires exactly the live segments the page proves persisted",
          "[session_state][retire]") {
    SessionState state("s-1");
    // Round one: text block, then a tool call that already finished.
    state.AppendStreamingText("round one text");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t1"));
    state.OnToolFinished("t1", ToolEnd("t1"));
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 2);   // [Text, Tool]

    // The page lands with round one's rows: the assistant text and t1's result.
    v1::GetMessagesResponse resp;
    *resp.add_messages() = ToolResultRow(12, "t1");
    *resp.add_messages() = AssistantText(11, "round one text");
    state.ApplyScrollbackPage(resp);

    snap = state.TakeSnapshot();
    CHECK(snap.live_segments.empty());
    CHECK(snap.has_streaming_text == false);
    // The finished row stays in the panel's tools list until turn end
    // (OnTurnCompleted sweeps it); only its LIVE segment retires here.
    REQUIRE(snap.tools.size() == 1);
    CHECK_FALSE(snap.tools[0].started);
}

TEST_CASE("a retirement rebuilds this turn's flat text, not an older turn's leftovers",
          "[session_state][retire]") {
    // Retire rebuilt the flat accumulation from every surviving segment: a
    // previous turn's segment no page had retired yet came back as the new
    // turn's text.
    SessionState state("s-1");
    state.AppendStreamingText("old turn");
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    state.AppendStreamingText("new turn");
    REQUIRE(state.FlatStreamingText() == "new turn");

    v1::GetMessagesResponse resp;
    *resp.add_messages() = AssistantText(3, "something else");
    state.ApplyScrollbackPage(resp);
    CHECK(state.FlatStreamingText() == "new turn");
}

TEST_CASE("a snapshot's live segment carries the seq it opened after", "[session_state][retire]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({7, 6}, /*has_more=*/false));
    state.AppendStreamingText("hi");
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    CHECK(snap.live_segments[0].opened_after_seq == 7);
}

TEST_CASE("an older block retires no newer segment of the same text",
          "[session_state][retire]") {
    SessionState state("s-1");
    // The window holds an earlier turn's "Let me check." already.
    v1::GetMessagesResponse held;
    *held.add_messages() = AssistantText(5, "Let me check.");
    state.ApplyScrollbackPage(held);

    // This turn says it again, then calls a tool: closed, not persisted yet.
    state.AppendStreamingText("Let me check.");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t1"));
    // A mid-turn page carrying only the old row (an unrelated refetch): it
    // must not stand in for the new segment.
    state.ApplyScrollbackPage(held);
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 2);
    CHECK(snap.live_segments[0].Text() == "Let me check.");
}

TEST_CASE("an older page evicting the newest rows lowers no retirement floor",
          "[session_state][retire]") {
    // The floor followed the window's newest seq, which an older page
    // lowers by evicting the newest rows: a segment opened then was open to
    // an earlier turn's block a later refetch brought back.
    SessionState state("s-1");
    state.SetBounds(/*scrollback_max_messages=*/3, /*tool_output_buffer_bytes=*/64 * 1024);
    v1::GetMessagesResponse held;
    *held.add_messages() = AssistantText(10, "Let me check.");
    held.set_has_more(true);
    state.ApplyScrollbackPage(held);
    state.ApplyScrollbackPage(PageOf({9, 8, 7}, /*has_more=*/true));   // 10 evicted
    REQUIRE(state.TakeSnapshot().scrollback_page->front().seq() == 9);

    state.AppendStreamingText("Let me check.");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t1"));
    state.ApplyScrollbackPage(held);   // the earlier turn's row again
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 2);
    CHECK(snap.live_segments[0].Text() == "Let me check.");
}

TEST_CASE("a retired open block closes, so the next delta fuses onto nothing older",
          "[session_state][retire]") {
    SessionState state("s-1");
    state.AppendStreamingText("alpha");
    state.FinalizeStreamingText();
    state.AppendStreamingText("ok");   // open: its page beats the block's stop
    v1::GetMessagesResponse resp;
    *resp.add_messages() = AssistantText(9, "ok");
    state.ApplyScrollbackPage(resp);
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    CHECK(snap.live_segments[0].Text() == "alpha");
    state.AppendStreamingText("next");
    snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 2);
    CHECK(snap.live_segments[0].Text() == "alpha");
    CHECK(snap.live_segments[1].Text() == "next");
}

TEST_CASE("one persisted block retires one live segment", "[session_state][retire]") {
    SessionState state("s-1");
    state.AppendStreamingText("same");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t1"));
    state.OnToolFinished("t1", ToolEnd("t1"));
    state.AppendStreamingText("same");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t2"));
    // Only the first round persisted: its one "same" covers one segment.
    v1::GetMessagesResponse resp;
    *resp.add_messages() = ToolResultRow(12, "t1");
    *resp.add_messages() = AssistantText(11, "same");
    state.ApplyScrollbackPage(resp);
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 2);
    CHECK(snap.live_segments[0].Text() == "same");
    CHECK(snap.live_segments[1].tool_use_id == "t2");
}

TEST_CASE("a retirement's rebuilt flat text keeps the cap and its marker",
          "[session_state][retire]") {
    // The rebuild joined every surviving segment uncapped: past the cap it
    // set the latch with no marker (further deltas dropped silently), and
    // materialized every segment's bytes at once.
    SessionState state("s-1");
    const std::string big(minimal::client::kLiveTextCapBytes / 2 + 16, 'x');
    state.AppendStreamingText("retired soon");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t0"));
    state.OnToolFinished("t0", ToolEnd("t0"));
    for (int i = 0; i < 3; ++i) {
        state.AppendStreamingText(big);
        state.FinalizeStreamingText();
        state.OnToolStarted(ToolStart("t" + std::to_string(i + 1)));
    }
    v1::GetMessagesResponse resp;
    *resp.add_messages() = ToolResultRow(12, "t0");
    *resp.add_messages() = AssistantText(11, "retired soon");
    state.ApplyScrollbackPage(resp);
    const std::string flat = state.FlatStreamingText();
    CHECK(flat.size() <= minimal::client::kLiveTextCapBytes + 200);
    CHECK(flat.find("live text truncated") != std::string::npos);
}

TEST_CASE("a mid-turn apply keeps what is still open or running",
          "[session_state][retire]") {
    SessionState state("s-1");
    state.AppendStreamingText("round one text");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t1"));
    state.OnToolFinished("t1", ToolEnd("t1"));
    // Round two: a second tool STILL RUNNING and a text block still OPEN.
    state.OnToolStarted(ToolStart("t2"));
    state.AppendStreamingText("round two streaming");

    v1::GetMessagesResponse resp;
    *resp.add_messages() = ToolResultRow(12, "t1");
    *resp.add_messages() = AssistantText(11, "round one text");
    state.ApplyScrollbackPage(resp);

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 2);
    CHECK(snap.live_segments[0].kind == LiveTurnSegment::Kind::Tool);
    CHECK(snap.live_segments[0].tool_use_id == "t2");
    CHECK(snap.live_segments[1].kind == LiveTurnSegment::Kind::Text);
    CHECK(snap.live_segments[1].Text() == "round two streaming");
    CHECK(state.FlatStreamingText() == "round two streaming");
    // Both panel rows survive until turn end's sweep; only t1's live
    // SEGMENT retired (its finish closed it, and its result is in the page).
    REQUIRE(snap.tools.size() == 2);
    const auto t1 = std::find_if(snap.tools.begin(), snap.tools.end(),
                                 [](const ToolExecutionState& t) { return t.tool_use_id == "t1"; });
    const auto t2 = std::find_if(snap.tools.begin(), snap.tools.end(),
                                 [](const ToolExecutionState& t) { return t.tool_use_id == "t2"; });
    REQUIRE(t1 != snap.tools.end());
    REQUIRE(t2 != snap.tools.end());
    CHECK_FALSE(t1->started);
    CHECK(t2->started);
}

TEST_CASE("the segment count cap trims text/thinking BEFORE tool markers",
          "[session_state][retire]") {
    // A tool-dense turn (a subagent doing dozens of round trips: one tool
    // marker + one text block per round) used to trim from the FRONT
    // indiscriminately, erasing live tool markers mid-turn -- those calls
    // vanished from the view until the persisted page replaced them. The
    // trim now spends the budget on the (typically larger) text/thinking
    // segments first.
    SessionState state("s-1");
    const std::size_t rounds = minimal::client::kMaxLiveSegments + 40;
    for (std::size_t i = 0; i < rounds; ++i) {
        state.OnToolStarted(ToolStart("t" + std::to_string(i)));
        state.AppendStreamingText("text " + std::to_string(i));
        state.FinalizeStreamingText();
    }
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == minimal::client::kMaxLiveSegments);
    // The cut is visible, never silent -- but in CHROME, not the stream: no
    // synthetic segment exists; the status bar's {activity} suffix reports
    // the latch instead (light snapshot carries it to GetAllTabs).
    CHECK(state.TakeLightSnapshot().live_view_truncated);
    for (const auto& segment : snap.live_segments) {
        REQUIRE_FALSE(segment.Text() == "[...truncated]");   // no synthetic row, ever
    }
    // With the budget spent on text first, the survivors are tools -- and
    // the newest text, the one streaming (never the victim) -- and the
    // OLDEST surviving marker is exactly the one the first erasure lands
    // on, not shifted arbitrarily.
    std::size_t tool_markers = 0;
    std::size_t text_besides_tools = 0;
    for (const auto& segment : snap.live_segments) {
        if (segment.kind == LiveTurnSegment::Kind::Tool) {
            ++tool_markers;
        } else {
            ++text_besides_tools;
        }
    }
    CHECK(tool_markers == minimal::client::kMaxLiveSegments - 1);
    CHECK(text_besides_tools == 1);
    CHECK(snap.live_segments.back().kind != LiveTurnSegment::Kind::Tool);
    // The newest marker survives, whatever else was trimmed.
    const auto newest = std::find_if(snap.live_segments.begin(), snap.live_segments.end(),
                                     [](const LiveTurnSegment& s) {
                                         return s.tool_use_id ==
                                                "t" + std::to_string(rounds - 1);
                                     });
    CHECK(newest != snap.live_segments.end());
}

TEST_CASE("the count cap never trims the segment streaming now", "[session_state][regression]") {
    // With every other survivor a Tool marker, the new text segment was the
    // first non-Tool: erased as it opened, and again on every delta.
    SessionState state("s-1");
    for (std::size_t i = 0; i < minimal::client::kMaxLiveSegments; ++i) {
        std::string id = "t";
        id += std::to_string(i);
        state.OnToolStarted(ToolStart(id));
    }
    state.AppendStreamingText("the answer");
    state.AppendStreamingText(", streaming");
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == minimal::client::kMaxLiveSegments);
    CHECK(snap.live_segments.back().kind == LiveTurnSegment::Kind::Text);
    CHECK(snap.live_segments.back().Text() == "the answer, streaming");
}

TEST_CASE("segment ids survive mid-turn removals, so per-segment stream slots stay aligned",
          "[session_state][retire]") {
    // Stream slots key on LiveTurnSegment::segment_id, not the vector index
    // -- the index shifts when a mid-turn page apply (or the count cap)
    // erases segments, and an index-keyed slot's seen-watermark then spliced
    // one segment's tail onto another segment's buffered view (the reported
    // "random unrelated text" at the end of long thinking blocks).
    SessionState state("s-1");
    state.AppendStreamingText("round one text");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t1"));
    state.OnToolFinished("t1", ToolEnd("t1"));
    // Round two: a still-running tool and an OPEN text block.
    state.OnToolStarted(ToolStart("t2"));
    state.AppendStreamingText("round two streaming");

    const auto before = state.TakeSnapshot();
    REQUIRE(before.live_segments.size() == 4);   // [Text, Tool t1, Tool t2, Text]
    // Ids exist, are nonzero, and never repeat.
    for (const auto& segment : before.live_segments) {
        CHECK(segment.segment_id != 0);
    }
    for (std::size_t i = 0; i < before.live_segments.size(); ++i) {
        for (std::size_t j = i + 1; j < before.live_segments.size(); ++j) {
            CHECK(before.live_segments[i].segment_id != before.live_segments[j].segment_id);
        }
    }

    // The page covers round one: its two segments retire, the survivors
    // shift down -- but keep their ids.
    v1::GetMessagesResponse resp;
    *resp.add_messages() = ToolResultRow(12, "t1");
    *resp.add_messages() = AssistantText(11, "round one text");
    state.ApplyScrollbackPage(resp);

    const auto after = state.TakeSnapshot();
    REQUIRE(after.live_segments.size() == 2);
    CHECK(after.live_segments[0].kind == LiveTurnSegment::Kind::Tool);
    CHECK(after.live_segments[0].segment_id == before.live_segments[2].segment_id);
    CHECK(after.live_segments[1].kind == LiveTurnSegment::Kind::Text);
    CHECK(after.live_segments[1].segment_id == before.live_segments[3].segment_id);

    // A continuation delta extends the OPEN segment in place -- same id.
    state.AppendStreamingText(", still streaming");
    auto continued = state.TakeSnapshot();
    REQUIRE(continued.live_segments.size() == 2);
    CHECK(continued.live_segments[1].segment_id == before.live_segments[3].segment_id);
    CHECK(continued.live_segments[1].Text() == "round two streaming, still streaming");

    // A NEW block (after the open one closes) gets a fresh id, never a
    // reused one.
    state.FinalizeStreamingText();
    state.AppendStreamingText("a new block");
    continued = state.TakeSnapshot();
    REQUIRE(continued.live_segments.size() == 3);
    const uint64_t fresh = continued.live_segments[2].segment_id;
    CHECK(fresh != before.live_segments[0].segment_id);
    CHECK(fresh != before.live_segments[1].segment_id);
    CHECK(fresh != before.live_segments[2].segment_id);
    CHECK(fresh != before.live_segments[3].segment_id);
}

namespace {

// A tool round as the server persists it -- the round's reasoning and its
// call, then the call's result -- in a newest page (newest first).
void ApplyRound(SessionState& state, int64_t seq, const std::string& thinking,
                const std::string& tool_use_id) {
    v1::GetMessagesResponse resp;
    *resp.add_messages() = ToolResultRow(seq + 1, tool_use_id);
    v1::StoredMessage assistant;
    assistant.set_seq(seq);
    assistant.mutable_message()->set_role(v1::ROLE_ASSISTANT);
    assistant.mutable_message()->add_content()->mutable_thinking()->set_text(thinking);
    assistant.mutable_message()->add_content()->mutable_tool_use()->set_id(tool_use_id);
    *resp.add_messages() = assistant;
    state.ApplyScrollbackPage(resp, /*delta=*/false, /*newest=*/true);
}

// A resync snapshot as the server sends it: the transcript's newest seq.
v1::ResyncSnapshot SnapshotAt(int64_t last_seq) {
    v1::ResyncSnapshot snapshot;
    snapshot.set_last_seq(last_seq);
    return snapshot;
}

}  // namespace

TEST_CASE("a tab that attached mid-block retires that block's tail with its round",
          "[session_state][retire]") {
    // A TUI watching a run another client drives (a headless `minimal run`)
    // attaches late: the server announces the gap (late_attach), and the
    // first reasoning it streams is the TAIL of a block already under way.
    // That tail never equals the persisted block, so exact matching kept it
    // live under every later round -- the round-one reasoning sat frozen at
    // the bottom of the chat through each later round's prefill until the
    // turn ended.
    SessionState state("s-1");
    const auto snapshot = SnapshotAt(1);   // the prompt's row
    state.OnResyncRequired("late_attach", /*turn_in_flight=*/true, &snapshot);
    state.AppendStreamingThinking("the end of round one's reasoning");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t1"));
    state.OnToolFinished("t1", ToolEnd("t1"));
    ApplyRound(state, 2, "the start of round one's reasoning, then the end of round one's reasoning",
               "t1");
    CHECK(state.TakeSnapshot().live_segments.empty());

    // Round two, seen whole: unchanged -- it retires exactly.
    state.AppendStreamingThinking("round two");
    state.FinalizeStreamingText();
    state.OnToolStarted(ToolStart("t2"));
    state.OnToolFinished("t2", ToolEnd("t2"));
    ApplyRound(state, 4, "round two", "t2");
    // The next round's prefill: nothing of the turn is left to show live, as
    // for a client that saw the whole turn.
    CHECK(state.TakeSnapshot().live_segments.empty());
}

TEST_CASE("a tail streamed after a gap retires only against its own block, once closed",
          "[session_state][retire]") {
    SessionState state("s-1");
    const auto snapshot = SnapshotAt(2);
    state.OnResyncRequired("overflow", /*turn_in_flight=*/true, &snapshot);
    state.AppendStreamingThinking("done.");
    // A block persisted before the gap that merely ends the same way is not
    // this one -- closed or not.
    ApplyRound(state, 1, "an earlier round, done.", "t0");
    REQUIRE(state.TakeSnapshot().live_segments.size() == 1);
    state.FinalizeStreamingText();
    ApplyRound(state, 1, "an earlier round, done.", "t0");
    REQUIRE(state.TakeSnapshot().live_segments.size() == 1);

    // The next block opened at a boundary the client saw: only its whole
    // block covers it. The gap's own block, persisted past the gap, covers
    // the tail.
    state.AppendStreamingThinking("seen whole");
    state.FinalizeStreamingText();
    v1::GetMessagesResponse resp;
    v1::StoredMessage assistant;
    assistant.set_seq(3);
    assistant.mutable_message()->set_role(v1::ROLE_ASSISTANT);
    assistant.mutable_message()->add_content()->mutable_thinking()->set_text("this round, done.");
    assistant.mutable_message()->add_content()->mutable_thinking()->set_text("not seen whole");
    *resp.add_messages() = assistant;
    state.ApplyScrollbackPage(resp, /*delta=*/false, /*newest=*/true);
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    CHECK(snap.live_segments[0].Text() == "seen whole");
}

TEST_CASE("a tail streamed after a gap is not retired while its block is open",
          "[session_state][retire]") {
    SessionState state("s-1");
    const auto snapshot = SnapshotAt(1);
    state.OnResyncRequired("late_attach", /*turn_in_flight=*/true, &snapshot);
    state.AppendStreamingThinking("done.");
    ApplyRound(state, 2, "this round, done.", "t0");
    REQUIRE(state.TakeSnapshot().live_segments.size() == 1);
}

TEST_CASE("a gap's mark goes with its turn, and needs the server's word",
          "[session_state][retire]") {
    // The next turn starts at a block the client sees whole -- or the gap has
    // no sound seq bound -- so it never retires by its tail.
    const auto snapshot = SnapshotAt(1);
    const auto whole_only = [](SessionState& state) {
        state.AppendStreamingThinking("done.");
        state.FinalizeStreamingText();
        ApplyRound(state, 5, "another block, done.", "t0");
        const auto snap = state.TakeSnapshot();
        REQUIRE(snap.live_segments.size() == 1);
        CHECK(snap.live_segments[0].Text() == "done.");
    };
    SECTION("no turn in flight") {
        SessionState state("s-1");
        state.OnResyncRequired("late_attach", /*turn_in_flight=*/false, &snapshot);
        whole_only(state);
    }
    SECTION("the server does not say") {
        SessionState state("s-1");
        state.OnResyncRequired("late_attach", std::nullopt, &snapshot);
        whole_only(state);
    }
    SECTION("no snapshot") {
        SessionState state("s-1");
        state.OnResyncRequired("late_attach", /*turn_in_flight=*/true, nullptr);
        whole_only(state);
    }
    SECTION("the cut turn ends first") {
        SessionState state("s-1");
        state.OnResyncRequired("late_attach", /*turn_in_flight=*/true, &snapshot);
        state.OnTurnCompleted(v1::TurnCompletedEvent{});
        whole_only(state);
    }
    SECTION("a later resync says the turn ended") {
        SessionState state("s-1");
        state.OnResyncRequired("late_attach", /*turn_in_flight=*/true, &snapshot);
        state.OnResyncRequired("overflow", /*turn_in_flight=*/false, &snapshot);
        whole_only(state);
    }
    SECTION("the provider retries before anything streamed") {
        SessionState state("s-1");
        state.OnResyncRequired("late_attach", /*turn_in_flight=*/true, &snapshot);
        state.OnRetryNotice("retrying");
        whole_only(state);
    }
}

TEST_CASE("segment ids never repeat across sessions", "[session_state][retire]") {
    // One chat pane shows one member of a unit at a time and keys its
    // markdown streams and thinking caches on the id: a child's first segment
    // must not reuse the id of the parent's, or the pane drew the parent's
    // reasoning in the child's place.
    SessionState parent("parent");
    SessionState child("child");
    parent.AppendStreamingThinking("the parent's reasoning");
    child.AppendStreamingThinking("the child's reasoning");
    const auto a = parent.TakeSnapshot();
    const auto b = child.TakeSnapshot();
    REQUIRE(a.live_segments.size() == 1);
    REQUIRE(b.live_segments.size() == 1);
    CHECK(a.live_segments[0].segment_id != b.live_segments[0].segment_id);
}

TEST_CASE("a background row survives its acked result landing in the page",
          "[session_state][retire]") {
    // ARCHITECTURE.md "Background bash rows": the result row acks the
    // launching call, but the detached task keeps running -- its live row
    // must not retire just because the result reached the page.
    SessionState state("s-1");
    state.OnToolStarted(ToolStart("bg1"));
    state.OnToolFinished("bg1", ToolEnd("bg1"));
    v1::BackgroundTaskEvent bg;
    bg.set_tool_use_id("bg1");
    bg.set_command("npm run dev");
    bg.set_state(v1::BackgroundTaskEvent::STARTED);
    state.OnBackgroundTask(bg);
    REQUIRE(state.TakeSnapshot().live_segments.size() == 1);

    v1::GetMessagesResponse resp;
    *resp.add_messages() = ToolResultRow(11, "bg1");
    state.ApplyScrollbackPage(resp);

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    CHECK(snap.live_segments[0].tool_use_id == "bg1");
    REQUIRE(snap.tools.size() == 1);
    CHECK(snap.tools[0].started);   // the task itself is still live
}

TEST_CASE("a finished round's text is not double-rendered after a mid-turn apply",
          "[session_state][retire]") {
    // The double-render hazard: the persisted assistant message carries the
    // round's text AND the live segment still holds it. Retirement must
    // remove the live copy (the flat accumulation rebuilt from survivors).
    SessionState state("s-1");
    state.AppendStreamingText("alpha block");
    state.FinalizeStreamingText();
    state.AppendStreamingText("beta block");
    state.FinalizeStreamingText();
    REQUIRE(state.FlatStreamingText() == "alpha block\n\nbeta block");

    v1::GetMessagesResponse resp;
    *resp.add_messages() = AssistantText(11, "alpha block");
    state.ApplyScrollbackPage(resp);

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    CHECK(snap.live_segments[0].Text() == "beta block");
    CHECK(state.FlatStreamingText() == "beta block");
}


// Invariant: the "older vs. newer" branch in ApplyScrollbackPage is what keeps
// paging backward from resetting the window instead of growing it. This is the
// scrollback-cursor invariant named in Track E2's acceptance criteria -- proven
// load-bearing here, not just asserted to pass by construction.
TEST_CASE("INVARIANT: paging backward twice must grow the window, not reset it",
          "[session_state][scrollback][invariant]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({20, 19, 18}, /*has_more=*/true));
    state.ApplyScrollbackPage(PageOf({17, 16}, /*has_more=*/true));
    state.ApplyScrollbackPage(PageOf({15, 14}, /*has_more=*/false));

    auto snap = state.TakeSnapshot();
    // If the cursor logic were broken (e.g. always replacing instead of
    // conditionally prepending), this would be 2, not 7 -- only the last page
    // applied would survive.
    REQUIRE(snap.scrollback_page->size() == 7);
    REQUIRE(snap.scrollback_page->front().seq() == 20);
    REQUIRE(snap.scrollback_page->back().seq() == 14);
}

// Track R1b-5: the notice used to be built by a hand-copied subset of the
// mapper, silently dropping display/view_hint -- every View-display result
// (e.g. /sessions) arrived as a STATUS line and its view never opened. The
// sequence number is what lets the frame's maintain pass perform a View
// notice's side-effects exactly once; without it the guard cannot exist.
TEST_CASE("command notice maps display/view_hint and advances the notice sequence",
          "[session_state][notice]") {
    SessionState state("s-1");

    v1::CommandResult evt;
    evt.set_message("6 sessions");
    evt.set_status(v1::COMMAND_STATUS_OK);
    evt.set_display(v1::COMMAND_DISPLAY_VIEW);
    evt.set_view_hint("sessions");
    state.OnCommandResult(evt);

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.latest_notice.has_value());
    CHECK(snap.latest_notice->message == "6 sessions");
    CHECK(snap.latest_notice->display == v1::COMMAND_DISPLAY_VIEW);
    CHECK(snap.latest_notice->view_hint == "sessions");
    CHECK(snap.notice_seq == 1);

    // A second result is a NEW notice: the seq must move, or a maintain pass
    // that already handled the first one would never handle the replacement.
    v1::CommandResult second;
    second.set_message("not a session");
    second.set_status(v1::COMMAND_STATUS_ERROR);
    second.set_display(v1::COMMAND_DISPLAY_STATUS);
    state.OnCommandResult(second);

    snap = state.TakeSnapshot();
    REQUIRE(snap.latest_notice.has_value());
    CHECK(snap.latest_notice->is_error);
    CHECK(snap.latest_notice->view_hint.empty());
    CHECK(snap.notice_seq == 2);
}

// Regression: a stale /-command notice (an old /help listing, a stale error)
// used to sit pinned across the WHOLE next turn -- persisted transcript rows
// are the record of what happened, so a status line about the LAST command
// has nothing to say about a turn the user just started.
TEST_CASE("submitting a chat turn clears a stale command notice", "[session_state][notice]") {
    SessionState state("s-1");

    v1::CommandResult evt;
    evt.set_message("11 commands");
    evt.set_status(v1::COMMAND_STATUS_OK);
    evt.set_display(v1::COMMAND_DISPLAY_STATUS);
    state.OnCommandResult(evt);
    REQUIRE(state.TakeSnapshot().latest_notice.has_value());
    const uint64_t seq_before = state.TakeSnapshot().notice_seq;

    state.OnChatSubmitted("what next");

    const auto snap = state.TakeSnapshot();
    CHECK_FALSE(snap.latest_notice.has_value());
    CHECK(snap.notice_seq > seq_before);
}

TEST_CASE("ClearNotice drops the notice and bumps notice_seq; a no-op is not "
          "counted",
          "[session_state][notice]") {
    SessionState state("s-1");

    // Nothing showing: no-op, reported as such, seq untouched.
    const uint64_t seq_before_any = state.TakeSnapshot().notice_seq;
    CHECK_FALSE(state.ClearNotice());
    CHECK(state.TakeSnapshot().notice_seq == seq_before_any);

    v1::CommandResult evt;
    evt.set_message("theme switched to 'dark'");
    evt.set_status(v1::COMMAND_STATUS_OK);
    state.OnCommandResult(evt);
    REQUIRE(state.TakeSnapshot().latest_notice.has_value());
    const uint64_t seq_before = state.TakeSnapshot().notice_seq;

    CHECK(state.ClearNotice());

    const auto snap = state.TakeSnapshot();
    CHECK_FALSE(snap.latest_notice.has_value());
    CHECK(snap.notice_seq > seq_before);
}

// THE BUG this guards against: a command-result notice ("/theme x", "/cost")
// had exactly one clear path (a chat turn) and otherwise sat above the editor
// indefinitely -- across tab switches, for days. TickNotice is the self-expiry
// half of the fix: it counts down and clears on its own once the user has
// gone on doing other things (see kNoticeTicksDefault's comment for why this
// is gated on UI activity, not a wall clock).
TEST_CASE("TickNotice expires the notice after kNoticeTicksDefault ticks, not "
          "before",
          "[session_state][notice]") {
    SessionState state("s-1");

    v1::CommandResult evt;
    evt.set_message("6 sessions");
    evt.set_status(v1::COMMAND_STATUS_OK);
    state.OnCommandResult(evt);
    REQUIRE(state.TakeSnapshot().latest_notice.has_value());

    const auto later = std::chrono::steady_clock::now() + kNoticeMinVisible;
    for (int i = 0; i < kNoticeTicksDefault - 1; ++i) {
        state.TickNotice(later);
        REQUIRE(state.TakeSnapshot().latest_notice.has_value());
    }
    const uint64_t seq_before_last_tick = state.TakeSnapshot().notice_seq;

    state.TickNotice(later);   // the kNoticeTicksDefault-th tick

    const auto snap = state.TakeSnapshot();
    CHECK_FALSE(snap.latest_notice.has_value());
    CHECK(snap.notice_seq > seq_before_last_tick);
}

TEST_CASE("a notice survives a burst of ticks until it has been visible long enough",
          "[session_state][notice][regression]") {
    // A background tab streaming deltas ticks the focused tab's notice once
    // per UI bump -- 20 ticks can land in well under a second.
    SessionState state("s-1");
    v1::CommandResult evt;
    evt.set_message("theme: moss");
    evt.set_status(v1::COMMAND_STATUS_OK);
    state.OnCommandResult(evt);
    const auto now = std::chrono::steady_clock::now();
    for (int i = 0; i < kNoticeTicksDefault * 3; ++i) state.TickNotice(now);
    REQUIRE(state.TakeSnapshot().latest_notice.has_value());
    state.TickNotice(now + kNoticeMinVisible);   // ticks spent, floor passed
    CHECK_FALSE(state.TakeSnapshot().latest_notice.has_value());
}

namespace {
// Spends the temporary notice's whole lifetime: every tick, past the floor.
void ExpireTemporaryNotice(SessionState& state) {
    const auto later = std::chrono::steady_clock::now() + kNoticeMinVisible;
    for (int i = 0; i < kNoticeTicksDefault; ++i) state.TickNotice(later);
}
}  // namespace

// The scenario: an agent run hits a gateway error while the user is away; the
// temporary line times out and the tab shows only "error". A failure is kept
// in the persistent slot until the user closes it.
TEST_CASE("a turn error stays in the persistent slot past the countdown and a submit",
          "[session_state][notice]") {
    SessionState state("s-1");
    state.OnError("502 Bad Gateway from the provider");
    REQUIRE(state.TakeSnapshot().persistent_notice.has_value());

    ExpireTemporaryNotice(state);
    state.OnChatSubmitted("try again");

    const auto snap = state.TakeSnapshot();
    CHECK_FALSE(snap.latest_notice.has_value());
    REQUIRE(snap.persistent_notice.has_value());
    CHECK(snap.persistent_notice->message == "502 Bad Gateway from the provider");
    CHECK(snap.persistent_notice->is_error);
}

TEST_CASE("a failed command is persistent; OK and CANCELLED results are temporary",
          "[session_state][notice]") {
    SessionState state("s-1");
    v1::CommandResult failed;
    failed.set_status(v1::COMMAND_STATUS_ERROR);
    failed.set_message("source 'bad': exit status 3");
    state.OnCommandResult(failed);

    // A newer temporary notice shows, but does not displace the failure.
    v1::CommandResult cancelled;
    cancelled.set_status(v1::COMMAND_STATUS_CANCELLED);
    cancelled.set_message("/t-run cancelled; nothing was run");
    state.OnCommandResult(cancelled);
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.latest_notice.has_value());
    CHECK_FALSE(snap.latest_notice->is_error);
    CHECK_FALSE(snap.latest_notice->persistent);
    REQUIRE(snap.persistent_notice.has_value());
    CHECK(snap.persistent_notice->message == "source 'bad': exit status 3");

    ExpireTemporaryNotice(state);
    snap = state.TakeSnapshot();
    CHECK_FALSE(snap.latest_notice.has_value());
    CHECK(snap.persistent_notice.has_value());

    // A NEWER failure replaces the older one.
    failed.set_message("source 'slow': timed out after 2s");
    state.OnCommandResult(failed);
    CHECK(state.TakeSnapshot().persistent_notice->message == "source 'slow': timed out after 2s");
}

TEST_CASE("DismissPersistentNotice closes the failure and its temporary copy, nothing else",
          "[session_state][notice]") {
    SessionState state("s-1");
    CHECK_FALSE(state.DismissPersistentNotice());   // nothing to close

    state.OnError("connection lost");
    const uint64_t seq_before = state.TakeSnapshot().notice_seq;
    // ClearNotice (a submit, an idle Escape) is not a close.
    state.ClearNotice();
    REQUIRE(state.TakeSnapshot().persistent_notice.has_value());

    CHECK(state.DismissPersistentNotice());
    auto snap = state.TakeSnapshot();
    CHECK_FALSE(snap.persistent_notice.has_value());
    CHECK_FALSE(snap.latest_notice.has_value());
    CHECK(snap.notice_seq > seq_before);

    // A temporary notice raised after the failure is left alone.
    state.OnError("connection lost again");
    v1::CommandResult ok;
    ok.set_status(v1::COMMAND_STATUS_OK);
    ok.set_message("theme: moss");
    state.OnCommandResult(ok);
    CHECK(state.DismissPersistentNotice());
    snap = state.TakeSnapshot();
    CHECK_FALSE(snap.persistent_notice.has_value());
    REQUIRE(snap.latest_notice.has_value());
    CHECK(snap.latest_notice->message == "theme: moss");
}

TEST_CASE("TickNotice on an empty notice is a no-op", "[session_state][notice]") {
    SessionState state("s-1");
    const uint64_t seq_before = state.TakeSnapshot().notice_seq;
    state.TickNotice();
    CHECK(state.TakeSnapshot().notice_seq == seq_before);
}

// Track R2-4: the scrollback window is a bounded SLIDING window. Loading older
// pages beyond the cap evicts from the window's NEWEST end and flags it -- the
// pre-R2 append grew client memory without bound (a long PageUp on a 1M-token
// history materialized the whole transcript). The flag exists so the view can
// mark the boundary instead of showing a silent gap; a newest-slice refresh
// resets both.
TEST_CASE("INVARIANT: paging older beyond the cap evicts newest pages and flags the trim",
          "[session_state][scrollback][invariant]") {
    SessionState state("s-1");
    state.SetBounds(/*scrollback_max_messages=*/5, /*tool_output_buffer_bytes=*/64 * 1024);

    state.ApplyScrollbackPage(PageOf({99, 98, 97, 96, 95}, /*has_more=*/true));
    REQUIRE(state.TakeSnapshot().scrollback_page->size() == 5);
    REQUIRE_FALSE(state.TakeSnapshot().scrollback_trimmed);

    // Each older page appends 3 rows; the window must stay at 5, evicting from
    // the newest end.
    state.ApplyScrollbackPage(PageOf({94, 93, 92}, /*has_more=*/true));
    auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 5);
    REQUIRE(snap.scrollback_trimmed);
    CHECK(snap.scrollback_page->front().seq() == 96);   // 99, 98, 97 evicted (8 rows -> 5)
    CHECK(snap.scrollback_page->back().seq() == 92);

    // A newest-slice refresh resets the trim flag and the window.
    state.ApplyScrollbackPage(PageOf({99, 98, 97}, /*has_more=*/false));
    snap = state.TakeSnapshot();
    CHECK_FALSE(snap.scrollback_trimmed);
    CHECK(snap.scrollback_page->size() == 3);
}

// Regression: RequestScrollback always asks for up to 100 rows, independent
// of scrollback_max_messages_ -- the "newer than what we hold" (assign)
// branch used to take the whole fetched page unconditionally, so a fresh/
// newest apply could exceed the configured cap outright.
TEST_CASE("a newest-page apply is capped even when the fetch itself exceeds "
         "scrollback_max_messages",
         "[session_state][scrollback]") {
    SessionState state("s-1");
    state.SetBounds(/*scrollback_max_messages=*/3, /*tool_output_buffer_bytes=*/64 * 1024);

    state.ApplyScrollbackPage(PageOf({20, 19, 18, 17, 16}, /*has_more=*/false));

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 3);
    CHECK(snap.scrollback_page->front().seq() == 20);   // kept the NEWEST rows
    CHECK(snap.scrollback_page->back().seq() == 18);
    // The server said has_more=false (this WAS the whole remaining history),
    // but the client itself chose to keep fewer rows than the fetch
    // returned -- "load older" must not read as exhausted.
    CHECK(snap.has_earlier_messages);
}

// THE DUPLICATE-FETCH REGRESSION: two "load older" presses inside one RPC
// round trip fetch the same before_seq page. The second apply used to fall
// through to the newer/assign branch (its newest seq is no longer below the
// window's oldest) and REPLACE the window with the older page -- the newest
// rows vanished from the view.
TEST_CASE("a fully-overlapping older page is a no-op, not a window replacement",
          "[session_state][scrollback][regression]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({20, 19, 18}, /*has_more=*/true));
    state.ApplyScrollbackPage(PageOf({17, 16}, /*has_more=*/false));

    // The raced duplicate: the SAME before_seq page applied a second time.
    state.ApplyScrollbackPage(PageOf({17, 16}, /*has_more=*/false));

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 5);   // not reset to 2
    REQUIRE(snap.scrollback_page->front().seq() == 20);   // the newest rows survive
    // Strictly descending: nothing was duplicated either.
    for (std::size_t i = 1; i < snap.scrollback_page->size(); ++i) {
        CHECK((*snap.scrollback_page)[i - 1].seq() > (*snap.scrollback_page)[i].seq());
    }
    CHECK(snap.last_loaded_seq == 16);
}

// SessionRewoundEvent: the server cut the transcript tail (rewind) or restored
// it (redo). The client trims its window to the ACTIVE transcript (rows with
// seq <= active_last_seq) and clears any streaming/pending-turn state -- the
// cut rows are gone for good. The version bump inside is what makes the
// refresh state machine refetch what survived.
TEST_CASE("OnSessionRewound trims the window to the active transcript and clears live state",
          "[session_state][rewind]") {
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({40, 39, 38, 37}, /*has_more=*/false));
    state.AppendStreamingText("partial reply of the discarded turn");
    state.OnChatSubmitted("the turn being rewound away");
    state.RequestCancel();
    const uint64_t version_before = state.TakeSnapshot().transcript_version;

    state.OnSessionRewound(/*truncated_to_seq=*/39, /*active_last_seq=*/38);

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->size() == 2);   // rows past active_last_seq are gone
    CHECK(snap.scrollback_page->front().seq() == 38);
    CHECK(snap.scrollback_page->back().seq() == 37);
    CHECK(snap.last_loaded_seq == 37);
    // Rows survived: conservatively older pages may exist (a spurious empty
    // "load older" round trip costs nothing; a missing one loses history).
    CHECK(snap.has_earlier_messages);
    // Live/pending-turn state goes with the discarded turn.
    CHECK(snap.has_streaming_text == false);
    CHECK(snap.live_segments.empty());
    CHECK(snap.pending_user_text.empty());
    CHECK_FALSE(snap.cancel_requested);
    // The refetch trigger: version mismatch for the refresh state machine.
    // (A fetch in flight across the rewind resolves itself -- DiscardStale.)
    CHECK(snap.transcript_version > version_before);
    CHECK(snap.refresh_succeeded);
}

TEST_CASE("only a newest-slice fetch resolves the frame's refresh latch",
          "[session_state][rewind]") {
    // refresh_seq moving is how the frame learns ITS newest fetch resolved.
    // A rewind, an older page, or a stale older page moved it too: the latch
    // then marked its generation fetched while the real fetch was still in
    // flight, and that fetch's failure was never retried.
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({40, 39, 38, 37}, /*has_more=*/true));
    const auto before = state.TakeSnapshot().refresh_seq;

    state.OnSessionRewound(/*truncated_to_seq=*/39, /*active_last_seq=*/38);
    CHECK(state.TakeSnapshot().refresh_seq == before);
    state.ApplyScrollbackPage(PageOf({36, 35}, /*has_more=*/false), /*delta=*/false,
                              /*newest=*/false);
    CHECK(state.TakeSnapshot().refresh_seq == before);
    state.DiscardStaleScrollbackPage(/*newest=*/false);
    state.NoteRefreshFailed("older page failed", /*newest=*/false);
    CHECK(state.TakeSnapshot().refresh_seq == before);

    state.NoteRefreshFailed("newest failed");
    CHECK(state.TakeSnapshot().refresh_seq == before + 1);
    CHECK_FALSE(state.TakeSnapshot().refresh_succeeded);
}

TEST_CASE("a rewind supersedes an in-flight fetch: the stale page is "
         "discarded, not applied",
         "[session_state][rewind]") {
    // Regression: RequestScrollback's job used to call ApplyScrollbackPage
    // unconditionally on RPC success, with no way to know a rewind trimmed
    // the window out from under it while the fetch was in flight -- the
    // stale (pre-rewind) response's front seq reads as "newer" than the
    // just-trimmed window and gets ASSIGNED wholesale, re-inserting the rows
    // OnSessionRewound just discarded. rewind_epoch_ is what RequestScrollback
    // now checks before applying.
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({40, 39, 38, 37}, /*has_more=*/false));

    // A fetch "in flight" captures the epoch before the rewind lands.
    const uint64_t epoch_at_submit = state.CurrentRewindEpoch();

    state.OnSessionRewound(/*truncated_to_seq=*/39, /*active_last_seq=*/38);
    CHECK(state.CurrentRewindEpoch() != epoch_at_submit);

    const auto before = state.TakeSnapshot();
    // What RequestScrollback's job calls instead of ApplyScrollbackPage once
    // it sees the epoch moved: must resolve the pending-fetch bookkeeping
    // without touching the (already-authoritative, post-rewind) window.
    state.DiscardStaleScrollbackPage();
    const auto after = state.TakeSnapshot();
    REQUIRE(after.scrollback_page->size() == before.scrollback_page->size());
    CHECK(after.scrollback_page->front().seq() == 38);   // still post-rewind, not 40
    CHECK(after.refresh_seq > before.refresh_seq);
    CHECK(after.refresh_succeeded);
}

TEST_CASE("OnSessionRewound REDO clears the whole window for a refetch",
          "[session_state][rewind]") {
    // Restored rows were never in the client's window; truncated_to_seq == -1
    // marks a redo -- only a clean clear plus a refetch is correct.
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({40, 39, 38}, /*has_more=*/false));
    state.AppendStreamingText("live text");

    state.OnSessionRewound(/*truncated_to_seq=*/-1, /*active_last_seq=*/42);

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.scrollback_page->empty());
    CHECK(snap.last_loaded_seq == -1);
    CHECK(snap.has_earlier_messages);
    CHECK(snap.has_streaming_text == false);
}

TEST_CASE("after a REDO the restored user rows retire no new echo", "[session_state][rewind][regression]") {
    // The emptied window's floor fell to -1: a message sent before the
    // refetch measured from there, and the restored (old) user rows retired
    // its echo before its own row persisted.
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({40, 39, 38}, /*has_more=*/false));
    state.OnSessionRewound(/*truncated_to_seq=*/-1, /*active_last_seq=*/42);
    state.OnChatSubmitted("after the redo");

    const auto user_row = [](int64_t seq, const char* text) {
        v1::StoredMessage row = MakeMessage(seq);
        row.mutable_message()->set_role(v1::ROLE_USER);
        row.mutable_message()->add_content()->mutable_text()->set_text(text);
        return row;
    };
    v1::GetMessagesResponse restored;
    *restored.add_messages() = user_row(42, "an old message, restored");
    *restored.add_messages() = user_row(41, "an older one");
    state.ApplyScrollbackPage(restored);
    CHECK(state.TakeSnapshot().pending_user_text == "after the redo");

    v1::GetMessagesResponse landed;
    *landed.add_messages() = user_row(43, "after the redo");
    state.ApplyScrollbackPage(landed);
    CHECK(state.TakeSnapshot().pending_user_text.empty());
}

TEST_CASE("a rewind before a REDO's refetch keeps the floor at the rewind's end",
          "[session_state][rewind][regression]") {
    // The rewind reset the redo's floor while the window was still empty: it
    // fell to -1 again, and a restored row retired the new echo.
    SessionState state("s-1");
    state.ApplyScrollbackPage(PageOf({40, 39, 38}, /*has_more=*/false));
    state.OnSessionRewound(/*truncated_to_seq=*/-1, /*active_last_seq=*/42);
    state.OnSessionRewound(/*truncated_to_seq=*/40, /*active_last_seq=*/40);
    state.OnChatSubmitted("after both");

    const auto user_row = [](int64_t seq, const char* text) {
        v1::StoredMessage row = MakeMessage(seq);
        row.mutable_message()->set_role(v1::ROLE_USER);
        row.mutable_message()->add_content()->mutable_text()->set_text(text);
        return row;
    };
    v1::GetMessagesResponse restored;
    *restored.add_messages() = user_row(40, "an old message, restored");
    state.ApplyScrollbackPage(restored);
    CHECK(state.TakeSnapshot().pending_user_text == "after both");

    v1::GetMessagesResponse landed;
    *landed.add_messages() = user_row(41, "after both");
    state.ApplyScrollbackPage(landed);
    CHECK(state.TakeSnapshot().pending_user_text.empty());
}

// Track R2-5: the tool-output "ring buffer" caps AT APPEND (head 1/4 + marker +
// tail 3/4), mirroring the server's persisted-result cap. The pre-R2 code
// appended without bound and truncated only at RENDER time, so a chatty tool
// grew client memory for the whole turn.
TEST_CASE("INVARIANT: tool output deltas stay bounded, with marker and tail preserved",
          "[session_state][tools][invariant]") {
    SessionState state("s-1");
    state.SetBounds(2000, /*tool_output_buffer_bytes=*/4096);

    state.OnToolStarted(StartTool("t1"));
    const std::string chunk(1024, 'x');
    for (int i = 0; i < 16; ++i) {
        state.OnToolOutputDelta("t1", chunk);   // 16 KB total vs a 4 KB cap
    }
    // The running-tools panel is the only renderer of the tool output, and it
    // reads the LIGHT snapshot (include_tool_output=true) -- see the "tool
    // tracking" test case above for why TakeSnapshot() no longer carries it.
    auto snap = state.TakeLightSnapshot(/*include_tool_output=*/true);
    REQUIRE(snap.tools.size() == 1);
    const std::string& out = *snap.tools[0].buffered_output;
    CHECK(out.size() <= 4096 + 256);   // bounded (small slack for the marker)
    CHECK(out.find("live output trimmed") != std::string::npos);   // marker present
    CHECK(out.find("xxx") != std::string::npos);   // head AND tail content preserved
}

// The working buffer compacts AMORTIZED (tail at 2x its budget), but the
// published view must be exactly what the per-delta trim produced: the
// stream's first cap/4 bytes, the marker, and its LAST tail-budget bytes --
// at every publish, whatever the compaction phase.
TEST_CASE("tool output: many small deltas publish the exact head + marker + newest tail",
          "[session_state][tools][invariant]") {
    constexpr std::size_t kCap = 4096;
    SessionState state("s-1");
    state.SetBounds(2000, static_cast<int>(kCap));
    state.OnToolStarted(StartTool("t1"));

    std::string stream;
    for (int i = 0; i < 3000; ++i) {
        const std::string chunk = std::to_string(i) + ",";
        stream += chunk;
        state.OnToolOutputDelta("t1", chunk);
        if (i % 97 != 0 || stream.size() <= kCap) continue;
        const auto snap = state.TakeLightSnapshot(/*include_tool_output=*/true);
        const std::string& out = *snap.tools[0].buffered_output;
        const std::string marker =
            "\n··· live output trimmed -- the full result is in the transcript ···\n";
        const std::size_t head = kCap / 4;
        const std::size_t tail = kCap - head - marker.size();
        REQUIRE(out.size() == kCap);
        CHECK(out.compare(0, head, stream, 0, head) == 0);
        CHECK(out.compare(head, marker.size(), marker) == 0);
        CHECK(out.compare(head + marker.size(), tail, stream, stream.size() - tail, tail) == 0);
    }
}

TEST_CASE("tool output below the cap publishes verbatim, no marker", "[session_state][tools]") {
    SessionState state("s-1");
    state.SetBounds(2000, /*tool_output_buffer_bytes=*/4096);
    state.OnToolStarted(StartTool("t1"));
    std::string stream;
    for (int i = 0; i < 300; ++i) {
        stream += "ab";
        state.OnToolOutputDelta("t1", "ab");
    }
    const auto snap = state.TakeLightSnapshot(/*include_tool_output=*/true);
    CHECK(*snap.tools[0].buffered_output == stream);
}

// The bug: all three cut points (the head-keep boundary and both tail-start
// boundaries) were raw byte offsets, with no check that they landed on a
// codepoint lead byte.
TEST_CASE("a tool-output buffer trim at the cap boundary never splits a UTF-8 codepoint",
          "[session_state][tools][utf8]") {
    SessionState state("s-1");
    state.SetBounds(2000, /*tool_output_buffer_bytes=*/4096);
    state.OnToolStarted(StartTool("t1"));
    // Every delta is a whole number of 3-byte CJK codepoints, so the running
    // total is always a multiple of 3 -- head_bytes (buffer/4 = 1024) and the
    // tail-start offset are NOT multiples of 3, so the raw byte-offset cuts
    // this replaced would land mid-codepoint on every trim pass.
    std::string chunk;
    for (int i = 0; i < 500; ++i) chunk += "\xE6\x97\xA5";   // U+65E5, 3 bytes
    for (int i = 0; i < 16; ++i) {
        state.OnToolOutputDelta("t1", chunk);   // far past the 4 KB cap
    }
    const auto snap = state.TakeLightSnapshot(/*include_tool_output=*/true);
    REQUIRE(snap.tools.size() == 1);
    CHECK(IsValidUtf8(*snap.tools[0].buffered_output));
}

// {tokens} liveness: usage events arrive at message start (input half) and
// message_delta (output half) DURING a turn; before OnUsage existed the
// segment sat empty until TurnCompleted.
TEST_CASE("OnUsage updates the token counters mid-turn", "[session_state]") {
    SessionState state("s-1");

    v1::UsageEvent evt;
    evt.mutable_usage()->set_input_tokens(1200);
    evt.mutable_usage()->set_output_tokens(34);
    evt.mutable_usage()->set_cache_read_input_tokens(100);
    evt.mutable_usage()->set_cache_creation_input_tokens(200);
    state.OnUsage(evt);

    const auto snap = state.TakeSnapshot();
    CHECK(snap.context_tokens == 1200 + 100 + 200);   // cache is context; output is not

    // The turn-end report lands last and replaces it.
    v1::TurnCompletedEvent done;
    done.mutable_usage()->set_input_tokens(1600);
    done.mutable_usage()->set_output_tokens(50);
    state.OnTurnCompleted(done);
    CHECK(state.TakeSnapshot().context_tokens == 1600);
}

// The user saw 110k/1m become 107k/1m: the bar summed the output half, which
// counts reasoning tokens the next request never carries (chat-completions
// drops thinking, Anthropic strips earlier turns'), so the next round's input
// came in below the previous round's input + output.
TEST_CASE("the context figure is what the model received, without output",
          "[session_state][tokens]") {
    SessionState state("s-1");

    v1::TurnCompletedEvent first;
    first.mutable_usage()->set_input_tokens(1000);
    first.mutable_usage()->set_cache_read_input_tokens(100'000);
    first.mutable_usage()->set_cache_creation_input_tokens(2000);
    first.mutable_usage()->set_output_tokens(8000);   // mostly reasoning
    state.OnTurnCompleted(first);
    CHECK(state.TakeSnapshot().context_tokens == 103'000);

    // The next request: the history grew by the visible answer only.
    v1::TurnCompletedEvent second;
    second.mutable_usage()->set_input_tokens(1500);
    second.mutable_usage()->set_cache_read_input_tokens(103'000);
    second.mutable_usage()->set_output_tokens(9000);
    state.OnTurnCompleted(second);
    CHECK(state.TakeSnapshot().context_tokens == 104'500);   // grew; never dipped
}

TEST_CASE("a message_start usage report does not dip the context figure",
          "[session_state][tokens]") {
    // Anthropic's reassembler reports usage at message_start (input and cache,
    // output still ~0) and again at message_delta (output added). With output
    // in the sum, every round's message_start read lower than the previous
    // round's end.
    SessionState state("s-1");
    v1::UsageEvent round_end;
    round_end.mutable_usage()->set_input_tokens(500);
    round_end.mutable_usage()->set_cache_read_input_tokens(50'000);
    round_end.mutable_usage()->set_output_tokens(3000);
    state.OnUsage(round_end);
    const int64_t before = state.TakeSnapshot().context_tokens;
    CHECK(before == 50'500);

    v1::UsageEvent message_start;
    message_start.mutable_usage()->set_input_tokens(800);
    message_start.mutable_usage()->set_cache_read_input_tokens(50'500);
    message_start.mutable_usage()->set_output_tokens(1);
    state.OnUsage(message_start);
    const int64_t at_start = state.TakeSnapshot().context_tokens;
    CHECK(at_start >= before);
    CHECK(at_start == 51'300);

    // message_delta: the same request's context, output added -- no wobble.
    v1::UsageEvent message_delta = message_start;
    message_delta.mutable_usage()->set_output_tokens(2500);
    state.OnUsage(message_delta);
    CHECK(state.TakeSnapshot().context_tokens == at_start);

    // A report with no context in it (a failed turn completes with zero
    // usage) says nothing about the context: the figure stays.
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    CHECK(state.TakeSnapshot().context_tokens == at_start);
}

// Track R2-8: stream recreation keys on turn_seq, not a buffer-size heuristic.
// The seq must advance once per streaming turn (a new stream after the previous
// one ended), and must NOT advance on intra-turn boundaries.
TEST_CASE("turn_seq advances once per streaming turn", "[session_state]") {    SessionState state("s-1");

    state.AppendStreamingText("hel");
    state.AppendStreamingText("lo");
    CHECK(state.TakeSnapshot().turn_seq == 1);

    state.FinalizeStreamingText();   // message boundary WITHIN a turn: no bump
    state.AppendStreamingText("more");
    CHECK(state.TakeSnapshot().turn_seq == 1);

    state.OnTurnCompleted(v1::TurnCompletedEvent{});   // ends the turn
    state.AppendStreamingText("next turn");
    CHECK(state.TakeSnapshot().turn_seq == 2);
}

// A1: a new content block WITHIN the same turn (text -> tool -> text, or
// thinking -> text) must not fuse its raw markdown onto the previous block's
// -- an unclosed fence from block one would otherwise eat block two whole.
// The first delta of the turn gets no leading separator (nothing precedes
// it); a turn boundary (OnTurnCompleted) gets none either, since streaming_text
// is cleared at the turn boundary in practice (SessionState::ClearStreaming,
// called by the post-turn scrollback apply) before the next turn's first delta.
TEST_CASE("AppendStreamingText separates blocks within a turn, not across turns",
          "[session_state]") {
    SessionState state("s-1");

    state.AppendStreamingText("block one");
    CHECK(state.FlatStreamingText() == "block one");

    state.FinalizeStreamingText();   // content_block_stop: block one ends
    state.AppendStreamingText("block two");   // same turn, a later block
    CHECK(state.FlatStreamingText() == "block one\n\nblock two");

    // A THIRD block does not double up the separator against the second's.
    state.FinalizeStreamingText();
    state.AppendStreamingText("block three");
    CHECK(state.FlatStreamingText() == "block one\n\nblock two\n\nblock three");
}

// C4: live_segments records this turn's text and tool activity in ARRIVAL
// order, not two separate groups (all text, then all tools). This is what
// lets the live chat view interleave a tool call between the text before
// and after it, matching the shape the PERSISTED rows decompose into
// (ChatRowsFromMessages) instead of only converging to that shape once the
// turn ends.
TEST_CASE("live_segments records text and tool activity in arrival order",
          "[session_state][live_segments]") {
    using Kind = LiveTurnSegment::Kind;
    SessionState state("s-1");

    state.AppendStreamingText("intro text");
    state.FinalizeStreamingText();   // content_block_stop: the text block ends
    state.OnToolStarted(StartTool("t-1", "bash"));
    state.OnToolFinished("t-1", FinishTool(/*is_error=*/false));
    state.AppendStreamingText("closing text");   // a NEW block, after the tool

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 3);
    CHECK(snap.live_segments[0].kind == Kind::Text);
    CHECK(snap.live_segments[0].Text() == "intro text");
    CHECK(snap.live_segments[1].kind == Kind::Tool);
    CHECK(snap.live_segments[1].tool_use_id == "t-1");
    CHECK(snap.live_segments[2].kind == Kind::Text);
    CHECK(snap.live_segments[2].Text() == "closing text");   // its OWN text, not the whole turn

    // streaming_text (the flat convenience field) still carries everything,
    // separator-joined, for consumers that only need "is anything
    // streaming" or the total text as one string.
    CHECK(state.FlatStreamingText() == "intro text\n\nclosing text");
}

// PARALLEL tool dispatch (ARCHITECTURE.md "Tool dispatch is parallel", width
// 4 by default): several tools started together each get their OWN marker,
// in GATE order -- the same order snapshot.tools already preserves.
TEST_CASE("live_segments gives each parallel tool its own marker, in gate order",
          "[session_state][live_segments]") {
    using Kind = LiveTurnSegment::Kind;
    SessionState state("s-1");

    state.AppendStreamingText("running a few tools");
    state.FinalizeStreamingText();
    state.OnToolStarted(StartTool("t-1", "bash"));
    state.OnToolStarted(StartTool("t-2", "read"));
    state.OnToolStarted(StartTool("t-3", "grep"));

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 4);
    CHECK(snap.live_segments[0].kind == Kind::Text);
    CHECK(snap.live_segments[1].tool_use_id == "t-1");
    CHECK(snap.live_segments[2].tool_use_id == "t-2");
    CHECK(snap.live_segments[3].tool_use_id == "t-3");
}

// live_segments follows streaming_text's exact clear lifecycle: cleared by
// ClearStreaming (the post-turn scrollback apply, once persisted rows take
// over) and by OnResyncRequired (a hole in event delivery -- drop the live
// half, the transcript is authoritative), never by the turn merely ending.
TEST_CASE("live_segments clears alongside streaming_text, not before",
          "[session_state][live_segments]") {
    SessionState state("s-1");
    state.AppendStreamingText("hello");
    state.OnToolStarted(StartTool("t-1"));
    REQUIRE(state.TakeSnapshot().live_segments.size() == 2);

    v1::TurnCompletedEvent done;
    state.OnTurnCompleted(done);
    // The turn ending alone does NOT clear it -- the live content stays
    // visible until the refresh actually swaps in the persisted rows,
    // exactly like streaming_text.
    CHECK(state.TakeSnapshot().live_segments.size() == 2);

    state.ClearStreaming();
    CHECK(state.TakeSnapshot().live_segments.empty());

    state.AppendStreamingText("next turn");
    state.OnResyncRequired("test");
    CHECK(state.TakeSnapshot().live_segments.empty());
    CHECK(state.FlatStreamingText().empty());
}

// The bug: the per-segment cap resized to a raw byte offset, which can land
// inside a multi-byte sequence straddling the boundary.
TEST_CASE("a streaming-text truncation at the cap boundary never splits a UTF-8 codepoint",
          "[session_state][live_segments][utf8]") {
    SessionState state("s-1");
    // kLiveTextCapBytes-1 ASCII bytes, then a 3-byte CJK codepoint
    // straddling the cap by 2 bytes.
    state.AppendStreamingText(std::string(kLiveTextCapBytes - 1, 'a'));
    state.AppendStreamingText("\xE6\x97\xA5");   // U+65E5, 3 bytes
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 1);
    CHECK(snap.live_segments[0].text_truncated);
    CHECK(IsValidUtf8(snap.live_segments[0].Text()));
}

// The bug: only the resize-and-mark step was guarded by text_truncated, not
// the append itself -- a segment kept growing past kLiveTextCapBytes
// indefinitely (deep-copied every frame) even though text_truncated was
// already true and the visible text could never grow past the cap.
TEST_CASE("a truncated live segment drops further deltas instead of still growing",
          "[session_state][live_segments]") {
    SessionState state("s-1");
    state.AppendStreamingText(std::string(kLiveTextCapBytes + 100, 'a'));
    const auto first = state.TakeSnapshot();
    REQUIRE(first.live_segments.size() == 1);
    CHECK(first.live_segments[0].text_truncated);
    const std::size_t capped_size = first.live_segments[0].Text().size();
    CHECK(capped_size <= kLiveTextCapBytes + 200);   // cap + marker

    state.AppendStreamingText(std::string(10000, 'b'));
    const auto second = state.TakeSnapshot();
    REQUIRE(second.live_segments.size() == 1);
    CHECK(second.live_segments[0].Text().size() == capped_size);   // unchanged, not larger
}

// Once the overflow latched live_view_truncated_, repeated overflows keep
// the latch set and the count at the cap; the turn-end clear and the
// fully-covered page apply are the only things that reset it. (The 2026-09
// bug this test replaced -- an erase pass eating the synthetic marker --
// is gone with the marker; the invariants that outlive it are these.)
TEST_CASE("the live-view truncation latch survives repeated overflows and resets on retirement",
          "[session_state][live_segments]") {
    SessionState state("s-1");
    // Two full overflow cycles: the cap plus enough more tool starts to
    // overflow a second time.
    for (std::size_t i = 0; i < minimal::client::kMaxLiveSegments + 50; ++i) {
        state.OnToolStarted(StartTool("t-" + std::to_string(i)));
    }
    const auto snap = state.TakeSnapshot();
    using Kind = LiveTurnSegment::Kind;
    for (const auto& segment : snap.live_segments) {
        if (segment.kind == Kind::Tool) {
            REQUIRE_FALSE(segment.tool_use_id.empty());
        }
        CHECK_FALSE(segment.Text() == "[...truncated]");   // no synthetic row, ever
    }
    CHECK(snap.live_segments.size() == minimal::client::kMaxLiveSegments);
    CHECK(state.TakeLightSnapshot().live_view_truncated);
    // The turn-end refresh's coarse clear is what clears it.
    state.ClearStreamingIfCurrentTurn(state.CurrentTurnSeq());
    CHECK_FALSE(state.TakeLightSnapshot().live_view_truncated);

    // Re-latch, then a page apply whose answer set covers every live row
    // (the public seam for RetireCoveredLiveSegments' full-retire branch)
    // empties the live view and resets the latch the same way. The tools
    // must be FINISHED first -- a still-running tool never retires even
    // though its result row reached the page.
    for (std::size_t i = 0; i < minimal::client::kMaxLiveSegments + 10; ++i) {
        const std::string id = "u-" + std::to_string(i);
        state.OnToolStarted(StartTool(id));
        state.OnToolFinished(id, FinishTool());
    }
    REQUIRE(state.TakeLightSnapshot().live_view_truncated);
    v1::GetMessagesResponse covered;
    for (std::size_t i = 0; i < minimal::client::kMaxLiveSegments + 10; ++i) {
        auto* stored = covered.add_messages();
        stored->set_seq(static_cast<int64_t>(i) + 1);
        auto* block = stored->mutable_message()->add_content();
        block->mutable_tool_result()->set_tool_use_id("u-" + std::to_string(i));
    }
    state.ApplyScrollbackPage(covered);
    CHECK(state.TakeSnapshot().live_segments.empty());
    CHECK_FALSE(state.TakeLightSnapshot().live_view_truncated);
}

// The bug: OnToolStarted/OnBackgroundTask pushed a live_segments_ entry with
// no trim check afterward, unlike the text/thinking delta paths -- a
// tool-only run (no text/thinking deltas at all) grew live_segments_ without
// bound.
TEST_CASE("OnToolStarted alone (no text/thinking deltas) stays within the count cap",
          "[session_state][live_segments]") {
    SessionState state("s-1");
    for (std::size_t i = 0; i < minimal::client::kMaxLiveSegments + 50; ++i) {
        state.OnToolStarted(StartTool("t-" + std::to_string(i)));
    }
    CHECK(state.TakeSnapshot().live_segments.size() <= minimal::client::kMaxLiveSegments);
}

TEST_CASE("OnBackgroundTask reopen alone (no text/thinking deltas) stays within the count cap",
          "[session_state][live_segments]") {
    SessionState state("s-1");
    for (std::size_t i = 0; i < minimal::client::kMaxLiveSegments + 50; ++i) {
        state.OnBackgroundTask(
            BackgroundEvent("bg-" + std::to_string(i), v1::BackgroundTaskEvent::STARTED));
    }
    CHECK(state.TakeSnapshot().live_segments.size() <= minimal::client::kMaxLiveSegments);
}

TEST_CASE("OnResyncRequired drops a stale foreground tool row and re-derives state_",
          "[session_state]") {
    // A dropped ToolExecutionEvent{finished} left a foreground row "running"
    // forever, and (per MaybeGoIdleLocked) blocked the tab from ever
    // resolving off Working -- and nothing called MaybeGoIdleLocked after a
    // resync at all, so state_ stayed stale regardless.
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));   // foreground; never gets a finished event
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);
    REQUIRE(state.TakeSnapshot().tools.size() == 1);

    state.OnResyncRequired("delivery hole");
    auto snap = state.TakeSnapshot();
    CHECK(snap.tools.empty());   // the stale row is dropped, not stuck "running" forever
    // turn_in_flight_ is still armed (this turn was never reported
    // complete), so MaybeGoIdleLocked correctly resolves this to Working --
    // the point under test is that state_ was RE-DERIVED at all.
    CHECK(snap.state == SessionStateKind::Working);
}

TEST_CASE("OnResyncRequired leaves a live BACKGROUND tool row alone", "[session_state]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    state.OnBackgroundTask(BackgroundEvent("t-1", v1::BackgroundTaskEvent::STARTED));
    state.OnToolFinished("t-1", FinishTool());   // the gating ack; the task itself keeps running
    REQUIRE(state.TakeSnapshot().tools.size() == 1);
    REQUIRE(state.TakeSnapshot().tools[0].is_background);

    state.OnResyncRequired("delivery hole");
    // Untouched: a resync knows nothing new about a background task, and its
    // own terminal BackgroundTaskEvent is a real, separate signal this does
    // not (and must not) preempt.
    CHECK(state.TakeSnapshot().tools.size() == 1);
}

// Thinking deltas are live segments too (the OpenAI-compatible backends
// dropped them outright before provider capture existed; the TUI then never
// rendered the accumulation). Reasoning typically OPENS a turn, so its
// segment must carry the same turn_seq the following text segments do.
TEST_CASE("thinking deltas become Thinking live segments in arrival order",
          "[session_state][live_segments]") {
    using Kind = LiveTurnSegment::Kind;
    SessionState state("s-1");

    state.AppendStreamingThinking("pondering");
    state.AppendStreamingThinking(" more");
    // Text resumes: a NEW segment, after the thinking one.
    state.AppendStreamingText("the answer");
    state.FinalizeStreamingText();
    // A second reasoning stretch: its own segment, after the text's.
    state.AppendStreamingThinking("second thought");

    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.live_segments.size() == 3);
    CHECK(snap.live_segments[0].kind == Kind::Thinking);
    CHECK(snap.live_segments[0].Text() == "pondering more");
    CHECK(snap.live_segments[1].kind == Kind::Text);
    CHECK(snap.live_segments[1].Text() == "the answer");
    CHECK(snap.live_segments[2].kind == Kind::Thinking);
    CHECK(snap.live_segments[2].Text() == "second thought");
    // Same turn stamp as everything else in the turn.
    CHECK(snap.live_segments[0].turn_seq == snap.turn_seq);

    // The flat convenience accumulation still carries everything (test seam;
    // the snapshot itself no longer carries the flat copies).
    CHECK(state.FlatThinkingText() == "pondering moresecond thought");
}

TEST_CASE("thinking segments follow the shared live_segments lifecycle",
          "[session_state][live_segments]") {
    SessionState state("s-1");

    state.AppendStreamingThinking("turn one reasoning");
    REQUIRE(state.TakeSnapshot().live_segments.size() == 1);

    v1::TurnCompletedEvent done;
    state.OnTurnCompleted(done);
    // The turn ending alone does NOT clear it -- same as text segments.
    CHECK(state.TakeSnapshot().live_segments.size() == 1);

    // A new turn opens with thinking: turn_seq bumps, the new segment stamps
    // with the NEW turn. The turn-1 segment lingers (the turn ending alone
    // does not clear anything) until the turn-aware clear retires BOTH.
    state.AppendStreamingThinking("turn two reasoning");
    CHECK(state.TakeSnapshot().turn_seq == 2);
    REQUIRE(state.TakeSnapshot().live_segments.size() == 2);
    CHECK(state.TakeSnapshot().live_segments[0].turn_seq == 1);
    CHECK(state.TakeSnapshot().live_segments[1].turn_seq == 2);
    CHECK(state.TakeSnapshot().live_segments[1].Text() == "turn two reasoning");

    // The turn-aware clear retires them like any other segment.
    state.ClearStreamingIfCurrentTurn(2);
    CHECK(state.TakeSnapshot().live_segments.empty());
    CHECK(state.FlatThinkingText().empty());
}

// THE STALE-CLEAR REGRESSION: the newest refresh applied its page then cleared
// streaming UNCONDITIONALLY -- if the user's next turn had already started
// streaming (a submit raced the fetch), its opening deltas were wiped until
// the turn ended: a visible transcript gap. The clear is turn-aware now: the
// persisted page covers the turn live at SUBMIT time, not whatever turn is
// current at apply time.
TEST_CASE("the newest-page clear keeps a NEWER turn's live text", "[session_state][streaming]") {
    SessionState state("s-1");

    SECTION("the common case -- turn ended, no new turn: the clear still happens") {
        state.AppendStreamingText("turn one");
        state.FinalizeStreamingText();
        state.OnTurnCompleted(v1::TurnCompletedEvent{});
        REQUIRE(state.TakeSnapshot().turn_seq == 1);

        // A page captured at turn 1 applies; the live text is exactly what the
        // persisted rows replace. Keeping it here would double-render.
        state.ClearStreamingIfCurrentTurn(1);
        CHECK(state.FlatStreamingText().empty());
        CHECK(state.TakeSnapshot().live_segments.empty());
    }

    SECTION("a newer turn started since -- its live text survives") {
        state.AppendStreamingText("turn one");
        state.FinalizeStreamingText();
        state.OnTurnCompleted(v1::TurnCompletedEvent{});
        REQUIRE(state.TakeSnapshot().turn_seq == 1);

        // Turn 2 begins before the fetch captured at turn 1 applies.
        state.AppendStreamingText("turn two opening deltas");
        REQUIRE(state.TakeSnapshot().turn_seq == 2);

        state.ClearStreamingIfCurrentTurn(1);   // the stale, turn-1 capture
        CHECK(state.FlatStreamingText() == "turn two opening deltas");
        REQUIRE(state.TakeSnapshot().live_segments.size() == 1);
        CHECK(state.TakeSnapshot().live_segments[0].Text() == "turn two opening deltas");

        // A fetch captured at the CURRENT turn clears as before.
        state.ClearStreamingIfCurrentTurn(2);
        CHECK(state.FlatStreamingText().empty());
        CHECK(state.TakeSnapshot().live_segments.empty());
    }
}

// ---------------------------------------------------------------------------
// Interrupt (the TUI's cancel verb) and the confirmation-answer state fix.
// ---------------------------------------------------------------------------

TEST_CASE("RequestCancel flags a busy tab; the turn end clears it", "[session_state]") {
    SessionState state("s-1");

    // Nothing in flight: a cancel press is a no-op, not a stuck flag.
    state.RequestCancel();
    CHECK_FALSE(state.TakeSnapshot().cancel_requested);

    state.AppendStreamingText("working");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Thinking);
    state.RequestCancel();
    REQUIRE(state.TakeSnapshot().cancel_requested);

    // The turn actually ending -- cancelled or not -- is what retires the flag.
    // (The message stop precedes turn completion and resolves Thinking -> Idle.)
    state.FinalizeStreamingText();
    state.OnTurnCompleted(v1::TurnCompletedEvent{});
    CHECK_FALSE(state.TakeSnapshot().cancel_requested);

    // Waiting counts as busy too: the server's cancel answers a parked prompt
    // with a denial, so a wedged prompt is interruptible.
    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    state.SetPermissionRequest(std::move(pp));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Waiting);
    state.RequestCancel();
    CHECK(state.TakeSnapshot().cancel_requested);
    state.OnError("connection lost");
    CHECK_FALSE(state.TakeSnapshot().cancel_requested);
}

TEST_CASE("a resync with no turn running keeps a submit the server still has queued",
          "[session_state][regression]") {
    // Armed here and acknowledged, not started: turn_in_flight=false is the
    // truth about the running turn, not about this one -- it used to be
    // ended, its echo dropped, and "updates were missed" said.
    SessionState state("s-1");
    state.OnChatSubmitted("queued message");
    state.OnTurnQueued(7, "queued message", /*steered=*/false);
    auto snapshot = SnapshotAt(3);
    snapshot.add_queued_turns()->set_turn_id(7);
    state.OnResyncRequired("overflow", /*turn_in_flight=*/false, &snapshot);
    const auto snap = state.TakeSnapshot();
    CHECK(snap.turn_in_flight);
    CHECK(snap.pending_user_text == "queued message");
}

TEST_CASE("a resync with no turn running ends a submit whose ack it never saw",
          "[session_state][regression]") {
    // An unacknowledged echo survives the reconcile, but its ack, start and
    // end may all be in the gap: kept armed, nothing would ever end it.
    SessionState state("s-1");
    state.OnChatSubmitted("maybe ran");
    auto snapshot = SnapshotAt(3);
    state.OnResyncRequired("overflow", /*turn_in_flight=*/false, &snapshot);
    CHECK_FALSE(state.TakeSnapshot().turn_in_flight);
}

TEST_CASE("RequestCancel that sends nothing latches no cancelling hint",
          "[session_state][regression]") {
    // Working from another client's command run, with no turn or command of
    // the tab's own: nothing is sent, and the latch used to stay with
    // nothing to end it.
    SessionState state("s-1");
    state.OnCommandRunStarted(StartTool("run-1"));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);
    const auto aim = state.RequestCancel();
    CHECK_FALSE(aim.send);
    CHECK_FALSE(state.TakeSnapshot().cancel_requested);
}

TEST_CASE("RequestCancel on a prompt with no turn of the tab's own sends, and the answer clears it",
          "[session_state]") {
    // A prompt replayed on attach (another client's command, a turn whose
    // start the tab never heard): no turn and no command here. The press
    // used to latch "cancelling..." and send nothing.
    SessionState state("s-1");
    auto pp = std::make_unique<PendingPermission>();
    pp->request_id = "perm-1";
    state.SetPermissionRequest(std::move(pp));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Waiting);
    const auto aim = state.RequestCancel();
    CHECK(aim.send);
    CHECK_FALSE(aim.turn_id.has_value());   // whatever runs: the server denies the prompt
    REQUIRE(state.TakeSnapshot().cancel_requested);
    // The denial lands: no turn end follows, so the answer retires the hint.
    state.ClearPendingFor("perm-1");
    state.OnPendingResolved();
    const auto snap = state.TakeSnapshot();
    CHECK_FALSE(snap.cancel_requested);
    CHECK(snap.state == SessionStateKind::Idle);
}

TEST_CASE("answering a command confirmation leaves Waiting -- the wedge fix",
          "[session_state]") {
    // A command confirmation (/clear) is answered with no
    // tool events or message stops following: the server worker was BLOCKED
    // on the answer, so nothing else re-derives the tab state. Without
    // OnPendingResolved the tab stayed stranded in Waiting with the '!' glyph
    // and nothing pending -- the exact wedge the confirmation-modal wiring
    // exists to kill.
    SessionState state("s-1");

    auto cp = std::make_unique<PendingConfirmation>();
    cp->request_id = "confirm-1";
    cp->options = {"Yes", "No"};
    state.SetConfirmationRequest(std::move(cp));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Waiting);

    // AnswerConfirmation = ClearPendingFor + OnPendingResolved (state.cpp).
    state.ClearPendingFor("confirm-1");
    state.OnPendingResolved();
    auto snap = state.TakeSnapshot();
    CHECK(snap.state == SessionStateKind::Idle);
    CHECK_FALSE(snap.pending_confirmation.has_value());
}

TEST_CASE("answering a prompt a running tool raised moves the tab to Working",
          "[session_state][regression]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1", "ask_user"));
    auto cp = std::make_unique<PendingConfirmation>();
    cp->request_id = "confirm-1";
    cp->options = {"Yes", "No"};
    state.SetConfirmationRequest(std::move(cp));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Waiting);
    state.ClearPendingFor("confirm-1");
    state.OnPendingResolved();
    CHECK(state.TakeSnapshot().state == SessionStateKind::Working);
}

TEST_CASE("OnPendingResolved does not clobber an active tool", "[session_state]") {
    SessionState state("s-1");
    state.OnToolStarted(StartTool("t-1"));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);

    state.OnPendingResolved();   // nothing pending: the guard keeps Working
    CHECK(state.TakeSnapshot().state == SessionStateKind::Working);
}

// ---------------------------------------------------------------------------
// Desired agent/model state (the pre/post-session unification): the client
// owns what the user CHOSE; the wire metadata reports what the session RUNS.
// PendingConvergence is the turn-start diff SubmitChatTurn sends as the
// core SetAgentPreset / SetModel switches.
// ---------------------------------------------------------------------------

TEST_CASE("convergence: the agent before the model, guarded on unknown effective state",
          "[session_state][desired]") {
    SessionState state("s-1");
    CHECK(state.PendingConvergence().empty());   // nothing desired, nothing effective

    state.SetDesiredAgentPreset("alt");
    state.SetDesiredModel("main/other-model");

    // No effective metadata yet: the create may still be in flight carrying
    // the desired state, so a blind switch would be pure noise (and on a
    // sessionless tab there is nothing to converge into at all).
    CHECK(state.PendingConvergence().empty());
    auto snap = state.TakeSnapshot();
    CHECK(snap.desired_agent_preset == "alt");
    CHECK(snap.desired_model == "main/other-model");
    CHECK(snap.agent_preset.empty());   // effective untouched by staging

    v1::SessionMetadataEvent meta;
    meta.set_agent_preset("main");
    meta.set_model("main/test-model");
    state.OnSessionMetadata(meta);

    // THE ORDER IS THE PRECEDENCE RULE: the server has a user-chosen model
    // survive an agent switch, so the agent switch must land FIRST.
    const auto pending = state.PendingConvergence();
    CHECK(pending.agent_preset == std::optional<std::string>("alt"));
    CHECK(pending.model == std::optional<std::string>("main/other-model"));
}

TEST_CASE("convergence: \"default\" clears the choice instead of pinning the ref",
          "[session_state][desired]") {
    SessionState state("s-1");
    v1::SessionMetadataEvent meta;
    meta.set_agent_preset("main");
    meta.set_model("main/pinned");
    state.OnSessionMetadata(meta);

    // The picker's default row: the default's ref is known (display), but the
    // switch clears the session's choice rather than pinning that ref.
    state.SetDesiredModel("main/default-model", /*is_default=*/true);
    CHECK(state.DesiredModelIsDefault());
    const auto pending = state.PendingConvergence();
    CHECK_FALSE(pending.agent_preset.has_value());
    CHECK(pending.model == std::optional<std::string>(""));   // "" = back to the default

    // Once the session runs the default, converged.
    meta.set_model("main/default-model");
    state.OnSessionMetadata(meta);
    CHECK(state.PendingConvergence().empty());

    // A typed `/model default` on a sessionless tab stages no ref: nothing to
    // converge (the create carried "no model"), never a repeated switch.
    SessionState fresh("s-2");
    fresh.SetDesiredModel("", /*is_default=*/true);
    fresh.OnSessionMetadata(meta);
    CHECK(fresh.PendingConvergence().empty());
}

TEST_CASE("convergence: a desired value equal to effective is a no-op",
          "[session_state][desired]") {
    SessionState state("s-1");
    state.SetDesiredModel("main/test-model");

    v1::SessionMetadataEvent meta;
    meta.set_agent_preset("main");
    meta.set_model("main/test-model");
    state.OnSessionMetadata(meta);

    CHECK(state.PendingConvergence().empty());   // already converged
}

TEST_CASE("convergence: the confirming metadata event silences the diff",
          "[session_state][desired]") {
    SessionState state("s-1");
    state.SetDesiredAgentPreset("alt");

    v1::SessionMetadataEvent before;
    before.set_agent_preset("main");
    before.set_model("main/test-model");
    state.OnSessionMetadata(before);
    REQUIRE(state.PendingConvergence().agent_preset.has_value());

    // The switch ran server-side; the metadata event now reports the desired
    // value as effective -- converged, nothing more to send.
    v1::SessionMetadataEvent after;
    after.set_agent_preset("alt");
    after.set_model("main/test-model");
    state.OnSessionMetadata(after);
    CHECK(state.PendingConvergence().empty());

    const auto snap = state.TakeSnapshot();
    CHECK(snap.agent_preset == "alt");
    CHECK(snap.desired_agent_preset == "alt");   // sticky: the user's choice stands
}

TEST_CASE("compactions merge from pages and live events, once each",
          "[session_state][compaction]") {
    SessionState state("s-1");
    v1::CompactionEvent live;
    live.set_at_seq(19);
    live.set_created_at_unix_ms(1000);
    live.set_tokens_after(1234);
    state.OnCompaction(live);

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.compactions->size() == 1);
    // The status bar's figure drops to the post-compaction size at once.
    CHECK(snap.context_tokens == 1234);

    // The page that later carries the same record does not duplicate it.
    auto page = PageOf({20, 19, 18}, /*has_more=*/true);
    *page.add_compactions() = live;
    v1::CompactionEvent older;
    older.set_at_seq(18);
    older.set_created_at_unix_ms(500);
    *page.add_compactions() = older;
    state.ApplyScrollbackPage(page);
    snap = state.TakeSnapshot();
    REQUIRE(snap.compactions->size() == 2);
    CHECK((*snap.compactions)[0].at_seq() == 18);   // ascending by at_seq
    CHECK((*snap.compactions)[1].at_seq() == 19);

    // A rewind drops the compactions of the rewound-away rows.
    state.OnSessionRewound(/*truncated_to_seq=*/19, /*active_last_seq=*/18);
    snap = state.TakeSnapshot();
    REQUIRE(snap.compactions->size() == 1);
    CHECK((*snap.compactions)[0].at_seq() == 18);
}

TEST_CASE("an unanswered /-command makes the tab interruptible until its result arrives",
          "[session_state][regression]") {
    // A markdown command's generators run on the session worker before its
    // turn exists; without this, ESC read the tab as idle and never sent the
    // Cancel that stops them.
    SessionState state("s-1");
    REQUIRE_FALSE(state.TakeSnapshot().turn_in_flight);

    state.OnCommandSent("cmd-1");
    state.OnCommandSent("cmd-2");
    CHECK(state.TakeSnapshot().turn_in_flight);

    v1::CommandResult first;
    first.set_request_id("cmd-1");
    state.OnCommandResult(first);
    CHECK(state.TakeSnapshot().turn_in_flight);   // cmd-2 still outstanding

    v1::CommandResult second;
    second.set_request_id("cmd-2");
    state.OnCommandResult(second);
    CHECK_FALSE(state.TakeSnapshot().turn_in_flight);

    // A dead stream answers nothing: outstanding commands are dropped with it.
    state.OnCommandSent("cmd-3");
    state.OnError("stream closed");
    CHECK_FALSE(state.TakeSnapshot().turn_in_flight);
}

TEST_CASE("token occupancy says when it is an estimate", "[session_state]") {
    // A compaction's after-figure and a proxy's missing usage are the
    // server's token count; the bar marks them ("~") instead of
    // presenting them as a measurement. A backend report clears the mark.
    SessionState state("s-1");
    v1::TurnCompletedEvent estimated;
    estimated.mutable_usage()->set_input_tokens(1000);
    estimated.set_usage_estimated(true);
    state.OnTurnCompleted(estimated);
    CHECK(state.TakeSnapshot().tokens_estimated);

    v1::UsageEvent reported;
    reported.mutable_usage()->set_input_tokens(1200);
    state.OnUsage(reported);
    CHECK_FALSE(state.TakeSnapshot().tokens_estimated);

    v1::CompactionEvent compacted;
    compacted.set_tokens_after(300);
    state.OnCompaction(compacted);
    auto snap = state.TakeSnapshot();
    CHECK(snap.tokens_estimated);
    CHECK(snap.context_tokens == 300);

    // The next real report replaces the estimate, mark and all.
    v1::UsageEvent next;
    next.mutable_usage()->set_input_tokens(320);
    state.OnUsage(next);
    snap = state.TakeSnapshot();
    CHECK_FALSE(snap.tokens_estimated);
    CHECK(snap.context_tokens == 320);

    // A skipped compaction folded nothing: the reported figure stands.
    v1::CompactionEvent skipped;
    skipped.set_skipped(true);
    skipped.set_tokens_before(900);
    skipped.set_tokens_after(900);
    state.OnCompaction(skipped);
    snap = state.TakeSnapshot();
    CHECK_FALSE(snap.tokens_estimated);
    CHECK(snap.context_tokens == 320);

    // A fold the server could not count (no token counter): the pre-fold
    // figure would be wrong, so the bar shows no size until a report.
    v1::CompactionEvent uncounted;
    state.OnCompaction(uncounted);
    CHECK(state.TakeSnapshot().context_tokens == 0);
}

TEST_CASE("a cancelled turn is remembered until the next turn starts",
          "[session_state][cancelled]") {
    SessionState state("s-1");
    v1::TurnCompletedEvent done;
    done.set_stop_reason(v1::STOP_REASON_CANCELLED);
    state.OnChatSubmitted("hi");
    state.OnTurnCompleted(done);
    CHECK(state.TakeSnapshot().last_turn_cancelled);
    state.OnChatSubmitted("again");
    CHECK_FALSE(state.TakeSnapshot().last_turn_cancelled);
    done.set_stop_reason(v1::STOP_REASON_END_TURN);
    state.OnTurnCompleted(done);
    CHECK_FALSE(state.TakeSnapshot().last_turn_cancelled);
}

namespace {
v1::ToolExecutionEvent CommandRun(const std::string& request_id, const std::string& source,
                                  bool started, bool is_error = false) {
    v1::ToolExecutionEvent evt;
    evt.set_tool_use_id("cmd:" + request_id + ":" + source);
    evt.set_tool_name("/t " + source);
    evt.set_started(started);
    if (!started) evt.set_is_error(is_error);
    evt.set_command_request_id(request_id);
    return evt;
}
v1::CommandResult ResultFor(const std::string& request_id, v1::CommandStatus status) {
    v1::CommandResult result;
    result.set_request_id(request_id);
    result.set_status(status);
    return result;
}
}  // namespace

TEST_CASE("a cancel for a /-command in flight on an idle tab shows as cancelling until it answers",
          "[session_state][command_runs]") {
    SessionState state("s-1");
    state.OnCommandSent("r1");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Idle);
    const auto aim = state.RequestCancel();
    CHECK(aim.send);
    CHECK(state.TakeSnapshot().cancel_requested);
    state.OnCommandResult(ResultFor("r1", v1::COMMAND_STATUS_CANCELLED));
    CHECK_FALSE(state.TakeSnapshot().cancel_requested);
}

TEST_CASE("a command's script output is capped at the configured tool output size",
          "[session_state][command_runs]") {
    SessionState state("s-1");
    state.SetBounds(2000, /*tool_output_buffer_bytes=*/4096);
    state.OnCommandSent("r1");
    state.OnCommandRunStarted(CommandRun("r1", "chatty", /*started=*/true));
    const std::string chunk(1024, 'x');
    for (int i = 0; i < 16; ++i) state.OnToolOutputDelta("cmd:r1:chatty", chunk);
    const auto snap = state.TakeSnapshot();
    REQUIRE(snap.command_runs.size() == 1);
    REQUIRE(snap.command_runs[0].buffered_output != nullptr);
    CHECK(snap.command_runs[0].buffered_output->size() <= 4096);
}

// A /-command's source scripts can run for minutes before any turn exists;
// they show as tool-shaped rows, but are not turn content.
TEST_CASE("a command's running script is a busy row, not a turn",
          "[session_state][command_runs]") {
    SessionState state("s-1");
    state.OnCommandSent("r1");
    state.OnCommandRunStarted(CommandRun("r1", "slow", /*started=*/true));
    state.OnToolOutputDelta("cmd:r1:slow", "started\n");

    auto snap = state.TakeSnapshot();
    CHECK(snap.state == SessionStateKind::Working);
    CHECK(snap.running_command == "/t slow");
    CHECK(snap.tools.empty());            // not a tool call
    CHECK(snap.live_segments.empty());    // not turn content
    REQUIRE(snap.command_runs.size() == 1);
    REQUIRE(snap.command_runs[0].buffered_output != nullptr);
    CHECK(*snap.command_runs[0].buffered_output == "started\n");
    CHECK(state.TakeLightSnapshot(false).running_command == "/t slow");
    CHECK(state.FastestRunningToolElapsedMs().has_value());

    state.OnCommandRunFinished(CommandRun("r1", "slow", /*started=*/false));
    state.OnCommandResult(ResultFor("r1", v1::COMMAND_STATUS_OK));
    snap = state.TakeSnapshot();
    CHECK(snap.command_runs.empty());   // its job is done: the turn takes over
    CHECK(snap.running_command.empty());
    CHECK(snap.turns_started == 0);
}

TEST_CASE("a failed command's rows stay until the user moves on",
          "[session_state][command_runs]") {
    SessionState state("s-1");
    state.OnCommandSent("r1");
    state.OnCommandRunStarted(CommandRun("r1", "bad", true));
    state.OnToolOutputDelta("cmd:r1:bad", "boom\n");
    state.OnCommandRunFinished(CommandRun("r1", "bad", false, /*is_error=*/true));
    state.OnCommandResult(ResultFor("r1", v1::COMMAND_STATUS_ERROR));

    auto snap = state.TakeSnapshot();
    REQUIRE(snap.command_runs.size() == 1);
    CHECK(snap.command_runs[0].is_error);
    CHECK(snap.state == SessionStateKind::Idle);

    state.OnChatSubmitted("never mind");
    CHECK(state.TakeSnapshot().command_runs.empty());

    // A new command clears them too; a CANCELLED one leaves none behind.
    state.OnCommandSent("r2");
    state.OnCommandRunStarted(CommandRun("r2", "x", true));
    state.OnCommandRunFinished(CommandRun("r2", "x", false, true));
    state.OnCommandResult(ResultFor("r2", v1::COMMAND_STATUS_CANCELLED));
    CHECK(state.TakeSnapshot().command_runs.empty());
}

TEST_CASE("a dead stream drops running command rows", "[session_state][command_runs]") {
    SessionState state("s-1");
    state.OnCommandSent("r1");
    state.OnCommandRunStarted(CommandRun("r1", "slow", true));
    state.OnError("connection lost");
    CHECK(state.TakeSnapshot().command_runs.empty());
}

TEST_CASE("interrupting a command's script ends with the command's answer, not a turn end",
          "[session_state][command_runs]") {
    SessionState state("s-1");
    state.OnCommandSent("r1");
    state.OnCommandRunStarted(CommandRun("r1", "slow", true));
    state.RequestCancel();
    REQUIRE(state.TakeSnapshot().cancel_requested);

    state.OnCommandRunFinished(CommandRun("r1", "slow", false, /*is_error=*/true));
    state.OnCommandResult(ResultFor("r1", v1::COMMAND_STATUS_CANCELLED));
    const auto snap = state.TakeSnapshot();
    CHECK_FALSE(snap.cancel_requested);
    CHECK(snap.state == SessionStateKind::Idle);
}

// --- Turn liveness as a wire fact (TurnStartedEvent, the resync notice's
// turn_in_flight). The bug: "the TUI shows the agent stopped while the server
// keeps working" -- a tab whose only evidence of a running turn was its next
// delta read Idle (or Error) through every silent stretch.

namespace {

v1::TurnCompletedEvent Completed(v1::StopReason reason) {
    v1::TurnCompletedEvent evt;
    evt.set_stop_reason(reason);
    return evt;
}

}  // namespace

TEST_CASE("TurnStarted arms a turn the client did not submit before its first delta",
          "[session_state][turn_liveness]") {
    // A queued turn popped after the last one went Idle, a wake turn (subagent
    // or background completion), the resume kick: a long prefill before the
    // first delta used to read Idle -- "stopped" -- the whole time.
    SessionState state("s-1");
    state.AppendStreamingText("first turn");
    state.OnTurnCompleted(Completed(v1::STOP_REASON_END_TURN));
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Idle);

    state.OnTurnStarted(0);   // server-started: no submission id
    auto snap = state.TakeSnapshot();
    CHECK(snap.state == SessionStateKind::Working);
    CHECK(snap.turn_in_flight);

    // Its first delta still opens the live block as a NEW turn.
    state.AppendStreamingText("second turn");
    CHECK(state.FlatStreamingText() == "second turn");
    state.OnTurnCompleted(Completed(v1::STOP_REASON_END_TURN));
    CHECK(state.TakeSnapshot().state == SessionStateKind::Idle);
}

TEST_CASE("a resync takes the server's word on whether a turn is running",
          "[session_state][turn_liveness]") {
    SECTION("attached mid-turn: idle-looking tab reads Working") {
        // A restarted TUI resumes a session whose long tool started before
        // the attach: no event will arm the turn until the tool finishes.
        SessionState state("s-1");
        state.OnResyncRequired("late_attach", true);
        auto snap = state.TakeSnapshot();
        CHECK(snap.state == SessionStateKind::Working);
        CHECK(snap.turn_in_flight);
        // The turn's real end still clears it.
        state.OnTurnCompleted(Completed(v1::STOP_REASON_END_TURN));
        CHECK(state.TakeSnapshot().state == SessionStateKind::Idle);
    }
    SECTION("an evicted TurnCompleted no longer pins Working") {
        SessionState state("s-1");
        state.AppendStreamingText("hi");
        state.FinalizeStreamingText();
        REQUIRE(state.TakeSnapshot().state == SessionStateKind::Working);
        state.OnResyncRequired("overflow", false);
        auto snap = state.TakeSnapshot();
        CHECK(snap.state == SessionStateKind::Idle);
        CHECK_FALSE(snap.turn_in_flight);
    }
    SECTION("no flag keeps the local derivation") {
        SessionState state("s-1");
        state.AppendStreamingText("hi");
        state.FinalizeStreamingText();
        state.OnResyncRequired("overflow");
        CHECK(state.TakeSnapshot().turn_in_flight);
    }
}

TEST_CASE("the running turn's id is what the tab's cancel names, until the turn ends",
          "[session_state][turn_liveness][cancel]") {
    // A cancel sent as a turn ends would otherwise reach the next one --
    // another client's, on a shared session. The tab names the turn the
    // server said runs, and none once it ended.
    SessionState state("s-1");
    CHECK_FALSE(state.RunningTurnId().has_value());
    // Nothing in flight: a press that reaches here sends nothing.
    CHECK_FALSE(state.RequestCancel().send);
    state.OnChatSubmitted("hi");   // optimistic: nothing confirmed to name yet
    CHECK_FALSE(state.RunningTurnId().has_value());
    {
        const auto aim = state.RequestCancel();
        CHECK(aim.send);   // for whatever runs: the submit is not a turn yet
        CHECK_FALSE(aim.turn_id.has_value());
    }
    state.OnTurnStarted(7);
    CHECK(state.RunningTurnId() == std::optional<std::uint64_t>(7));
    {
        const auto aim = state.RequestCancel();
        CHECK(aim.send);
        CHECK(aim.turn_id == std::optional<std::uint64_t>(7));
    }
    state.OnTurnCompleted(Completed(v1::STOP_REASON_END_TURN));
    CHECK_FALSE(state.RunningTurnId().has_value());
    // The turn the press was for ended before it was read: nothing is sent,
    // rather than a cancel for whatever runs next.
    CHECK_FALSE(state.RequestCancel().send);
    // A turn the server started itself is named too (0), not "none".
    state.OnTurnStarted(0);
    CHECK(state.RunningTurnId() == std::optional<std::uint64_t>(0));
    state.OnError("stream lost");
    CHECK_FALSE(state.RunningTurnId().has_value());
    // A resync says which turn the gap left running, or that none runs; one
    // naming no id leaves it unnamed, never "turn 0".
    v1::ResyncSnapshot snapshot;
    state.OnResyncRequired("late_attach", true, &snapshot);
    CHECK_FALSE(state.RunningTurnId().has_value());
    state.OnResyncRequired("late_attach", true, &snapshot, 9);
    CHECK(state.RunningTurnId() == std::optional<std::uint64_t>(9));
    state.OnResyncRequired("overflow", false, &snapshot);
    CHECK_FALSE(state.RunningTurnId().has_value());
}

TEST_CASE("a resync that ends the tab's turn says updates were missed",
          "[session_state][turn_liveness]") {
    SECTION("a turn the tab had running: a notice, not a quiet Idle") {
        // Its ErrorEvent may have gone with the gap, and the transcript
        // records no error: Idle alone read as a clean finish.
        SessionState state("s-1");
        state.OnChatSubmitted("go");
        state.OnTurnStarted(1);
        state.OnResyncRequired("overflow", false);
        const auto snap = state.TakeSnapshot();
        CHECK(snap.state == SessionStateKind::Idle);
        REQUIRE(snap.latest_notice.has_value());
        CHECK_FALSE(snap.latest_notice->is_error);
        CHECK(snap.latest_notice->message.find("missed") != std::string::npos);
    }
    SECTION("no turn running: nothing to say") {
        SessionState state("s-1");
        state.OnResyncRequired("overflow", false);
        CHECK_FALSE(state.TakeSnapshot().latest_notice.has_value());
    }
    SECTION("the turn's own error is already showing: no second notice") {
        SessionState state("s-1");
        state.OnChatSubmitted("go");
        state.OnTurnStarted(1);
        state.OnServerError("provider failed");
        state.OnResyncRequired("overflow", false);
        const auto snap = state.TakeSnapshot();
        REQUIRE(snap.latest_notice.has_value());
        CHECK(snap.latest_notice->message == "provider failed");
    }
}

TEST_CASE("a rewind ends a server turn whose end the tab missed",
          "[session_state][turn_liveness][rewind]") {
    // A rewind runs on the session worker between turns: a server turn still
    // marked running lost its TurnCompleted.
    SECTION("server turn: ended, the observer pair closes") {
        SessionState state("s-1");
        state.OnChatSubmitted("go");
        state.OnTurnStarted(1);
        REQUIRE(state.TakeSnapshot().turn_in_flight);
        state.OnSessionRewound(0, 0);
        const auto snap = state.TakeSnapshot();
        CHECK_FALSE(snap.turn_in_flight);
        CHECK(snap.turns_started == snap.turns_ended);
        CHECK(snap.state == SessionStateKind::Idle);
        // A later error is not taken as mid-turn: it ends nothing and shows.
        state.OnServerError("refused");
        CHECK(state.TakeSnapshot().state == SessionStateKind::Error);
    }
    SECTION("a submission queued behind the rewind stays in flight") {
        SessionState state("s-1");
        state.OnChatSubmitted("after the rewind");   // armed locally, not started
        state.OnSessionRewound(0, 0);
        CHECK(state.TakeSnapshot().turn_in_flight);
    }
}

TEST_CASE("a server error during a running turn does not end it",
          "[session_state][turn_liveness]") {
    // A hook refusing a steered message, a rejected rewind, a tool source
    // failing to start: each arrives as an ErrorEvent while the turn keeps
    // running. Ending the turn on it showed the agent stopped mid-work.
    SessionState state("s-1");
    state.OnChatSubmitted("do the thing");
    state.OnTurnStarted(1);
    state.OnToolStarted(StartTool("t-1"));
    state.OnServerError("steered message rejected by hook: nope");
    auto snap = state.TakeSnapshot();
    CHECK(snap.turn_in_flight);
    CHECK(snap.state == SessionStateKind::Working);
    REQUIRE(snap.latest_notice.has_value());
    CHECK(snap.latest_notice->is_error);
    REQUIRE(snap.tools.size() == 1);
    CHECK(snap.tools[0].started);   // the tool is still running

    SECTION("a turn that still ends normally keeps the notice, not the tint") {
        state.OnTurnCompleted(Completed(v1::STOP_REASON_END_TURN));
        CHECK(state.TakeSnapshot().state == SessionStateKind::Idle);
    }
    SECTION("a turn that failed reads Error at its end") {
        state.OnTurnCompleted(Completed(v1::STOP_REASON_UNSPECIFIED));
        CHECK(state.TakeSnapshot().state == SessionStateKind::Error);
    }
}

TEST_CASE("a server error before the server confirmed the turn still ends it",
          "[session_state][turn_liveness]") {
    // A refused submit ("session backlog is full") never gets a TurnStarted
    // or a TurnCompleted: the optimistic local turn must end with it.
    SessionState state("s-1");
    state.OnChatSubmitted("one more");
    state.OnServerError("session backlog is full; turn refused");
    auto snap = state.TakeSnapshot();
    CHECK(snap.state == SessionStateKind::Error);
    CHECK_FALSE(snap.turn_in_flight);
}

TEST_CASE("a new turn clears the last turn's Error; a steer during a turn does not",
          "[session_state][turn_liveness]") {
    SessionState state("s-1");
    state.OnError("gateway timeout");
    REQUIRE(state.TakeSnapshot().state == SessionStateKind::Error);
    state.OnChatSubmitted("try again");
    CHECK(state.TakeSnapshot().state == SessionStateKind::Working);
}

TEST_CASE("terminal stream ends sweep tool rows nothing will finish",
          "[session_state][turn_liveness]") {
    SECTION("session ended") {
        SessionState state("s-1");
        state.OnToolStarted(StartTool("t-1"));
        state.OnSessionEnded();
        CHECK(state.TakeSnapshot().tools.empty());
    }
    SECTION("connection lost") {
        SessionState state("s-1");
        state.OnToolStarted(StartTool("t-1"));
        state.OnError("connection lost: socket closed");
        CHECK(state.TakeSnapshot().tools.empty());
    }
}

TEST_CASE("a provider retry discards what the failed attempt streamed", "[session_state]") {
    // A NoticeEvent with ProviderRetry was a plain notice: the failed
    // attempt's partial text stayed live and the retried reply's deltas
    // appended onto it until the turn ended.
    SessionState state("s-1");
    state.AppendStreamingText("before the tool");
    state.FinalizeStreamingText();
    v1::ToolExecutionEvent started;
    started.set_tool_use_id("call-1");
    started.set_tool_name("bash");
    started.set_started(true);
    state.OnToolStarted(started);
    state.AppendStreamingThinking("hmm");
    state.AppendStreamingText("half an ans");

    state.OnRetryNotice("retrying in 2s (overloaded)");
    state.AppendStreamingText("the answer");

    const auto snap = state.TakeSnapshot();
    std::vector<std::string> texts;
    for (const auto& segment : snap.live_segments) {
        if (segment.kind == minimal::client::LiveTurnSegment::Kind::Text) {
            REQUIRE(segment.text_view != nullptr);
            texts.push_back(*segment.text_view);
        }
        CHECK(segment.kind != minimal::client::LiveTurnSegment::Kind::Thinking);
    }
    CHECK(texts == std::vector<std::string>{"before the tool", "the answer"});
    CHECK(state.FlatStreamingText() == "before the tool\n\nthe answer");
    REQUIRE(snap.latest_notice.has_value());
    CHECK(snap.latest_notice->message == "retrying in 2s (overloaded)");
}

TEST_CASE("an error's [non-retryable] tag is for categorized failures only", "[session_state]") {
    // Every session error (a hook's rejection, a full backlog, a refused
    // rewind) reaches the client uncategorized with is_retryable=false, and
    // each one read as a provider failure not worth retrying.
    v1::ErrorEvent session_error;
    session_error.set_message("rejected by hook");
    CHECK(minimal::client::ErrorEventText(session_error) == "rejected by hook");

    v1::ErrorEvent provider_error;
    provider_error.set_message("bad key");
    provider_error.set_category(v1::LLM_ERROR_CATEGORY_AUTH_ERROR);
    provider_error.set_http_status(401);
    CHECK(minimal::client::ErrorEventText(provider_error) == "bad key (auth, HTTP 401) [non-retryable]");
    provider_error.set_is_retryable(true);
    CHECK(minimal::client::ErrorEventText(provider_error) == "bad key (auth, HTTP 401)");

    v1::ErrorEvent missing;
    missing.set_message("no such model");
    missing.set_category(v1::LLM_ERROR_CATEGORY_MODEL_UNAVAILABLE);
    missing.set_http_status(404);
    CHECK(minimal::client::ErrorEventText(missing) ==
          "no such model (model unavailable, HTTP 404) [non-retryable]");
}

TEST_CASE("every snapshot's page and compactions are there to read, light and unknown ones too",
          "[session_state]") {
    // Documented never null, a light snapshot and an unknown tab's details
    // carried null pointers a consumer dereferencing them crashed on.
    const SessionState::Snapshot blank;
    REQUIRE(blank.scrollback_page != nullptr);
    REQUIRE(blank.compactions != nullptr);
    CHECK(blank.scrollback_page->empty());

    SessionState state("s-1");
    const auto light = state.TakeLightSnapshot();
    REQUIRE(light.scrollback_page != nullptr);
    REQUIRE(light.compactions != nullptr);
    // The deep one's buffer, shared.
    CHECK(light.scrollback_page == state.TakeSnapshot().scrollback_page);

    AppState app(nullptr);
    const auto unknown = app.GetDetails("no-such-tab");
    REQUIRE(unknown.scrollback_page != nullptr);
    REQUIRE(unknown.compactions != nullptr);
}
