#include "minimal/client/state.hpp"

#include "minimal/client/plugins/attention_state.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/sdk/client_registries.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <exception>
#include <iterator>
#include <memory>
#include <set>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "minimal/client/command_line.hpp"
#include "minimal/client/connection_policy.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/client/session_state_policy.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/common/fnv.hpp"
#include "minimal/common/notice_tags.hpp"
#include "minimal/common/signal_frame.hpp"

namespace minimal::client {

namespace {
// A listing comes newest first; the index orders siblings by when it first
// heard of each, so a unit listed from the store reads in launch order, as
// one whose launches it heard does.
void OldestFirst(std::vector<v1::SessionSummary>& rows) {
    std::stable_sort(rows.begin(), rows.end(),
                     [](const v1::SessionSummary& a, const v1::SessionSummary& b) {
                         if (a.created_at_unix_ms() != b.created_at_unix_ms()) {
                             return a.created_at_unix_ms() < b.created_at_unix_ms();
                         }
                         return a.session_id() < b.session_id();
                     });
}

// The wire spellings of the run mode, as the server renders it into session
// metadata's permission_mode field (server's config/permission_codec.hpp
// ToString -- the client never links that, so the vocabulary is mirrored
// here; a drift would show up as a status bar that never confirms a pending
// switch, not as a wrong mode being enforced).
std::string PermissionModeName(v1::PermissionRunMode mode) {
    switch (mode) {
        case v1::PERMISSION_RUN_MODE_BYPASS: return "bypass";
        case v1::PERMISSION_RUN_MODE_ALLOW_ONLY: return "allow-only";
        default: return "normal";
    }
}

// One tick toward a temporary notice's self-expiry: true once it has used up
// its ticks AND been up for kNoticeMinVisible. A tab's notice and the
// tab-less screen's expire by the same rule.
bool NoticeExpiresOnTick(CommandNotice& notice, std::chrono::steady_clock::time_point now) {
    if (notice.ticks_remaining > 0) --notice.ticks_remaining;
    if (notice.ticks_remaining > 0) return false;
    return now - notice.shown_at >= kNoticeMinVisible;
}

// The line quit prints for what was typed and dropped: the tab's name when it
// has one, and why. Appended piece by piece rather than concatenated.
std::string NotSentAtQuit(const std::string& name, const std::string& reason) {
    std::string line = "what you typed";
    if (!name.empty()) line.append(" in '").append(name).append("'");
    line.append(" before quit was not sent: ").append(reason);
    return line;
}

// Detaches every stream at once: each Detach is bounded (a wedged server
// costs its two join bounds plus, for TERMINATE, the fresh-call retry), but
// one after another N wedged tabs cost N times that. A stream whose thread
// cannot be started is detached inline -- it must still be detached.
void DetachConcurrently(const std::vector<std::shared_ptr<SessionClient::Stream>>& streams,
                        EndSessionMode mode) {
    std::vector<std::thread> workers;
    workers.reserve(streams.size());
    for (const auto& stream : streams) {
        try {
            workers.emplace_back([stream, mode] { stream->Detach(mode); });
        } catch (const std::system_error&) {
            stream->Detach(mode);
        }
    }
    for (auto& worker : workers) worker.join();
}
}  // namespace

// ===========================================================================
// SessionState — one per tab, thread-safe snapshot surface.
// All mutators lock an internal mutex (never held across RPC/IO), so they are
// safe to call from the reader thread while AppState owns its own ordering.
// ===========================================================================

SessionState::SessionState(std::string session_id, std::string name)
    : session_id_(std::move(session_id)), display_name_(std::move(name)) {}

// The fields BOTH snapshots carry: identity, derived state, usage, turn
// flags and the status-bar metadata. One list, so a field added for the tab
// bar cannot reach one snapshot and not the other.
void SessionState::FillCommonLocked(Snapshot& s) const {
    s.session_id = session_id_;
    s.display_name = display_name_;
    s.state = state_;
    s.context_tokens = context_tokens_;
    s.tokens_estimated = tokens_estimated_;
    s.cancel_requested = cancel_requested_;
    s.turn_in_flight = turn_in_flight_ || !commands_in_flight_.empty();
    s.turns_started = turns_started_;
    s.turns_ended = turns_ended_;
    s.last_turn_completed = last_turn_completed_;
    s.last_turn_cancelled = last_turn_cancelled_;
    s.live_view_truncated = live_.view_truncated();
    s.model = model_;
    s.agent_preset = agent_preset_;
    s.desired_model = desired_model_;
    s.desired_agent_preset = desired_agent_;
    s.desired_permission_mode = desired_permission_mode_;
    s.desired_paused = desired_paused_;
    s.permission_mode = permission_mode_;
    s.paused = paused_;
    s.context_window_tokens = context_window_tokens_;
    s.retention_class = retention_class_;
    s.retention_seconds = retention_seconds_;
    s.retention_unknown = retention_unknown_;
    for (const auto& row : command_runs_.rows()) {
        if (row.started) {
            s.running_command = row.tool_name;
            break;
        }
    }
}

SessionState::Snapshot SessionState::TakeLightSnapshot(bool include_tool_output) {
    std::lock_guard lk(mtx_);
    Snapshot s;
    FillCommonLocked(s);
    s.tools = tools_.Copy(include_tool_output);
    // Shared, not copied: the "never null" a consumer dereferences holds here
    // as well.
    s.scrollback_page = window_.page_view();
    s.compactions = window_.compactions_view();
    // Deliberately NOT copied (only the focused tab renders them): the
    // streaming accumulations (has_streaming_text + live_segments'
    // copy-on-publish views instead), pending_permission/confirmation,
    // latest_notice -- the header lists all of it.
    return s;
}

std::string SessionState::FlatStreamingText() const {
    std::lock_guard lk(mtx_);
    return live_.flat_text();
}

std::string SessionState::FlatThinkingText() const {
    std::lock_guard lk(mtx_);
    return live_.flat_thinking();
}

void SessionState::SetBounds(int scrollback_max_messages, int tool_output_buffer_bytes) {
    std::lock_guard lk(mtx_);
    // Floored here as ui.json's reader floors them: a zero or negative bound
    // would empty the window or break the head+marker+tail split.
    window_.SetMaxMessages(std::max(1, scrollback_max_messages));
    const int output_cap = std::max(kMinToolOutputBufferBytes, tool_output_buffer_bytes);
    tools_.SetOutputCap(output_cap);
    // A command's script streams output as a tool does: the same cap.
    command_runs_.SetOutputCap(output_cap);
}

SessionState::Snapshot SessionState::TakeSnapshot() {
    std::lock_guard lk(mtx_);
    Snapshot s;
    FillCommonLocked(s);
    s.scrollback_page = window_.page_view();   // shared, copy-on-write
    s.compactions = window_.compactions_view();
    s.pending_user_messages = window_.echoes();
    s.pending_user_text =
        window_.echoes().empty() ? std::string{} : window_.echoes().front().text;
    s.has_earlier_messages = window_.has_earlier();
    s.last_loaded_seq = window_.last_loaded_seq();
    // The flat streaming/thinking accumulations are NOT copied here: they
    // duplicate live_segments' text, they change on every delta, and the
    // per-event deep copy of a growing stream was churn for consumers that
    // only ask "is anything streaming" (has_streaming_text) or render the
    // segments' own copy-on-publish views (live_segments below). See
    // FlatStreamingText/FlatThinkingText for the test seam.
    s.has_streaming_text = live_.has_text();
    s.is_streaming_finalized = !live_.is_streaming();   // not streaming => finalized this turn
    s.live_segments = live_.CopySegments();
    s.pending_permission = prompts_.permission();
    s.pending_confirmation = prompts_.confirmation();
    s.pending_prompt = prompts_.plugin_prompt();
    // With output: the chat view shows a focused live tool row's output tail.
    // Cheap -- buffered_output is a shared immutable view republished once
    // per change (ToolRunTracker::Copy), so a snapshot costs a refcount bump
    // per tool, not a copy of its buffer.
    s.tools = tools_.Copy(/*include_output=*/true);
    s.command_runs = command_runs_.Copy(/*include_output=*/true);
    s.transcript_version = transcript_version_;
    s.fetch_generation = fetch_generation_;
    s.rewind_epoch = window_.rewind_epoch();
    s.turn_ended = live_.turn_ended();
    s.scrollback_trimmed = window_.trimmed();
    s.scrollback_gap = window_.gap();
    s.turn_seq = live_.turn_seq();
    s.latest_notice = latest_notice_;
    s.notice_seq = notice_seq_;
    s.persistent_notice = persistent_notice_;
    s.refresh_seq = window_.refresh_seq();
    s.refresh_succeeded = window_.refresh_succeeded();
    return s;
}

void SessionState::OnSessionCreated(std::string name) {
    std::lock_guard lk(mtx_);
    if (!name.empty()) display_name_ = std::move(name);
    state_ = SessionStateKind::Idle;
}

void SessionState::SeedDisplayNameIfUnset(std::string name) {
    std::lock_guard lk(mtx_);
    if (name.empty() || !display_name_.empty()) return;
    display_name_ = std::move(name);
    // The tools panel shows each row's session name (see OnSessionMetadata).
    tools_.BumpVersion();
}

void SessionState::OnSessionMetadata(const v1::SessionMetadataEvent& metadata) {
    std::lock_guard lk(mtx_);
    if (!metadata.name().empty()) {
        if (display_name_ != metadata.name()) {
            // The tools panel shows each row's session name -- a rename must
            // invalidate its cache too (see ToolsVersion).
            tools_.BumpVersion();
        }
        display_name_ = metadata.name();
    }
    // The E5 metadata fields: the status bar's wire source. Empty/0 leaves the
    // previous value alone -- a partial re-emit (a rename event) must not wipe
    // fields it does not carry.
    if (!metadata.model().empty()) model_ = metadata.model();
    if (!metadata.agent_preset().empty()) agent_preset_ = metadata.agent_preset();
    if (!metadata.permission_mode().empty()) {
        permission_mode_ = metadata.permission_mode();
        // The metadata confirmation of a shift+tab: retire the desired
        // state ONLY when the wire mode matches it. Racing presses send two
        // changes; the first confirmation (the intermediate mode) must not
        // clear the pending marker for the second.
        if (!desired_permission_mode_.empty() &&
            desired_permission_mode_ == permission_mode_) {
            desired_permission_mode_.clear();
        }
    }
    if (metadata.context_window_tokens() > 0) {
        context_window_tokens_ = metadata.context_window_tokens();
    }
    // The pause state rides EVERY metadata emission (see the proto comment --
    // partial renames fill it in too), so it applies unconditionally; there
    // is no partial event that leaves it stale.
    paused_ = metadata.paused();
    // Retired only by the state it asked for, as the run mode is: a rename's
    // emission between two presses carries the old state.
    if (desired_paused_ && *desired_paused_ == paused_) desired_paused_.reset();
    // Only a full emission carries the class (a rename's partial event has
    // none); an empty field is "not stated", not "no class".
    if (!metadata.retention_class().empty()) {
        retention_class_ = metadata.retention_class();
        retention_seconds_ = metadata.retention_seconds();
        retention_unknown_ = metadata.retention_unknown();
    }
}

void SessionState::SetSessionId(std::string session_id) {
    std::lock_guard lk(mtx_);
    session_id_ = std::move(session_id);
}

void SessionState::SetDesiredModel(std::string model_ref, bool is_default) {
    std::lock_guard lk(mtx_);
    desired_model_ = std::move(model_ref);
    desired_model_default_ = is_default;
}

bool SessionState::DesiredModelIsDefault() const {
    std::lock_guard lk(mtx_);
    return desired_model_default_;
}

void SessionState::SetDesiredAgentPreset(std::string preset_name, bool is_default) {
    std::lock_guard lk(mtx_);
    desired_agent_ = std::move(preset_name);
    desired_agent_default_ = is_default;
}

bool SessionState::DesiredAgentIsDefault() const {
    std::lock_guard lk(mtx_);
    return desired_agent_default_;
}

void SessionState::SetDesiredPermissionMode(std::string mode) {
    std::lock_guard lk(mtx_);
    desired_permission_mode_ = std::move(mode);
}

void SessionState::SetDesiredPaused(std::optional<bool> paused) {
    std::lock_guard lk(mtx_);
    desired_paused_ = paused;
}

std::optional<bool> SessionState::DesiredPaused() const {
    std::lock_guard lk(mtx_);
    return desired_paused_;
}

std::string SessionState::DesiredModel() const {
    std::lock_guard lk(mtx_);
    return desired_model_;
}

std::string SessionState::DesiredAgentPreset() const {
    std::lock_guard lk(mtx_);
    return desired_agent_;
}

std::string SessionState::DesiredPermissionMode() const {
    std::lock_guard lk(mtx_);
    return desired_permission_mode_;
}

SessionState::Convergence SessionState::PendingConvergence() const {
    std::lock_guard lk(mtx_);
    Convergence out;
    // No effective metadata yet: either the session was just created with the
    // desired state riding the request (the metadata event is in flight), or
    // this is a sessionless tab (nothing to converge into). Sending blind
    // switches against unknown effective state would be pure noise.
    if (agent_preset_.empty() && model_.empty()) return out;
    // The agent FIRST (the caller sends in this order): the server's
    // precedence rule has a user-chosen model survive a preset switch, so
    // agent-then-model lands the desired pair exactly. (The reverse order
    // would let the agent switch re-resolve the preset's own model and drop
    // the model choice.)
    if (!desired_agent_.empty() && desired_agent_ != agent_preset_) {
        out.agent_preset = desired_agent_;
    }
    if (!desired_model_.empty() && desired_model_ != model_) {
        // "Back to the default" clears the session's choice rather than
        // pinning the default's ref, so a later settings change still applies.
        out.model = desired_model_default_ ? std::string() : desired_model_;
    }
    return out;
}

void SessionState::BeginTurnLocked() {
    if (turn_in_flight_) return;
    turn_in_flight_ = true;
    ++turns_started_;
    last_turn_cancelled_ = false;
}

void SessionState::EndTurnLocked(bool completed) {
    if (!turn_in_flight_) return;
    turn_in_flight_ = false;
    ++turns_ended_;
    last_turn_completed_ = completed;
}

bool SessionState::ArmNewTurnLocked() {
    if (!live_.Arm()) return false;
    BeginTurnLocked();
    return true;
}

void SessionState::AppendStreamingText(std::string_view text) {
    std::lock_guard lk(mtx_);
    // The first delta of a NEW turn arms it -- the only arming an INJECTED
    // turn gets (a subagent completion triggers a seedless turn without
    // OnChatSubmitted). "A genuinely new turn just started" (vs. a stray late
    // event for the turn that just errored) is also what authorizes clearing
    // a sticky Error below.
    const bool starting_new_turn = live_.AppendText(text);
    if (starting_new_turn) BeginTurnLocked();
    // A fresh assistant turn supersedes any unanswered prompt (including
    // Waiting -- the prompt is cleared by this same call, so the state must
    // move with it rather than strand in Waiting with nothing pending).
    // Error is normally sticky here too (a stray delta for the turn that just
    // errored must not silently erase the visible error tint) -- EXCEPT when
    // this delta starts a genuinely new turn: the user tried again, and Error
    // must not outlive the turn that caused it.
    if (state_ != SessionStateKind::Error || starting_new_turn) {
        state_ = SessionStateKind::Thinking;
    }
    prompts_.ClearAll();
}

void SessionState::FinalizeStreamingText() {
    std::lock_guard lk(mtx_);
    live_.EndBlock();
    MaybeGoIdleLocked();
}

void SessionState::AppendStreamingThinking(std::string_view text) {
    std::lock_guard lk(mtx_);
    // Same turn arming as AppendStreamingText (thinking typically OPENS the
    // turn, so it is often the first delta to see the last one end). Unlike
    // a text delta, a thinking delta does not clear a pending prompt.
    const bool starting_new_turn = live_.AppendThinking(text);
    if (starting_new_turn) BeginTurnLocked();
    // See AppendStreamingText's identical guard: Error stays sticky within a
    // turn, but must not outlive it.
    if (state_ != SessionStateKind::Error || starting_new_turn) {
        state_ = SessionStateKind::Thinking;
    }
}

// "Idle | MessageStopEvent, nothing pending" (ARCHITECTURE.md, Tab states and
// attention). A tool-using turn emits several message_stops before the turn is
// actually done -- this fires between tool cycles too, which used to resolve
// the tab to Idle there. Now the turn-in-flight signal outranks that: a turn
// whose provider went silent between a message stop and the next event (a
// long prefill, reasoning without deltas) sat Idle for MINUTES while the turn
// was very much alive -- the interrupt probe read it as idle, ESC did
// nothing, and ctrl+c hit the idle-quit path. While turn_in_flight_ stands,
// the tab holds Working (the spinner persists between cycles, which is the
// honest display anyway).
void SessionState::MaybeGoIdleLocked() {
    if (state_ == SessionStateKind::Error || state_ == SessionStateKind::Done) return;
    // ANY tool still running, not just the LAST-started one: ARCHITECTURE.md
    // "Tool dispatch is parallel" makes several tools in flight at once the
    // COMMON case (width 4 by default), and results arrive in COMPLETION
    // order, not gate order -- tools_.back().started alone flipped the tab to
    // Idle (spinner gone, "Working" lost) the moment the last-STARTED tool
    // finished, even with earlier calls of the same round still executing on
    // the pool.
    // Excludes background rows: OnTurnCompleted deliberately KEEPS a live
    // background row across a turn boundary (its launching call already got
    // its own finished ack; the detached process is a separate concern whose
    // terminal BackgroundTaskEvent can arrive many turns later). Counting it
    // here as "still active" made a backgrounded `npm run dev` pin this
    // whole branch off forever -- state_ simply stopped being re-derived by
    // this function for as long as that background task ran.
    const bool tool_active = tools_.AnyForegroundRunning() || command_runs_.AnyRunning();
    if (prompts_.Any()) return;
    if (!tool_active) {
        state_ = turn_in_flight_ ? SessionStateKind::Working : SessionStateKind::Idle;
    } else if (state_ == SessionStateKind::Waiting) {
        // Answered while the asking call still runs (an ask_user, a plugin
        // prompt mid-tool): nothing waits on the user any more, and the
        // tab read "!" until that call finished.
        state_ = SessionStateKind::Working;
    }
}

void SessionState::OnTurnCompleted(const v1::TurnCompletedEvent& evt) {
    std::lock_guard lk(mtx_);
    live_.EndTurn();
    EndTurnLocked(/*completed=*/true);   // the turn ended, whatever the stop reason
    server_turn_active_ = false;
    running_turn_id_.reset();
    const bool errored = std::exchange(turn_error_seen_, false);
    cancel_requested_ = false;   // the interrupted turn ended -- whatever the stop reason
    last_turn_cancelled_ = evt.stop_reason() == v1::STOP_REASON_CANCELLED;
    RecordUsageLocked(evt.usage(), evt.usage_estimated());
    // Turn completion is bookkeeping, not a state transition: `Done` means the
    // SESSION ended (see OnSessionEnded), not that a turn finished -- the
    // preceding message_stop already resolved state_ (normally to Idle). An
    // in-flight Error is left alone rather than silently cleared here.
    //
    // The panel resets when a new turn begins -- EXCEPT a still-running
    // background task's row (ARCHITECTURE.md "Background bash rows"): its
    // ToolExecutionEvent{finished} already acked the launching call, so it is
    // no longer a live FOREGROUND tool by the time any turn completes, but
    // the detached process keeps running and its terminal BackgroundTaskEvent
    // can arrive many turns later. A blanket clear here silently dropped that
    // row out from under the still-running task. A finished background row
    // (its own terminal event already closed it) is swept here exactly like
    // any other finished row -- only a LIVE one survives.
    {
        // The turn's live Tool markers outlive this sweep -- they stay until
        // the post-turn refresh retires them against the persisted rows --
        // so each keeps a copy of its row's final state first.
        live_.CaptureFinalTools(tools_.rows());
        tools_.SweepForTurnEnd();   // bumps ToolsVersion when it swept rows
    }
    // A CANCELLED turn (or one that died at a prompt) ends WITHOUT a message
    // stop: the server denied the parked prompt on our behalf
    // (Session::Cancel's pending.CancelAll), so the answer never traveled
    // through AnswerPermission/AnswerConfirmation and the client-side pending
    // request would outlive its turn -- stranding the tab in Waiting with
    // nothing left to answer. A turn cannot complete while its OWN prompt is
    // genuinely outstanding (the worker is blocked on it), so anything pending
    // here is stale. MaybeGoIdleLocked resolves the Waiting the missing
    // message stop would have; it leaves an in-flight Error alone. A plugin prompt is the
    // same shape as permission/confirmation here -- CancelAll covers all
    // three pending kinds identically -- so it resets alongside them; leaving
    // it out stranded the tab Waiting with a dead prompt modal after ESC.
    prompts_.ClearAll();
    MaybeGoIdleLocked();
    // An error reported during the turn (OnServerError) did not end it; the
    // turn's own outcome decides whether the tab reads Error now. A turn that
    // still finished normally (a refused steering message, say) keeps the
    // notice but not the tint.
    if (errored) {
        switch (evt.stop_reason()) {
            case v1::STOP_REASON_END_TURN:
            case v1::STOP_REASON_CANCELLED:
            case v1::STOP_REASON_PAUSED:
                break;
            default:
                if (state_ != SessionStateKind::Done) state_ = SessionStateKind::Error;
                // As OnError: a failed turn (a rejected prompt is never
                // persisted) leaves an echo no page apply will retire.
                window_.ClearEchoes();
        }
    }
    // The completed turn's messages are persisted now but NOT yet in the
    // scrollback window; bumping the version is what makes the chat view
    // re-fetch and swap its streaming block for the real rows.
    ++transcript_version_;
    ++fetch_generation_;
}

void SessionState::OnUsage(const v1::UsageEvent& evt) {
    std::lock_guard lk(mtx_);
    // Mid-turn liveness for {tokens}: providers emit usage at message start
    // (the input/context half) and at message_delta (the output half). The
    // turn-end OnTurnCompleted report still lands last; this only keeps the
    // segment from sitting empty or stale for the whole turn.
    RecordUsageLocked(evt.usage(), /*estimated=*/false);   // the backend's own report
}

void SessionState::RecordUsageLocked(const v1::Usage& usage, bool estimated) {
    // What the model RECEIVED, not occupancy: the output half is left out
    // because the next request does not necessarily carry it -- reasoning
    // tokens count as output and are never replayed (chat-completions drops
    // thinking, Anthropic strips earlier turns'), so input+output overstated
    // the context and the next round's smaller input read as the bar going
    // DOWN. It also made a message_start report (output still ~0) dip below
    // the previous round's total. Clamped like the server's sum: a negative
    // field must not lower the figure.
    const auto field = [](int64_t n) { return std::max<int64_t>(n, 0); };
    const int64_t received = field(usage.input_tokens()) +
                             field(usage.cache_read_input_tokens()) +
                             field(usage.cache_creation_input_tokens());
    // A report with no context in it says nothing about the context: a failed
    // turn completes with zero usage, and a proxy may stream an empty usage
    // chunk. Keep the last figure rather than blanking the segment.
    if (received <= 0) return;
    context_tokens_ = received;
    tokens_estimated_ = estimated;
}

void SessionState::OnCommandResult(const v1::CommandResult& evt) {
    std::lock_guard lk(mtx_);
    // The FULL mapper, not a hand-copied subset: dropping display/view_hint
    // here silently downgraded every View-display result (e.g. /sessions) to a
    // status line, dead on arrival.
    SetNoticeLocked(NoticeFromCommandResult(evt));
    commands_in_flight_.erase(evt.request_id());
    // An interrupt aimed at a command (its scripts running, its prompt up)
    // ends with the command's answer when no turn is in flight -- the turn
    // end that otherwise clears it never comes, and "cancelling…" stuck.
    if (commands_in_flight_.empty() && !turn_in_flight_) cancel_requested_ = false;
    // Its rows' job is done unless it FAILED: then the red row and its
    // output tail stay, the "what went wrong" next to the error notice,
    // until the user moves on (DropFinishedCommandRunsLocked).
    if (evt.status() != v1::COMMAND_STATUS_ERROR) {
        const std::string prefix = "cmd:" + evt.request_id() + ":";
        command_runs_.EraseIf([&prefix](const ToolExecutionState& row) {
            return row.tool_use_id.rfind(prefix, 0) == 0;
        });
    }
    // No state re-derivation here: OnCommandRunFinished already did it for
    // this command's rows, and a beside-turn command can answer mid-turn.
}

void SessionState::DropFinishedCommandRunsLocked() {
    command_runs_.EraseIf([](const ToolExecutionState& row) { return !row.started; });
}

void SessionState::OnCommandRunStarted(const v1::ToolExecutionEvent& evt) {
    std::lock_guard lk(mtx_);
    if (command_runs_.Has(evt.tool_use_id())) return;   // a redelivered start
    command_runs_.Start(evt);
    // Busy while it runs -- the spinner, "running /cmd source…" -- but no
    // turn exists yet: nothing is armed, so the turn bookkeeping is untouched.
    if (state_ == SessionStateKind::Idle || state_ == SessionStateKind::Done ||
        state_ == SessionStateKind::Error) {
        state_ = SessionStateKind::Working;
    }
}

void SessionState::OnCommandRunFinished(const v1::ToolExecutionEvent& evt) {
    std::lock_guard lk(mtx_);
    command_runs_.Finish(evt.tool_use_id(), evt);
    MaybeGoIdleLocked();
}

void SessionState::SetNoticeLocked(CommandNotice notice) {
    if (notice.persistent) persistent_notice_ = notice;
    latest_notice_ = std::move(notice);
    ++notice_seq_;
}

bool SessionState::DismissPersistentNotice() {
    std::lock_guard lk(mtx_);
    if (!persistent_notice_.has_value()) return false;
    persistent_notice_.reset();
    if (latest_notice_.has_value() && latest_notice_->persistent) latest_notice_.reset();
    ++notice_seq_;
    return true;
}

void SessionState::OnCommandSent(const std::string& request_id) {
    std::lock_guard lk(mtx_);
    commands_in_flight_.insert(request_id);
    DropFinishedCommandRunsLocked();
}

bool SessionState::ClearNotice() {
    std::lock_guard lk(mtx_);
    if (!latest_notice_.has_value()) return false;
    latest_notice_.reset();
    ++notice_seq_;
    return true;
}

void SessionState::TickNotice(std::chrono::steady_clock::time_point now) {
    std::lock_guard lk(mtx_);
    if (!latest_notice_.has_value() || !NoticeExpiresOnTick(*latest_notice_, now)) return;
    latest_notice_.reset();
    ++notice_seq_;
}

bool SessionState::HasRunningTool() const {
    std::lock_guard lk(mtx_);
    return tools_.AnyRunning();
}

SessionStateKind SessionState::Kind() const {
    std::lock_guard lk(mtx_);
    return state_;
}

std::string SessionState::DisplayName() const {
    std::lock_guard lk(mtx_);
    return display_name_;
}

std::vector<PendingPrompts::Entry> SessionState::PendingEntries() const {
    std::lock_guard lk(mtx_);
    return {prompts_.entries().begin(), prompts_.entries().end()};
}

std::string SessionState::AgentPreset() const {
    std::lock_guard lk(mtx_);
    return agent_preset_;
}

bool SessionState::IsBusy() const {
    std::lock_guard lk(mtx_);
    return state_ == SessionStateKind::Thinking || state_ == SessionStateKind::Working;
}

std::optional<std::chrono::milliseconds> SessionState::FastestRunningToolElapsedMs() const {
    std::lock_guard lk(mtx_);
    const auto tool = tools_.FastestRunningElapsed();
    const auto command = command_runs_.FastestRunningElapsed();
    if (!tool) return command;
    if (!command) return tool;
    return std::min(*tool, *command);
}

SessionState::CancelAim SessionState::RequestCancel() {
    std::lock_guard lk(mtx_);
    switch (state_) {
        case SessionStateKind::Thinking:
        case SessionStateKind::Working:
        case SessionStateKind::Waiting:
            cancel_requested_ = true;   // held until the turn actually ends
            break;
        default:
            // A /-command sent and not yet answered is in flight on an idle
            // tab: the cancel goes out for it, and says so.
            if (!commands_in_flight_.empty()) cancel_requested_ = true;
            break;
    }
    // Decided under the same hold as the hint: a turn ending between the two
    // reads would otherwise turn a cancel for it into one for whatever runs.
    CancelAim aim;
    if (running_turn_id_) {
        aim.turn_id = running_turn_id_;
    } else if (!turn_in_flight_ && commands_in_flight_.empty() &&
               state_ != SessionStateKind::Waiting) {
        // What the press was for ended before it got here: nothing to send.
        // A prompt still up is not that: one replayed on attach (another
        // client's command, a turn whose start the tab never heard) has no
        // turn or command here, and the cancel is what denies it.
        aim.send = false;
        // Nothing goes out, so nothing will end the "cancelling" hint.
        cancel_requested_ = false;
    }
    return aim;
}

std::optional<std::uint64_t> SessionState::RunningTurnId() const {
    std::lock_guard lk(mtx_);
    return running_turn_id_;
}

void SessionState::ClearStreaming() {
    std::lock_guard lk(mtx_);
    live_.Clear();
}

void SessionState::ClearStreamingIfCurrentTurn(uint64_t turn_seq) {
    std::lock_guard lk(mtx_);
    live_.ClearIfTurn(turn_seq);
}

uint64_t SessionState::CurrentTurnSeq() const {
    std::lock_guard lk(mtx_);
    return live_.turn_seq();
}

bool SessionState::CurrentTurnEnded() const {
    std::lock_guard lk(mtx_);
    return live_.turn_ended();
}

uint64_t SessionState::CurrentRewindEpoch() const {
    std::lock_guard lk(mtx_);
    return window_.rewind_epoch();
}

void SessionState::DiscardStaleScrollbackPage(bool newest) {
    std::lock_guard lk(mtx_);
    window_.DiscardStale(newest);
}

void SessionState::OnServerError(const std::string& error_message) {
    {
        std::lock_guard lk(mtx_);
        if (server_turn_active_) {
            turn_error_seen_ = true;
            CommandNotice notice{error_message, /*is_error=*/true, v1::COMMAND_DISPLAY_STATUS,
                                 /*view_hint=*/{}};
            notice.persistent = true;   // as OnError: the failure the user comes back to
            SetNoticeLocked(std::move(notice));
            return;
        }
    }
    OnError(error_message);
}

void SessionState::OnError(const std::string& error_message) {
    std::lock_guard lk(mtx_);
    EndStreamLocked();
    // The message is part of the outcome: dropped here, an errored tab showed
    // only a state tint and "cannot send"/"connection lost"/"resume failed"
    // explained nothing -- the failure read as the harness ignoring input.
    // The notice line is the established transient surface; an error notice
    // renders there in the error color, and its default STATUS display runs
    // no view side-effects (TabMaintenance::HandleNotice).
    CommandNotice notice{error_message, /*is_error=*/true, v1::COMMAND_DISPLAY_STATUS,
                         /*view_hint=*/{}};
    // The failure the user comes back to (a gateway error mid-turn): kept
    // until closed, not lost to the countdown.
    notice.persistent = true;
    SetNoticeLocked(std::move(notice));
}

void SessionState::OnConnectionLost(const std::string& message) {
    std::lock_guard lk(mtx_);
    EndStreamLocked();
    CommandNotice notice{message, /*is_error=*/false, v1::COMMAND_DISPLAY_STATUS,
                         /*view_hint=*/{}};
    notice.persistent = true;   // up until the reconnect settles, either way
    SetNoticeLocked(std::move(notice));
}

void SessionState::OnReconnecting(const std::string& message) {
    std::lock_guard lk(mtx_);
    CommandNotice notice{message, /*is_error=*/false, v1::COMMAND_DISPLAY_STATUS,
                         /*view_hint=*/{}};
    notice.persistent = true;
    SetNoticeLocked(std::move(notice));
}

void SessionState::OnReconnected(const std::string& message) {
    {
        std::lock_guard lk(mtx_);
        // The "reconnecting" notice is over; the failure tint with it. What
        // runs now is the server's to say (the resync below, the stream's
        // own events after it).
        persistent_notice_.reset();
        if (state_ == SessionStateKind::Error) state_ = SessionStateKind::Idle;
        SetNoticeLocked(CommandNotice{message, /*is_error=*/false, v1::COMMAND_DISPLAY_STATUS,
                                      /*view_hint=*/{}});
    }
    OnResyncRequired("reconnected");
}

void SessionState::EndStreamLocked() {
    live_.EndTurn();   // the errored turn is over; the next stream is a new one
    EndTurnLocked(/*completed=*/false);   // dead streams end turns too -- the probe must not latch
    server_turn_active_ = false;
    running_turn_id_.reset();
    turn_error_seen_ = false;
    // A dead stream finishes no tool: a foreground row still "running" kept
    // the timer and the redraw cadence going on a tab nothing will answer.
    tools_.SweepForResync();
    commands_in_flight_.clear();   // nothing will answer them on this stream
    command_runs_.SweepForResync();   // nor finish their running rows
    cancel_requested_ = false;   // a cancel can BE the error path (dead stream)
    prompts_.ClearAll();
    // A queued run-mode change whose turn/stream just errored may never reach
    // its apply-time metadata event; the pending marker would outlive the
    // change it advertised. The confirming path (OnSessionMetadata) is the
    // normal retirement; this is the failure path.
    desired_permission_mode_.clear();
    desired_paused_.reset();
    // The turn failed before any page apply could retire the echo; nothing
    // will, so drop it here rather than leaving a ghost of an unacknowledged
    // message above the error.
    window_.ClearEchoes();
    state_ = SessionStateKind::Error;
}

void SessionState::OnNotice(const std::string& message) {
    std::lock_guard lk(mtx_);
    SetNoticeLocked(CommandNotice{message, /*is_error=*/false, v1::COMMAND_DISPLAY_STATUS,
                                  /*view_hint=*/{}});
}

void SessionState::OnRetryNotice(const std::string& message) {
    std::lock_guard lk(mtx_);
    live_.DiscardAttempt();
    SetNoticeLocked(CommandNotice{message, /*is_error=*/false, v1::COMMAND_DISPLAY_STATUS,
                                  /*view_hint=*/{}});
}

void SessionState::OnSendFailed(const std::string& error_message) {
    std::lock_guard lk(mtx_);
    // Same transient-notice surface OnError uses, and nothing else: no
    // pending_* reset, no state_ change, no turn bookkeeping. Answer*'s own
    // comment is "leave the modal up so the user can retry" -- OnError's
    // blanket clearing (including the very pending field the modal reads)
    // directly contradicted that, making the prompt the user was trying to
    // answer vanish with nothing left to retry while the server worker
    // stayed parked on it.
    CommandNotice notice{error_message, /*is_error=*/true, v1::COMMAND_DISPLAY_STATUS,
                         /*view_hint=*/{}};
    notice.persistent = true;
    SetNoticeLocked(std::move(notice));
}

// The real "subagent session stopped" signal (ARCHITECTURE.md): the session's
// stream ended, not merely a turn. Terminal -- nothing can answer a pending
// modal once the session is gone.
void SessionState::OnSessionEnded() {
    std::lock_guard lk(mtx_);
    live_.EndTurn();   // terminal: a final newest-fetch may still swap the partial stream
    EndTurnLocked(/*completed=*/false);   // terminal -- the probe must not survive the session
    server_turn_active_ = false;
    running_turn_id_.reset();
    turn_error_seen_ = false;
    // Terminal: nothing will finish a running row, background ones included
    // (the session's detached work died with it).
    tools_.EraseIf([](const ToolExecutionState& row) { return row.started; });
    commands_in_flight_.clear();
    command_runs_.EraseIf([](const ToolExecutionState&) { return true; });   // terminal
    cancel_requested_ = false;
    prompts_.ClearAll();
    window_.ClearEchoes();   // same rule as OnError: nothing will retire it
    // Nor will any metadata event retire a pending switch.
    desired_permission_mode_.clear();
    desired_paused_.reset();
    state_ = SessionStateKind::Done;
    ended_ = true;
}

bool SessionState::IsEnded() const {
    std::lock_guard lk(mtx_);
    // The latch, not state_: Done is not sticky (a stray late event moves
    // state_ off it), so a second send into an ended session went out into
    // the void.
    return ended_;
}

void SessionState::OnResyncRequired(const std::string& reason,
                                    std::optional<bool> turn_in_flight,
                                    const v1::ResyncSnapshot* snapshot,
                                    std::optional<std::uint64_t> running_turn_id) {
    std::unique_lock lk(mtx_);
    // The streamed material on hand may be missing pieces -- drop the live
    // half (the persisted transcript has the authoritative record) and mark
    // the content changed so the frame pump's newest-slice refresh fires.
    // While a turn runs, what streams next may continue a block the gap
    // swallowed the start of; that block persists past the snapshot's newest
    // seq. Marked only on the server's word for both: with no turn the next
    // one starts whole (the edge below ends the turn, and any earlier mark
    // with it), and with no snapshot there is no sound bound -- the window's
    // own newest may be one a rewind in the gap cut.
    live_.Clear();
    if (turn_in_flight.value_or(false) && snapshot != nullptr) {
        live_.MarkGap(snapshot->last_seq());
    }
    // The window is REPLACED by that refresh, never extended from its newest
    // seq: a rewind inside the gap cut rows the window still shows and the
    // appends after it reuse their seqs. The echoes follow the server's
    // queue when the snapshot says what is in it.
    window_.Resync(snapshot);
    live_.NotePersistedThrough(window_.PersistedFloor());
    if (snapshot != nullptr) {
        // What the client was owed answers for, as the server still owes
        // them: a CommandResult the gap dropped no longer pins the tab busy.
        commands_in_flight_ = std::set<std::string>(snapshot->commands_in_flight().begin(),
                                                    snapshot->commands_in_flight().end());
        // A prompt still open is kept (its replay, queued behind the notice,
        // replaces it in place); one not listed was answered or withdrawn in
        // the gap and its dismissal lost.
        prompts_.RetainOnly(std::set<std::string>(snapshot->open_prompts().begin(),
                                                  snapshot->open_prompts().end()));
    }
    // A dropped ToolExecutionEvent{finished} is exactly the kind of gap a
    // resync exists to cover: a FOREGROUND row whose finish never arrived
    // stays "running" forever, and (per MaybeGoIdleLocked) blocks the tab
    // from ever resolving off Working. Background rows are left alone, same
    // exception MaybeGoIdleLocked and OnTurnCompleted both already draw:
    // their terminal BackgroundTaskEvent is a real, separate signal this
    // resync does not touch.
    {
        tools_.SweepForResync();   // bumps ToolsVersion when it swept rows
        command_runs_.SweepForResync();
    }
    // The gap may have swallowed a turn edge -- the TurnStarted of the turn
    // running now (a tab attached mid-turn: idle until the next delta, which a
    // long tool or prefill holds off for minutes), or the TurnCompleted of
    // one that ended (pinned Working until the next turn's end). The server
    // says which; edges after the notice still apply on top.
    if (turn_in_flight) {
        if (*turn_in_flight) {
            BeginTurnLocked();
            server_turn_active_ = true;
            running_turn_id_ = running_turn_id;
            if (state_ == SessionStateKind::Error) state_ = SessionStateKind::Working;
        } else if (!server_turn_active_ && snapshot != nullptr &&
                   std::any_of(window_.echoes().begin(), window_.echoes().end(),
                               [](const PendingUserMessage& echo) { return echo.turn_id != 0; })) {
            // Armed here and never started: a submit the server still lists
            // as queued (the reconcile keeps an id only on an echo the
            // snapshot's queue lists) runs next -- not a turn that ended, nor
            // one to say was lost. An echo with no ack proves nothing: its
            // ack, start and end may all be in the gap.
        } else {
            // A turn the tab still had running ended inside the gap: how is
            // unknown (an ErrorEvent may have gone with it, and the
            // transcript does not record one), so say so rather than read a
            // quiet Idle.
            const bool lost_end = turn_in_flight_ && !turn_error_seen_;
            live_.EndTurn();
            EndTurnLocked(/*completed=*/false);
            server_turn_active_ = false;
            running_turn_id_.reset();
            turn_error_seen_ = false;
            if (lost_end) {
                SetNoticeLocked(CommandNotice{
                    "updates were missed while the turn ended; check the transcript for how "
                    "it finished",
                    /*is_error=*/false, v1::COMMAND_DISPLAY_STATUS, /*view_hint=*/{}});
            }
        }
    }
    // Nothing else re-derives state_ after a resync otherwise -- a resync
    // that arrived while the tab looked idle-but-actually-Working (or vice
    // versa) left it stuck reading that way until some unrelated event
    // happened to fire MaybeGoIdleLocked next.
    // An interrupt aimed at a command the gap answered ends with it, as in
    // OnCommandResult.
    if (commands_in_flight_.empty() && !turn_in_flight_) cancel_requested_ = false;
    MaybeGoIdleLocked();
    ++transcript_version_;
    ++fetch_generation_;
    // Logged after the unlock: the log is file I/O, and the render thread
    // takes this lock every frame.
    const std::string session_id = session_id_;
    lk.unlock();
    common::DefaultLogger().info("session {}: resync required ({})", session_id, reason);
}

// SessionRewoundEvent (proto/minimal/v1): the transcript tail was cut (rewind)
// or restored (redo). The durable record moved under the window -- trim it to
// the ACTIVE transcript and drop the live/pending-turn state that belonged to
// the discarded rows. Not a turn terminator, so state_ is left alone -- except
// for a server turn whose end the client missed (below).
void SessionState::OnSessionRewound(int64_t truncated_to_seq, int64_t active_last_seq) {
    std::lock_guard lk(mtx_);
    // The window (rows, compactions, echoes, refresh bookkeeping) follows the
    // durable record; the live-state wipe goes with the rows it belonged to,
    // and a pending cancel belongs to the discarded turn.
    window_.Rewind(truncated_to_seq, active_last_seq);
    live_.Clear();
    live_.NotePersistedThrough(window_.PersistedFloor());
    live_.ForgetGap();
    last_turn_cancelled_ = false;   // its rows may be the ones just cut
    cancel_requested_ = false;
    // A rewind runs on the session worker BETWEEN turns: a server turn still
    // marked active here lost its TurnCompleted, and is over. One only armed
    // locally (submitted, queued behind the rewind) stays: it runs next.
    if (server_turn_active_) {
        EndTurnLocked(/*completed=*/false);
        MaybeGoIdleLocked();
    }
    server_turn_active_ = false;
    running_turn_id_.reset();
    turn_error_seen_ = false;
    // The version bump is the mismatch the refresh state machine refetches.
    ++transcript_version_;
    ++fetch_generation_;
}

// Pending modals -------------------------------------------------------------

void SessionState::SetPermissionRequest(std::unique_ptr<PendingPermission> req) {
    std::lock_guard lk(mtx_);
    prompts_.SetPermission(std::move(*req));
    // Waiting from ANY active-turn state: mid-turn prompts used to arrive
    // with the tab in Working/Thinking (a tool row, or streamed text, had
    // already moved it off Idle) and left it there -- the modal still showed,
    // but the tab read as busy rather than blocked. Only Error outranks a
    // prompt: a failed turn has nothing to wait on.
    if (state_ != SessionStateKind::Error) {
        state_ = SessionStateKind::Waiting;
    }
}

void SessionState::SetConfirmationRequest(std::unique_ptr<PendingConfirmation> req) {
    std::lock_guard lk(mtx_);
    prompts_.SetConfirmation(std::move(*req));
    if (state_ != SessionStateKind::Error) {
        state_ = SessionStateKind::Waiting;
    }
}

void SessionState::SetPluginPrompt(std::unique_ptr<PendingPluginPrompt> req) {
    std::lock_guard lk(mtx_);
    prompts_.SetPluginPrompt(std::move(*req));
    if (state_ != SessionStateKind::Error) {
        state_ = SessionStateKind::Waiting;
    }
}

bool SessionState::ClearPendingFor(std::string_view request_id) {
    std::lock_guard lk(mtx_);
    return prompts_.ClearFor(request_id);
}

void SessionState::OnPendingResolved() {
    std::lock_guard lk(mtx_);
    // The worker was parked on the prompt this just answered, so nothing else
    // is in flight and MaybeGoIdleLocked's guards all hold.
    // An interrupt aimed at a prompt no turn or command of this tab's owned
    // ends with its answer, as in OnCommandResult: no turn end will come.
    if (commands_in_flight_.empty() && !turn_in_flight_) cancel_requested_ = false;
    MaybeGoIdleLocked();
}

// Tools ---------------------------------------------------------------------
// Tool dispatch is parallel (ARCHITECTURE.md "Tool dispatch is parallel",
// width 4 by default): several tools of one assistant round can be RUNNING
// at once, and their start/delta/finish events interleave and resolve in
// COMPLETION order, not gate order. Every handler here keys on tool_use_id
// (never on position) for exactly that reason -- multi-row is the common
// case, not just subagents and long bash commands.

void SessionState::OnToolStarted(const v1::ToolExecutionEvent& evt) {
    std::lock_guard lk(mtx_);
    // A duplicate started (a redelivery from a stream replay) must not open a
    // second row and a second live segment: the reverse-scan finisher would
    // resolve only the copy, stranding the original in "running" forever --
    // and MaybeGoIdleLocked would wait on it. Ignore the redelivery whether
    // the existing row is still running OR already finished; this handler
    // never legitimately reopens one (background rows reopen through
    // OnBackgroundTask, not here).
    if (tools_.Has(evt.tool_use_id())) return;
    // A NEW TURN can open on a tool call with no preceding text or thinking
    // delta -- a tool-first turn, or an injected turn (a subagent completion
    // triggers one with no OnChatSubmitted at all, same as the delta paths'
    // "seedless turn" case). Without this arming, the tool's live segment
    // kept the PREVIOUS turn's turn_seq_, so that turn's later
    // ClearStreamingIfCurrentTurn retired this turn's own tool marker along
    // with it, and turn_in_flight_ was never armed -- the tab dropped to
    // Idle between tool cycles. Mirrors the delta paths' identical arming,
    // including clearing BOTH flat buffers: consuming turn_ended_ here means
    // whichever delta path sees the next event for this turn no longer finds
    // turn_ended_ set, and never gets to clear its own buffer's leftover.
    const bool starting_new_turn = ArmNewTurnLocked();
    tools_.Start(evt);
    // Track C4: a marker in the SAME arrival-order timeline text segments
    // use, so the live view can render this tool call between the text
    // that preceded and followed it instead of after everything.
    live_.PushToolMarker(evt.tool_use_id());
    // Same Error-stickiness guard as the delta paths: Error stays sticky
    // within a turn, but must not outlive it -- including when a tool call,
    // not a delta, is what opens the new turn.
    if (state_ == SessionStateKind::Idle || state_ == SessionStateKind::Done ||
        (state_ == SessionStateKind::Error && starting_new_turn)) {
        state_ = SessionStateKind::Working;
    }
}

std::size_t SessionState::BackgroundableToolsRunning() const {
    std::lock_guard lk(mtx_);
    return tools_.CountBackgroundable();
}

void SessionState::OnToolOutputDelta(const std::string& tool_use_id, const std::string& chunk) {
    if (chunk.empty()) return;   // ignore empty writes to avoid a spurious space
    std::lock_guard lk(mtx_);
    if (command_runs_.Has(tool_use_id)) {
        command_runs_.OutputDelta(tool_use_id, chunk);
        return;
    }
    tools_.OutputDelta(tool_use_id, chunk);
}

void SessionState::OnToolFinished(const std::string& tool_use_id, const v1::ToolExecutionEvent& final_evt) {
    std::lock_guard lk(mtx_);
    if (tools_.Finish(tool_use_id, final_evt) == ToolRunTracker::Finished::Foreground) {
        // A finished foreground tool round is exactly when the server has the
        // round's rows persisted (the assistant message at response
        // completion, the results after the pool drains) -- bump the version
        // so the frame pump fetches and the content-matched retirement in
        // ApplyScrollbackPage swaps the finished live rows for the real
        // persisted ones MID-TURN, instead of holding everything live until
        // the turn ends. Background rows stay out of it: their result row
        // retires nothing (the live row outlives the ack).
        ++transcript_version_;
        ++fetch_generation_;
    }
}

void SessionState::OnBackgroundTask(const v1::BackgroundTaskEvent& evt) {
    std::lock_guard lk(mtx_);
    if (!tools_.BackgroundTask(evt)) return;
    // Reopened: the same C4 marker OnToolStarted pushes -- a reopened
    // background row (its own STARTED never reached this client, or the row
    // already finished and was swept) is still live content for whatever
    // turn is current now.
    live_.PushToolMarker(evt.tool_use_id());
}

// Scrollback -----------------------------------------------------------------

void SessionState::OnCompaction(const v1::CompactionEvent& evt) {
    std::lock_guard lk(mtx_);
    window_.MergeCompaction(evt);
    // The status bar reads the last request's context; the compaction just
    // replaced it. The server's after-figure is its token counter's, but so is
    // any number the bar could show before the next response reports real
    // usage. 0 is unknown (the server has no counter): the pre-fold figure
    // would be wrong, so the segment goes blank until the next report. A
    // skipped compaction (a notice) folded nothing: the bar keeps its figure.
    if (!evt.skipped()) {
        context_tokens_ = std::max<int64_t>(evt.tokens_after(), 0);
        tokens_estimated_ = true;   // the server's count until the next report
    }
    ++transcript_version_;
    ++fetch_generation_;
}

void SessionState::ApplyScrollbackPage(const v1::GetMessagesResponse& resp, bool delta,
                                       bool newest) {
    std::lock_guard lk(mtx_);
    const ScrollbackWindow::Coverage coverage = window_.ApplyPage(resp, delta, newest);
    live_.RaisePersistedThrough(window_.PersistedFloor());
    if (!coverage.applied) return;   // an empty page: resolved, nothing changed
    // Content-matched retirement: the rows just applied prove what is now
    // persisted, so live segments whose content they carry retire here rather
    // than waiting for the turn-end refresh. This is what makes a MID-TURN
    // apply safe (a tool round's finished rows swap in while the turn keeps
    // streaming): the page covers exactly the finished rounds' segments, and
    // anything still open or running stays live below them. The turn-end
    // refresh's coarse clear (ClearStreamingIfCurrentTurn, called by the
    // fetcher after this) remains the belt-and-suspenders for anything the
    // exact match cannot name.
    if (!coverage.answered_tool_ids.empty() || !coverage.assistant_text.empty() ||
        !coverage.assistant_thinking.empty()) {
        live_.Retire(coverage.answered_tool_ids, coverage.assistant_text,
                     coverage.assistant_thinking,
                     [this](const std::string& tool_use_id) { return tools_.Done(tool_use_id); });
    }
    ++transcript_version_;
}

void SessionState::NoteFetchNeeded() {
    std::lock_guard lk(mtx_);
    ++fetch_generation_;
}

void SessionState::OnChatSubmitted(const std::string& text) {
    std::lock_guard lk(mtx_);
    DropFinishedCommandRunsLocked();   // a failed command's rows: the user moved on
    // FIFO of echoes: a second submit while the agent is still working is
    // QUEUED server-side (runs after the current turn), and only the oldest
    // echo surviving meant every later queued message was invisible -- and
    // unaddressable by a per-message cancel -- for the whole wait.
    window_.SubmitEcho(text);
    const bool was_in_flight = turn_in_flight_;
    // The turn is in flight from this instant, whatever the display state
    // does -- UNCONDITIONALLY, not only from Idle: a submit right after a
    // Done/Error session must still be interruptible before the first wire
    // event arrives. (The state transition below stays conditional; it is a
    // display choice, and Done means something to the renderer.)
    BeginTurnLocked();
    // Immediate state feedback, too: the turn was ACCEPTED onto the wire, so
    // the tab is no longer Idle even before the server says anything. Nor
    // Error, when this starts a new turn: the user tried again, and the last
    // turn's error tint must not sit over this one's whole prefill (its
    // notice stays). A submit that only steers a running turn leaves it.
    if (state_ == SessionStateKind::Idle ||
        (state_ == SessionStateKind::Error && !was_in_flight)) {
        state_ = SessionStateKind::Working;
    }
    // A stale /-command notice (an old /help listing, a stale error) used to
    // sit pinned across the WHOLE next turn -- persisted transcript rows are
    // the record of what happened, so a status line about the LAST command
    // has nothing to say about the new one the user just started.
    latest_notice_.reset();
    ++notice_seq_;
}

void SessionState::OnTurnQueued(std::uint64_t turn_id, const std::string& text, bool steered) {
    std::lock_guard lk(mtx_);
    window_.EchoQueued(turn_id, text, steered);
}

void SessionState::OnTurnStarted(std::uint64_t turn_id) {
    std::lock_guard lk(mtx_);
    if (turn_id != 0) window_.EchoStarted(turn_id);   // 0: a server-started turn, no echo
    // Liveness only: the live buffer is armed by the turn's first content
    // event (its new-turn edge), and consuming that edge here would leave the
    // first delta unable to tell a new turn from a straggler.
    const bool was_in_flight = turn_in_flight_;
    BeginTurnLocked();
    server_turn_active_ = true;
    running_turn_id_ = turn_id;
    turn_error_seen_ = false;
    // A queued turn popped after the last one went Idle, a wake turn, the
    // resume kick: the prefill before their first delta is work, not idle.
    // Error yields only to a NEW turn (as on submit); Thinking/Waiting stand.
    if (state_ == SessionStateKind::Idle ||
        (state_ == SessionStateKind::Error && !was_in_flight)) {
        state_ = SessionStateKind::Working;
    }
}

void SessionState::OnTurnCanceled(std::uint64_t turn_id, bool removed) {
    std::lock_guard lk(mtx_);
    if (window_.EchoCanceled(turn_id, removed)) {
        // The click lost the race: the turn had already been popped (or a
        // steered one flushed) and the model has it. Say so -- a silent press
        // reads as "the message was cancelled" when it was not.
        latest_notice_ = CommandNotice{"message already sent to the model; it was not cancelled",
                                       /*is_error=*/true, v1::COMMAND_DISPLAY_STATUS,
                                       /*view_hint=*/{}};
        ++notice_seq_;
    }
}

bool SessionState::CanLoadMore() const {
    std::lock_guard lk(mtx_);
    return window_.has_earlier();
}

int64_t SessionState::ScrollbackDeltaCursor() const {
    std::lock_guard lk(mtx_);
    return window_.DeltaCursor();
}

int64_t SessionState::NewestScrollbackSeq() const {
    std::lock_guard lk(mtx_);
    return window_.NewestSeq();
}

std::string SessionState::SessionId() const {
    std::lock_guard lk(mtx_);
    return session_id_;
}

void SessionState::NoteRefreshFailed(const std::string& reason, bool newest) {
    std::lock_guard lk(mtx_);
    // Retry PACING is scrollback_refresh.hpp's per-tab backoff; the streak
    // only decides when the silence ends. A server that refuses every page
    // (an undecodable transcript row answers INTERNAL) used to retry forever
    // with no user-visible symptom -- a transcript frozen mid-conversation.
    // Fire ONCE per streak (==, not >=): further failures extend the backoff
    // window but must not spam the notice line every retry.
    const int failures = window_.NoteFailure(newest);
    if (failures == kScrollbackFailureNoticeAfter) {
        CommandNotice notice{
            "transcript refresh failed " + std::to_string(failures) + " times in a row" +
                (reason.empty() ? "" : ": " + reason) +
                "; still retrying -- the transcript shown may be stale",
            /*is_error=*/true, v1::COMMAND_DISPLAY_STATUS, /*view_hint=*/{}};
        // Fires once per streak, so the warning must outlast the countdown.
        notice.persistent = true;
        SetNoticeLocked(std::move(notice));
    }
}

bool SessionState::TryBeginOlderFetch() {
    std::lock_guard lk(mtx_);
    return window_.TryBeginOlderFetch();
}

void SessionState::EndOlderFetch() {
    std::lock_guard lk(mtx_);
    window_.EndOlderFetch();
}

// ===========================================================================
// AppState — manages all tabs (roots + subagent children), focus, derived UI.
// Each public method locks mtx_ for its container mutation so a single app-level view
// is consistent; per-tab SessionState owns its own mutex.
// ===========================================================================

namespace {

// Which non-OK stream statuses mean "the server is unreachable" versus "the
// server deliberately ended this RPC". The first probe run settled it: a
// server-side session termination surfaces as NOT_FOUND ("unknown session_id")
// -- an application response from a live server, which must reach Done, not a
// "connection lost" error. A crashed server fails the call with UNAVAILABLE /
// INTERNAL / DEADLINE_EXCEEDED.
bool IsTransportDeath(const grpc::Status& status) {
    switch (status.error_code()) {
        case grpc::StatusCode::UNAVAILABLE:
        case grpc::StatusCode::INTERNAL:
        case grpc::StatusCode::DEADLINE_EXCEEDED:
        // A single message over the channel's size cap kills the stream, not
        // the session: reading it as "ended" told the user the agent had
        // stopped while it kept working server-side.
        case grpc::StatusCode::RESOURCE_EXHAUSTED:
            return true;
        default:
            return false;
    }
}

// The attach-time refusals OpenSession can answer with INSTEAD of attaching
// (unknown session_id, session already terminated, subagent resumed
// standalone, resume validation): the bidi never carried a live session, and
// the tab must say WHY it is dead rather than render the clean "Done ✓" of a
// session that actually ran. Code alone cannot always carry that distinction
// -- a stream refused at attach and a stream that ran and then lost its
// session can end with the same NOT_FOUND -- so callers pair this with
// Stream::received_any() (see WireOnClosed).
bool IsAttachRefusal(const grpc::Status& status) {
    switch (status.error_code()) {
        case grpc::StatusCode::NOT_FOUND:
        case grpc::StatusCode::ALREADY_EXISTS:
        case grpc::StatusCode::FAILED_PRECONDITION:
        case grpc::StatusCode::INVALID_ARGUMENT:
            return true;
        default:
            return false;
    }
}

// Human names for the ErrorEvent taxonomy (common.proto LlmErrorCategory) --
// what the error notice renders in parentheses next to the provider's message.
// nullptr for UNSPECIFIED: an unnamed category contributes nothing.
const char* ErrorCategoryName(v1::LlmErrorCategory category) {
    switch (category) {
        case v1::LLM_ERROR_CATEGORY_TRANSPORT: return "transport";
        case v1::LLM_ERROR_CATEGORY_RATE_LIMIT: return "rate limit";
        case v1::LLM_ERROR_CATEGORY_SERVER_ERROR: return "server error";
        case v1::LLM_ERROR_CATEGORY_AUTH_ERROR: return "auth";
        case v1::LLM_ERROR_CATEGORY_REQUEST_ERROR: return "request";
        case v1::LLM_ERROR_CATEGORY_PARSE_ERROR: return "parse";
        case v1::LLM_ERROR_CATEGORY_MODEL_UNAVAILABLE: return "model unavailable";
        default: return nullptr;
    }
}

}  // namespace

std::string ErrorEventText(const v1::ErrorEvent& error) {
    std::string message = error.message();
    std::string tag;
    const char* category = ErrorCategoryName(error.category());
    if (category != nullptr) tag = category;
    if (error.has_http_status()) {
        if (!tag.empty()) tag += ", ";
        tag += "HTTP " + std::to_string(error.http_status());
    }
    if (!tag.empty()) message += " (" + tag + ")";
    if (category != nullptr && !error.is_retryable()) message += " [non-retryable]";
    return message;
}

AppState::AppState(std::shared_ptr<SessionClient> client) : client_(std::move(client)) {}

// The whole point of ~AppState running CloseAllTabs: leave NO stream alive
// when member destruction begins. Every slot's reader thread is joined inside
// stream->Close() (its on_closed_ callback still sees a fully-alive AppState
// -- slots_ cleared but valid), and every watch thread is joined, so by the
// time the members' destructors run no callback can reach into this object.
// Detach would be wrong here: it leaves the client threads running, exactly
// the half-destroyed-race this prevents.
AppState::~AppState() {
    // Per StopRpcQueue()'s own documented ordering contract (state.hpp): a
    // queued RPC job's completion callback touches SessionState/AppState the
    // same way a reader-thread dispatch does, so the worker must stop before
    // CloseAllTabs() tears down the tabs a straggling job would publish into.
    StopRpcQueue();
    CloseAllTabs();
}

void AppState::SetUiBounds(int scrollback_max_messages, int tool_output_buffer_bytes) {
    std::lock_guard lk(mtx_);   // ApplyUiBounds reads them under it (NewSlotLocked)
    if (scrollback_max_messages > 0) scrollback_max_messages_ = scrollback_max_messages;
    if (tool_output_buffer_bytes > 0) tool_output_buffer_bytes_ = tool_output_buffer_bytes;
}

void AppState::ApplyUiBounds(SessionState& state) const {
    state.SetBounds(
        scrollback_max_messages_ > 0 ? scrollback_max_messages_
                                     : minimal::client::kDefaultScrollbackWindowMaxMessages,
        tool_output_buffer_bytes_ > 0 ? tool_output_buffer_bytes_
                                      : minimal::client::kDefaultToolOutputBufferBytes);
}

std::shared_ptr<SessionClient::Stream> AppState::MakeSlotStream(
    const std::shared_ptr<SessionState>& state) {
    // The slot's OWN state, weakly: a stream that outlives its slot (swept
    // after its grace, its tab closed) dispatches into nothing -- never into
    // a newer slot of the same session, which has a stream of its own.
    return client_->MakeStream(
        [this, weak = std::weak_ptr<SessionState>(state)](const v1::ServerEvent& e) {
            DispatchToSlot(weak.lock(), e);
        });
}

void AppState::WireOnClosed(SessionClient::Stream& stream, const std::weak_ptr<SessionState>& weak,
                            const std::string& slot_id, bool attached) {
    stream.SetOnClosed([this, weak, &stream, slot_id, attached](const grpc::Status& status) {
        if (auto state = weak.lock()) {
            // An attach the server refused (the member ended between the word
            // that it was open and this attach): no error -- the slot becomes
            // the member's stored view, its transcript read from the store,
            // and a message sent there resumes it (ConnectSlot's resume).
            if (attached && !stream.received_any() && IsAttachRefusal(status)) {
                std::shared_ptr<SessionClient::Stream> dead;
                bool sent_into_it = false;
                bool closer_gone = false;
                {
                    std::lock_guard lk(mtx_);
                    SessionSlot* slot = FindSlotLocked(slot_id);
                    if (slot != nullptr && slot->stream.get() == &stream) {
                        // Read under the lock, with the stream: once it is
                        // out, a new message can resume the slot and arm a
                        // turn of its own.
                        sent_into_it = state->TakeLightSnapshot().turn_in_flight;
                        dead = std::move(slot->stream);
                        slot->pending_create.resume_session_id = slot->session_id;
                        // Released off this (the stream's own reader)
                        // thread: the last reference dropped here would join
                        // the thread from inside itself. Without the closer
                        // (shutdown), the teardown closes it.
                        closer_gone = !closer_.Submit([dead] { dead->Close(); },
                                                      /*must_run=*/true);
                        if (closer_gone) refused_streams_.push_back(dead);
                    }
                }
                if (dead && sent_into_it) {
                    // Something sent in the attach window went to the
                    // refused stream: said, not lost silently (OnError ends
                    // the turn and drops its echo).
                    state->OnError("the run ended before it attached: your message was not "
                                   "sent -- send it again to resume the run");
                }
                if (dead) {
                    BumpUiVersion();
                    return;
                }
            }
            // The reader's Finish() status distinguishes transport death, an
            // attach refusal, and a clean server-side close: a crashed server
            // used to render as a happy "Done ✓" tab that silently swallowed
            // typed input, and so did an attach the server refused (the
            // picker-resume bug: the dead tab even RENDERED its history,
            // because scrollback reads the database directly). The status
            // RIDES IN on the callback -- reaching back into the stream from
            // here could make this callback the stream's last owner while the
            // reader thread is inside it (see Stream::SetOnClosed) -- the one
            // safe read is `received_any()`, an atomic the reader itself set.
            //
            // The refusal check NEEDS that flag: a terminated session's stream
            // ends with the very same NOT_FOUND an attach refusal carries
            // ("unknown session_id" / "already terminated"), and it must reach
            // the clean Done. Only a stream that never delivered a single
            // event -- attach refused -- is an error.
            if (IsTransportDeath(status)) {
                // The server crashed, restarted or dropped this stream: the
                // tab comes back on its own (ReconnectSlots). Not while the
                // client is going, nor for a slot another stream took.
                if (BeginReconnect(stream, *state, slot_id)) {
                    BumpUiVersion();
                    return;
                }
                state->OnError("connection lost: " + status.error_message());
            } else if (!stream.received_any() && IsAttachRefusal(status)) {
                state->OnError("session attach failed: " + status.error_message());
            } else {
                state->OnSessionEnded();
            }
            BumpUiVersion();   // a close with no preceding event must still repaint
        }
    });
}

// --- Lookups (mutex held) ------------------------------------------------------

AppState::Tab* AppState::FindTabLocked(const std::string& tab_id) {
    for (auto& tab : tabs_) {
        if (tab.tab_id == tab_id) return &tab;
    }
    return nullptr;
}

const AppState::Tab* AppState::FindTabLocked(const std::string& tab_id) const {
    for (const auto& tab : tabs_) {
        if (tab.tab_id == tab_id) return &tab;
    }
    return nullptr;
}

AppState::SessionSlot* AppState::FindSlotLocked(const std::string& slot_id) {
    if (slot_id.empty()) return nullptr;
    for (auto& slot : slots_) {
        if (slot.slot_id == slot_id) return &slot;
    }
    return nullptr;
}

const AppState::SessionSlot* AppState::FindSlotLocked(const std::string& slot_id) const {
    if (slot_id.empty()) return nullptr;
    for (const auto& slot : slots_) {
        if (slot.slot_id == slot_id) return &slot;
    }
    return nullptr;
}

AppState::SessionSlot* AppState::SlotForLocked(const std::string& id) {
    if (const Tab* tab = FindTabLocked(id)) return FindSlotLocked(tab->shown_slot);
    return FindSlotLocked(id);
}

const AppState::SessionSlot* AppState::SlotForLocked(const std::string& id) const {
    if (const Tab* tab = FindTabLocked(id)) return FindSlotLocked(tab->shown_slot);
    return FindSlotLocked(id);
}

AppState::SessionSlot* AppState::FindSlotBySession(const std::string& session_id) {
    // A sessionless slot's session_id is "" -- an empty id here must never
    // match it, or every session-keyed call made with an unresolved id (e.g.
    // SendCancel(FocusedSessionId()) when the focused tab is sessionless)
    // resolves to an ARBITRARY sessionless slot and surfaces its error notice
    // on the wrong one.
    if (session_id.empty()) return nullptr;
    for (auto& slot : slots_) {
        if (slot.session_id == session_id) return &slot;
    }
    return nullptr;
}

const AppState::SessionSlot* AppState::FindSlotBySession(const std::string& session_id) const {
    if (session_id.empty()) return nullptr;
    for (const auto& slot : slots_) {
        if (slot.session_id == session_id) return &slot;
    }
    return nullptr;
}

std::string AppState::NewSlotLocked(const std::string& session_id) {
    SessionSlot slot;
    slot.slot_id = "v" + std::to_string(++next_slot_seq_);
    slot.session_id = session_id;
    slot.state = std::make_shared<SessionState>(session_id);
    ApplyUiBounds(*slot.state);
    slots_.push_back(std::move(slot));
    return slots_.back().slot_id;
}

std::string AppState::MemberSlotLocked(const std::string& session_id) {
    const MemberStatus* member = index_.Find(session_id);
    if (SessionSlot* existing = FindSlotBySession(session_id)) {
        // A stored view the member is live again since (a continue, a
        // resume elsewhere): attach it, as nothing waits on its resume.
        if (existing->stream == nullptr && !existing->ensuring && existing->pending.empty() &&
            !existing->pending_create.resume_session_id.empty() && member != nullptr &&
            member->state != MemberState::kGone && member->state != MemberState::kUnknown) {
            existing->attach = true;
        }
        // Needed again: a full grace before any sweep may take it.
        existing->released_at.reset();
        return existing->slot_id;
    }
    const std::string id = NewSlotLocked(session_id);
    SessionSlot* slot = FindSlotLocked(id);
    if (member != nullptr && member->state == MemberState::kGone) {
        // Stored: the chat reads its transcript from the store, and a message
        // sent there resumes it in place (ConnectSlot's resume).
        slot->pending_create.resume_session_id = session_id;
    } else {
        slot->attach = true;
    }
    // The launch's title (which names the child's row too) labels the slot
    // until the row's name arrives (SessionMetadataEvent wins).
    if (member != nullptr && !member->title.empty()) {
        slot->state->SeedDisplayNameIfUnset(member->title);
    }
    return id;
}

bool AppState::NeedsConnect(const SessionSlot& slot) {
    return slot.attach && slot.stream == nullptr && !slot.ensuring && !slot.session_id.empty();
}

bool AppState::InUnitLocked(const Tab& tab, const std::string& session_id) const {
    if (session_id.empty() || tab.unit_id.empty()) return false;
    if (tab.kind == UnitKind::kGroup) return index_.GroupOf(session_id) == tab.unit_id;
    return session_id == tab.unit_id || index_.IsWithin(session_id, tab.unit_id);
}

std::vector<MemberRow> AppState::UnitRowsLocked(const Tab& tab) const {
    std::vector<MemberRow> rows;
    if (tab.unit_id.empty()) return rows;   // sessionless: no members yet
    std::map<std::string, int> levels;
    const auto add = [&](const std::string& session_id, const MemberStatus* member) {
        MemberRow row;
        row.session_id = session_id;
        if (member != nullptr) {
            row.launched_by = member->launched_by;
            row.title = member->title;
            row.state = member->state;
            row.failed = member->failed;
            row.run = member->run;
            row.created_at_unix_ms = member->created_at_unix_ms;
            row.updated_at_unix_ms = member->updated_at_unix_ms;
        }
        row.raised = plugin_attention_ != nullptr && plugin_attention_->TabRaised(session_id);
        const auto parent = levels.find(row.launched_by);
        row.level = parent == levels.end() ? 0 : parent->second + 1;
        levels[session_id] = row.level;
        if (const SessionSlot* slot = FindSlotBySession(session_id);
            slot != nullptr && slot->stream != nullptr) {
            // Its own stream outranks the index: that is what its chat shows.
            row.attached = true;
            switch (slot->state->Kind()) {
                case SessionStateKind::Waiting: row.state = MemberState::kWaiting; break;
                case SessionStateKind::Thinking:
                case SessionStateKind::Working: row.state = MemberState::kRunning; break;
                case SessionStateKind::Done: row.state = MemberState::kDone; break;
                case SessionStateKind::Error:
                    // Its own stream says it stopped: whatever the index last
                    // heard of it running is over.
                    row.failed = true;
                    if (IsBusy(row)) row.state = MemberState::kIdle;
                    break;
                case SessionStateKind::Idle:
                    if (row.state == MemberState::kRunning || row.state == MemberState::kUnknown) {
                        row.state = MemberState::kIdle;
                    }
                    break;
            }
            if (std::string name = slot->state->DisplayName(); !name.empty()) {
                row.title = std::move(name);
            }
        }
        rows.push_back(std::move(row));
    };
    if (tab.kind == UnitKind::kGroup) {
        for (const MemberStatus* member : index_.GroupMembers(tab.unit_id)) {
            add(member->session_id, member);
            for (const MemberStatus* under : index_.Subtree(member->session_id)) {
                add(under->session_id, under);
            }
        }
        return rows;
    }
    add(tab.unit_id, index_.Find(tab.unit_id));
    // The root's launcher is outside the unit (a popped-out member's).
    rows.front().level = 0;
    levels[tab.unit_id] = 0;
    for (const MemberStatus* member : index_.Subtree(tab.unit_id)) {
        add(member->session_id, member);
    }
    return rows;
}

bool AppState::SlotNeededLocked(const SessionSlot& slot) const {
    if (slot.ensuring || !slot.pending.empty() || slot.draining) return true;
    for (const auto& tab : tabs_) {
        if (tab.root_slot == slot.slot_id || tab.shown_slot == slot.slot_id) return true;
    }
    if (slot.session_id.empty() || slot.stream == nullptr) return false;
    // A question waiting on the user: its prompt must reach the screen, so
    // the stream that carries it stays while its unit is open.
    const MemberStatus* member = index_.Find(slot.session_id);
    const bool waiting = slot.state->Kind() == SessionStateKind::Waiting ||
                         (member != nullptr && member->state == MemberState::kWaiting);
    if (!waiting) return false;
    return std::any_of(tabs_.begin(), tabs_.end(),
                       [&](const Tab& tab) { return InUnitLocked(tab, slot.session_id); });
}

std::vector<std::shared_ptr<SessionClient::Stream>> AppState::DropUnneededSlotsLocked() {
    std::vector<std::shared_ptr<SessionClient::Stream>> streams;
    for (auto it = slots_.begin(); it != slots_.end();) {
        // Released earlier, by another tab: its grace is the sweep's.
        if (SlotNeededLocked(*it) || it->released_at.has_value()) {
            ++it;
            continue;
        }
        if (it->stream) streams.push_back(it->stream);
        it = slots_.erase(it);
    }
    return streams;
}

std::string AppState::WatchKeyLocked(const Tab& tab) const {
    if (tab.unit_id.empty()) return {};
    if (tab.kind == UnitKind::kGroup) return "g:" + tab.unit_id;
    // A watch's scope must top its unit: a popped-out member watches its
    // unit's top (and reads its own subtree out of it).
    const MemberStatus* root = index_.Find(tab.unit_id);
    const std::string& top =
        root != nullptr && !root->root_session_id.empty() ? root->root_session_id : tab.unit_id;
    return "r:" + top;
}

void AppState::EnsureWatchLocked(const Tab& tab) {
    const std::string key = WatchKeyLocked(tab);
    if (key.empty() || shutting_down_.load(std::memory_order_acquire)) return;
    if (const auto it = watches_.find(key); it != watches_.end()) {
        if (!it->second.ended->load(std::memory_order_acquire)) return;   // running
        // Its call returned (the server went away, a refused scope): a new
        // member is a reason to try again. The thread has nothing left to
        // do but return -- `ended` is its last act -- so joining is brief.
        if (it->second.thread.joinable()) it->second.thread.join();
        watches_.erase(it);
    }
    v1::WatchSessionsRequest request;
    if (tab.kind == UnitKind::kGroup) {
        request.set_group_id(tab.unit_id);
    } else {
        request.set_root_session_id(key.substr(2));
    }
    UnitWatch watch;
    watch.cancel = std::make_shared<SessionClient::CallCanceller>();
    watch.ended = std::make_shared<std::atomic<bool>>(false);
    try {
        watch.thread = std::thread([this, key, request, cancel = watch.cancel,
                                    ended = watch.ended] {
            RunWatch(key, request, cancel);
            ended->store(true, std::memory_order_release);
        });
    } catch (const std::system_error& error) {
        // No watch: the unit still works on what its streams say.
        common::DefaultLogger().warn("no status watch for {}: {}", key, error.what());
        return;
    }
    watches_.emplace(key, std::move(watch));
}

std::vector<AppState::UnitWatch> AppState::TakeUnusedWatchesLocked() {
    std::set<std::string> used;
    for (const auto& tab : tabs_) used.insert(WatchKeyLocked(tab));
    std::vector<UnitWatch> out;
    for (auto it = watches_.begin(); it != watches_.end();) {
        if (used.count(it->first) != 0) {
            ++it;
            continue;
        }
        out.push_back(std::move(it->second));
        it = watches_.erase(it);
    }
    return out;
}

void AppState::StopWatches(std::vector<UnitWatch> watches) {
    if (watches.empty()) return;
    for (auto& watch : watches) watch.cancel->Cancel();
    // Joined off the calling thread when the closer runs: a watch thread can
    // be inside an attach (its 5 s deadline) when it is cancelled.
    auto held = std::make_shared<std::vector<UnitWatch>>(std::move(watches));
    const auto join = [held] {
        for (auto& watch : *held) {
            if (watch.thread.joinable()) watch.thread.join();
        }
    };
    if (!closer_.Submit(join, /*must_run=*/true)) join();
}

void AppState::RunWatch(const std::string& key, const v1::WatchSessionsRequest& request,
                        const std::shared_ptr<SessionClient::CallCanceller>& cancel) {
    grpc::Status status;
    const auto outcome = client_->Watch(
        request,
        [this, &request](const v1::SessionStatusEvent& event) {
            if (shutting_down_.load(std::memory_order_acquire)) return false;
            OnWatchEvent(request, event);
            return true;
        },
        &status, cancel);
    if (outcome == SubscribeOutcome::kError && status.error_code() != grpc::StatusCode::CANCELLED) {
        // An older server has no watch, a unit's top can be gone: the tab
        // still works on what its own streams say.
        common::DefaultLogger().info("status watch {} ended: {}", key, status.error_message());
    }
}

void AppState::OnWatchEvent(const v1::WatchSessionsRequest& request,
                            const v1::SessionStatusEvent& event) {
    std::vector<std::string> connect;
    {
        std::lock_guard lk(mtx_);
        std::vector<std::string> heard;
        if (event.has_snapshot()) {
            index_.OnWatchSnapshot(request.root_session_id(), request.group_id(), event.snapshot());
            for (const auto& member : event.snapshot().members()) heard.push_back(member.session_id());
        } else if (event.has_status()) {
            index_.OnWatchStatus(event.status());
            heard.push_back(event.status().session_id());
        } else {
            return;   // a resync: the snapshot after it says it all
        }
        if (shutting_down_.load(std::memory_order_acquire)) return;
        // A member parked on a question, with no stream here: attach it, so
        // the prompt replays into its slot and the tab carries the '!'.
        for (const auto& session_id : heard) {
            const MemberStatus* member = index_.Find(session_id);
            if (member == nullptr || member->state != MemberState::kWaiting) continue;
            if (const SessionSlot* slot = FindSlotBySession(session_id);
                slot != nullptr && (slot->stream != nullptr || slot->ensuring)) {
                continue;
            }
            const bool open = std::any_of(tabs_.begin(), tabs_.end(), [&](const Tab& tab) {
                return InUnitLocked(tab, session_id);
            });
            if (!open) continue;
            const std::string slot_id = MemberSlotLocked(session_id);
            if (NeedsConnect(*FindSlotLocked(slot_id))) connect.push_back(slot_id);
        }
    }
    BumpUiVersion();
    // On this thread: the watch reads on once they are in.
    for (const auto& slot_id : connect) ConnectSlot(slot_id);
}

void AppState::ConnectLater(const std::vector<std::string>& slot_ids) {
    for (const auto& slot_id : slot_ids) {
        RunOnRpcQueue([this, slot_id] { ConnectSlot(slot_id); });
    }
}

// --- Tabs --------------------------------------------------------------------

// Open a brand-new tab. Sessionless by construction: nothing is created
// server-side and no stream exists until the first message forces one
// (SubmitChatTurn -> ConnectSlot). `opts` are parked as the slot's pending
// create-options -- including any /model //agent choices the user stages
// before typing -- and go out verbatim with that eventual CreateSession.
// Returns immediately; this is the property that makes "+ new session", /new
// and the empty-app command flows incapable of leaving a 0-message row behind.
std::string AppState::OpenTab(const SessionClient::CreateOptions& opts) {
    std::string tab_id;
    {
        std::lock_guard lk(mtx_);
        const std::string slot_id = NewSlotLocked("");
        FindSlotLocked(slot_id)->pending_create = opts;
        Tab tab;
        tab.tab_id = "t" + std::to_string(++next_tab_seq_);
        tab.root_slot = slot_id;
        tab.shown_slot = slot_id;
        tab_id = tab.tab_id;
        if (focused_id_.empty()) focused_id_ = tab_id;   // focus an empty app on its first tab
        tabs_.push_back(std::move(tab));
    }
    BumpUiVersion();
    return tab_id;
}

// Attach an existing server-side session as the root of a tab of its own.
// The slot connects BEFORE the tab registers, so a refused attach leaves no
// tab behind (the caller falls back to a resume).
AttachMode AppState::AttachModeForLocked(const SessionSlot& slot) const {
    if (slot.attach_driver) return AttachMode::kDriver;
    // Up its launch chain: a run under any session this client drives (its
    // live stream, not watching) is this client's own -- the unit's top, or
    // a member popped out into a tab of its own and driven there. A run its
    // launcher's process started has a client of its own.
    // Unit members only (depth > 0): a top-level session launched from one
    // driven here -- a `minimal run`, one in a group -- is that run's own.
    std::set<std::string> seen;
    for (const MemberStatus* member = index_.Find(slot.session_id);
         member != nullptr && !member->run && member->depth > 0 &&
         !member->launched_by.empty() && seen.insert(member->launched_by).second;
         member = index_.Find(member->launched_by)) {
        const SessionSlot* launcher = FindSlotBySession(member->launched_by);
        if (launcher != nullptr && launcher->stream != nullptr &&
            !launcher->stream->observing() && !launcher->state->IsEnded()) {
            return AttachMode::kDriver;
        }
    }
    return AttachMode::kObserver;
}

std::string AppState::AttachTab(const std::string& session_id, AttachMode mode) {
    if (session_id.empty()) return "";
    std::string slot_id;
    bool made = false;
    {
        // Duplicate refusal BEFORE any wire traffic: a second tab rooted at
        // one session would be a second view of the same unit.
        std::lock_guard lk(mtx_);
        if (shutting_down_.load(std::memory_order_acquire)) return "";
        for (const auto& tab : tabs_) {
            if (tab.kind == UnitKind::kSession && !tab.popped_out && tab.unit_id == session_id) {
                return "";
            }
        }
        if (SessionSlot* existing = FindSlotBySession(session_id)) {
            // Shown as a member elsewhere (or being attached): its slot, its
            // stream -- one per session.
            slot_id = existing->slot_id;
            if (existing->stream == nullptr && !existing->ensuring) {
                existing->attach = true;
                existing->attach_driver = mode == AttachMode::kDriver;
            }
        } else {
            slot_id = NewSlotLocked(session_id);
            FindSlotLocked(slot_id)->attach = true;
            FindSlotLocked(slot_id)->attach_driver = mode == AttachMode::kDriver;
            made = true;
        }
    }
    // (A no-op on a slot already connected.) The attach is the tab's even
    // when the server's refusal has already turned the slot into a stored
    // view by now: that is the tab, showing the transcript.
    const bool connected = !ConnectSlot(slot_id).empty();

    std::string registered;
    std::shared_ptr<SessionClient::Stream> orphan;
    {
        std::lock_guard lk(mtx_);
        SessionSlot* slot = FindSlotLocked(slot_id);
        // Quit's teardown latched while the Attach was on the wire: ConnectSlot
        // dropped the stream already (the session keeps running server-side
        // and stays resumable). Not connected (another caller's connect in
        // flight), or a racing AttachTab registered first: no tab.
        bool duplicate = false;
        for (const auto& tab : tabs_) {
            if (tab.kind == UnitKind::kSession && !tab.popped_out && tab.unit_id == session_id) {
                duplicate = true;
            }
        }
        if (slot == nullptr || (!connected && slot->stream == nullptr) || duplicate ||
            shutting_down_.load(std::memory_order_acquire)) {
            if (slot != nullptr && made && !SlotNeededLocked(*slot)) {
                orphan = slot->stream;
                slots_.remove_if([&](const SessionSlot& s) { return s.slot_id == slot_id; });
            }
        } else {
            Tab tab;
            tab.tab_id = "t" + std::to_string(++next_tab_seq_);
            tab.unit_id = session_id;
            tab.root_slot = slot_id;
            tab.shown_slot = slot_id;
            registered = tab.tab_id;
            // Focus an empty app on its first tab (OpenTab's rule): a picker
            // resume into a fresh session-less TUI must show the session, not
            // the welcome placeholder.
            if (focused_id_.empty()) focused_id_ = registered;
            tabs_.push_back(std::move(tab));
        }
    }
    // Outside mtx_: Close() joins the stream's threads.
    if (orphan && !closer_.Submit([orphan] { orphan->Close(); }, /*must_run=*/true)) {
        orphan->Close();
    }
    BumpUiVersion();
    return registered;
}

// Resume a STORED session (the picker's "open a past session" action): the
// CreateSession RPC is re-issued with resume_session_id so the server revives
// the session from its transcript (ResumeSession) BEFORE the bidi names it.
// Bare attach (AttachTab) resolves its id against the LIVE registry only, so
// it answered NOT_FOUND for every session from a previous run -- and the dead
// stream then swallowed every prompt and /command silently while the tab still
// rendered its history (scrollback reads the database directly). The tab
// registers FIRST: a refused resume leaves it, with the refusal as its
// notice, and its next message retries.
std::string AppState::ResumeTab(const std::string& session_id) {
    std::string slot_id;
    std::string tab_id;
    {
        std::lock_guard lk(mtx_);
        // Already open here: focusing it (the picker's next call) beats a
        // duplicate stream against one live session.
        for (const auto& tab : tabs_) {
            if (tab.kind == UnitKind::kSession && !tab.popped_out && tab.unit_id == session_id) {
                return tab.tab_id;
            }
        }
        if (shutting_down_.load(std::memory_order_acquire)) return "";
        if (SessionSlot* existing = FindSlotBySession(session_id)) {
            slot_id = existing->slot_id;
        } else {
            slot_id = NewSlotLocked(session_id);
            // Resume carries session_id (and the client-owned run_mode) ONLY:
            // the stored row's name/preset/project_root govern, and the
            // server rejects the rest (SessionServiceImpl::ResumeSession).
            FindSlotLocked(slot_id)->pending_create.resume_session_id = session_id;
        }
        Tab tab;
        tab.tab_id = "t" + std::to_string(++next_tab_seq_);
        tab.unit_id = session_id;
        tab.root_slot = slot_id;
        tab.shown_slot = slot_id;
        tab_id = tab.tab_id;
        if (focused_id_.empty()) focused_id_ = tab_id;   // OpenTab's rule
        tabs_.push_back(std::move(tab));
    }
    BumpUiVersion();
    ConnectSlot(slot_id);
    // A stored unit's members: none of them will launch again to say so.
    ListUnit(session_id, "");
    WatchIfMembers(tab_id);
    return tab_id;
}

void AppState::ForkSession(const std::string& source_tab_id, const std::string& session_id,
                           const std::string& instruction) {
    RunOnRpcQueue([this, source_tab_id, session_id, instruction] {
        const auto forked = client_->ForkSession(session_id, instruction);
        if (!forked.status.ok()) {
            TabNotice(source_tab_id, "/fork failed: " + forked.status.error_message());
            return;
        }
        // The fork is born live server-side: attach it. Resume is the
        // fallback for a fork that already ended (the picker's same rule).
        const std::string& fork_id = forked.summary.session_id();
        std::string tab = AttachTab(fork_id, AttachMode::kDriver);
        if (tab.empty()) tab = ResumeTab(fork_id);
        SetFocusedTab(tab);
    });
}

// The startup --resume path for a LIVE session (see the header): one listing
// of its unit fills the member index, then one tab -- the live top's, with
// the session shown, or the session's own.
std::string AppState::AttachSessionGroup(const std::string& session_id,
                                         const std::string& unit_root) {
    const std::string top = unit_root.empty() ? session_id : unit_root;
    const bool top_live = ListUnit(session_id, top);
    // Under a live top: the top's unit, the session shown in it. A top that
    // is not live (or the session itself): the unit rooted at the session.
    std::string tab;
    if (top != session_id && top_live) {
        // The top's tab, when one is open here already.
        tab = TabOfSession(top);
        bool made = false;
        if (tab.empty()) {
            tab = AttachTab(top);
            made = !tab.empty();
        }
        // Not a member there after all (it is not in the index -- its
        // launchers unknown): the unit rooted at the session instead, and no
        // top tab left behind for it.
        if (!tab.empty() && !SelectMember(tab, session_id)) {
            if (made) CloseTab(tab);
            tab.clear();
        }
    }
    if (tab.empty()) tab = AttachTab(session_id);
    if (tab.empty()) return "";
    WatchIfMembers(tab);
    return tab;
}

bool AppState::ListUnit(const std::string& session_id, std::string top) {
    if (top.empty()) top = session_id;
    bool top_live = false;
    // Two listings at most: one of the unit `top` is taken to top, and --
    // when that lists only `session_id`, under another unit's top -- that
    // top's.
    for (int pass = 0; pass < 2; ++pass) {
        // The server filters: ONE listing of the unit (its top and every
        // child session under it, from any project), whatever their state --
        // an ended member is a member. Runs its process launched sit outside
        // the unit (depth 0) and are not members.
        const std::uint64_t stamp = ListingStamp();
        SessionClient::ListSessionsOptions opts;
        opts.include_all_dirs = true;
        opts.root_session_id = top;
        auto listed = client_->ListAllSessions(
            opts,
            [&top](const v1::SessionSummary& row) {
                return row.depth() > 0 || row.session_id() == top;
            },
            kUnitListingMaxMembers);
        if (!listed.status.ok()) {
            // The unit still opens: its members arrive as they launch or
            // change, and the tree pages the rest.
            common::DefaultLogger().warn("listing unit {} failed: {}", top,
                                         listed.status.error_message());
        }
        // A capped listing keeps the most recently active rows: the top
        // itself may be past the cap (whether it is live decides the tab).
        if (listed.truncated &&
            std::none_of(listed.sessions.begin(), listed.sessions.end(),
                         [&top](const v1::SessionSummary& row) { return row.session_id() == top; })) {
            if (auto got = client_->GetSession(top); got.status.ok()) {
                listed.sessions.push_back(std::move(got.summary));
            }
        }
        OldestFirst(listed.sessions);
        std::string above;
        {
            std::lock_guard lk(mtx_);
            if (listed.truncated) DropUnreachableLocked(listed.sessions, top);
            for (const auto& row : listed.sessions) {
                index_.OnListed(row, stamp);
                if (row.session_id() == top) {
                    top_live = row.is_live() || (row.live_state() != v1::SESSION_LIVE_STATE_NOT_LIVE &&
                                                 row.live_state() != v1::SESSION_LIVE_STATE_UNSPECIFIED);
                    if (row.depth() > 0) above = row.root_session_id();
                }
            }
        }
        if (pass > 0 || above.empty() || above == top) break;
        top = above;
    }
    BumpUiVersion();
    return top_live;
}

void AppState::DropUnreachableLocked(std::vector<v1::SessionSummary>& rows,
                                     const std::string& top) const {
    // A launcher between the top and a kept member may also be past a
    // listing's cap: that member's row would hang under no row the tree
    // walks. It is left out -- the tree pages it in with its launcher.
    std::unordered_map<std::string, std::string> launcher;
    for (const auto& row : rows) launcher.emplace(row.session_id(), row.launched_by_session_id());
    const auto reachable = [&](const std::string& id) {
        std::string at = id;
        // A chain is no longer than the rows it walks; past that, a cycle.
        for (std::size_t steps = 0; steps <= rows.size(); ++steps) {
            if (at == top || index_.Find(at) != nullptr) return true;
            const auto up = launcher.find(at);
            if (up == launcher.end() || up->second.empty()) return false;
            at = up->second;
        }
        return false;
    };
    std::erase_if(rows, [&](const v1::SessionSummary& row) {
        return row.session_id() != top && !reachable(row.launched_by_session_id());
    });
}

void AppState::WatchIfMembers(const std::string& tab_id) {
    std::lock_guard lk(mtx_);
    if (const Tab* tab = FindTabLocked(tab_id); tab != nullptr && UnitRowsLocked(*tab).size() > 1) {
        EnsureWatchLocked(*tab);
    }
}

std::string AppState::OpenGroup(const std::string& group_id, const std::string& show) {
    if (group_id.empty()) return "";
    std::string open;
    {
        std::lock_guard lk(mtx_);
        for (const auto& tab : tabs_) {
            if (tab.kind == UnitKind::kGroup && tab.unit_id == group_id) open = tab.tab_id;
        }
    }
    if (!open.empty()) {
        if (!show.empty()) SelectMember(open, show);
        return open;
    }
    const std::uint64_t stamp = ListingStamp();
    SessionClient::ListSessionsOptions opts;
    opts.include_all_dirs = true;   // a group crosses projects
    opts.group_id = group_id;
    auto listed = client_->ListAllSessions(opts, nullptr, kUnitListingMaxMembers);
    // The member picked to show may be past the cap (a group's older run).
    if (listed.truncated && !show.empty() &&
        std::none_of(listed.sessions.begin(), listed.sessions.end(),
                     [&show](const v1::SessionSummary& row) { return row.session_id() == show; })) {
        if (auto got = client_->GetSession(show); got.status.ok() && got.summary.group_id() == group_id) {
            listed.sessions.push_back(std::move(got.summary));
        }
    }
    OldestFirst(listed.sessions);
    if (!listed.status.ok()) {
        common::DefaultLogger().warn("OpenGroup({}): listing failed: {}", group_id,
                                     listed.status.error_message());
    }
    std::string tab_id;
    std::string slot_id;
    {
        std::lock_guard lk(mtx_);
        if (shutting_down_.load(std::memory_order_acquire)) return "";
        std::string title;
        // The member to show: `show`, else the newest live member, else the
        // newest.
        const v1::SessionSummary* newest = nullptr;
        const v1::SessionSummary* newest_live = nullptr;
        bool show_listed = false;
        for (const auto& row : listed.sessions) {
            index_.OnListed(row, stamp);
            if (title.empty()) title = !row.group_title().empty() ? row.group_title() : row.group_name();
            if (row.depth() != 0) continue;
            show_listed = show_listed || row.session_id() == show;
            if (newest == nullptr || row.updated_at_unix_ms() > newest->updated_at_unix_ms()) {
                newest = &row;
            }
            if (row.is_live() && (newest_live == nullptr ||
                                  row.updated_at_unix_ms() > newest_live->updated_at_unix_ms())) {
                newest_live = &row;
            }
        }
        if (newest == nullptr) return "";   // no member: nothing to show
        const std::string shown = show_listed            ? show
                                  : newest_live != nullptr ? newest_live->session_id()
                                                           : newest->session_id();
        slot_id = MemberSlotLocked(shown);
        Tab tab;
        tab.tab_id = "t" + std::to_string(++next_tab_seq_);
        tab.kind = UnitKind::kGroup;
        tab.unit_id = group_id;
        tab.title = title.empty() ? group_id : title;
        tab.shown_slot = slot_id;
        tab_id = tab.tab_id;
        if (focused_id_.empty()) focused_id_ = tab_id;
        tabs_.push_back(std::move(tab));
        EnsureWatchLocked(tabs_.back());
        // A stored member shows its transcript from the store: nothing to
        // connect (a message sent there resumes it).
        if (!NeedsConnect(*FindSlotLocked(slot_id))) slot_id.clear();
    }
    BumpUiVersion();
    if (!slot_id.empty()) ConnectSlot(slot_id);
    return tab_id;
}

bool AppState::HasTab(const std::string& tab_id) const {
    std::lock_guard lk(mtx_);
    return FindTabLocked(tab_id) != nullptr;
}

bool AppState::HasQueuedWork() const {
    std::lock_guard lk(mtx_);
    return std::any_of(slots_.begin(), slots_.end(),
                       [](const SessionSlot& slot) { return SlotHasBacklog(slot); }) ||
           std::any_of(tabs_.begin(), tabs_.end(),
                       [](const Tab& tab) { return tab.selection_checks > 0; });
}

void AppState::NoteSelectionCheck(const std::string& tab_id, bool begun) {
    {
        std::lock_guard lk(mtx_);
        Tab* tab = FindTabLocked(tab_id);
        // Closed meanwhile: its count went with it.
        if (tab == nullptr) return;
        if (begun) {
            ++tab->selection_checks;
        } else if (tab->selection_checks > 0) {
            --tab->selection_checks;
        }
    }
    BumpUiVersion();
}

std::string AppState::TabOfSession(const std::string& session_id) const {
    std::lock_guard lk(mtx_);
    for (const auto& tab : tabs_) {
        if (tab.kind == UnitKind::kSession && !tab.popped_out && tab.unit_id == session_id) {
            return tab.tab_id;
        }
    }
    for (const auto& tab : tabs_) {
        if (InUnitLocked(tab, session_id)) return tab.tab_id;
    }
    return "";
}

std::uint64_t AppState::ListingStamp() const {
    std::lock_guard lk(mtx_);
    return index_.Stamp();
}

void AppState::NoteListed(const v1::SessionSummary& row, std::uint64_t stamp) {
    {
        std::lock_guard lk(mtx_);
        index_.OnListed(row, stamp);
    }
    BumpUiVersion();
}

bool AppState::SelectMember(const std::string& tab_id, const std::string& session_id) {
    std::vector<std::string> connect;
    {
        std::lock_guard lk(mtx_);
        Tab* tab = FindTabLocked(tab_id);
        if (tab == nullptr || !InUnitLocked(*tab, session_id)) return false;
        const std::string slot_id = MemberSlotLocked(session_id);
        tab->shown_slot = slot_id;
        SessionSlot* slot = FindSlotLocked(slot_id);
        slot->released_at.reset();
        if (NeedsConnect(*slot)) connect.push_back(slot_id);
    }
    ConnectLater(connect);
    BumpUiVersion();
    return true;
}

std::string AppState::PopOut(const std::string& tab_id, const std::string& session_id) {
    std::string popped;
    std::vector<std::string> connect;
    {
        std::lock_guard lk(mtx_);
        const Tab* source = FindTabLocked(tab_id);
        if (source == nullptr || !InUnitLocked(*source, session_id)) return "";
        // The root of a session unit IS that tab.
        if (source->kind == UnitKind::kSession && session_id == source->unit_id) return "";
        for (const auto& tab : tabs_) {
            if (tab.popped_out && tab.unit_id == session_id) return tab.tab_id;   // already out
        }
        const std::string slot_id = MemberSlotLocked(session_id);
        Tab tab;
        tab.tab_id = "t" + std::to_string(++next_tab_seq_);
        tab.unit_id = session_id;
        tab.popped_out = true;
        tab.root_slot = slot_id;
        tab.shown_slot = slot_id;
        popped = tab.tab_id;
        const auto at = std::find_if(tabs_.begin(), tabs_.end(),
                                     [&](const Tab& t) { return t.tab_id == tab_id; });
        tabs_.insert(std::next(at), std::move(tab));
        if (NeedsConnect(*FindSlotLocked(slot_id))) connect.push_back(slot_id);
    }
    ConnectLater(connect);
    BumpUiVersion();
    return popped;
}

bool AppState::StopMember(const std::string& tab_id, const std::string& session_id,
                          bool terminate) {
    bool now = false;   // its stream is up and clear: act at once
    std::vector<std::string> connect;
    {
        std::lock_guard lk(mtx_);
        const Tab* tab = FindTabLocked(tab_id);
        if (tab == nullptr || !InUnitLocked(*tab, session_id)) return false;
        SessionSlot* slot = FindSlotBySession(session_id);
        if (slot != nullptr && slot->stream != nullptr && !slot->draining) {
            now = true;
        } else {
            // Stored, as far as anything here knows (gone, or the unit's
            // root with no stream and no word of it in the index): nothing
            // runs to stop, and attaching would resume it -- unless work
            // queued on its view is on its way to resume it (a message
            // typed there, its connect not started yet): the stop goes
            // behind that work, or the resume runs it on a member the user
            // has just stopped.
            const MemberStatus* member = index_.Find(session_id);
            const bool stored = member == nullptr || member->state == MemberState::kGone;
            const bool queued = slot != nullptr && (slot->ensuring || SlotHasBacklog(*slot));
            if ((slot == nullptr || slot->stream == nullptr) && stored && !queued) return true;
            // Made, or a stored view of it set to attach (it is live again).
            slot = FindSlotLocked(MemberSlotLocked(session_id));
            // Behind the attach (or a backlog still draining), in order.
            slot->pending.push_back([this, terminate](const std::string& sid) {
                if (terminate) {
                    TerminateAttached(sid);
                } else {
                    SendCancel(sid, /*whatever_runs=*/true);
                }
            });
            if (NeedsConnect(*slot)) connect.push_back(slot->slot_id);
        }
    }
    if (now) {
        if (terminate) {
            TerminateAttached(session_id);
        } else {
            SendCancel(session_id, /*whatever_runs=*/true);
        }
    }
    ConnectLater(connect);
    BumpUiVersion();
    return true;
}

void AppState::TerminateAttached(const std::string& session_id) {
    std::shared_ptr<SessionClient::Stream> stream;
    {
        std::lock_guard lk(mtx_);
        const auto it = std::find_if(slots_.begin(), slots_.end(), [&](const SessionSlot& slot) {
            return slot.session_id == session_id && slot.stream != nullptr;
        });
        if (it == slots_.end()) return;
        stream = it->stream;
        // Ended: a member that is attached for again would reach a session
        // on its way out (the watch says gone soon after; this says it now).
        index_.OnEnded(session_id);
        // The tabs that show it get a stored view of it in a slot of its
        // own -- its transcript read from the store, a message sent there
        // resuming it (ConnectSlot's resume) -- so the ending stream's last
        // events (its session_ended) land on the old state, never the new.
        const std::string old_id = it->slot_id;
        std::string fresh;
        for (auto& tab : tabs_) {
            if (tab.root_slot != old_id && tab.shown_slot != old_id) continue;
            if (fresh.empty()) {
                fresh = NewSlotLocked(session_id);
                SessionSlot* stored = FindSlotLocked(fresh);
                stored->pending_create.resume_session_id = session_id;
                stored->state->SeedDisplayNameIfUnset(it->state->DisplayName());
            }
            if (tab.root_slot == old_id) tab.root_slot = fresh;
            if (tab.shown_slot == old_id) tab.shown_slot = fresh;
        }
        slots_.erase(it);
    }
    // Off the calling thread (a reader's drain, the UI): Detach joins the
    // stream's threads, bounded. The last reference goes with the job.
    const auto end = [stream] { stream->Detach(EndSessionMode::kTerminate); };
    if (!closer_.Submit(end, /*must_run=*/true)) end();   // shutdown: the closer has stopped
    BumpUiVersion();
}

bool AppState::Follow() const {
    std::lock_guard lk(mtx_);
    return follow_;
}

void AppState::SetFollow(bool follow) {
    {
        std::lock_guard lk(mtx_);
        follow_ = follow;
        if (!follow) follows_.clear();
    }
    BumpUiVersion();
}

void AppState::ApplyFollows(const std::function<bool(const std::string& tab_id)>& editor_empty) {
    std::string tab_id;
    std::string child;
    bool viewing_launcher = false;
    {
        std::lock_guard lk(mtx_);
        if (follows_.empty()) return;
        std::map<std::string, std::string> heard;
        heard.swap(follows_);
        const Tab* tab = FindTabLocked(focused_id_);
        const SessionSlot* shown = tab != nullptr ? FindSlotLocked(tab->shown_slot) : nullptr;
        if (shown == nullptr) return;
        const auto it = heard.find(shown->session_id);
        if (it == heard.end() || !InUnitLocked(*tab, it->second)) return;
        // A run that ended before this pass has nothing to follow.
        const MemberStatus* member = index_.Find(it->second);
        if (member != nullptr &&
            (member->state == MemberState::kDone || member->state == MemberState::kGone)) {
            return;
        }
        viewing_launcher = true;
        tab_id = tab->tab_id;
        child = it->second;
        if (!follow_) return;
    }
    const bool empty = !editor_empty || editor_empty(tab_id);
    if (ShouldFollow(/*follow_enabled=*/true, viewing_launcher, empty)) SelectMember(tab_id, child);
}

bool AppState::SweepSlots(std::chrono::steady_clock::time_point now) {
    std::vector<std::shared_ptr<SessionClient::Stream>> to_close;
    bool changed = false;
    {
        std::lock_guard lk(mtx_);
        for (auto it = slots_.begin(); it != slots_.end();) {
            if (SlotNeededLocked(*it)) {
                it->released_at.reset();   // a need came back in time: kept
                ++it;
                continue;
            }
            if (!it->released_at.has_value()) {
                it->released_at = now;
                ++it;
                continue;
            }
            if (now - *it->released_at < kSlotDetachGrace) {
                ++it;
                continue;
            }
            if (it->stream) to_close.push_back(it->stream);
            it = slots_.erase(it);
            changed = true;
        }
    }
    // A bare drop (the server reads it as a detach), off the loop thread.
    for (auto& stream : to_close) {
        if (!closer_.Submit([stream] { stream->Close(); }, /*must_run=*/true)) stream->Close();
    }
    if (changed) BumpUiVersion();
    return changed;
}

bool AppState::SlotSweepDue(std::chrono::steady_clock::time_point now) const {
    std::lock_guard lk(mtx_);
    return std::any_of(slots_.begin(), slots_.end(), [&](const SessionSlot& slot) {
        return slot.released_at.has_value() && now - *slot.released_at >= kSlotDetachGrace;
    });
}

// --- Reconnecting ---------------------------------------------------------------

namespace {

// The wait before the attempt after `attempts` failed ones: twice the last,
// from kReconnectInitialDelay, at most kReconnectMaxDelay.
std::chrono::milliseconds ReconnectDelay(int attempts) {
    auto delay = kReconnectInitialDelay;
    for (int i = 1; i < attempts && delay < kReconnectMaxDelay; ++i) delay *= 2;
    return std::min(delay, kReconnectMaxDelay);
}

std::string ReconnectingNotice(int failed, const std::string& reason) {
    std::string notice = "connection to the server lost -- reconnecting";
    if (failed > 0) {
        notice += " (attempt " + std::to_string(failed) + " of " +
                  std::to_string(kReconnectMaxAttempts) + " failed";
        if (!reason.empty()) notice += ": " + reason;
        notice += ")";
    }
    return notice + "...";
}

}  // namespace

bool AppState::BeginReconnect(SessionClient::Stream& stream, SessionState& state,
                              const std::string& slot_id) {
    std::shared_ptr<SessionClient::Stream> dead;
    int failed = 0;
    {
        std::lock_guard lk(mtx_);
        if (shutting_down_.load(std::memory_order_acquire) ||
            quitting_.load(std::memory_order_acquire)) {
            return false;
        }
        SessionSlot* slot = FindSlotLocked(slot_id);
        if (slot == nullptr || slot->stream.get() != &stream || slot->session_id.empty()) {
            return false;
        }
        // Cleared, not left for a send to find: a dead stream read as live
        // sent into nothing ("closing or stalled") and kept every connect
        // from running. Released off this (the stream's own reader) thread,
        // as an attach refusal's is.
        dead = std::move(slot->stream);
        if (!closer_.Submit([dead] { dead->Close(); }, /*must_run=*/true)) {
            refused_streams_.push_back(dead);
        }
        auto& reconnect = slot->reconnect;
        if (stream.received_any()) reconnect.attempts = 0;   // it had come back
        reconnect.active = true;
        reconnect.failed = false;
        reconnect.driver = !stream.observing();
        // A turn the server may have taken down with it: said once it is
        // known that it did (a resume).
        reconnect.turn_lost = reconnect.turn_lost || state.TakeLightSnapshot().turn_in_flight;
        reconnect.error.clear();
        failed = reconnect.attempts;
        reconnect.due = std::chrono::steady_clock::now() +
                        (failed == 0 ? std::chrono::milliseconds::zero() : ReconnectDelay(failed));
    }
    if (failed >= kReconnectMaxAttempts) {
        // Came back and died again before a single event, every time.
        RetryOrGiveUp(slot_id, "the connection keeps dropping", std::chrono::steady_clock::now(),
                      /*give_up=*/true);
        return true;
    }
    state.OnConnectionLost(ReconnectingNotice(failed, ""));
    return true;
}

bool AppState::ReconnectSlots(std::chrono::steady_clock::time_point now) {
    std::vector<std::string> due;
    {
        std::lock_guard lk(mtx_);
        if (shutting_down_.load(std::memory_order_acquire) ||
            quitting_.load(std::memory_order_acquire)) {
            return false;
        }
        for (auto& slot : slots_) {
            auto& reconnect = slot.reconnect;
            if (!reconnect.active || reconnect.failed || reconnect.queued || now < reconnect.due) {
                continue;
            }
            reconnect.queued = true;
            due.push_back(slot.slot_id);
        }
    }
    if (due.empty()) return false;
    RunOnRpcQueue([this, due] { RunReconnects(due); });
    return true;
}

bool AppState::ReconnectDue(std::chrono::steady_clock::time_point now) const {
    std::lock_guard lk(mtx_);
    return std::any_of(slots_.begin(), slots_.end(), [&](const SessionSlot& slot) {
        const auto& reconnect = slot.reconnect;
        return reconnect.active && !reconnect.failed && !reconnect.queued && now >= reconnect.due;
    });
}

void AppState::SetServerRecovery(std::function<grpc::Status()> recover) {
    std::lock_guard lk(mtx_);
    server_recovery_ = std::move(recover);
}

bool AppState::TabReconnecting(const std::string& tab_id) const {
    std::lock_guard lk(mtx_);
    const SessionSlot* slot = SlotForLocked(tab_id);
    return slot != nullptr && slot->reconnect.active;
}

void AppState::RunReconnects(const std::vector<std::string>& slot_ids) {
    std::function<grpc::Status()> recover;
    bool going = false;
    {
        std::lock_guard lk(mtx_);
        recover = server_recovery_;
        going = quitting_.load(std::memory_order_acquire) ||
                shutting_down_.load(std::memory_order_acquire);
    }
    // Once for every slot in the job: N tabs that lost one server start
    // one. A job queued behind this one finds it up (the recovery probes
    // before it spawns). Not for a client on its way out: quit joins this
    // worker, and a server started now would be nobody's.
    grpc::Status server = grpc::Status::OK;
    if (going) {
        server = grpc::Status(grpc::StatusCode::CANCELLED, "quitting");
    } else if (recover) {
        try {
            server = recover();
        } catch (const std::exception& error) {
            server = grpc::Status(grpc::StatusCode::UNAVAILABLE, error.what());
        }
    }
    for (const auto& slot_id : slot_ids) ReconnectSlot(slot_id, server);
    BumpUiVersion();
}

void AppState::ReconnectSlot(const std::string& slot_id, const grpc::Status& server) {
    // The slot is this job's until the attempt settled -- its next wait set,
    // or it is back: a pass meanwhile must not queue it again, at once.
    // (RetryOrGiveUp lets it go itself, with the wait it sets.)
    struct ReleaseOnExit {
        AppState& app;
        const std::string& slot_id;
        bool armed = true;
        ~ReleaseOnExit() {
            if (!armed) return;
            std::lock_guard lk(app.mtx_);
            if (SessionSlot* slot = app.FindSlotLocked(slot_id)) slot->reconnect.queued = false;
        }
    } release{*this, slot_id};
    const auto retry = [&](const std::string& reason, bool give_up = false) {
        release.armed = false;
        RetryOrGiveUp(slot_id, reason, std::chrono::steady_clock::now(), give_up);
    };
    std::string session_id;
    {
        std::lock_guard lk(mtx_);
        SessionSlot* slot = FindSlotLocked(slot_id);
        if (slot == nullptr) return;   // its tab closed meanwhile
        if (!slot->reconnect.active || slot->stream != nullptr || slot->ensuring ||
            shutting_down_.load(std::memory_order_acquire) ||
            quitting_.load(std::memory_order_acquire)) {
            return;
        }
        ++slot->reconnect.attempts;
        session_id = slot->session_id;
    }
    if (!server.ok()) {
        retry(server.error_message());
        return;
    }
    // Attach or resume -- whether the session outlived the stream: a server
    // that only dropped the stream still runs it; one that went took it
    // down, and the store has it.
    const auto found = client_->GetSession(session_id);
    if (found.status.error_code() == grpc::StatusCode::NOT_FOUND) {
        retry("the server no longer has this session", /*give_up=*/true);
        return;
    }
    if (!found.status.ok()) {
        retry(found.status.error_message());
        return;
    }
    {
        std::lock_guard lk(mtx_);
        SessionSlot* slot = FindSlotLocked(slot_id);
        if (slot == nullptr || !slot->reconnect.active) return;
        slot->reconnect.connecting = true;   // ConnectSlot's, below
        slot->attach = found.summary.is_live();
        if (!slot->attach) {
            // Resume carries session_id ONLY, as the picker's does: the
            // stored row's name/preset/project_root govern.
            slot->pending_create = SessionClient::CreateOptions{};
            slot->pending_create.resume_session_id = session_id;
        }
    }
    if (!ConnectSlot(slot_id).empty()) {
        // Its unit's status watch went with the server too.
        std::vector<std::string> tabs;
        {
            std::lock_guard lk(mtx_);
            for (const auto& tab : tabs_) {
                if (tab.root_slot == slot_id) tabs.push_back(tab.tab_id);
            }
        }
        for (const auto& tab : tabs) WatchIfMembers(tab);
        return;
    }
    std::string reason;
    {
        std::lock_guard lk(mtx_);
        if (const SessionSlot* slot = FindSlotLocked(slot_id)) reason = slot->reconnect.error;
    }
    retry(reason);
}

void AppState::RetryOrGiveUp(const std::string& slot_id, const std::string& reason,
                             std::chrono::steady_clock::time_point now, bool give_up) {
    std::shared_ptr<SessionState> state;
    bool gave_up = false;
    int failed = 0;
    {
        std::lock_guard lk(mtx_);
        SessionSlot* slot = FindSlotLocked(slot_id);
        if (slot == nullptr) return;
        auto& reconnect = slot->reconnect;
        reconnect.connecting = false;
        reconnect.queued = false;   // settled: a pass may take it again once due
        if (!reconnect.active || slot->stream != nullptr) return;
        failed = reconnect.attempts;
        gave_up = give_up || failed >= kReconnectMaxAttempts;
        if (gave_up) {
            reconnect.failed = true;
        } else {
            reconnect.due = now + ReconnectDelay(failed);
        }
        state = slot->state;
    }
    if (gave_up) {
        state->OnError("could not reconnect to the server" +
                       (reason.empty() ? std::string() : ": " + reason) +
                       " -- send a message to try again");
    } else {
        state->OnReconnecting(ReconnectingNotice(failed, reason));
    }
    BumpUiVersion();
}

std::shared_ptr<SessionState> AppState::RefuseWhileReconnectingLocked(SessionSlot& slot,
                                                                      bool& restarted) {
    restarted = false;
    auto& reconnect = slot.reconnect;
    if (!reconnect.active) return nullptr;
    if (reconnect.failed) {
        // The manual retry: the attempts start over, at once.
        reconnect.failed = false;
        reconnect.attempts = 0;
        reconnect.error.clear();
        reconnect.due = std::chrono::steady_clock::now();
        restarted = true;
    }
    return slot.state;
}

std::vector<std::string> AppState::ViewIds() const {
    std::lock_guard lk(mtx_);
    std::vector<std::string> out;
    out.reserve(slots_.size());
    for (const auto& slot : slots_) out.push_back(slot.slot_id);
    return out;
}

std::size_t AppState::AttachedSlotCount() const {
    std::lock_guard lk(mtx_);
    return static_cast<std::size_t>(std::count_if(
        slots_.begin(), slots_.end(), [](const SessionSlot& slot) { return slot.stream != nullptr; }));
}

// Reader-thread callback: apply a ServerEvent from a slot's own stream to that
// slot's state. `target` is the stream's slot's state, owned for the call --
// a sweep or a tab close can erase the slot (dropping its last shared_ptr)
// while this dispatch is in flight.
void AppState::DispatchToSlot(const std::shared_ptr<SessionState>& target,
                              const v1::ServerEvent& event) {
    // Every wire event can change what the frame renders; bumped on the way
    // out, once the event has been applied.
    const UiVersionBumpOnExit bump{*this};
    if (!target) return;   // its slot is gone (a detached stream's last words)
    const std::string& session_id = event.session_id();

    // Use has_* predicates (not the oneof case enum) so this stays correct across protobuf
    // codegen versions; each ServerEvent carries exactly one of these fields.
    if (event.has_turn_completed()) {
        target->OnTurnCompleted(event.turn_completed());   // Done + occupancy metrics
    } else if (event.has_error()) {
        // The ErrorEvent taxonomy fields (category/http_status/is_retryable)
        // are produced server-side; rendering them into the visible text is
        // what makes a non-retryable failure READ as one instead of a generic
        // error the user keeps re-sending.
        target->OnServerError(ErrorEventText(event.error()));
    } else if (event.has_notice()) {
        // A fallback model's attempt supersedes the failed one's output the
        // same way a retry's does.
        if (event.notice().has_retry() || event.notice().has_fallback()) {
            target->OnRetryNotice(event.notice().message());
        } else {
            target->OnNotice(event.notice().message());
        }
    } else if (event.has_resync_required()) {
        // S5: this stream's delivery had a hole. The durable record is the
        // transcript; bumping the version makes the next maintain() pass
        // refetch the newest scrollback through the async RPC queue (T2).
        const auto& resync = event.resync_required();
        // The running turn's id is stamped with turn_in_flight: absent with it.
        target->OnResyncRequired(resync.reason(),
                                 resync.has_turn_in_flight()
                                     ? std::optional<bool>(resync.turn_in_flight())
                                     : std::nullopt,
                                 resync.has_snapshot() ? &resync.snapshot() : nullptr,
                                 resync.has_turn_in_flight()
                                     ? std::optional<std::uint64_t>(resync.running_turn_id())
                                     : std::nullopt);
    } else if (event.has_prompt_resolved()) {
        // S5.3: another subscriber answered first. Dismiss this tab's modal
        // for that request_id if it still has one open -- a no-op on the tab
        // that answered, since it already cleared its own on send.
        // OnPendingResolved must ride the same "actually cleared" condition:
        // the dismissed prompt was the only thing parking the tab (the
        // server worker was blocked on it), so the tab needs the same
        // re-derive the local answer path does (AnswerConfirmation) --
        // without it a tab whose prompt was answered elsewhere stranded in
        // Waiting (the '!' glyph) and a command confirmation never recovered.
        if (target->ClearPendingFor(event.prompt_resolved().request_id())) {
            target->OnPendingResolved();
        }
    } else if (event.has_session_metadata()) {
        target->OnSessionMetadata(event.session_metadata());   // refreshes tab label later
    } else if (event.has_session_ended()) {
        // THE TERMINAL EVENT (Session::Terminate publishes it before closing
        // every subscriber queue): a session terminated server-side while this
        // client was attached. Unrouted, it went silent -- the stream itself
        // stays open (the server's read loop keeps reading), so the tab could
        // only leave Done-marking to a stream close that never comes, and
        // every send into the dead session vanished server-side. Terminal
        // state, same as a stream close: pending modals are dropped (nothing
        // can answer them anymore).
        target->OnSessionEnded();
    } else if (event.has_session_rewound()) {
        // Rewind/redo (proto: SessionRewoundEvent): trim the scrollback to the
        // ACTIVE transcript and clear streaming/pending-turn state; the version
        // bump inside makes the refresh state machine refetch what survived.
        target->OnSessionRewound(event.session_rewound().truncated_to_seq(),
                                 event.session_rewound().active_last_seq());
    } else if (event.has_turn_queued()) {
        // A submitted turn was accepted onto the server's work queue: assign
        // its id to the matching optimistic echo, making that message
        // addressable by a per-message cancel while it waits.
        target->OnTurnQueued(event.turn_queued().turn_id(), event.turn_queued().text(),
                             event.turn_queued().steered());
    } else if (event.has_turn_started()) {
        // The queued turn popped: its echo is now the running turn's prompt.
        target->OnTurnStarted(event.turn_started().turn_id());
    } else if (event.has_turn_canceled()) {
        target->OnTurnCanceled(event.turn_canceled().turn_id(), event.turn_canceled().removed());
    } else if (event.has_compaction()) {
        target->OnCompaction(event.compaction());
    } else if (event.has_stream_event()) {
        const auto& se = event.stream_event();
        if (se.has_text_delta()) {
            target->AppendStreamingText(se.text_delta().text());
        } else if (se.has_thinking_delta()) {
            // Same live-path obligation as text_delta: dropping these made
            // thinking appear only in the turn-end refetch (a visible jump).
            target->AppendStreamingThinking(se.thinking_delta().text());
        } else if (se.has_usage()) {
            target->OnUsage(se.usage());
        } else if (se.has_content_block_stop() || se.has_message_stop()) {
            target->FinalizeStreamingText();
        }
        // message_start carries only the provider's message id/model, which
        // the TUI derives from SessionMetadataEvent instead -- nothing to
        // accumulate, deliberately unhandled.
    } else if (event.has_permission_request()) {
        const auto& pr = event.permission_request();
        auto pp = std::make_unique<PendingPermission>();
        pp->request_id = pr.request_id();
        pp->tool_name = pr.tool_name();
        pp->plugin = pr.plugin();
        pp->summary = pr.summary();
        pp->complete = pr.complete();
        pp->reason = pr.reason();
        pp->preview = pr.preview();
        pp->grants.assign(pr.grants().begin(), pr.grants().end());
        target->SetPermissionRequest(std::move(pp));
    } else if (event.has_confirmation_request()) {
        const auto& cr = event.confirmation_request();
        auto cp = std::make_unique<PendingConfirmation>();
        cp->request_id = cr.request_id();
        cp->kind = cr.kind();
        cp->title = cr.title();
        cp->detail = cr.detail();
        cp->options.assign(cr.options().begin(), cr.options().end());
        cp->safe_option = cr.safe_option();
        target->SetConfirmationRequest(std::move(cp));
    } else if (event.has_plugin_prompt()) {
        const auto& wire = event.plugin_prompt();
        auto pp = std::make_unique<PendingPluginPrompt>();
        pp->request_id = wire.request_id();
        pp->kind = wire.kind();
        pp->payload = nlohmann::json::parse(wire.payload_json(), nullptr,
                                            /*allow_exceptions=*/false);
        if (pp->payload.is_discarded()) pp->payload = nullptr;
        target->SetPluginPrompt(std::move(pp));
    } else if (event.has_tool_execution() && !event.tool_execution().command_request_id().empty()) {
        // A /-command's own work, not a tool call (see OnCommandRunStarted).
        const auto& te = event.tool_execution();
        if (te.started()) {
            target->OnCommandRunStarted(te);
        } else {
            target->OnCommandRunFinished(te);
        }
    } else if (event.has_tool_execution()) {
        const auto& te = event.tool_execution();
        if (te.started()) {
            target->OnToolStarted(te);
        } else {
            target->OnToolFinished(te.tool_use_id(), te);   // finished tool
        }
    } else if (event.has_tool_output_delta()) {
        target->OnToolOutputDelta(event.tool_output_delta().tool_use_id(),
                                   event.tool_output_delta().chunk());
    } else if (event.has_background_task()) {
        target->OnBackgroundTask(event.background_task());
    } else if (event.has_command_result()) {
        target->OnCommandResult(event.command_result());
    } else if (event.has_session_launched()) {
        OnSessionLaunched(event.session_launched());   // takes mtx_ itself; opens no stream
    } else if (event.has_session_launch_ended()) {
        OnSessionLaunchEnded(event.session_launch_ended());
    } else if (event.has_session_idle()) {
        // Headless's end-of-run signal (no turn, task or child left). The tab
        // already reads idle from the turn and tool events; nothing to do --
        // but known, so it does not warn as an unknown payload every time.
    } else {
        // No final else used to exist: an UNSET payload and an UNKNOWN future
        // case (a NEWER server against this client) both fell through
        // silently. Warn at least, so wire evolution leaves a trace.
        minimal::common::DefaultLogger().warn(
            "session {}: server event with {} payload (case {})",
            session_id, event.payload_case() == v1::ServerEvent::PAYLOAD_NOT_SET
                            ? "no"
                            : "unknown",
            static_cast<int>(event.payload_case()));
    }
    // command_result is stored as the tab's transient notice above (routed by
    // its display mode in RunTui); PluginCall data is a plugin's own path.
}

void AppState::OnSessionLaunched(const v1::SessionLaunchedEvent& evt) {
    // A run that is not owned (a `minimal run` its launcher's process started)
    // has a client of its own: not a member.
    if (!evt.owned()) return;
    // Teardown race: nothing to remember for a client that is going away.
    if (shutting_down_.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lk(mtx_);
        // One launch may be announced on several streams of ours (every
        // owning ancestor's), in any order against its end: the index keeps
        // one row, and only news moves anything here -- a late copy must
        // not pin a launcher to a run already over.
        if (!index_.OnLaunched(evt)) return;
        // The launch's title (the launcher model's own formulation of the
        // job, which names the child's row too) labels a member already
        // shown -- ONLY while it is unnamed, so a real SessionMetadataEvent
        // name always wins.
        if (SessionSlot* slot = FindSlotBySession(evt.session_id());
            slot != nullptr && !evt.title().empty()) {
            slot->state->SeedDisplayNameIfUnset(evt.title());
        }
        // A blocking task pins its launcher's turn: shown if the user is
        // looking at the launcher (ApplyFollows), never otherwise.
        if (evt.focus() && !evt.launched_by_session_id().empty()) {
            follows_[evt.launched_by_session_id()] = evt.session_id();
        }
        // The unit has members now: its watch says what the unattached ones do.
        for (const auto& tab : tabs_) {
            if (InUnitLocked(tab, evt.session_id())) EnsureWatchLocked(tab);
        }
    }
    BumpUiVersion();
}

void AppState::OnSessionLaunchEnded(const v1::SessionLaunchEndedEvent& evt) {
    {
        std::lock_guard lk(mtx_);
        // Old news -- an older launch's end, or this one's again -- must
        // not unpin a newer launch. A row no longer held is no news either,
        // yet what it pinned ends with it.
        if (!index_.OnLaunchEnded(evt) && index_.Find(evt.session_id()) != nullptr) return;
        // Ended before anyone looked: nothing to follow.
        if (const auto it = follows_.find(evt.launched_by_session_id());
            it != follows_.end() && it->second == evt.session_id()) {
            follows_.erase(it);
        }
    }
    BumpUiVersion();
}

void AppState::CloseTab(const std::string& tab_id) {
    const UiVersionBumpOnExit bump{*this};
    std::vector<std::shared_ptr<SessionClient::Stream>> to_close;
    std::vector<UnitWatch> watches;
    {
        std::lock_guard lk(mtx_);
        const auto it = std::find_if(tabs_.begin(), tabs_.end(),
                                     [&](const Tab& tab) { return tab.tab_id == tab_id; });
        if (it == tabs_.end()) return;
        const bool was_focused = focused_id_ == tab_id;
        // erase() returns an iterator to whatever tab shifted into the closed
        // one's position -- the NEXT tab in render order, if any. Focusing
        // that (falling back to the new last tab when the closed one WAS the
        // last) keeps focus on a NEIGHBOR of the tab that closed. Jumping to
        // tabs_.back() instead sent focus to the far end of the bar
        // regardless of which tab closed -- closing tab 2 of 10 landed on 10.
        const auto next = tabs_.erase(it);
        if (was_focused) {
            // ... and when the LAST tab closed there is no neighbor: focus
            // must clear (as CloseAllTabs/DetachAllTabs do), or
            // FocusedTabId() dangles on the closed id -- reads as "a tab is
            // focused" to every caller, and the next picker-resume's
            // focus-if-empty rule never fires.
            focused_id_ = !tabs_.empty()
                              ? (next != tabs_.end() ? next : std::prev(tabs_.end()))->tab_id
                              : std::string{};
        }
        // What only this tab needed goes now, not after the grace: a closed
        // tab is not coming back.
        to_close = DropUnneededSlotsLocked();
        watches = TakeUnusedWatchesLocked();
    }
    // Bare drop (the server reads it as a DETACH), off the loop thread --
    // see closer_. Inline once the closer has stopped (shutdown): nothing may
    // leak.
    for (auto& stream : to_close) {
        if (!closer_.Submit([stream] { stream->Close(); }, /*must_run=*/true)) stream->Close();
    }
    StopWatches(std::move(watches));
}

void AppState::EndTabSessions(const std::vector<std::string>& tab_ids, EndSessionMode mode) {
    // Same shape as CloseTab/DetachAllTabs: copy the streams out from under
    // the lock -- Detach() drains and joins the writer (bounded), which must
    // never happen under mtx_ (nor, now, on the loop thread).
    std::vector<std::shared_ptr<SessionClient::Stream>> terminate;
    std::vector<std::shared_ptr<SessionClient::Stream>> detach;
    std::vector<std::function<void(const std::string&)>> dropped;
    {
        std::lock_guard lk(mtx_);
        const std::set<std::string> closing(tab_ids.begin(), tab_ids.end());
        // A slot another open tab still shows (a popped-out member whose
        // unit closes) is that tab's business.
        std::vector<const Tab*> ending;
        std::vector<const Tab*> staying;
        for (const auto& tab : tabs_) {
            (closing.count(tab.tab_id) != 0 ? ending : staying).push_back(&tab);
        }
        // What a staying tab still needs of a slot: it shows it, or it is a
        // question waiting in its unit.
        const auto kept = [&](const SessionSlot& slot) {
            const MemberStatus* member = index_.Find(slot.session_id);
            const bool waiting = slot.state->Kind() == SessionStateKind::Waiting ||
                                 (member != nullptr && member->state == MemberState::kWaiting);
            return std::any_of(staying.begin(), staying.end(), [&](const Tab* tab) {
                return tab->root_slot == slot.slot_id || tab->shown_slot == slot.slot_id ||
                       (waiting && InUnitLocked(*tab, slot.session_id));
            });
        };
        for (auto& slot : slots_) {
            if (kept(slot)) continue;
            bool root = false;
            bool in_unit = false;
            for (const Tab* tab : ending) {
                if (tab->root_slot == slot.slot_id || tab->shown_slot == slot.slot_id ||
                    InUnitLocked(*tab, slot.session_id)) {
                    in_unit = true;
                }
                // Only a session unit's own root ends with TERMINATE: the
                // server cascades it over the runs it owns. A group's
                // members and a popped-out member are other runs.
                if (tab->kind == UnitKind::kSession && !tab->popped_out &&
                    tab->root_slot == slot.slot_id) {
                    root = true;
                }
            }
            if (!in_unit) continue;
            if (slot.stream == nullptr) {
                // Not connected yet: "stop all" drops what is queued on it,
                // which its connect would otherwise send -- creating, and
                // running, what the user just ended. Destroyed outside the
                // lock (a closure's captures may take locks of their own).
                // A root whose connect is already out ends the session that
                // connect makes, the way a connected root is terminated.
                if (mode == EndSessionMode::kTerminate) {
                    std::move(slot.pending.begin(), slot.pending.end(),
                              std::back_inserter(dropped));
                    slot.pending.clear();
                    if (root && slot.ensuring) {
                        slot.pending.push_back(
                            [this](const std::string& sid) { TerminateAttached(sid); });
                    }
                }
                continue;
            }
            (mode == EndSessionMode::kTerminate && root ? terminate : detach).push_back(slot.stream);
        }
    }
    dropped.clear();
    // Off the loop thread (see closer_), ahead of the Close a following
    // CloseTab queues for the same streams. One job for the whole unit,
    // detaching concurrently: a TERMINATE's retry against a wedged server
    // would otherwise add up per stream. The roots first, so their cascade
    // is under way before the members' streams let go.
    if (terminate.empty() && detach.empty()) return;
    const auto end = [terminate, detach] {
        DetachConcurrently(terminate, EndSessionMode::kTerminate);
        DetachConcurrently(detach, EndSessionMode::kDetach);
    };
    if (!closer_.Submit(end, /*must_run=*/true)) end();   // shutdown: the closer has stopped
}

void AppState::SetFocusedTab(const std::string& tab_id) {
    const UiVersionBumpOnExit bump{*this};
    std::lock_guard lk(mtx_);
    // FindTabLocked, not HasTab: HasTab locks mtx_ itself, and this mutex is
    // not recursive.
    if (FindTabLocked(tab_id) != nullptr) focused_id_ = tab_id;
}

void AppState::SendChatTurn(const std::string& session_id, const std::string& text) {
    // A refused or stream-less send is surfaced (SendOnStream): typed input
    // silently vanishing reads as "the model ignored me".
    if (!SendOnStream(session_id, "send", [&](v1::ClientEvent& ev) {
            ev.mutable_chat_turn()->set_text(text);
            // OPTIMISTIC ECHO. The persisted user row only reaches a page
            // through a fetch, and mid-turn it is not even persisted yet (the
            // server appends the seed message when the queued turn RUNS, not
            // at submit) -- so a submitted message did not render until the
            // turn ENDED, after the assistant's streaming reply had been
            // visible for the whole turn (the reported "assistant renders
            // before user hi"). Echo the text now; the server-side @-mention
            // expansion (attachments render differently from raw text)
            // arrives with the persisted row and retires the echo.
            //
            // BEFORE the send, like OnCommandSent and RequestCancel: once the
            // turn is on the wire the server can run it to completion and the
            // reader thread apply its TurnCompleted before this thread runs
            // again -- arming afterwards then latched a finished turn as in
            // flight, and the tab sat in Working forever. A refused send
            // goes through OnError, which ends the turn and drops the echo.
            if (auto state = GetState(session_id)) state->OnChatSubmitted(text);
            return true;
        })) {
        return;
    }

    // And fetch eagerly: with the echo covering the latency, this is what
    // swaps in the authoritative expanded row within one round trip instead
    // of at turn end. Safe MID-TURN too (a submit while the agent is still
    // working): the apply's content-matched retirement only ever retires
    // live segments the page proves persisted. Through the refresh latch,
    // on the next pass: a fetch of its own resolved the latch's for it.
    if (auto state = GetState(session_id)) state->NoteFetchNeeded();
    BumpUiVersion();
}


// --- Sessionless-slot submission layer -----------------------------------------
//
// The only paths that can create (or resume, or attach) a session. On a
// connected slot both delegate inline (the loop thread's fire-and-forget
// enqueue, exactly as before); otherwise the action is parked on the slot's
// pending queue and ConnectSlot runs once on the RPC worker -- so a message
// typed and a /-command sent before the create resolves land on ONE session,
// and an abandoned sessionless tab never reaches the server at all. The slot
// is resolved ONCE, here: a member selected away from before the connect
// lands keeps what was sent to it.

namespace {

// What a reconnecting tab says to input it refuses (AppState::SubmitChatTurn).
void SayNotSentWhileReconnecting(SessionState& state, bool restarted) {
    if (restarted) state.OnReconnecting("connection to the server lost -- reconnecting...");
    state.OnNotice("not sent: reconnecting to the server -- send it again once reconnected");
}

}  // namespace

bool AppState::SubmitChatTurn(const std::string& tab_id, const std::string& text) {
    // The sessioned fast path MUST call SendChatTurn OUTSIDE the lock: the
    // senders take mtx_ themselves (GetStream/GetState), and this mutex is
    // not recursive.
    std::string sessioned;
    std::string slot_id;
    std::shared_ptr<SessionState> refused;
    bool restarted = false;
    {
        std::lock_guard lk(mtx_);
        if (SessionSlot* slot = SlotForLocked(tab_id); slot != nullptr) {
            slot_id = slot->slot_id;
            refused = RefuseWhileReconnectingLocked(*slot, restarted);
            if (refused != nullptr) {
                // Not queued behind the reconnect: the session it would
                // reach is not known yet.
            } else if (slot->stream != nullptr && !slot->draining) {
                // `draining` keeps the fast path closed until the connect-time
                // backlog is on the wire -- a send racing the drain would
                // reorder FIFO submission order (see SessionSlot::draining).
                sessioned = slot->session_id;
            } else {
                slot->pending.push_back([this, text](const std::string& sid) {
                    SendChatTurn(sid, text);
                });
            }
        }
    }
    if (!sessioned.empty()) {
        // DESIRED-STATE CONVERGENCE. The user's last agent/model choice
        // (a picker selection or a command that staged it) is applied HERE,
        // at the turn boundary, by sending at most two core switches ahead of
        // the turn on the same stream -- FIFO ordering lands them at the
        // server's turn boundary before the turn runs, never between a
        // tool_use and its tool_result. (A message steered into a turn
        // already running rides that turn; the switches wait for its end.)
        // Selection itself never touches a live session, so swapping models
        // fifteen times between turns costs zero server traffic; only the
        // final value is ever sent. A failed
        // switch (an unknown ref) surfaces as its error notice while the turn
        // proceeds on the model already in force.
        if (const auto state = GetState(sessioned)) {
            const auto pending = state->PendingConvergence();
            if (pending.agent_preset) SendSetAgentPreset(sessioned, *pending.agent_preset);
            if (pending.model) SendSetModel(sessioned, *pending.model);
        }
        SendChatTurn(sessioned, text);
        return true;
    }
    if (refused != nullptr) {
        SayNotSentWhileReconnecting(*refused, restarted);
        BumpUiVersion();
        return false;
    }
    if (!slot_id.empty()) RunEnsure(slot_id);
    return true;
}

bool AppState::SubmitCommand(const std::string& tab_id, const std::string& line) {
    // Symmetric with OnChatSubmitted's own clear: a stale notice from a
    // PREVIOUS command (an old /help listing, a stale /cost table) has
    // nothing to say about the one the user is submitting now. Before the
    // locked block below, not after: GetStateByTab takes mtx_ itself.
    if (auto state = GetStateByTab(tab_id)) state->ClearNotice();
    std::string sessioned;
    std::string slot_id;
    std::shared_ptr<SessionState> refused;
    bool restarted = false;
    {
        std::lock_guard lk(mtx_);
        if (SessionSlot* slot = SlotForLocked(tab_id); slot != nullptr) {
            slot_id = slot->slot_id;
            refused = RefuseWhileReconnectingLocked(*slot, restarted);
            if (refused != nullptr) {
                // As SubmitChatTurn's.
            } else if (slot->stream != nullptr && !slot->draining) {
                sessioned = slot->session_id;
            } else {
                slot->pending.push_back([this, line](const std::string& sid) {
                    SendCommand(sid, line);
                });
            }
        }
    }
    if (!sessioned.empty()) {
        SendCommand(sessioned, line);
        return true;
    }
    if (refused != nullptr) {
        SayNotSentWhileReconnecting(*refused, restarted);
        BumpUiVersion();
        return false;
    }
    if (!slot_id.empty()) RunEnsure(slot_id);
    return true;
}

// Kicks ConnectSlot onto the RPC worker. Public entry points call this
// without holding mtx_ (RunOnRpcQueue takes its own internal lock).
void AppState::RunEnsure(const std::string& slot_id) {
    RunOnRpcQueue([this, slot_id] { ConnectSlot(slot_id, /*for_queued=*/true); });
}

void AppState::OnTabEnsureSession(const std::string& tab_id,
                                  std::function<void(const std::string& session_id)> action) {
    // Like SubmitChatTurn: the sessioned inline run must happen OUTSIDE the
    // lock (actions may re-enter AppState's own locked methods).
    std::string sessioned;
    std::string slot_id;
    {
        std::lock_guard lk(mtx_);
        SessionSlot* slot = SlotForLocked(tab_id);
        if (slot == nullptr) return;
        slot_id = slot->slot_id;
        if (slot->stream != nullptr && !slot->draining) {
            // The `draining` gate, same as SubmitChatTurn/SubmitCommand: an
            // action must not overtake the connect-time backlog still being
            // drained onto the wire.
            sessioned = slot->session_id;
        } else {
            slot->pending.push_back(std::move(action));
        }
    }
    if (!sessioned.empty()) {
        action(sessioned);   // sessioned: inline, no queue hop
        return;
    }
    RunEnsure(slot_id);
}

// Never the loop thread (RunEnsure schedules it on the RPC worker; the
// blocking openers and a watch call it on theirs): the blocking CreateSession
// / Attach round trip must never run there. Single-flight per slot --
// `ensuring` turns a second caller away, and the one in flight drains what
// it queued.
std::string AppState::ConnectSlot(const std::string& slot_id, bool for_queued) {
    SessionClient::CreateOptions opts;
    std::string attach_to;
    AttachMode attach_mode = AttachMode::kObserver;
    std::shared_ptr<SessionState> state;
    bool name_default_agent = false;   // a resume following the default, its name unknown
    // A reconnect (ReconnectSlot): the session comes back as it was -- no
    // desired-state overlay (the next turn converges it, as on any live
    // session) -- and an attach watches first, for the resync snapshot the
    // server hands an observer (the turn running, the prompts open), then
    // drives as the dead stream did.
    bool reconnect = false;
    bool promote = false;
    bool turn_lost = false;
    {
        std::lock_guard lk(mtx_);
        SessionSlot* slot = FindSlotLocked(slot_id);
        if (slot == nullptr) return "";   // gone while queued
        if (slot->stream != nullptr) return slot->session_id;   // raced a winner
        if (slot->ensuring) return "";   // queued behind the one in flight
        if (shutting_down_.load(std::memory_order_acquire)) return "";
        // Each submit queues a connect of its own. Several queued before the
        // first ran, and that one failed: it dropped them all, its notice
        // saying so, and a later one finds nothing to send. Connecting
        // anyway made a session (or resumed one) for nothing, after the
        // user was told their messages had failed.
        if (for_queued && slot->pending.empty()) return "";
        // Only its reconnect brings a reconnecting slot back: another
        // opener's connect would go out on whatever the slot held before the
        // reconnect decided between attach and resume.
        if (slot->reconnect.active && !slot->reconnect.connecting) return "";
        slot->ensuring = true;
        state = slot->state;
        reconnect = slot->reconnect.active;
        slot->reconnect.connecting = false;
        turn_lost = slot->reconnect.turn_lost;
        if (slot->attach && !slot->session_id.empty()) {
            attach_to = slot->session_id;
            attach_mode = reconnect ? AttachMode::kObserver : AttachModeForLocked(*slot);
            promote = reconnect && slot->reconnect.driver;
        } else if (reconnect) {
            opts = slot->pending_create;
        } else {
            opts = slot->pending_create;
            // DESIRED-STATE OVERLAY. The user's /agent //model choices (typed
            // or picker-selected on this tab, whenever made before the create
            // resolved) ride the CreateSessionRequest: the session is BORN on
            // them instead of being created on defaults and switched
            // afterwards. On a RESUME (a tab whose resume was refused,
            // retrying) they replace the stored row's choices -- the way past
            // a preset deleted since.
            const auto desired_model = state->DesiredModel();
            const auto desired_agent = state->DesiredAgentPreset();
            if (state->DesiredModelIsDefault()) {
                // No override: the session runs default_model. A remembered
                // agent still rides as remembered (dropped, not refused,
                // when it no longer resolves).
                opts.model.clear();
            } else if (!desired_model.empty()) {
                opts.model = desired_model;
                // A choice made now is a decision, not a preference: refused
                // when it does not resolve, never silently dropped.
                opts.remembered_selection = false;
            }
            if (state->DesiredAgentIsDefault()) {
                // No preset named: the session starts on the server's
                // default as it is at the create. A remembered model still
                // rides as remembered. A resume takes the stored preset when
                // none is named, so there the default is named, when known.
                if (opts.resume_session_id.empty()) {
                    opts.agent_preset.clear();
                } else if (!desired_agent.empty()) {
                    opts.agent_preset = desired_agent;
                    opts.remembered_selection = false;
                } else {
                    name_default_agent = true;   // asked below, off the lock
                }
            } else if (!desired_agent.empty()) {
                opts.agent_preset = desired_agent;
                opts.remembered_selection = false;
            }
        }
    }

    if (name_default_agent) {
        // `/agent default` on a refused resume's tab: the server's default
        // by name, else the resume keeps the preset it was refused for.
        const auto listed = client_->ListAgentPresets(opts.project_root);
        if (listed.status.ok() && !listed.response.default_agent_preset().empty()) {
            opts.agent_preset = listed.response.default_agent_preset();
            opts.remembered_selection = false;
        }
    }
    auto stream = MakeSlotStream(state);
    // Names the bidi (threads off): attaches the open member, or creates /
    // resumes the session.
    const std::optional<std::string> sid =
        attach_to.empty() ? stream->Open(opts) : stream->Attach(attach_to, attach_mode);

    bool slot_gone = false;      // swept, closed, or quit while the RPC was out
    bool connect_failed = false; // the create/resume was refused (or no server reachable)
    bool dropped_agent = false;  // a remembered pick the server did not honor
    bool dropped_model = false;
    SelectionHooks selection_hooks;
    std::vector<std::function<void(const std::string&)>> drained;
    {
        std::lock_guard lk(mtx_);
        SessionSlot* slot = FindSlotLocked(slot_id);
        if (slot == nullptr || shutting_down_.load(std::memory_order_acquire)) {
            // The stream is inert (its naming event was sent but Resume()
            // never started any thread to read or write more) -- cancelling
            // ends the call without touching the session beyond what the
            // reaper's never-attached guard already collects. A teardown that
            // latched meanwhile has snapshotted the slots without this
            // stream: registering it would leave one no teardown detaches.
            if (slot != nullptr) slot->ensuring = false;
            slot_gone = true;
        } else {
            slot->ensuring = false;
            // (An attach never fails here: the server's refusal arrives as
            // the stream's close, where WireOnClosed turns the slot into the
            // member's stored view.)
            if (!sid && reconnect) {
                // The reconnect's to retry or give up on (ReconnectSlot);
                // nothing is queued behind it (input is refused meanwhile).
                slot->reconnect.error = stream->status().error_message();
                connect_failed = true;
            } else if (!sid) {
                // The create or resume was refused (or no server reachable).
                // The slot STAYS -- a sessionless tab is a real tab, a
                // refused resume retries on its next message -- with the
                // refusal visible, and everything queued behind the connect
                // is dropped: their senders see this notice, the same visible
                // outcome a failed synchronous create always had.
                std::string notice;
                if (!opts.resume_session_id.empty()) {
                    notice = "resume failed: " + stream->status().error_message();
                    // A preset or model that no longer resolves (the stored
                    // one: a precondition) or that the retry named (the
                    // request's own error) is fixed the same way.
                    const auto code = stream->status().error_code();
                    if (code == grpc::StatusCode::FAILED_PRECONDITION ||
                        code == grpc::StatusCode::INVALID_ARGUMENT) {
                        notice += " -- pick another with /agent or /model; your next message retries";
                    }
                } else {
                    notice = "could not start a session: " + stream->status().error_message();
                }
                state->OnError(notice);
                connect_failed = true;
                // Dropped, as the header promises: left queued, the next
                // connect re-sent what the user was just told had failed, and
                // HasQueuedWork stayed true for the slot forever. Swapped out
                // to die below, outside the lock (a closure's captures may
                // take locks of their own on destruction).
                drained.swap(slot->pending);
                // Quitting, no frame will show the notice: said at quit.
                if (quitting_.load(std::memory_order_acquire) && !drained.empty()) {
                    quit_failures_.push_back(NotSentAtQuit(state->DisplayName(), notice));
                }
            } else {
                slot->stream = stream;
                slot->attach = false;
                if (reconnect) {
                    // Back. The attempts count on until the new stream
                    // delivers an event (BeginReconnect).
                    slot->reconnect.active = false;
                    slot->reconnect.failed = false;
                    slot->reconnect.turn_lost = false;
                    slot->reconnect.error.clear();
                }
                if (slot->session_id.empty()) {
                    // A sessionless tab's session now exists: its unit has a
                    // root.
                    for (auto& tab : tabs_) {
                        if (tab.root_slot == slot_id && tab.unit_id.empty()) tab.unit_id = *sid;
                    }
                }
                slot->session_id = *sid;
                state->SetSessionId(*sid);
                if (state->DesiredAgentIsDefault() && attach_to.empty() &&
                    opts.resume_session_id.empty() && opts.agent_preset.empty()) {
                    // The default the session was born on, which /config may
                    // have changed since the picker named one: the next
                    // turn must not converge it to the older name.
                    state->SetDesiredAgentPreset(stream->created().agent_preset(),
                                                 /*is_default=*/true);
                }
                if (opts.remembered_selection) {
                    // The server started without whatever part of the
                    // remembered pick no longer resolves: say so once, and
                    // forget it (below, outside the lock).
                    const auto& created = stream->created();
                    dropped_agent = !opts.agent_preset.empty() &&
                                    created.agent_preset() != opts.agent_preset;
                    dropped_model = !opts.model.empty() && created.model() != opts.model;
                    if (dropped_agent || dropped_model) {
                        std::string what;
                        if (dropped_agent) what = "agent '" + opts.agent_preset + "'";
                        if (dropped_model) {
                            what += (what.empty() ? "" : " and ") + std::string("model '") +
                                    opts.model + "'";
                        }
                        v1::CommandResult notice;
                        notice.set_status(v1::COMMAND_STATUS_OK);
                        notice.set_message("your last pick (" + what +
                                           ") is no longer available here; started with the "
                                           "defaults");
                        state->OnCommandResult(notice);
                    }
                    selection_hooks = selection_hooks_;
                }
                // Close the fast path BEFORE the backlog drains: a submit
                // landing between this unlock and the drained sends would
                // otherwise overtake them (reordered FIFO submissions -- the
                // server would start the LATER message's turn first and steer
                // the backlog into it). Reopened when pending runs dry, below.
                slot->draining = true;
                drained.swap(slot->pending);
            }
        }
    }
    BumpUiVersion();

    if (slot_gone) {
        // Cancel OUTSIDE mtx_: the stream destructor's Finish() plucks the
        // completion queue and must never run under the app-state lock.
        stream->Cancel();
        return "";
    }
    if (connect_failed) return "";
    if ((dropped_agent || dropped_model) && selection_hooks.dropped) {
        selection_hooks.dropped(dropped_agent, dropped_model);
    }
    if (reconnect) {
        // Before the stream's first event: the transcript is refetched from
        // the store, as a --resume reads it, and what the stream says lands
        // on top (an observer's resync with the server's snapshot first).
        std::string notice = "reconnected";
        if (attach_to.empty()) {
            notice += " -- the server had restarted; the session was resumed";
            if (turn_lost) notice += " and the turn that was running did not finish";
        }
        state->OnReconnected(notice);
        if (promote) stream->Promote();
    }

    WireOnClosed(*stream, state, slot_id, /*attached=*/!attach_to.empty());
    try {
        stream->Resume();   // start threads AFTER unlock — a dispatched event must find this slot
    } catch (const std::system_error& error) {
        // No thread to carry the stream (thread exhaustion): it is closed
        // already (Resume's contract). What was queued behind the connect is
        // dropped, as on a refused connect -- said, with the slot reopened
        // rather than left draining (busy) for good -- and the dead stream
        // goes, so the next message attaches afresh.
        const std::string notice =
            std::string("could not start the session's stream: ") + error.what();
        state->OnError(notice);
        std::shared_ptr<SessionClient::Stream> dead;
        {
            std::lock_guard lk(mtx_);
            if (SessionSlot* slot = FindSlotLocked(slot_id)) {
                slot->draining = false;
                if (slot->stream == stream) {
                    // The session lives on server-side (a cancelled stream
                    // is a detach): the next connect attaches to it.
                    dead = std::move(slot->stream);
                    slot->attach = true;
                }
                drained.insert(drained.end(), std::make_move_iterator(slot->pending.begin()),
                               std::make_move_iterator(slot->pending.end()));
                slot->pending.clear();
                // Quitting, no frame will show the notice: said at quit, as
                // a refused connect's is.
                if (quitting_.load(std::memory_order_acquire) && !drained.empty()) {
                    quit_failures_.push_back(NotSentAtQuit(state->DisplayName(), notice));
                }
            }
        }
        drained.clear();   // outside the lock: a closure's captures may take locks
        BumpUiVersion();
        return "";
    }
    // The drain LOOPS: anything submitted while `draining` is set lands on
    // slot->pending instead of overtaking the backlog, and each pass sweeps
    // it in arrival order. The flag only clears under mtx_ once a pass found
    // pending empty -- from that instant, direct sends cannot reorder against
    // anything (the queue is gone).
    for (bool more = true; more;) {
        for (auto& action : drained) {
            // One action's throw must not end the drain: the rest would be
            // lost, and `draining` left set -- the fast path closed for good
            // and the slot read busy (HasQueuedWork) for the rest of the run.
            try {
                action(*sid);
            } catch (const std::exception& error) {
                common::DefaultLogger().warn("queued action on session {} threw: {}", *sid,
                                             error.what());
            } catch (...) {
                common::DefaultLogger().warn("queued action on session {} threw", *sid);
            }
        }
        drained.clear();
        {
            std::lock_guard lk(mtx_);
            SessionSlot* slot = FindSlotLocked(slot_id);
            if (slot == nullptr) break;   // gone mid-drain: pending dies with the slot
            more = !slot->pending.empty();
            if (more) {
                drained.swap(slot->pending);
            } else {
                slot->draining = false;
            }
        }
    }
    return *sid;
}

bool AppState::StageModel(const std::string& tab_id, const std::string& model_ref,
                          bool is_default) {
    SelectionHooks hooks;
    {
        std::lock_guard lk(mtx_);
        SessionSlot* tab = SlotForLocked(tab_id);
        if (tab == nullptr) return false;
        // The same desired state on every tab (see the header): ConnectSlot
        // overlays it onto the create request, and SubmitChatTurn converges a
        // live session to it at the next turn boundary.
        tab->state->SetDesiredModel(model_ref, is_default);
        hooks = selection_hooks_;
    }
    BumpUiVersion();
    if (hooks.picked) hooks.picked(std::nullopt, is_default ? std::string() : model_ref);
    return true;
}

bool AppState::StageAgentPreset(const std::string& tab_id, const std::string& preset_name,
                                bool is_default) {
    SelectionHooks hooks;
    {
        std::lock_guard lk(mtx_);
        SessionSlot* tab = SlotForLocked(tab_id);
        if (tab == nullptr) return false;
        tab->state->SetDesiredAgentPreset(preset_name, is_default);
        hooks = selection_hooks_;
    }
    BumpUiVersion();
    // "The default" is remembered as itself, not as today's default's name:
    // a new tab then follows default_agent_preset as it is by then.
    if (hooks.picked) hooks.picked(is_default ? std::string() : preset_name, std::nullopt);
    return true;
}

void AppState::SetSelectionHooks(SelectionHooks hooks) {
    std::lock_guard lk(mtx_);
    selection_hooks_ = std::move(hooks);
}

void AppState::RunSessionlessCommand(const std::string& tab_id, const std::string& line) {
    const auto state = GetStateByTab(tab_id);
    if (!state) return;
    // Same "the user has moved on" clear SubmitCommand does for the sessioned
    // path -- this is the sessionless one (bare /sessions, /model, /agent
    // before a session exists).
    state->ClearNotice();
    const auto invocation = SplitCommand(line);
    // The RPC runs on the async worker (bounded deadline -- see
    // SessionClient::RunSessionlessCommand); the result publishes into the
    // tab's SessionState exactly like an on-stream CommandResult, so the
    // notice line and the View side-effects (TabMaintenance::HandleNotice)
    // treat both identically.
    // must_run: the command result resolves a user action (the tab's notice
    // line / view side-effects); a keystroke-class suggestion may be dropped,
    // an answered command may not (rpc_queue.hpp).
    rpc_queue_.Submit([this, state, invocation] {
        const auto result = client_->RunSessionlessCommand(invocation.name, invocation.positional,
                                                           invocation.raw);
        state->OnCommandResult(result);
        BumpUiVersion();
    }, /*must_run=*/true);
}

void AppState::TabNotice(const std::string& tab_id, const std::string& message) {
    if (auto state = GetStateByTab(tab_id)) {
        v1::CommandResult notice;
        notice.set_status(v1::COMMAND_STATUS_OK);
        notice.set_message(message);
        state->OnCommandResult(notice);
        BumpUiVersion();
    }
}

bool AppState::ClearTabNotice(const std::string& tab_id) {
    if (auto state = GetStateByTab(tab_id)) {
        if (!state->ClearNotice()) return false;
        BumpUiVersion();
        return true;
    }
    return false;
}

bool AppState::DismissTabPersistentNotice(const std::string& tab_id) {
    if (auto state = GetStateByTab(tab_id)) {
        if (!state->DismissPersistentNotice()) return false;
        BumpUiVersion();
        return true;
    }
    return false;
}

void AppState::TickTabNotice(const std::string& tab_id) {
    if (auto state = GetStateByTab(tab_id)) state->TickNotice();
}

void AppState::AppNotice(const std::string& message) {
    v1::CommandResult result;
    result.set_status(v1::COMMAND_STATUS_OK);
    result.set_message(message);
    {
        std::lock_guard lk(mtx_);
        app_notice_ = NoticeFromCommandResult(result);
    }
    BumpUiVersion();
}

bool AppState::ClearAppNotice() {
    {
        std::lock_guard lk(mtx_);
        if (!app_notice_.has_value()) return false;
        app_notice_.reset();
    }
    BumpUiVersion();
    return true;
}

void AppState::TickAppNotice(std::chrono::steady_clock::time_point now) {
    std::lock_guard lk(mtx_);
    if (app_notice_.has_value() && NoticeExpiresOnTick(*app_notice_, now)) app_notice_.reset();
}

std::optional<CommandNotice> AppState::CurrentAppNotice() const {
    std::lock_guard lk(mtx_);
    return app_notice_;
}

void AppState::RequestSuggestPaths(const std::string& session_id, const std::string& prefix,
                                   int32_t limit,
                                   std::function<void(std::vector<std::string>)> on_result) {
    rpc_queue_.Submit([this, session_id, prefix, limit, on_result = std::move(on_result)] {
        const auto result = client_->SuggestPaths(session_id, prefix, limit);
        std::vector<std::string> paths;
        if (result.status.ok()) {
            paths.assign(result.response.paths().begin(), result.response.paths().end());
        }
        if (on_result) on_result(std::move(paths));
        BumpUiVersion();   // wake the pump so the editor's next poll sees it
    });
}

void AppState::RequestSuggestPathsForRoot(const std::string& project_root,
                                          const std::string& prefix, int32_t limit,
                                          std::function<void(std::vector<std::string>)> on_result) {
    rpc_queue_.Submit([this, project_root, prefix, limit, on_result = std::move(on_result)] {
        const auto result = client_->SuggestPathsForRoot(project_root, prefix, limit);
        std::vector<std::string> paths;
        if (result.status.ok()) {
            paths.assign(result.response.paths().begin(), result.response.paths().end());
        }
        if (on_result) on_result(std::move(paths));
        BumpUiVersion();   // wake the pump so the editor's next poll sees it
    });
}

void AppState::RequestListCommands(
    const std::string& session_id, const std::string& project_root,
    std::function<void(std::optional<v1::ListCommandsResponse>)> on_result) {
    // must_run: the completion is the only thing that clears the catalog
    // slot's in-flight latch (CommandCatalogCache); an evicted fetch froze
    // that scope's command list for good.
    rpc_queue_.Submit(
        [this, session_id, project_root, on_result = std::move(on_result)] {
            auto result = client_->ListCommands(project_root, session_id);
            if (on_result) {
                on_result(result.status.ok()
                              ? std::optional<v1::ListCommandsResponse>(std::move(result.response))
                              : std::nullopt);
            }
            BumpUiVersion();   // wake the pump so the next frame reads the new catalog
        },
        /*must_run=*/true);
}

bool AppState::AnswerPermission(const std::string& session_id, const std::string& request_id,
                                v1::PermissionDecision decision,
                                std::vector<std::string> granted_keys, std::string deny_message,
                                bool stop_turn) {
    // A refused send must NOT close the prompt: the server worker is parked
    // on this request, and clearing the pending entry locally would strand it
    // there forever with the answer undelivered (the "blocked UI" failure) --
    // hence kKeepPending (OnSendFailed: a notice, the modal stays up for a
    // retry). Only keys the request offered are answered; the server filters
    // extras too.
    if (!SendOnStream(session_id, "answer", [&](v1::ClientEvent& ev) {
            auto* pr = ev.mutable_permission_response();
            pr->set_request_id(request_id);
            pr->set_decision(decision);
            for (auto& k : granted_keys) pr->add_granted_keys(k);
            pr->set_deny_message(std::move(deny_message));
            pr->set_stop_turn(stop_turn);
            return true;
        }, SendRefusal::kKeepPending)) {
        return false;
    }
    // The server collects every permission for a round before starting any
    // tool, so no tool event or message stop necessarily follows THIS answer:
    // without the re-derive the tab stayed Waiting for the whole tool run.
    ResolvePending(session_id, request_id);
    return true;
}

bool AppState::AnswerConfirmation(const std::string& session_id, const std::string& request_id,
                                  const std::string& chosen_option) {
    // Same refusal rule as AnswerPermission.
    if (!SendOnStream(session_id, "answer", [&](v1::ClientEvent& ev) {
            auto* cr = ev.mutable_confirmation_response();
            cr->set_request_id(request_id);
            cr->set_chosen_option(chosen_option);
            return true;
        }, SendRefusal::kKeepPending)) {
        return false;
    }
    // The worker was parked on THIS answer: nothing else re-derives the tab.
    ResolvePending(session_id, request_id);
    return true;
}

bool AppState::AnswerPluginPrompt(const std::string& session_id, const std::string& request_id,
                                  v1::PromptOutcome outcome, const std::string& answer_json) {
    // Same refusal rule as AnswerPermission.
    if (!SendOnStream(session_id, "answer", [&](v1::ClientEvent& ev) {
            auto* response = ev.mutable_plugin_prompt_response();
            response->set_request_id(request_id);
            response->set_outcome(outcome);
            if (outcome == v1::PROMPT_OUTCOME_ANSWERED) response->set_answer_json(answer_json);
            return true;
        }, SendRefusal::kKeepPending)) {
        return false;
    }
    ResolvePending(session_id, request_id);
    return true;
}

void AppState::SendCommand(const std::string& session_id, const std::string& line) {
    // Refusals are surfaced: a `/`-command silently vanishing reads as
    // "the harness ignored me", indistinguishable from no visible result.
    SendOnStream(session_id, "send", [&](v1::ClientEvent& ev) {
        const auto invocation = SplitCommand(line);
        auto* command = ev.mutable_command();
        // Client-generated, echoed on the CommandResult (the client's one
        // counter, shared with the headless path).
        command->set_request_id(client_->NextCommandRequestId());
        command->set_name(invocation.name);
        for (const auto& value : invocation.positional) {
            command->mutable_args()->add_positional(value);
        }
        command->mutable_args()->set_raw(invocation.raw);
        if (auto state = GetState(session_id)) state->OnCommandSent(command->request_id());
        return true;
    });
}

void AppState::SendSetAgentPreset(const std::string& session_id, const std::string& preset_name) {
    SendOnStream(session_id, "switch agent", [&](v1::ClientEvent& ev) {
        auto* request = ev.mutable_set_agent_preset();
        // The command counter: the answer is a CommandResult like a command's,
        // shown as the tab's notice. Not counted as a command in flight: the
        // turn it rides ahead of keeps the tab busy, and a server that never
        // answers (one too old to know the verb) must not pin the tab.
        request->set_request_id(client_->NextCommandRequestId());
        request->set_name(preset_name);
        return true;
    });
}

void AppState::SendSetModel(const std::string& session_id, const std::string& model_ref) {
    SendOnStream(session_id, "switch model", [&](v1::ClientEvent& ev) {
        auto* request = ev.mutable_set_model();
        request->set_request_id(client_->NextCommandRequestId());   // as SendSetAgentPreset
        request->set_model(model_ref);
        return true;
    });
}

void AppState::SendCancel(const std::string& session_id, bool whatever_runs) {
    SendOnStream(session_id, "cancel", [&](v1::ClientEvent& ev) {
        // The "cancelling…" hint stands until the turn ends (TurnCompleted /
        // Error / session end clear it) -- the send alone would leave the
        // press silent while the server winds down.
        SessionState::CancelAim aim;
        if (auto state = GetState(session_id)) aim = state->RequestCancel();
        if (whatever_runs) aim = {};
        if (!aim.send) return false;
        auto* cancel = ev.mutable_cancel();
        // The turn this tab shows running: one that ends before the cancel
        // lands takes it along, and the turn after it (another client's, on
        // a shared session) is untouched.
        if (aim.turn_id) cancel->set_turn_id(*aim.turn_id);
        // include_queued: the interrupt takes this stream's queued (not yet
        // started) messages with it -- ESC means "stop everything you were
        // going to do", and each dropped turn announces itself
        // (TurnCanceledEvent) so the echoes come off the transcript. Another
        // client's queued turns are not this tab's: the server keeps them.
        cancel->set_include_queued(true);
        return true;
    });
}

void AppState::SendCancelQueuedTurn(const std::string& session_id, std::uint64_t turn_id) {
    SendOnStream(session_id, "cancel the queued message", [&](v1::ClientEvent& ev) {
        ev.mutable_cancel_queued_turn()->set_turn_id(turn_id);
        return true;
    });
}

void AppState::SendCancelQueuedTurnByTab(const std::string& tab_id, std::uint64_t turn_id) {
    if (const auto state = GetStateByTab(tab_id)) {
        SendCancelQueuedTurn(state->SessionId(), turn_id);
    }
}

void AppState::SendSetRunMode(const std::string& session_id, v1::PermissionRunMode mode) {
    // The server applies the change immediately (an atomic flip, like
    // SetPaused) and confirms with a metadata event; until that lands, the
    // requested mode is the tab's desired state -- what the status bar
    // renders with a pending marker and what the next shift+tab advances
    // from. Recorded BEFORE the send, like OnCommandSent: a confirmation
    // read before the send returned found nothing to retire, and the
    // marker set after it stayed pending for good.
    const auto state = GetState(session_id);
    const std::string previous = state ? state->DesiredPermissionMode() : std::string();
    if (state) state->SetDesiredPermissionMode(PermissionModeName(mode));
    if (!SendOnStream(session_id, "switch permission mode", [&](v1::ClientEvent& ev) {
            ev.mutable_set_run_mode()->set_run_mode(mode);
            return true;
        })) {
        // Put back only our own marker: a failure that errored the tab
        // (OnError) dropped every pending one, and the previous value would
        // come back on a stream nothing will confirm it on.
        if (state && state->DesiredPermissionMode() == PermissionModeName(mode)) {
            state->SetDesiredPermissionMode(previous);
        }
    }
}

void AppState::SendSetPaused(const std::string& session_id, bool paused) {
    // The desired state, as for the run mode and recorded before the send
    // for the same reason: the next alt+p toggles from it until the
    // confirming metadata event lands.
    const auto state = GetState(session_id);
    const std::optional<bool> previous = state ? state->DesiredPaused() : std::nullopt;
    if (state) state->SetDesiredPaused(paused);
    if (!SendOnStream(session_id, paused ? "pause" : "resume", [&](v1::ClientEvent& ev) {
            ev.mutable_set_paused()->set_paused(paused);
            return true;
        })) {
        // As SendSetRunMode: only our own marker goes back.
        if (state && state->DesiredPaused() == paused) state->SetDesiredPaused(previous);
    }
}

std::size_t AppState::SendBackgroundTools(const std::string& session_id) {
    const auto state = GetState(session_id);
    const std::size_t running = state ? state->BackgroundableToolsRunning() : 0;
    if (running == 0) return 0;
    // No local state change: each call that moves answers with its own
    // BackgroundTaskEvent{started}, which promotes its row.
    if (!SendOnStream(session_id, "move tool calls to the background", [](v1::ClientEvent& ev) {
            ev.mutable_background_tools();
            return true;
        })) {
        return 0;
    }
    return running;
}

void AppState::SendRewind(const std::string& session_id, std::optional<int64_t> target_seq,
                          bool redo) {
    SendOnStream(session_id, redo ? "redo" : "rewind", [&](v1::ClientEvent& ev) {
        auto* rewind = ev.mutable_rewind();
        if (redo) {
            rewind->set_redo(true);
        } else if (target_seq.has_value()) {
            rewind->set_target_seq(*target_seq);
        } else {
            return false;   // neither a target nor redo: nothing to send
        }
        return true;
    });
}

void AppState::SendStepBack(const std::string& session_id) {
    SendOnStream(session_id, "step back", [](v1::ClientEvent& ev) {
        ev.mutable_rewind()->set_step(true);
        return true;
    });
}

// The /pause // /resume guard. The lookup is TAB-keyed (GetDetails resolves
// the tab's shown member): the state of the session the user is LOOKING at, which is
// what "already paused" means. It used to be fed FocusedSessionId() -- a ULID
// can never equal a "t<n>" tab id, so the lookup always returned a default
// snapshot reading paused=false, making typed /resume on a paused session
// answer "not paused" and never send the unpause (alt+p was unaffected: its
// dispatcher passes the focused TAB id). The wire event itself is SESSION-
// keyed, like every other send.
AppState::PauseToggle AppState::RequestPaused(bool want_paused) {
    const std::string tab_id = FocusedTabId();
    if (tab_id.empty()) return PauseToggle::NoSession;
    const std::string session = FocusedSessionId();
    if (session.empty()) return PauseToggle::NoSession;
    // The state asked for, not only the one confirmed: right after the
    // opposite request (its metadata not back yet) the confirmed state
    // still reads as what the user just asked to leave (alt+p's rule).
    const auto details = GetDetails(tab_id);
    if (details.desired_paused.value_or(details.paused) == want_paused) {
        return want_paused ? PauseToggle::AlreadyPaused : PauseToggle::AlreadyRunning;
    }
    SendSetPaused(session, want_paused);
    if (!want_paused) return PauseToggle::SentResume;
    // What the notice says: a running turn stops at its next tool-call
    // return; with none running there is nothing to stop after. The display
    // state reads Idle between a turn's provider events, so the turn edges
    // count too (not turn_in_flight, which a command in flight also sets).
    const bool running = details.turns_started > details.turns_ended ||
                         details.state == SessionStateKind::Thinking ||
                         details.state == SessionStateKind::Working ||
                         details.state == SessionStateKind::Waiting;
    return running ? PauseToggle::SentPause : PauseToggle::SentPauseIdle;
}

std::optional<int64_t> AppState::FindRewindTargetSeq(const std::string& session_id, int n) {
    const auto state = GetState(session_id);
    if (!state || n <= 0) return std::nullopt;

    // scrollback_page is DESCENDING by seq (newest at index 0, matching what
    // GetMessages returns -- see ApplyScrollbackPage), so a forward scan
    // already walks from the newest message backward.
    //
    // The predicate is the SERVER's IsRewindTarget (agent/transcript_rewinder.cpp
    // -> IsUserTextMessage), mirrored here: role User whose FIRST non-empty
    // TextBlock is not a machine-written notice. Counting bare User rows as
    // well would let /rewind N target an injected subagent completion (User
    // role, tool-result blocks only), and counting the notices a detached
    // task's result or a bounded loop's last round -- each a position the
    // server refuses to rewind to, and one the user never typed. Narrower
    // than the server's on one point: a delivered signal (a schedule firing,
    // another session's message) is a target the server takes, but not a
    // turn the person typed, so "the last N turns" passes over it -- the
    // check echo retirement makes (session_components.cpp RetireEchoes).
    const auto snapshot = state->TakeSnapshot();
    // A trimmed window's front is NOT the true newest message (the sliding
    // window evicts from the newest end once scrollback_max_messages_ is
    // exceeded by older-page loads) -- counting "the last n user turns" off
    // it can name a turn far older than the user asked for, and /rewind
    // enacts whatever target this returns. Refuse rather than guess wrong.
    // So for a stitching hole inside the window: the user rows missing from
    // it are turns the count would step over.
    if (snapshot.scrollback_trimmed || snapshot.scrollback_gap) return std::nullopt;
    int remaining = n;
    for (const auto& stored : *snapshot.scrollback_page) {
        if (stored.message().role() != v1::ROLE_USER) continue;
        bool typed_text = false;
        for (const auto& block : stored.message().content()) {
            if (!block.has_text() || block.text().text().empty()) continue;
            const std::string& text = block.text().text();
            typed_text = !common::IsServerNoticeText(text) &&
                         !common::IsSignalFrame(text);
            break;
        }
        if (!typed_text) continue;
        if (--remaining == 0) return stored.seq();
    }
    return std::nullopt;
}

void AppState::RequestScrollback(const std::string& session_id, bool newest) {
    // Owning copy up front, captured by value into the job: the fetch now
    // runs on the RPC worker thread, well after this call returns, and can
    // outlive a CloseTab that races it (picker delete / tab close mid-fetch)
    // -- the same reasoning the old synchronous body already relied on, just
    // extended across the thread hop.
    const auto state = GetState(session_id);
    if (!state) return;

    std::optional<int64_t> cursor;
    if (!newest) {
        // In-flight latch FIRST: two "load older" presses inside one RPC round
        // trip fetch the same before_seq page, and the second apply used to
        // replace the window with the older page. While one fetch is
        // outstanding the press no-ops (ApplyScrollbackPage's overlap dedupe
        // is the second layer, for fetches that raced the latch).
        if (!state->TryBeginOlderFetch()) return;
        const auto snapshot = state->TakeSnapshot();
        cursor = NextScrollbackCursor(snapshot.last_loaded_seq, snapshot.has_earlier_messages);
        if (!cursor.has_value()) {
            state->EndOlderFetch();   // history exhausted; nothing to ask
            return;
        }
    }

    // The turn live at submit time (Fix: the persisted page covers THIS turn;
    // a newer one that starts before the apply must keep its live text).
    const uint64_t turn_at_submit = state->CurrentTurnSeq();
    // A turn-end refresh coarsely clears the covered turns' live material
    // after the apply (ClearStreamingIfCurrentTurn); a MID-TURN fetch -- a
    // tool round finishing while the turn continues -- must not: its apply's
    // content-matched retirement (ApplyScrollbackPage) is the only safe
    // mechanism there, and the coarse clear of the OLD code was exactly what
    // made a mid-turn submit finalize every live row into its collapsed
    // persisted form while the agent was still working. The turn-end bump's
    // own refresh (OnTurnCompleted) always follows with the coarse clear.
    const bool turn_ended_at_submit = state->CurrentTurnEnded();
    // Delta-fetch cursor: the newest seq the window holds. A newest refresh
    // with a non-empty window asks only for rows past this (an append-only
    // transcript makes seq an exact content address -- no window re-send);
    // -1 (nothing held) falls back to the plain newest page. Captured once;
    // a racing apply only makes some returned rows duplicates, which the
    // apply's merge skips.
    const int64_t delta_cursor = newest ? state->ScrollbackDeltaCursor() : -1;
    // A rewind/redo between submit and apply means this response describes a
    // transcript OnSessionRewound has already trimmed away -- applying it
    // would re-insert the discarded rows. See CurrentRewindEpoch's header
    // comment.
    const uint64_t rewind_epoch_at_submit = state->CurrentRewindEpoch();

    // `this` is captured because BumpUiVersion() is AppState's own private
    // method -- SessionState has no back-reference to bump it, so the
    // original synchronous body called it directly instead. Safe: RunTui
    // joins the worker (StopRpcQueue) before AppState can be destroyed, so
    // no queued job outlives its `this`.
    // must_run: the job resolves the window's load-older latch
    // (opened by TryBeginOlderFetch before this Submit) and the refresh
    // machine's refresh_pending (resolved only by a refresh_seq bump, which
    // only a run produces) -- drop-oldest eviction of this job stranded both
    // forever, so it is protected (rpc_queue.hpp).
    rpc_queue_.Submit([this, state, session_id, newest, cursor, turn_at_submit,
                       turn_ended_at_submit, delta_cursor, rewind_epoch_at_submit] {
        // Delta mode: page forward (after_seq) while the server says more
        // newer rows remain -- a turn-end catch-up after a long absence can
        // exceed one page. Bounded: 50 pages = 5000 rows per job; a longer
        // backlog finishes over subsequent refreshes instead of one
        // unbounded worker occupation.
        const bool delta = newest && delta_cursor >= 0;
        int64_t after = delta_cursor;
        // Whether every page this job asked for actually applied. The turn-end
        // coarse clear below is only sound when the persisted rows replacing
        // the live ones are in the window -- clearing after a failed fetch
        // blanked the turn's live rows until a retry happened to succeed.
        bool applied_all = true;
        bool caught_up = false;   // a delta fetch reached the server's newest
        for (int page = 0; page < kMaxScrollbackPagesPerRefresh; ++page) {
            // Bounded (GetMessagesPage's deadline): a wedged server must not
            // wedge the worker, and every OTHER queued request with it. A
            // quit stops the paging: Stop()'s join waits one page, not 50.
            if (page > 0 && rpc_queue_.Stopping()) {
                applied_all = false;
                break;
            }
            v1::GetMessagesRequest request;
            request.set_session_id(session_id);
            if (cursor.has_value()) {
                request.set_before_seq(*cursor);
            } else if (delta) {
                request.set_after_seq(after);
            }
            request.set_limit(kScrollbackPageSize);
            auto fetched = client_->GetMessagesPage(request);
            const v1::GetMessagesResponse& resp = fetched.response;
            if (const grpc::Status& status = fetched.status; !status.ok()) {
                // Resolve the attempt without applying anything: the fetch that
                // opened the mismatch is still open, so the next frame's
                // maintain() sees fetch_generation != fetched_generation again
                // and retries -- this used to be a dead comment ("the next
                // trigger retries") because the loop-thread caller had already
                // latched the rendered state to the pre-refresh version before
                // this failure was known. The status message rides along: the
                // failure streak's user-visible notice (NoteRefreshFailed) names
                // WHY the transcript stopped moving.
                state->NoteRefreshFailed(status.error_message(), newest);
                applied_all = false;
                break;
            }
            if (state->CurrentRewindEpoch() != rewind_epoch_at_submit) {
                // Superseded by a rewind/redo since this fetch was submitted:
                // OnSessionRewound already produced the authoritative window --
                // applying this stale response would silently undo it (re-insert
                // rows the rewind just cut, or hide the redo's restored ones
                // behind a page keyed to seqs that no longer mean what they did).
                state->DiscardStaleScrollbackPage(newest);
                applied_all = false;
                break;
            }
            // Bumps transcript_version, and refresh_seq for a newest fetch.
            state->ApplyScrollbackPage(resp, /*delta=*/delta, newest);
            if (!delta) break;
            // Continue only while this page came back full (has_more on an
            // after_seq response = more NEWER rows) and non-empty.
            if (resp.messages().empty() || !resp.has_more()) {
                caught_up = true;
                break;
            }
            after = resp.messages().rbegin()->seq();   // ascending: last row is the newest
        }
        if (delta && applied_all && !caught_up) {
            // Stopped at the page bound with newer rows left: not caught up,
            // so no turn-end clear, and the rest is the next refresh's.
            applied_all = false;
            state->NoteFetchNeeded();
        }
        if (newest && turn_ended_at_submit && applied_all) {
            // Turn-end refresh only: coarsely retire the covered turns' live
            // material. A mid-turn fetch (turn_ended_at_submit == false)
            // relies on the apply's content-matched retirement alone -- see
            // the capture site above.
            state->ClearStreamingIfCurrentTurn(turn_at_submit);
        }
        if (!newest) state->EndOlderFetch();
        BumpUiVersion();
    }, /*must_run=*/true);
}

uint64_t AppState::ToolsVersion() const {
    // A hash over (slot, version) pairs, not a plain sum: after a slot goes,
    // the survivors' bumps could walk a sum back to a value the panel cache
    // already holds (same count too), and the cache served a stale panel.
    std::lock_guard lk(mtx_);
    uint64_t h = common::kFnv1a64OffsetBasis;
    const auto mix = [&h](uint64_t v) {
        h = common::Fnv1a64(std::string_view(reinterpret_cast<const char*>(&v), sizeof(v)), h);
    };
    for (const auto& slot : slots_) {
        mix(std::hash<std::string>{}(slot.slot_id));
        mix(slot.state->ToolsVersion());
    }
    return h;
}

std::vector<AppState::TabSnapshot> AppState::GetAllTabs(bool include_tool_output) const {
    std::lock_guard lk(mtx_);
    std::vector<TabSnapshot> out;
    out.reserve(tabs_.size());
    for (const auto& tab : tabs_) {
        const SessionSlot* shown = FindSlotLocked(tab.shown_slot);
        if (shown == nullptr) continue;   // not reachable: a tab's slots live as long as it
        TabSnapshot snap;
        // LIGHT: no scrollback/streaming copies; tool output only when asked.
        const SessionState::Snapshot ss = shown->state->TakeLightSnapshot(include_tool_output);
        snap.tools = ss.tools;
        snap.running_command = ss.running_command;
        snap.tab_id = tab.tab_id;
        snap.view_id = shown->slot_id;
        snap.session_id = shown->session_id;
        snap.has_session = shown->stream != nullptr;
        // "" until the session is named (TabStatus's documented contract):
        // the placeholder an unnamed tab shows is each view's own text, not
        // a name core makes up.
        snap.display_name = ss.display_name;
        snap.state = ss.state;
        snap.cancel_requested = ss.cancel_requested;
        snap.paused = ss.paused;
        snap.watching =
            shown->stream != nullptr && shown->stream->observing() && !shown->state->IsEnded();
        snap.turn_in_flight = ss.turn_in_flight;
        snap.turns_started = ss.turns_started;
        snap.turns_ended = ss.turns_ended;
        snap.last_turn_completed = ss.last_turn_completed;
        snap.model = ss.model;
        snap.agent_preset = ss.agent_preset;
        snap.permission_mode = ss.permission_mode;
        snap.live_view_truncated = ss.live_view_truncated;

        snap.unit_kind = tab.kind;
        snap.unit_id = tab.unit_id;
        snap.popped_out = tab.popped_out;
        snap.members = UnitRowsLocked(tab);
        if (tab.kind == UnitKind::kGroup) {
            snap.unit_title = tab.title;
        } else if (const SessionSlot* root = FindSlotLocked(tab.root_slot); root != nullptr) {
            snap.unit_title = root == shown ? ss.display_name : root->state->DisplayName();
        }
        if (snap.unit_title.empty() && !snap.members.empty() && tab.kind == UnitKind::kSession) {
            snap.unit_title = snap.members.front().title;
        }
        // The glyph merge (docs/EXTENSIBILITY.md 4.2, "Attention sink"): core
        // event derivation is the default source; a plugin raise wins until
        // cleared. '!' stays the only color-independent signal whatever raised
        // it, so both sources render the SAME glyph -- and it is the unit's:
        // a member three levels down waiting on the user marks its tab.
        bool attention = ss.state == SessionStateKind::Waiting ||
                         (plugin_attention_ != nullptr &&
                          plugin_attention_->TabRaised(shown->session_id));
        // A backlog not sent yet is work too, on any of the unit's slots:
        // the state reads Idle until its first message is on the wire.
        snap.unit_busy = ss.turn_in_flight || ss.state == SessionStateKind::Thinking ||
                         ss.state == SessionStateKind::Working ||
                         ss.state == SessionStateKind::Waiting || SlotHasBacklog(*shown) ||
                         tab.selection_checks > 0;
        if (const SessionSlot* root = FindSlotLocked(tab.root_slot); root != nullptr) {
            snap.unit_busy = snap.unit_busy || SlotHasBacklog(*root);
        }
        for (const auto& row : snap.members) {
            // This client's own: whoever started the member, what was queued
            // here goes with the tab.
            if (const SessionSlot* member = FindSlotBySession(row.session_id);
                member != nullptr && SlotHasBacklog(*member)) {
                snap.unit_busy = true;
            }
            // A run its launcher's process started is not this unit's work.
            if (row.run) continue;
            if (row.state == MemberState::kRunning) ++snap.members_running;
            if (IsWaiting(row)) ++snap.members_waiting;
            if (row.failed) ++snap.members_failed;
            snap.unit_busy = snap.unit_busy || IsBusy(row);
            attention = attention || NeedsAttention(row);
            // The cross-session tools panel: every member this client is
            // attached to, not only the shown one.
            if (!row.attached || row.session_id == shown->session_id) continue;
            if (const SessionSlot* member = FindSlotBySession(row.session_id)) {
                const auto tools = member->state->TakeLightSnapshot(include_tool_output).tools;
                snap.tools.insert(snap.tools.end(), tools.begin(), tools.end());
            }
        }
        snap.attention_glyph = attention ? '!' : '\0';
        snap.is_focused = (focused_id_ == tab.tab_id);
        out.push_back(std::move(snap));
    }
    return out;
}

std::vector<AppState::UnitPrompt> AppState::UnitPrompts(const std::string& tab_id) const {
    std::vector<UnitPrompt> out;
    std::lock_guard lk(mtx_);
    const Tab* tab = FindTabLocked(tab_id);
    if (tab == nullptr) return out;
    const SessionSlot* shown = FindSlotLocked(tab->shown_slot);
    const std::string shown_session = shown != nullptr ? shown->session_id : std::string{};
    std::vector<MemberRow> rows = UnitRowsLocked(*tab);
    // The shown member is the tab's whatever the index says of it.
    if (!shown_session.empty() &&
        std::none_of(rows.begin(), rows.end(),
                     [&](const MemberRow& row) { return row.session_id == shown_session; })) {
        MemberRow row;
        row.session_id = shown_session;
        row.title = shown->state->DisplayName();
        rows.push_back(std::move(row));
    }
    for (const auto& row : rows) {
        const SessionSlot* slot = FindSlotBySession(row.session_id);
        if (slot == nullptr) continue;
        auto entries = slot->state->PendingEntries();
        if (entries.empty()) continue;
        const plugins::MemberPath path = MemberPathOf(rows, row.session_id);
        // The stream's metadata first (it follows a switch). Until it lands
        // -- a member's first attach gets its parked question AHEAD of the
        // metadata, out of the backlog the server kept while nobody
        // listened -- the index's word: the watch status that said WAITING,
        // and so attached the member, carried its preset. Neither yet: ""
        // for now, and the modal is rebuilt once it is known (PromptUiKey).
        std::string asker = slot->state->AgentPreset();
        if (asker.empty()) {
            const MemberStatus* member = index_.Find(row.session_id);
            if (member != nullptr) asker = member->agent_preset;
        }
        for (auto& entry : entries) {
            UnitPrompt prompt;
            prompt.session_id = row.session_id;
            prompt.asker = asker;
            prompt.path = path;
            prompt.shown = row.session_id == shown_session;
            prompt.arrival = entry.arrival;
            prompt.request = std::move(entry.request);
            out.push_back(std::move(prompt));
        }
    }
    std::sort(out.begin(), out.end(), [](const UnitPrompt& a, const UnitPrompt& b) {
        return a.arrival < b.arrival;
    });
    return out;
}

SessionState::Snapshot AppState::GetDetails(const std::string& tab_id) const {
    // The DEEP snapshot for ONE member (track R's focused-tab pump redesign):
    // the frame renders the focused tab's shown member only, so deep-copying
    // every tab per frame -- under each tab's lock -- was pure waste. Keyed
    // by tab or view id: the focused handle may be a sessionless tab (whose
    // session_id is still "").
    std::lock_guard lk(mtx_);
    if (const SessionSlot* slot = SlotForLocked(tab_id)) return slot->state->TakeSnapshot();
    return SessionState::Snapshot{};
}

std::string AppState::FocusedSessionId() const {
    std::lock_guard lk(mtx_);
    const SessionSlot* slot = SlotForLocked(focused_id_);
    return slot != nullptr ? slot->session_id : std::string{};
}

AppState::TabSelection AppState::SelectionFor(const std::string& tab_id) const {
    std::lock_guard lk(mtx_);
    TabSelection out;
    const SessionSlot* slot = SlotForLocked(tab_id);
    if (slot == nullptr) return out;
    out.exists = true;
    out.sessioned = !slot->session_id.empty();
    out.project_root = slot->pending_create.project_root;
    out.agent_default = slot->state->DesiredAgentIsDefault();
    out.agent = slot->state->DesiredAgentPreset();
    if (out.agent.empty() && !out.agent_default) out.agent = slot->pending_create.agent_preset;
    out.model_default = slot->state->DesiredModelIsDefault();
    out.model = slot->state->DesiredModel();
    if (out.model.empty() && !out.model_default) out.model = slot->pending_create.model;
    return out;
}

AppState::CommandScope AppState::FocusedCommandScope() const {
    std::lock_guard lk(mtx_);
    const SessionSlot* slot = SlotForLocked(focused_id_);
    if (slot == nullptr) return {};
    if (!slot->session_id.empty()) return {slot->session_id, {}};
    return {{}, slot->pending_create.project_root};
}

std::string AppState::FocusedTabId() const {
    std::lock_guard lk(mtx_);
    return focused_id_;
}

std::string AppState::FocusedViewId() const {
    std::lock_guard lk(mtx_);
    const Tab* tab = FindTabLocked(focused_id_);
    return tab != nullptr ? tab->shown_slot : std::string{};
}

std::string AppState::ViewOf(const std::string& tab_id) const {
    std::lock_guard lk(mtx_);
    const Tab* tab = FindTabLocked(tab_id);
    return tab != nullptr ? tab->shown_slot : std::string{};
}

bool AppState::FocusedTabHasRunningTool() const {
    // GetStateByTab takes mtx_ itself: resolve the tab id first, then release
    // before that lookup, same ordering FocusedTabId's callers already use.
    const std::string tab_id = FocusedTabId();
    if (tab_id.empty()) return false;
    const auto state = GetStateByTab(tab_id);
    return state && state->HasRunningTool();
}

std::optional<std::chrono::milliseconds> AppState::FocusedTabFastestRunningToolElapsedMs() const {
    const std::string tab_id = FocusedTabId();
    if (tab_id.empty()) return std::nullopt;
    const auto state = GetStateByTab(tab_id);
    if (!state) return std::nullopt;
    return state->FastestRunningToolElapsedMs();
}

bool AppState::AnyTabBusy() const {
    // Copy the state pointers under mtx_, query them after releasing it, as
    // FocusedTabHasRunningTool does: a per-frame poll keeps every state's
    // lock out from under the app lock (the order itself is mtx_ first).
    std::vector<std::shared_ptr<SessionState>> states;
    {
        std::lock_guard lk(mtx_);
        states.reserve(slots_.size());
        for (const auto& slot : slots_) states.push_back(slot.state);
    }
    for (const auto& state : states) {
        if (state && state->IsBusy()) return true;
    }
    return false;
}

void AppState::CloseAllTabs() {
    // Latch BEFORE anything else -- before the slots snapshot and the drain:
    // a connect landing after the snapshot but before the clear is exactly
    // the attach-we-never-detach race, and the latch is what makes
    // ConnectSlot refuse it (see there).
    shutting_down_.store(true, std::memory_order_release);
    std::vector<std::shared_ptr<SessionClient::Stream>> to_close;
    std::vector<UnitWatch> watches;
    {
        std::lock_guard lk(mtx_);
        // A sessionless slot (no message sent yet) has a null stream.
        for (auto& slot : slots_) {
            if (slot.stream) to_close.push_back(slot.stream);
        }
        for (auto& stream : refused_streams_) to_close.push_back(std::move(stream));
        refused_streams_.clear();
        slots_.clear();
        tabs_.clear();
        focused_id_.clear();
        for (auto& [key, watch] : watches_) watches.push_back(std::move(watch));
        watches_.clear();
    }
    // Outside the lock: Close() drains and joins the stream's threads.
    for (auto& stream : to_close) stream->Close();
    // Joined here, not on the closer: this is the destructor's net, and the
    // closer may already be stopped.
    for (auto& watch : watches) watch.cancel->Cancel();
    for (auto& watch : watches) {
        if (watch.thread.joinable()) watch.thread.join();
    }
}

std::vector<std::string> AppState::SendBacklogsBeforeDetach() {
    BeginQuit();
    // The slots with something typed and no stream to send it on. A slot
    // that has a stream drained its backlog on the worker StopRpcQueue
    // joined; one still `ensuring` belongs to a blocking opener that drains
    // it itself.
    std::vector<std::string> waiting;
    {
        std::lock_guard lk(mtx_);
        for (const auto& slot : slots_) {
            if (slot.stream == nullptr && !slot.ensuring && !slot.pending.empty()) {
                waiting.push_back(slot.slot_id);
            }
        }
    }
    // Concurrently, like DetachConcurrently: quit waits for the slowest
    // connect, not their sum. A failure records itself (quit_failures_).
    const auto connect = [this](const std::string& slot_id) {
        // Contained like an RPC-queue job: a throw on a thread of its own
        // would end the process, inline it would escape Shutdown.
        try {
            (void)ConnectSlot(slot_id, /*for_queued=*/true);
        } catch (const std::exception& error) {
            common::DefaultLogger().warn("sending a backlog at quit threw: {}", error.what());
        } catch (...) {
            common::DefaultLogger().warn("sending a backlog at quit threw");
        }
    };
    std::vector<std::thread> workers;
    workers.reserve(waiting.size());
    for (const auto& slot_id : waiting) {
        try {
            workers.emplace_back(connect, slot_id);
        } catch (const std::system_error&) {
            connect(slot_id);
        }
    }
    for (auto& worker : workers) worker.join();
    std::lock_guard lk(mtx_);
    return std::exchange(quit_failures_, {});
}

void AppState::DetachAllTabs() {
    // S5.4: quit's teardown. Same shape as CloseAllTabs() -- copy the streams
    // out from under the lock, then act on the copies -- but Detach() instead
    // of Close(): every session this client was attached to keeps running
    // server-side (any turn in flight completes unattended), rather than
    // being torn down just because the terminal closed.
    //
    // Latch FIRST (before the slots snapshot): a connect landing after the
    // snapshot would open a stream no teardown will ever detach -- see
    // ConnectSlot. Connects racing BEFORE the latch are still drained by the
    // slots copy below (they are already in slots_).
    shutting_down_.store(true, std::memory_order_release);
    std::vector<std::shared_ptr<SessionClient::Stream>> to_detach;
    std::vector<std::shared_ptr<SessionClient::Stream>> refused;
    std::vector<UnitWatch> watches;
    {
        std::lock_guard lk(mtx_);
        // Same null guard as CloseAllTabs(): a sessionless slot has no stream.
        for (auto& slot : slots_) {
            if (slot.stream) to_detach.push_back(slot.stream);
        }
        refused.swap(refused_streams_);
        slots_.clear();
        tabs_.clear();
        focused_id_.clear();
        for (auto& [key, watch] : watches_) watches.push_back(std::move(watch));
        watches_.clear();
    }
    for (auto& watch : watches) watch.cancel->Cancel();
    for (auto& stream : refused) stream->Close();   // refused already: nothing to detach
    DetachConcurrently(to_detach, EndSessionMode::kDetach);
    for (auto& watch : watches) {
        if (watch.thread.joinable()) watch.thread.join();
    }
}

bool AppState::SendOnStream(const std::string& session_id, const std::string& what,
                            const std::function<bool(v1::ClientEvent&)>& fill,
                            SendRefusal refusal) {
    // Every outcome can change what the frame shows (a notice, a hint, a
    // closed modal): one bump, after the change.
    const UiVersionBumpOnExit bump{*this};
    auto stream = GetStream(session_id);
    if (!stream) {
        // A slot with no stream (a refused resume, a stored member) must say
        // why nothing happened -- a silent return reads as "ignored".
        if (auto state = GetState(session_id)) {
            bool reconnecting = false;
            {
                std::lock_guard lk(mtx_);
                const SessionSlot* slot = FindSlotBySession(session_id);
                reconnecting = slot != nullptr && slot->reconnect.active;
            }
            if (reconnecting) {
                // Said in passing, and nothing else: the tab's state and its
                // standing notice are the reconnect's.
                state->OnNotice("cannot " + what + ": reconnecting to the server");
                return false;
            }
            // The refusal's rule, as for a refused Send below: an answer
            // keeps its prompt up to retry.
            const std::string message = "cannot " + what + ": this session is not attached";
            if (refusal == SendRefusal::kKeepPending) {
                state->OnSendFailed(message);
            } else {
                state->OnError(message);
            }
        }
        return false;
    }
    if (RefuseIfEnded(session_id, what.c_str())) return false;
    v1::ClientEvent ev;
    ev.set_session_id(session_id);
    if (!fill(ev)) return false;
    // A refused send: the bounded send queue is full (the server stopped
    // reading) or the stream is dead. Surfaced, never swallowed.
    if (!stream->Send(ev)) {
        if (auto state = GetState(session_id)) {
            const std::string message = "cannot " + what + ": the stream is closing or stalled";
            if (refusal == SendRefusal::kKeepPending) {
                state->OnSendFailed(message);
            } else {
                state->OnError(message);
            }
        }
        return false;
    }
    return true;
}

void AppState::ResolvePending(const std::string& session_id, const std::string& request_id) {
    if (auto state = GetState(session_id)) {
        state->ClearPendingFor(request_id);
        state->OnPendingResolved();
    }
}

bool AppState::RefuseIfEnded(const std::string& session_id, const char* verb) {
    const auto state = GetState(session_id);
    if (!state || !state->IsEnded()) return false;
    // Said, and nothing else: OnError would move the ended tab off Done to
    // Error, reading as a failure a retry could fix.
    state->OnSendFailed(std::string("cannot ") + verb + ": this session has ended");
    BumpUiVersion();
    return true;
}

std::shared_ptr<SessionClient::Stream> AppState::GetStream(const std::string& session_id) {
    std::lock_guard lk(mtx_);
    const SessionSlot* slot = FindSlotBySession(session_id);
    return slot != nullptr ? slot->stream : nullptr;   // copy the shared_ptr, hold no state lock
}

std::shared_ptr<SessionState> AppState::GetState(const std::string& session_id) const {
    std::lock_guard lk(mtx_);
    const SessionSlot* slot = FindSlotBySession(session_id);
    // Owning copy: survives a close or sweep erasing the slot.
    return slot != nullptr ? slot->state : nullptr;
}

std::shared_ptr<SessionState> AppState::GetStateByTab(const std::string& tab_id) const {
    std::lock_guard lk(mtx_);
    const SessionSlot* slot = SlotForLocked(tab_id);
    return slot != nullptr ? slot->state : nullptr;
}

}  // namespace minimal::client
