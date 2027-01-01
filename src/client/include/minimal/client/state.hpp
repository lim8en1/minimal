#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <atomic>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "minimal/v1/common.pb.h"
#include "minimal/v1/session_service.pb.h"
#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/rpc_queue.hpp"
#include "minimal/client/session_components.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/common/units.hpp"
#include "minimal/client/rpc_policy.hpp"
#include "minimal/client/unit_index.hpp"

namespace minimal::client::plugins {
class AttentionState;
}  // namespace minimal::client::plugins

namespace minimal::client {

// ============================================================================
// Per-session state (one SessionState per session slot: a session shown or
// attached, whichever tabs show it). Thread-safe; updated by the reader
// callback and read by a snapshot every frame.
// ============================================================================

class SessionState {
public:
    explicit SessionState(std::string session_id, std::string name = "");

    // Memory bounds (track R2): kDefaultScrollbackWindowMaxMessages and
    // kDefaultToolOutputBufferBytes (client/session_state_policy.hpp) until AppState applies
    // ui.json's values, right after construction, before any event arrives.
    // Streaming caps: kLiveTextCapBytes, kMaxLiveSegments -- on overflow the
    // truncation latch stands and the status bar's {activity} segment says
    // "earlier rows hidden", never a synthetic row. After
    // kScrollbackFailureNoticeAfter consecutive refresh failures the tab shows
    // an error notice, so a stuck transcript is not a silent one.
    void SetBounds(int scrollback_max_messages, int tool_output_buffer_bytes);

    // Renderable copy taken under a short lock held minimally (no blocking I/O).
    struct Snapshot {
        std::string session_id;
        std::string display_name;
        SessionStateKind state = SessionStateKind::Idle;

        // Scrollback window (keyset-paged). Most recent N messages, descending.
        // SHARED with the window, copy-on-write: snapshots taken between
        // applies (one per wire event, on the maintenance pass) share its one
        // buffer instead of deep-copying up to scrollback_max_messages_
        // messages per event -- per-delta copies during a busy turn were the
        // render freeze -- and a page a snapshot holds never changes under
        // it (the window copies its rows before a change while one does).
        // Never null: a default snapshot (an unknown tab's) shares one empty
        // page.
        std::shared_ptr<const std::vector<v1::StoredMessage>> scrollback_page = EmptyPage();
        // Context compactions known for this session (from scrollback pages
        // and live CompactionEvents), ascending by at_seq. Shared,
        // copy-on-change like scrollback_page; never null. The chat view
        // renders each after the message at its at_seq.
        std::shared_ptr<const std::vector<v1::CompactionEvent>> compactions = EmptyCompactions();
        bool has_earlier_messages = false;   // paging back will yield more
        int64_t last_loaded_seq = -1;        // cursor for the next "load older"

        // The turns the user submitted that have not yet landed as persisted
        // rows, in submit order (FIFO -- the server queue is FIFO too and
        // each entry produces exactly one text-bearing user row when its
        // turn pops). Mid-turn submits are QUEUED server-side and their seed
        // row persists only at pop, so without this echo a submitted message
        // did not render until the turn ENDED, after the assistant's
        // streaming reply. Rendered by the chat view ahead of the streaming
        // block, one queued row each; an entry retires when a page apply
        // pairs its persisted row with it (in order, past the oldest
        // baseline), when its queued turn is cancelled, or on error/session
        // end. `turn_id` is 0 until the server's TurnQueuedEvent assigns the
        // id a per-message cancel addresses.
        std::vector<PendingUserMessage> pending_user_messages;
        // Convenience for consumers that only test "is anything pending" or
        // show one line: the OLDEST pending entry's text.
        std::string pending_user_text;

        // Whether the live turn has TEXT -- the only thing the flat
        // accumulated text was ever good for on the snapshot path. Thinking
        // and tool segments do not count: "is anything live" is
        // live_segments' emptiness (frame_renderer.cpp's fresh-session check
        // reads both). The flat text itself stopped being copied
        // into every deep snapshot: it duplicates live_segments' text (track
        // C4), it changed on every delta, and the per-event deep copy of a
        // growing stream was pure churn. The internal flat accumulation
        // (AppendStreamingText's block joins, the retirement matching) still
        // lives in SessionState; tests read it via FlatStreamingText().
        bool has_streaming_text = false;
        // No block is streaming now: between blocks, or the turn is over.
        bool is_streaming_finalized = false;
        // This turn's live content in arrival order (LiveTurnSegment above).
        // Empty exactly when has_streaming_text is false AND no tool/thinking
        // segment is live (same clear sites: ClearStreaming, OnResyncRequired).
        // Each segment's text rides its copy-on-publish `text_view` (see the
        // struct) -- NOT a per-event deep copy.
        std::vector<LiveTurnSegment> live_segments;

        // Pending modals
        std::optional<PendingPermission> pending_permission;
        std::optional<PendingConfirmation> pending_confirmation;
        std::optional<PendingPluginPrompt> pending_prompt;

        // Active tools in gate order (the order the model asked for them);
        // several may be RUNNING at once (parallel dispatch, width 4 by
        // default) and finish in completion order, not this order.
        std::vector<ToolExecutionState> tools;

        // A /-command's own work (commands-md source scripts), reported while
        // the command runs (ToolExecutionEvent.command_request_id): the same
        // row shape as a tool call, but never turn content -- kept apart from
        // `tools` and the live segments, dropped by the command's OK or
        // CANCELLED result, a failed one's kept until the next submit.
        // Full snapshot only, output included.
        std::vector<ToolExecutionState> command_runs;
        // The first RUNNING command row's name ("" = none) -- the light
        // snapshot's share of command_runs, for the status bar.
        std::string running_command;

        // The status bar's context size: what the model received in the most
        // recent request (input + cache read + cache creation), never a sum
        // across requests. Cumulative totals -- across turns, in $ -- are
        // NOT tracked here; that's the bundled cost-tracker server plugin's
        // job, consumed by a paired client plugin.
        int64_t context_tokens = 0;
        // True when context_tokens came from the server's token counter
        // (a proxy that reports no usage, or a compaction's after-figure)
        // rather than a backend count: shown as such ("~") until a backend
        // report replaces the figure. After a fold nothing counted,
        // context_tokens is 0 (no size) with this still set.
        bool tokens_estimated = false;

        // Bumped whenever the persisted transcript changed in a way the chat
        // view should re-fetch (new scrollback page applied, turn completed).
        // The view compares its cached value to decide a refresh; no timer.
        uint64_t transcript_version = 0;

        // Bumped only by events that mean "the server has persisted rows the
        // window does not hold yet" (a tool round finished, the turn
        // completed, a resync, a rewind, a compaction) -- NOT by a page
        // apply. The refresh state machine (scrollback_refresh.hpp) keys on
        // THIS rather than on transcript_version: an apply bumps
        // transcript_version to re-render, and when "fetch needed" and
        // "re-render" shared one counter, a fetch that resolved after a newer
        // trigger marked that trigger handled too -- the turn-end fetch never
        // ran and the final round's tool rows vanished until restart.
        uint64_t fetch_generation = 0;

        // SessionState's rewind epoch (CurrentRewindEpoch): a rewind/redo
        // moved the transcript under the window, and later appends REUSE the
        // cut seqs -- anything a view cached by seq is stale when this moves.
        uint64_t rewind_epoch = 0;

        // True when older-page loads evicted pages from the window's NEWEST
        // end to hold the cap: the top of the window is no longer the live
        // newest message, so the view renders a boundary marker instead of a
        // silent gap. Cleared by the newest-slice refresh at turn end.
        bool scrollback_trimmed = false;

        // True when an older-page apply could not be stitched contiguously
        // onto the window (a server-side hole between the fetched rows and
        // what we already held -- e.g. rows deleted or lost across a rewind):
        // there are seq values missing INSIDE the window, which no boundary
        // marker at either end can account for. The view can render a gap
        // marker for it the way it does scrollback_trimmed. Cleared by the
        // newest-slice refresh (the same reset scrollback_trimmed gets).
        bool scrollback_gap = false;

        // Increments once per streaming turn (new stream start). The frame's
        // maintain pass keys stream recreation on this instead of the old
        // buffer-size heuristic, which could splice two rapid turns.
        uint64_t turn_seq = 0;

        // The latest /-command outcome, for the transient notice line, or a
        // client-side error (a refused send, a dead stream, a failed resume).
        // NEVER a chat row (EXTENSIBILITY §4.4) — that is a type-level
        // property of CommandNotice, not a rendering choice made here. The
        // display/view_hint fields carry the E5 CommandDisplay refinement.
        std::optional<CommandNotice> latest_notice;

        // Monotonic per-session id for latest_notice: the VIEW side-effects
        // (open the picker, show a plugin modal) are performed ONCE per notice
        // by the frame's maintain pass, keyed on this — never from Render(),
        // which runs every frame and must stay side-effect-free for view
        // routing.
        uint64_t notice_seq = 0;

        // The newest PERSISTENT notice (CommandNotice::persistent), held
        // until DismissPersistentNotice -- latest_notice's countdown and
        // clears do not reach it. Rendered with a close control; the
        // latest_notice copy of the same notice is not drawn twice.
        std::optional<CommandNotice> persistent_notice;

        // The user asked to interrupt the in-flight turn and the turn has not
        // ended yet (TurnCompleted / Error / session end all clear it). The
        // status bar renders the focused session as "cancelling…" while this
        // stands, so the press is never silent.
        bool cancel_requested = false;

        // The live view dropped older segments of the current turn (the
        // kMaxLiveSegments count cap latched the live buffer's truncation flag): the
        // status bar's {activity} suffix reports it until the turn-end
        // refresh retires the covered segments. Chrome-only signal -- no
        // synthetic segment exists in the stream.
        bool live_view_truncated = false;

        // A turn is (or may be) running on this session, from the CLIENT's
        // point of view: armed by OnChatSubmitted and by the first delta of a
        // new turn (injected turns -- a subagent completion -- never go
        // through OnChatSubmitted), cleared by the same terminal events as
        // cancel_requested. This is the interrupt probe's signal, NOT a
        // display state: the derived `state` deliberately reads Idle in the
        // windows between message stops and the next provider event
        // (MaybeGoIdleLocked), during which a turn can still be alive --
        // treating that Idle as "nothing to cancel" made ESC dead and
        // ctrl+c lethal (idle-quit) for exactly as long as the provider
        // stayed silent. Also true while a /-command this tab sent awaits
        // its result (OnCommandSent), and a resync sets it to the server's
        // word -- so it can stand on an idle session.
        bool turn_in_flight = false;
        // Turns begun / ended since the tab opened (the TURN edges behind
        // turn_in_flight -- a command in flight moves neither), and how the
        // last one ended:
        // completed (a TurnCompletedEvent, any stop reason) or not (an error,
        // the session ending). What plugin observers' turn events derive from:
        // two counters cannot miss a turn that started and ended between two
        // frames the way sampling turn_in_flight could.
        std::uint64_t turns_started = 0;
        std::uint64_t turns_ended = 0;
        bool last_turn_completed = true;
        // The newest turn ended STOP_REASON_CANCELLED; cleared when the next
        // starts. Its partial reply is persisted like a finished one, so
        // only this tells the two apart.
        bool last_turn_cancelled = false;

        // --- Session metadata (the E5 emission, one per attach + on change) ---
        // The wire source for the status bar's {model} {agent}
        // {permission_mode} segments and the `max` half of {tokens}. Empty/0 =
        // unknown; the segment renders nothing, per the unknown-segment rule.
        // model/agent_preset are the EFFECTIVE values (wire truth);
        // desired_* below are the client-chosen ones still awaiting
        // convergence.
        std::string model;
        std::string agent_preset;
        std::string permission_mode;
        int64_t context_window_tokens = 0;
        // The pause state (SetPausedEvent -> SessionMetadataEvent.paused, set
        // on EVERY metadata emission -- a bool has no "absent" wire encoding,
        // so the server fills it in on the partial renames too). The status
        // bar's paused segment renders from this.
        bool paused = false;
        // The session's retention class (SessionMetadataEvent): "" until
        // announced (retention_seconds then means nothing); seconds -1 = kept
        // forever, 0 = purged when it ends. retention_unknown: the class names
        // none the server defines, so the server keeps the session.
        std::string retention_class;
        std::int64_t retention_seconds = -1;
        bool retention_unknown = false;

        // The tab's DESIRED agent/model (SetDesired*), when it differs from
        // the effective metadata above the status bar shows THIS (the fresh
        // value, the user's last word) with a pending marker until the
        // confirming metadata event lands. Empty = no desired state / equal
        // to effective.
        std::string desired_model;
        std::string desired_agent_preset;
        // Same desired-state pattern for the run mode (shift+tab): the mode
        // the client asked for that has not yet been confirmed by the
        // server's metadata event (the server applies it immediately -- an
        // atomic flip -- but the confirming event still arrives on a later
        // read). The status bar shows it with the pending marker and the
        // shift+tab cycle advances from it, so two rapid presses walk the
        // cycle instead of repeating it. Empty = none pending / equal to
        // effective.
        std::string desired_permission_mode;
        // The pause state the client asked for (alt+p, /pause) that the
        // server's metadata has not confirmed yet: the next alt+p toggles
        // from it, so two quick presses send pause then resume rather than
        // the same state twice. nullopt = none pending.
        std::optional<bool> desired_paused;

        // True when the LAST turn ended (TurnCompleted / Error) and no new
        // turn has begun. The frame's maintain pass fetches the newest
        // scrollback slice only on a turn boundary: streaming_text stays
        // non-empty until the refresh itself swaps it for persisted rows,
        // so "text empty" cannot tell "turn over" from "mid-turn" -- this
        // flag can.
        bool turn_ended = false;

        // Bumped by every RESOLVED async newest-slice refresh attempt (success
        // OR failure) -- see AppState::RequestScrollback / rpc_queue.hpp.
        // Load-older pages and rewinds do not move it: they are not the fetch
        // the frame's refresh latch waits on. A
        // successful apply also bumps transcript_version, but a FAILED fetch
        // does not touch it at all -- so a frame that only watched
        // transcript_version to learn "my outstanding request resolved"
        // could never distinguish "still waiting" from "it failed, stop
        // waiting and let the next mismatch retry", and would latch on a
        // failure forever (the bug this counter exists to fix: T2's "the
        // next trigger retries" comment used to be false).
        uint64_t refresh_seq = 0;

        // The outcome of the refresh attempt that bumped refresh_seq: a
        // resolved SUCCESSFUL fetch means what is rendered can be marked
        // current even when the page applied no new rows (an empty page
        // moves no version -- retrying it every frame was a 20 Hz GetMessages
        // loop). A resolved FAILED attempt leaves the version mismatch in
        // place so the next frame retries.
        bool refresh_succeeded = false;

    private:
        // The shared empties the defaults hand out: a refcount bump, not an
        // allocation per snapshot.
        static std::shared_ptr<const std::vector<v1::StoredMessage>> EmptyPage() {
            static const auto kEmpty = std::make_shared<const std::vector<v1::StoredMessage>>();
            return kEmpty;
        }
        static std::shared_ptr<const std::vector<v1::CompactionEvent>> EmptyCompactions() {
            static const auto kEmpty = std::make_shared<const std::vector<v1::CompactionEvent>>();
            return kEmpty;
        }
    };

    Snapshot TakeSnapshot();

    // LIGHT variant for the per-frame tab list (track R: the focused-tab pump
    // redesign): everything the tab bar and the CROSS-SESSION tools panel
    // render, WITHOUT the heavy copies. GetAllTabs() calls this per tab per
    // frame; the deep TakeSnapshot() runs for the FOCUSED tab only.
    //
    // What it carries: the identity, state and status fields (name, model,
    // preset, permission mode, tokens, turn counters, retention, the running
    // command) and the tool rows; the page and compactions as the deep one
    // shares them (a refcount bump). What it leaves at the defaults, not to be
    // read from it: the echoes and paging cursor, the live turn
    // (has_streaming_text, live_segments, turn_seq), the pending modals, the
    // command runs, the notices and the version/refresh counters.
    //
    // `include_tool_output`: the running-tools panel's live stdout tail is
    // the only consumer of ToolExecutionState::buffered_output (up to
    // tool_output_buffer_bytes_ (64 KiB default) of live stdout per tool).
    // Since the buffer became a copy-on-publish shared pointer (see the
    // struct), a fetch is cheap either way -- but false (the default) still
    // carries NO view (null), keeping the "only a caller that is actually
    // about to render the panel's live tail publishes output" rule explicit;
    // true hands out the current published view, one refcount bump per tool.
    Snapshot TakeLightSnapshot(bool include_tool_output = false);

    // The session's id ("" until SetSessionId) without a full snapshot --
    // what tab-keyed senders resolve at call time.
    std::string SessionId() const;

    // --- Session lifecycle ---
    void OnSessionCreated(std::string name);
    // Names the tab only while it has no name yet, atomically (one lock) and
    // without touching the derived state -- the subagent-spawn seed. The old
    // check-snapshot-then-OnSessionCreated pair raced the child's own reader
    // thread, and OnSessionCreated's state_ = Idle could knock a child that
    // had just started working back to Idle.
    void SeedDisplayNameIfUnset(std::string name);
    void OnSessionMetadata(const v1::SessionMetadataEvent& metadata);

    // Sessionless-tab support. A tab's SessionState is constructed before its
    // session exists (session_id "" and no metadata), so ConnectSlot tells
    // the state its id once the create resolves. The /agent //model desired
    // state (SetDesired* below) seeds the status-bar fields directly -- the
    // wire metadata event only arrives once a session exists.
    void SetSessionId(std::string session_id);
    void SetDesiredModel(std::string model_ref, bool is_default = false);
    void SetDesiredAgentPreset(std::string preset_name, bool is_default = false);
    void SetDesiredPermissionMode(std::string mode);
    void SetDesiredPaused(std::optional<bool> paused);

    // The tab's desired agent/model (unresolved refs, client-chosen; empty =
    // none). Read by ConnectSlot (create-options overlay) under the state's
    // own mutex.
    std::string DesiredModel() const;
    // The desired model is "the default" (the picker's default row, `/model
    // default`): the session's own choice is to be CLEARED, not pinned.
    // DesiredModel() is then the default's ref when known (for display and
    // convergence), or empty.
    bool DesiredModelIsDefault() const;
    std::string DesiredAgentPreset() const;
    // The desired agent is "the default" (the agents view's default row,
    // `/agent default`): a session is created on the server's default
    // preset, whatever it is then. DesiredAgentPreset() is the default's
    // name when known (for display and convergence), or empty.
    bool DesiredAgentIsDefault() const;
    std::string DesiredPermissionMode() const;
    std::optional<bool> DesiredPaused() const;

    // The switches that would converge the session's EFFECTIVE agent/model
    // to the desired state right now -- the wire's core SetAgentPreset /
    // SetModel verbs, sent in this order (agent first, so the user's model
    // survives the switch -- the server's precedence rule). Both unset when
    // converged. Divergence is measured against the wire metadata's
    // effective values: while none have arrived yet (fresh create, metadata
    // in flight) nothing is sent -- the create already carried the desired
    // state, and a later diff self-corrects. Idempotent: a redundant switch
    // of an already-equal value is a server-side no-op, so a second turn
    // fired before the confirming metadata event re-sending it is harmless.
    struct Convergence {
        std::optional<std::string> agent_preset;   // the preset to switch to
        // "<provider>/<model>", or "" for back to the default model.
        std::optional<std::string> model;
        bool empty() const { return !agent_preset && !model; }
    };
    Convergence PendingConvergence() const;

    // --- Streaming response ---
    void AppendStreamingText(std::string_view text);
    // Thinking deltas, the mirror of AppendStreamingText for the model's
    // thinking blocks: same cap-and-truncate budget, same turn arming, a
    // dedicated flat accumulation AND its own Thinking LiveTurnSegment, so
    // reasoning renders in arrival order among text and tool segments
    // (typically as the turn's opening block) rather than as one
    // out-of-position lump.
    void AppendStreamingThinking(std::string_view text);
    void FinalizeStreamingText();

    // --- Turn boundaries (ToolExecution / TextDelta set Working/Thinking; these clear it) ---
    void OnTurnCompleted(const v1::TurnCompletedEvent& evt);
    void OnError(const std::string& error_message);
    // The stream died on the transport and the tab reconnects on its own
    // (AppState::ReconnectSlots): what OnError ends -- the turn, the running
    // rows, the prompts (a re-attach replays the open ones as new arrivals)
    // -- and the tab reads Error until it is back; `message` is a persistent
    // notice, not in the error color: nothing has failed for good yet.
    void OnConnectionLost(const std::string& message);
    // A reconnect attempt failed and another follows: `message` replaces the
    // persistent notice.
    void OnReconnecting(const std::string& message);
    // The slot's new stream is up: the persistent notice goes, `message` is a
    // transient one, and the state starts over from the store and the
    // server's word -- the transcript refetched, as a --resume reads it
    // (OnResyncRequired without a snapshot; an observer attach's own resync,
    // with one, follows on the stream).
    void OnReconnected(const std::string& message);
    // A server ErrorEvent. During a turn the server has confirmed running
    // (TurnStartedEvent), an error does not end it -- a refused steering
    // message, a rejected rewind, a tool source that failed to start all
    // leave the turn running, and only its TurnCompletedEvent ends it. The
    // message is surfaced at once; the tab reads Error at that turn's end
    // when the turn failed. Outside one, the same as OnError.
    void OnServerError(const std::string& error_message);
    // A local send failure for an in-flight answer (Answer*'s stream->Send()
    // returned false: the stream is closing or its bounded queue is
    // stalled) -- NOT the same as OnError's "the session is dead" meaning.
    // Surfaces the failure as a transient notice only; touches no pending_*
    // field and no state_/turn bookkeeping, so the modal the user was trying
    // to answer (and needs to retry) stays exactly as it was. A real
    // disconnect surfaces separately, through the reader thread's own
    // on_closed_/OnError path.
    void OnSendFailed(const std::string& error_message);
    // A NoticeEvent: information on the notice line, nothing else. Unlike
    // OnError it ends no turn and leaves the session's state alone.
    void OnNotice(const std::string& message);
    // A NoticeEvent carrying ProviderRetry: the same notice, and what the
    // failed attempt streamed is discarded -- the retried reply replaces it
    // rather than appending onto it.
    void OnRetryNotice(const std::string& message);

    // Mid-turn usage (message_start/message_delta). Keeps {tokens} live
    // during a turn; OnTurnCompleted's final tally replaces it when that
    // tally carries any context, and leaves it alone when it does not (a
    // failed turn's zero usage).
    void OnUsage(const v1::UsageEvent& evt);

    // /-command outcome. Stored as a transient notice for the notice line;
    // never enters the chat rows. Also retires the invocation's request_id
    // from the in-flight set (OnCommandSent).
    void OnCommandResult(const v1::CommandResult& evt);

    // A /-command was sent on this session's stream and has not answered
    // yet. While any is outstanding the tab counts as interruptible
    // (Snapshot::turn_in_flight): a markdown command's generators run on the
    // session worker BEFORE its turn exists, and ESC must reach the server's
    // Cancel -- which stops them -- instead of reading the tab as idle.
    void OnCommandSent(const std::string& request_id);

    // Drops the notice line immediately, if one is showing -- a no-op
    // otherwise (still bumps nothing when there is nothing to clear, so a
    // burst of these does not spuriously invalidate handled_notice_seq).
    // Callers: submitting another command/turn, or an idle Escape -- see
    // their own comments for why each counts as "the user has moved on".
    // Returns whether there was a notice to clear -- an idle Escape needs
    // this to decide whether it just did something (consume the key) or
    // truly had nothing to do (fall through to the editor, unchanged).
    bool ClearNotice();

    // One tick toward the notice's self-expiry (kNoticeTicksDefault), called
    // from TabMaintenance::Run for whichever tab is focused. A no-op when
    // there is no notice showing, so ticking an idle tab with nothing to
    // expire costs nothing beyond the check.
    void TickNotice(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

    // Closes the persistent notice (its [x], or notice.dismiss) -- the only
    // thing that does. Its temporary copy, if still showing, goes with it.
    // Returns whether there was one to close.
    bool DismissPersistentNotice();

    // True while any tool is mid-call (started, not yet finished). A plain
    // scan, not a copy -- unlike ToolRunTracker::Copy, this never touches
    // buffered_output, so it is cheap enough for the render pump to poll every
    // tick (see AppState::FocusedTabHasRunningTool). What it drives: a
    // foreground tool that prints nothing for a while produced no wire
    // events, so nothing bumped UiVersion, so even the spinner froze -- this
    // is the seam that gives the pump a heartbeat while that is true.
    bool HasRunningTool() const;

    // True while the session is thinking or working -- the states that draw
    // a spinner. Same cheap locked read as HasRunningTool; the render pump
    // polls it to keep that spinner moving through a silent stretch (a
    // model prefill streams nothing).
    bool IsBusy() const;

    // The derived state alone, without a snapshot copy -- the slot sweep's
    // "is it waiting on the user" read (AppState::SweepSlots).
    SessionStateKind Kind() const;
    // The label alone ("" until named), for the unit rows.
    std::string DisplayName() const;
    // Every question the session is parked on, oldest first, and the preset
    // it runs ("" until known): what the unit's prompt layer gathers
    // (AppState::UnitPrompts) without a snapshot copy per member.
    std::vector<PendingPrompts::Entry> PendingEntries() const;
    std::string AgentPreset() const;

    // Elapsed time of whichever running tool started most recently (the one
    // whose live clock is in the finest-grained FormatDuration bucket), or
    // nullopt if nothing is running. Same cheap scan as HasRunningTool -- the
    // pump uses this to throttle its forced-repaint cadence to whatever the
    // displayed number can actually show instead of a flat 20Hz (app.cpp).
    std::optional<std::chrono::milliseconds> FastestRunningToolElapsedMs() const;

    // Monotonic stamp of "what the running-tools panel renders changed":
    // bumped by every tool-row mutation (OnToolStarted/OnToolOutputDelta/
    // OnToolFinished/OnBackgroundTask, the turn-completed and resync sweeps,
    // and a display rename -- the panel shows each row's session name).
    // Deliberately NOT bumped by text/thinking deltas or other wire events
    // the panel does not render, which is exactly what lets the panel's
    // render cache skip its rebuild-and-deep-copy on those (frame_renderer).
    // Atomic so the render thread can poll it without taking mtx_ (the
    // bumps themselves run under mtx_ on the reader threads); a raced read
    // is harmless -- the key only gates a cache, and a missed bump means
    // the next bump's rebuild picks the change up.
    uint64_t ToolsVersion() const { return tools_.Version(); }

    // alt+b's precondition: running foreground calls that can move to the
    // background (their started event said backgroundable).
    std::size_t BackgroundableToolsRunning() const;

    // What an interrupt from this tab sends: the turn the server said runs,
    // or -- with none confirmed but a submit or a command still in flight --
    // whatever runs (`turn_id` empty); nothing at all (`send` false) once
    // what it was for has ended.
    struct CancelAim {
        bool send = true;
        std::optional<std::uint64_t> turn_id;
    };
    // The user asked to interrupt the in-flight turn: shows the hint unless
    // the tab is not actually mid-turn (Thinking / Working / Waiting --
    // Waiting counts: the server's Cancel answers a parked
    // permission/confirmation prompt with a denial, so a wedged prompt is
    // interruptible too), and says what to send -- in one hold, so a turn
    // ending meanwhile cannot leave a cancel for it aimed at the next.
    CancelAim RequestCancel();
    // The turn the server said runs (TurnStartedEvent, or a resync), until
    // its end. Empty when none is confirmed (a submit not yet started, a
    // command running).
    std::optional<std::uint64_t> RunningTurnId() const;

    // Drops the accumulated streaming text. The chat view calls this after a
    // post-turn scrollback refresh, when the streamed message has become a
    // persisted row -- otherwise the same content would render twice.
    void ClearStreaming();

    // Test/debug seam: the FLAT accumulated text (AppendStreamingText's
    // block joins) under the state lock. The snapshot stopped carrying it
    // (see Snapshot::has_streaming_text -- the per-event deep copy of a
    // growing stream was churn); these hand a copy to tests that assert the
    // accumulation semantics.
    std::string FlatStreamingText() const;
    std::string FlatThinkingText() const;

    // Turn-aware ClearStreaming (AppState::RequestScrollback's newest apply).
    // The persisted page covers the turn that was live at SUBMIT time
    // (`turn_seq` captured then); a DIFFERENT turn that started since owns the
    // live text now, and clearing it wiped the new turn's opening deltas until
    // it ended -- a visible transcript gap. A matching turn_seq clears exactly
    // as ClearStreaming does (the common case: turn ended, no new turn).
    void ClearStreamingIfCurrentTurn(uint64_t turn_seq);

    // The live turn's identity (Snapshot::turn_seq) without a full snapshot --
    // what RequestScrollback captures at submit time for the check above.
    uint64_t CurrentTurnSeq() const;

    // Whether the LAST turn has ended and no new one has begun (Snapshot::
    // turn_ended) without a full snapshot -- what RequestScrollback captures
    // at submit time to decide its apply's retirement mode: a turn-end
    // refresh coarsely clears the covered turns' live material; a mid-turn
    // fetch (a tool round finishing while the turn continues) relies on the
    // content-matched retirement inside ApplyScrollbackPage alone.
    bool CurrentTurnEnded() const;

    // Bumped by OnSessionRewound -- what RequestScrollback captures at submit
    // time (mirroring CurrentTurnSeq above) to detect a rewind/redo that
    // happened while its fetch was in flight, so the stale response can be
    // discarded instead of re-inserting rows the rewind just cut.
    uint64_t CurrentRewindEpoch() const;

    // A GetMessages response that arrived after a rewind/redo superseded the
    // fetch that requested it: resolves the pending-fetch bookkeeping
    // (mirroring ApplyScrollbackPage's empty-page branch) WITHOUT touching
    // the window -- OnSessionRewound already produced the authoritative
    // window, and this response no longer describes it. Deliberately not
    // NoteRefreshFailed: nothing failed, the fetch was just superseded, and
    // that path's failure-streak notice would be spurious here.
    // `newest`: see ApplyScrollbackPage.
    void DiscardStaleScrollbackPage(bool newest = true);

    // The session's stream ended (server closed it / session terminated) --
    // the real "Done" (✓) signal, distinct from a turn merely completing.
    void OnSessionEnded();

    // True once OnSessionEnded ran: the session is terminated server-side and
    // the server will silently drop everything sent to it. Senders check this
    // to refuse visibly instead of queueing into a void (the stream itself
    // often stays open after a session_ended -- the server's read loop does
    // not close on termination).
    bool IsEnded() const;

    // The server reported a HOLE in this stream's event delivery
    // (ResyncRequiredEvent): drop-oldest overflow on this subscriber's queue,
    // or a late attach that missed events another subscriber took. Events are
    // ephemeral; the durable record is the transcript, so the response is to
    // discard the possibly-incomplete live material (streaming segments) and
    // REPLACE the window with the next newest fetch (no delta: a rewind the
    // gap swallowed reuses seqs). `turn_in_flight` is the server's word on
    // whether a turn is running at this point in the stream
    // (ResyncRequiredEvent.turn_in_flight); nullopt keeps the local
    // derivation. `snapshot` (ResyncSnapshot) replaces the rest of what the
    // gap could have changed: the commands in flight, the echoes' queued
    // turns, the open prompts (each one still open is replayed right after);
    // null keeps them. `running_turn_id` names the turn running with
    // turn_in_flight (ResyncRequiredEvent.running_turn_id): what a cancel
    // from here targets; nullopt leaves it unnamed.
    void OnResyncRequired(const std::string& reason,
                          std::optional<bool> turn_in_flight = std::nullopt,
                          const v1::ResyncSnapshot* snapshot = nullptr,
                          std::optional<std::uint64_t> running_turn_id = std::nullopt);

    // The server cut or restored the transcript tail (SessionRewoundEvent):
    // rewind trims the window to the ACTIVE transcript (rows with seq <=
    // active_last_seq); redo (truncated_to_seq == -1) restores rows the client
    // has never seen, so the whole window is cleared for the refresh to
    // refetch. Either way streaming/pending-turn state goes with the rows it
    // belonged to. Not a turn terminator: no TurnCompletedEvent accompanies it.
    void OnSessionRewound(int64_t truncated_to_seq, int64_t active_last_seq);

    // --- Pending interactions ---
    void SetPermissionRequest(std::unique_ptr<PendingPermission> req);
    void SetConfirmationRequest(std::unique_ptr<PendingConfirmation> req);
    void SetPluginPrompt(std::unique_ptr<PendingPluginPrompt> req);
    // Clears any pending modal matching `request_id`. Returns TRUE when
    // something was actually cleared -- callers that must re-derive the tab
    // state afterwards (the worker was parked on that prompt) use the return
    // value so a no-op clear (the request was never ours, or already
    // answered) does not fire the re-derive spuriously.
    bool ClearPendingFor(std::string_view request_id);

    // A pending prompt was just answered. The server worker was BLOCKED on
    // this answer, so no further event is guaranteed to re-derive the tab
    // state: a command confirmation (/clear) produces no
    // tool events or message stops afterwards, and without this call the tab
    // stays stranded in Waiting with the '!' glyph and nothing pending.
    void OnPendingResolved();

    // --- Tool execution (stream order, keyed by tool_use_id) ---
    void OnToolStarted(const v1::ToolExecutionEvent& evt);
    void OnToolOutputDelta(const std::string& tool_use_id, const std::string& chunk);
    void OnToolFinished(const std::string& tool_use_id, const v1::ToolExecutionEvent& final_evt);
    // A /-command's own reported work (ToolExecutionEvent.command_request_id
    // set): a row in command_runs_, never a turn's -- no turn arming, no live
    // segment, no transcript refresh. Output deltas for it arrive through
    // OnToolOutputDelta, routed by id.
    void OnCommandRunStarted(const v1::ToolExecutionEvent& evt);
    void OnCommandRunFinished(const v1::ToolExecutionEvent& evt);

    // ARCHITECTURE.md "Background bash rows": a BackgroundTaskEvent rides the
    // same tool_use_id as the ToolExecutionEvent that acked the original
    // (synchronous) call, so STARTED opens or REOPENS a row -- a row closed
    // by its ack legitimately reopens when the detached task later reports a
    // terminal state, possibly many turns afterward. OnToolOutputDelta
    // already keys by tool_use_id + started, so background output deltas are
    // routed correctly with no change there.
    void OnBackgroundTask(const v1::BackgroundTaskEvent& evt);

    // --- Scrollback paging (keyset by seq) ---
    // `delta` marks an after_seq response (ASCENDING rows: only what the
    // client does not hold -- see GetMessagesRequest.after_seq): the page
    // merges onto the window's newest end instead of replacing it, and
    // has_more ("more newer rows") never touches the load-older affordance.
    // A non-delta (newest-page) apply keeps its replace semantics.
    // `newest` is false for a load-older page: it resolves the load-older
    // latch, never the frame's refresh latch (Snapshot::refresh_seq), which
    // waits on the newest-slice fetch alone.
    void ApplyScrollbackPage(const v1::GetMessagesResponse& resp, bool delta = false,
                             bool newest = true);
    bool CanLoadMore() const;

    // The window's NEWEST seq (descending window: front), or -1 when nothing
    // is held.
    int64_t NewestScrollbackSeq() const;
    // The delta-fetch cursor a newest refresh asks from, captured without a
    // full snapshot: NewestScrollbackSeq, or -1 (a plain newest page that
    // replaces the window) while a resync's replace is pending.
    int64_t ScrollbackDeltaCursor() const;

    // In-flight latch for "load older" fetches (AppState::RequestScrollback,
    // newest=false). Two presses inside one RPC round trip fetch the SAME
    // before_seq page, and the second apply used to fall through to the
    // newer/assign branch -- replacing the window with the older page, newest
    // rows vanishing. TryBeginOlderFetch claims the slot (false = one is
    // outstanding, the caller no-ops); EndOlderFetch resolves it on BOTH apply
    // paths, success and failure.
    bool TryBeginOlderFetch();
    void EndOlderFetch();

    // Records the optimistic echo of a turn the user just submitted (called
    // by SendChatTurn after the event was accepted onto the wire). Entries
    // retire when a page apply pairs their persisted row with them (FIFO),
    // when the server cancels their queued turn, or on error/session end,
    // which leave nothing to echo.
    void OnChatSubmitted(const std::string& text);
    // Asks the next maintenance pass for a newest fetch, through the refresh
    // latch (a fetch_generation bump): the latch resolves on ANY newest
    // fetch's resolution, so one submitted beside it answered for it --
    // succeeding before the latch's own failed, it marked rows fetched that
    // never were.
    void NoteFetchNeeded();

    // The server accepted a queued turn (TurnQueuedEvent): assigns the
    // per-session id to the OLDEST still-unassigned echo with the same text,
    // making it addressable by a per-message cancel. An event with no
    // matching echo (another client's submission) is ignored.
    void OnTurnQueued(std::uint64_t turn_id, const std::string& text, bool steered);
    // TurnStartedEvent: a turn is running now -- every turn, including one
    // the server started itself (turn_id 0). Arms turn liveness so a silent
    // prefill reads Working, not Idle; a non-zero id also moves that queued
    // echo off "queued".
    void OnTurnStarted(std::uint64_t turn_id);

    // A queued turn left the server's work queue without running
    // (TurnCanceledEvent): removed=true drops the matching echo (its row will
    // never exist); removed=false (already popped) keeps it -- the persisted
    // row will retire it in the normal way.
    void OnTurnCanceled(std::uint64_t turn_id, bool removed);

    // The server compacted this session's working context (CompactionEvent).
    // Records it for the chat view's compaction row and, when it folded
    // something, sets the status bar's context to the post-compaction
    // estimate (marked "~") -- the next turn's usage would otherwise be the
    // first sign the context shrank. A skipped one leaves the bar alone.
    void OnCompaction(const v1::CompactionEvent& evt);

    // Resolves an outstanding async scrollback refresh whose fetch FAILED (an
    // empty page that arrived is a success: ApplyScrollbackPage's, which
    // must not count toward the failure streak below): bumps refresh_seq
    // without touching any content, so the frame
    // that requested it can tell "resolved, nothing changed" from "still
    // waiting" and is free to retry on the next mismatch. ApplyScrollbackPage
    // bumps refresh_seq itself on the success path.
    //
    // `reason` (optional) is the RPC's error message: counted across
    // consecutive failures, the kScrollbackFailureNoticeAfter-th failure in a
    // row surfaces a visible error notice on the tab's notice line -- the
    // server refuses a transcript page with INTERNAL on an undecodable row,
    // and before this the client retried forever with no user-visible
    // symptom. Retrying itself stays the frame pass's job (its backoff is
    // untouched); the notice only ends the silence.
    // `newest`: see ApplyScrollbackPage (an older page's failure extends the
    // streak but resolves no refresh).
    void NoteRefreshFailed(const std::string& reason = {}, bool newest = true);

private:
    void MaybeGoIdleLocked();   // mtx_ held by caller

    void FillCommonLocked(Snapshot& s) const;   // caller holds mtx_
    // Raises a notice: the temporary line, and the persistent slot too when
    // notice.persistent. Caller holds mtx_.
    void SetNoticeLocked(CommandNotice notice);
    // What a dead stream ends (OnError, OnConnectionLost): the turn, the
    // running rows, the prompts, the pending switches, the echoes; state_
    // reads Error. Caller holds mtx_.
    void EndStreamLocked();
    // A new turn's first event: LiveTurnBuffer::Arm, plus the in-flight edge.
    // Returns whether a new turn started. Caller holds mtx_.
    bool ArmNewTurnLocked();
    // The only writers of turn_in_flight_ (caller holds mtx_): each edge
    // counts once (Snapshot::turns_started/turns_ended).
    void BeginTurnLocked();
    void EndTurnLocked(bool completed);

    mutable std::mutex mtx_;

    std::string session_id_;
    std::string display_name_;   // tab/picker label; refreshed from server metadata
    SessionStateKind state_ = SessionStateKind::Idle;
    // Set by OnSessionEnded and never cleared (IsEnded): terminal, unlike
    // state_, which later events still move.
    bool ended_ = false;

    // The transcript window and its refresh bookkeeping.
    ScrollbackWindow window_;
    uint64_t transcript_version_ = 0;
    uint64_t fetch_generation_ = 0;   // see Snapshot::fetch_generation

    // Latest /-command outcome (transient notice line; never a chat row).
    // notice_seq_ advances on every OnCommandResult so consumers can tell a
    // fresh notice from a re-snapshot of the same one.
    std::optional<CommandNotice> latest_notice_;
    uint64_t notice_seq_ = 0;
    std::optional<CommandNotice> persistent_notice_;   // see Snapshot::persistent_notice

    // Set by RequestCancel, cleared when the turn actually ends.
    bool cancel_requested_ = false;

    // Session metadata (see Snapshot). model_/agent_preset_ are EFFECTIVE
    // (wire truth); the desired_* pair is the client-chosen state awaiting
    // convergence (see PendingConvergence).
    std::string model_;
    std::string agent_preset_;
    std::string desired_model_;
    bool desired_model_default_ = false;
    std::string desired_agent_;
    bool desired_agent_default_ = false;
    std::string permission_mode_;
    std::string desired_permission_mode_;  // shift+tab, sent but not yet confirmed
    std::optional<bool> desired_paused_;   // alt+p, sent but not yet confirmed
    bool paused_ = false;
    int64_t context_window_tokens_ = 0;
    std::string retention_class_;
    std::int64_t retention_seconds_ = -1;
    bool retention_unknown_ = false;

    // The current turn's live material and identity (turn_seq, turn_ended).
    LiveTurnBuffer live_;
    // The interrupt probe's turn-liveness signal (Snapshot::turn_in_flight):
    // armed by OnChatSubmitted and by every new-turn arming (ArmNewTurnLocked),
    // cleared ONLY by the turn-terminal events. Never disarmed mid-turn --
    // unlike turn_ended, which flips at every turn end.
    bool turn_in_flight_ = false;
    // The SERVER has confirmed the running turn (TurnStartedEvent, or a
    // resync saying so) and not yet ended it. turn_in_flight_ is also armed
    // optimistically by a local submit the server may still refuse; this is
    // what tells OnServerError whether an error ends the turn or rides it.
    bool server_turn_active_ = false;
    // That turn's id (TurnStartedEvent.turn_id; 0 for a turn the server
    // started itself), set and cleared with server_turn_active_: what this
    // tab's cancel names, so one sent as the turn ends never reaches the
    // next -- another client's, on a shared session.
    std::optional<std::uint64_t> running_turn_id_;
    // A server ErrorEvent arrived during the server-confirmed turn: at its
    // TurnCompletedEvent the tab reads Error if the turn did not finish
    // normally.
    bool turn_error_seen_ = false;
    std::uint64_t turns_started_ = 0;
    std::uint64_t turns_ended_ = 0;
    bool last_turn_completed_ = true;
    bool last_turn_cancelled_ = false;
    // Request ids of /-commands sent and not yet answered (OnCommandSent /
    // OnCommandResult); cleared with turn_in_flight_ by the stream-terminal
    // events. Folded into Snapshot::turn_in_flight.
    std::set<std::string> commands_in_flight_;

    // Pending modals, queued and shown one at a time (PendingPrompts).
    PendingPrompts prompts_;

    // Tool executions (parallel dispatch; keyed by tool_use_id, not
    // position). Its version (ToolsVersion) is atomic: the render thread
    // polls it lock-free while the reader threads bump it under mtx_.
    ToolRunTracker tools_;
    // The /-command rows (Snapshot::command_runs). Mostly empty: a command
    // with source scripts fills it while it runs.
    ToolRunTracker command_runs_;
    // Drops finished command rows: the user moved on (a submit, a new
    // command). Running ones stay -- their command has not answered yet.
    void DropFinishedCommandRunsLocked();

    // Snapshot::context_tokens. Moved by usage reports only through
    // RecordUsageLocked, so every report path applies the same rules.
    int64_t context_tokens_ = 0;
    bool tokens_estimated_ = false;
    void RecordUsageLocked(const v1::Usage& usage, bool estimated);
};

// ============================================================================
// App-level state: tabs (one per unit of work), the session slots behind them,
// the member index, focus.
// ============================================================================

class AppState {
public:
    explicit AppState(std::shared_ptr<SessionClient> client);
    // Closes every tab BEFORE member destruction begins. The gRPC reader
    // threads call back into GetState under mtx_ (via each stream's
    // on_closed_), and tabs_ is destroyed BEFORE mtx_ (reverse declaration
    // order) -- an open stream at scope exit therefore races a half-destroyed
    // AppState: a corrupted mutex word reads as an eternal lock, a freed
    // session_id as a SEGV. (The close itself runs outside mtx_ -- see
    // CloseAllTabs.)
    ~AppState();

    // One tab: a UNIT of work (a root session and the sessions under it, a
    // run group and its members, or one member popped out into a tab of its
    // own) and the member its chat SHOWS. The per-session fields below are
    // the shown member's; the unit's are marked.
    struct TabSnapshot {
        std::string tab_id;            // the UI's tab handle (focus/close/the tab bar)
        // The shown member's VIEW id: the key of the per-session UI caches
        // (chat pane, prompt modals, refresh state) -- one per session, shared
        // by every tab that shows it. The per-session calls that resolve a
        // tab id or a view id (SlotForLocked: sends, snapshots of the shown
        // member) take it too -- the Answer* verbs take a session id; the
        // UNIT verbs take the tab id alone --
        // SelectMember, PopOut, StopMember, UnitPrompts, CloseTab, HasTab,
        // NoteSelectionCheck, EndTabSessions -- and refuse a view id.
        std::string view_id;
        std::string session_id;        // the shown member's; empty while sessionless
        bool has_session = false;      // its session's stream is open (not merely an id)
        std::string display_name;      // the shown member's ("" until named)
        SessionStateKind state = SessionStateKind::Idle;

        // --- The unit ---
        UnitKind unit_kind = UnitKind::kSession;
        // The root session ("" while the tab is sessionless), or the group.
        std::string unit_id;
        bool popped_out = false;       // one member, opened in a tab of its own
        std::string unit_title;        // the root's name, or the group's ("" until named)
        // Every member the client knows of, in tree order -- the root first
        // for a session unit. Bounded by the member index.
        std::vector<MemberRow> members;
        int members_running = 0;       // of `members`: running, waiting, failed
        int members_waiting = 0;
        int members_failed = 0;
        // Anything in the unit busy (the shown member's turn included):
        // closing the tab asks first (keybinding_dispatch.hpp CloseAskFor).
        bool unit_busy = false;

        // UI-derived
        // '!' when any member waits on the user (or a plugin raised one), else nothing
        char attention_glyph = '\0';
        bool is_focused = false;

        // The tool rows of every member this client is attached to (bounded
        // buffers, R2) -- what the cross-session running-tools panel renders.
        // Filled by the LIGHT snapshot; before it existed the panel forced a
        // full deep Snapshot of EVERY tab per frame.
        std::vector<ToolExecutionState> tools;
        // See SessionState::Snapshot::running_command.
        std::string running_command;

        // The focused tab's interrupt request still awaiting its turn end.
        bool cancel_requested = false;

        // The tab's live view dropped older segments of its current turn
        // (the live buffer's truncation latch, via GetAllTabs) -- the
        // status bar's {activity} suffix reports it.
        bool live_view_truncated = false;

        // The tab's session pause state (SessionMetadataEvent.paused -- the
        // confirming event for SetPausedEvent). The status bar's paused
        // segment renders from the same source.
        bool paused = false;

        // The shown member's stream only watches (an observer: a session
        // another client drives, opened here): its first input -- a message,
        // a command, a prompt answer -- makes it a driver.
        bool watching = false;

        // The interrupt probe's turn-liveness signal (SessionState's
        // turn_in_flight, copied through GetAllTabs): the display state above
        // reads Idle in the silent windows between message stops, so the
        // busy verdicts (TabBusyForInterrupt, AnyWorkInFlight) consult this.
        bool turn_in_flight = false;

        // For plugin observers (see SessionState::Snapshot's fields of the
        // same names).
        std::uint64_t turns_started = 0;
        std::uint64_t turns_ended = 0;
        bool last_turn_completed = true;
        std::string model;
        std::string agent_preset;
        std::string permission_mode;
    };

    // One question a member of a tab's unit is parked on (UnitPrompts).
    struct UnitPrompt {
        std::string session_id;     // the asking member
        // The preset it runs: its stream's metadata, else what the unit's
        // index heard (a launch, a listing, the watch). "" only while
        // neither has said: a first attach gets the question ahead of the
        // metadata.
        std::string asker;
        plugins::MemberPath path;   // the unit's root first, the asking member last
        bool shown = false;         // the asking member is the one the tab's chat shows
        std::uint64_t arrival = 0;  // PendingPrompts::Entry::arrival
        PendingPrompts::Request request;
        const std::string& request_id() const {
            return std::visit([](const auto& r) -> const std::string& { return r.request_id; },
                              request);
        }
        // Unique across the unit: a request id is only unique within its
        // session (each numbers its own), so two members' first asks share
        // one.
        std::string key() const { return session_id + "/" + request_id(); }
    };

    // Every question the members of tab `tab_id`'s unit are parked on --
    // each attached member's, the shown one's and the root's included --
    // oldest first. A tab answers for its whole unit: a member that waits
    // is attached for it (the status watch's WAITING), so its question
    // replays here. Empty for no such tab.
    std::vector<UnitPrompt> UnitPrompts(const std::string& tab_id) const;

    // --- Tab management (all thread-safe) ---
    //
    // TAB vs SESSION. A tab is a client-side UI container holding a NULLABLE
    // session reference. OpenTab creates ONLY the tab -- no RPC, no server-side
    // row -- and the session comes into existence when the first message is
    // sent (SubmitChatTurn -> ConnectSlot), or never for a tab the user
    // abandons. This is the fix for the 0-message junk sessions a startup or
    // picker create used to leave behind: nothing is persisted until there is
    // something to say. Tabs are keyed by a client-generated tab_id (every
    // sessionless tab would collide on an empty session_id); the session-keyed
    // senders below remain the wire layer and are only reached through a tab
    // that HAS a session.

    // Opens a SESSIONLESS tab carrying `opts` as its pending create-options
    // (applied verbatim when the session is eventually created -- /model and
    // /agent choices a user makes before the first message are staged here).
    // Returns the new tab's tab_id. Never blocks, never touches the network.
    std::string OpenTab(const SessionClient::CreateOptions& opts);

    // Attach a session already known to the server as a tab of its own: the
    // unit rooted at it (the picker's pick of a live session, a fork).
    // Blocking. Returns the new tab's tab_id ("" when a tab is already rooted
    // at it, or quit is under way). An attach the server refuses arrives
    // later, as the stream's close: the tab then shows the session's stored
    // transcript, and its next message resumes it.
    // Attached as an observer by default -- the session is another
    // client's (a running headless job, a tool's run) until the first input
    // here, which takes part; kDriver for one this client started (a fork).
    std::string AttachTab(const std::string& session_id,
                          AttachMode mode = AttachMode::kObserver);

    // Resume a STORED session (the session picker's "open a past session"
    // action): re-issues CreateSession with resume_session_id so the server
    // revives the session from its transcript BEFORE the stream names it --
    // bare attach answers NOT_FOUND for a stored session, and the dead
    // stream used to swallow every prompt/command silently. A tab already
    // open (or registered by a racing call) is returned without
    // duplicating; a resume the server REFUSES still registers the tab --
    // in the Error state, with the refusal as its visible notice -- so a
    // failed pick is something the user can see and close. Always returns the
    // registered tab's tab_id; focus-if-empty follows OpenTab's rule, and the
    // picker focuses explicitly afterward.
    std::string ResumeTab(const std::string& session_id);

    // The startup --resume path for a LIVE session: ONE tab for its unit.
    // When the session is under a unit's top that is live, that unit's tab
    // with the session shown; otherwise the unit rooted at the session. One
    // listing of the unit (root_session_id: `unit_root`, the session's row's,
    // empty when it tops its own unit -- required, so no caller lists the
    // wrong unit by leaving it out) fills the member index; only the root and
    // the shown member are attached -- the rest are attached when shown or
    // waiting on the user. Runs launched later arrive through
    // OnSessionLaunched. Returns the tab's tab_id, or "" when no tab could
    // be opened (one rooted at the session is open already, or quit is
    // under way -- the caller falls back to ResumeTab). A session that ended
    // between the caller's probe and this call shows its stored transcript
    // (AttachTab). Blocking.
    std::string AttachSessionGroup(const std::string& session_id, const std::string& unit_root);

    // A run group's tab (the picker's group member): its members from one
    // listing, `show` shown when it is one of them, else the newest live
    // member, else the newest. A tab already open for the group shows `show`
    // instead. Blocking (the listing, the attach). Returns the tab id, ""
    // when the group lists no member.
    std::string OpenGroup(const std::string& group_id, const std::string& show = "");

    // /fork: forks `session_id` at its current state (instruction, when
    // non-empty, is the fork's first user turn) and opens the fork as its own
    // root tab, focused. Never blocks: the RPC and the attach run on the RPC
    // worker. A refusal lands as a notice on `source_tab_id`.
    void ForkSession(const std::string& source_tab_id, const std::string& session_id,
                     const std::string& instruction);

    // Called by the reader thread for a SessionLaunchedEvent on a stream of
    // ours -- the run's launcher's, or any session above it in its unit, so
    // one launch may arrive on several streams. An OWNED run joins the member
    // index (and so its unit's tab) WITHOUT a stream: it is attached when
    // shown or waiting on the user. A blocking one is a follow candidate
    // (ApplyFollows). A run that is not owned has a client of its own and is
    // not a member.
    void OnSessionLaunched(const v1::SessionLaunchedEvent& evt);
    void OnSessionLaunchEnded(const v1::SessionLaunchEndedEvent& evt);

    // Drops the tab. The slots only it needed close at once (a bare stream
    // drop, which the server reads as a detach); the unit's watch with them.
    void CloseTab(const std::string& tab_id);
    bool HasTab(const std::string& tab_id) const;

    // --- Units: the verbs ---------------------------------------------------

    // Shows member `session_id` of tab `tab_id`'s unit in its chat. Never
    // blocks: a member not attached yet is attached on the RPC worker (a
    // stored one shows its transcript; a message sent there resumes it).
    // False -- nothing changes -- when the session is not in the unit as far
    // as the member index knows.
    bool SelectMember(const std::string& tab_id, const std::string& session_id);

    // Opens member `session_id` of tab `tab_id`'s unit in a tab of its own,
    // right after it, sharing the member's stream; returns the new tab ("" when
    // it is not a member, or is the unit's root). Never blocks. The caller
    // focuses it.
    std::string PopOut(const std::string& tab_id, const std::string& session_id);

    // Interrupts member `session_id`'s running turn (its queued messages
    // with it), or with `terminate` ends the session for good (EndSession
    // TERMINATE: the server ends the runs it owns with it; its slot becomes
    // a stored view, so a message sent there resumes it). A member this
    // client holds no stream to is attached first, the verb queued behind
    // the attach; a stored one has nothing to stop (true, nothing sent),
    // unless work queued on its view is about to resume it -- the verb then
    // goes behind that work.
    // Never blocks. False -- nothing done -- when the session is not in tab
    // `tab_id`'s unit as far as the member index knows.
    bool StopMember(const std::string& tab_id, const std::string& session_id, bool terminate);

    // The tab whose unit has `session_id` in it ("" none): the one rooted at
    // it first, then one it is a member of.
    std::string TabOfSession(const std::string& session_id) const;
    // A stored row the caller fetched (GetSession): where the session sits,
    // for the member index -- so a run of an earlier TUI can be shown in its
    // unit.
    // `stamp`: ListingStamp() taken before the row was asked for -- newer
    // word of the member outranks the row's state.
    void NoteListed(const v1::SessionSummary& row, std::uint64_t stamp);
    std::uint64_t ListingStamp() const;

    // tree.follow: whether a blocking child is shown when the user looks at
    // its launcher (ShouldFollow); on by default, per run.
    bool Follow() const;
    void SetFollow(bool follow);

    // Applies the follow rule (ShouldFollow) to the blocking launches heard
    // since the last call, and forgets them. `editor_empty(tab_id)` says
    // whether the tab's prompt is empty. UI thread (the editor is its).
    void ApplyFollows(const std::function<bool(const std::string& tab_id)>& editor_empty);

    // The slot sweep: a session slot nothing needs any more (not a tab's root
    // or shown member, not waiting on the user, nothing queued on it) is
    // detached once it has been unneeded for kSlotDetachGrace -- a need that
    // returns first keeps it. Returns whether anything was detached. Called
    // by the maintenance pass; `now` is a parameter so the grace is testable.
    bool SweepSlots(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    // True when a released slot's grace has run out by `now`: the pump wakes
    // a frame for the sweep (nothing else would, on an idle screen).
    bool SlotSweepDue(std::chrono::steady_clock::time_point now =
                          std::chrono::steady_clock::now()) const;
    // Reconnecting (ARCHITECTURE.md, "Reconnecting after the server went"): a
    // slot whose stream died on the transport is brought back on its own.
    // This starts the attempts due by `now`: ONE job on the RPC worker for
    // all of them, which first brings a server back (SetServerRecovery -- one
    // spawn however many tabs lost it), then re-attaches each session still
    // live and resumes each one the server went down with. A failed attempt
    // waits twice the last wait (kReconnectInitialDelay .. kReconnectMaxDelay);
    // after kReconnectMaxAttempts the tab says so and stops, and its next
    // submit starts over. Returns whether it started any. Called by the
    // maintenance pass; `now` is a parameter so the backoff is testable.
    bool ReconnectSlots(std::chrono::steady_clock::time_point now =
                            std::chrono::steady_clock::now());
    // True when a reconnect attempt is due by `now`: the pump wakes a frame
    // for it (nothing else would, on an idle screen).
    bool ReconnectDue(std::chrono::steady_clock::time_point now =
                          std::chrono::steady_clock::now()) const;
    // Brings a server back before a reconnect job's attempts: the TUI's
    // starts one when none is running (the startup auto-spawn) and holds it
    // again (SessionClient::Reconnect). Runs on the RPC worker, once per job;
    // a failure is every due slot's failed attempt, its message their
    // notice's reason. Unset, the attempts go to the channel as it is.
    void SetServerRecovery(std::function<grpc::Status()> recover);
    // Whether `tab_id`'s shown session is reconnecting (or gave up): what it
    // refuses input for.
    bool TabReconnecting(const std::string& tab_id) const;

    // Every view id a slot holds now: per-session UI caches for any other id
    // are stale (TabMaintenance prunes them).
    std::vector<std::string> ViewIds() const;
    // How many session slots hold a stream: what the sweep bounds.
    std::size_t AttachedSlotCount() const;

    // Ends each named tab's stream with an EXPLICIT EndSession{mode} --
    // DETACH: the session keeps running server-side (the close
    // confirmation's "detach", /detach-session); TERMINATE: the session and
    // everything in flight are destroyed (the confirmation's "close
    // anyway"). CloseTab's bare stream drop also detaches server-side, but
    // only by fallback; these are the paths that state their intent on the
    // wire. Tabs themselves are untouched -- callers erase them (and their
    // UI caches) via CloseTab afterward; a stream Detach already latched is
    // a no-op there. A slot not connected yet has no stream to end:
    // TERMINATE drops what is queued on it (and a root's connect already out
    // ends the session it makes); DETACH leaves it to be sent.
    //
    // Per unit: TERMINATE ends a session unit's ROOT (the server cascades it
    // over the runs it owns) and detaches the rest; a group's members, and a
    // popped-out member, are only ever detached -- they are other runs.
    // A slot another open tab still needs is left alone.
    void EndTabSessions(const std::vector<std::string>& tab_ids, EndSessionMode mode);

    // --- Sending on a tab's stream (UI calls these; routes ClientEvents out) ---

    // THE SEND ENTRIES for the prompt editor. Tab-keyed, and the only paths
    // that can CREATE a session: on a tab whose session does not exist yet the
    // action is queued and ConnectSlot runs on the RPC worker (single-flight
    // per tab), so a burst of submissions before the create resolves still
    // lands on ONE session. On a sessioned tab both delegate inline, exactly
    // like the session-keyed senders always did (fire-and-forget enqueue; no
    // loop-thread blocking either way).
    // False when refused, nothing taken: the tab is reconnecting (see
    // ReconnectSlots). Input typed then is not queued behind the reconnect --
    // the session it would reach is not yet known (the server may have gone
    // down mid-turn) -- and the tab's notice says so; a tab that gave up
    // starts over instead. The caller keeps the text (the TUI puts it back
    // in the prompt).
    bool SubmitChatTurn(const std::string& tab_id, const std::string& text);
    bool SubmitCommand(const std::string& tab_id, const std::string& line);

    // The wire layer under the Submit* entries. Session-keyed: only legal on a
    // tab that HAS a session (the Submit* wrappers route around them
    // otherwise; a direct call with an unknown/empty id surfaces a visible
    // refusal on the tab).
    void SendChatTurn(const std::string& session_id, const std::string& text);

    // A `/name args` prompt from the prompt editor. Split client-side (the same
    // parser the headless flag uses) and sent as a CommandInvocation; the
    // CommandResult arrives back as the tab's transient notice.
    void SendCommand(const std::string& session_id, const std::string& line);

    // The core switches (ClientEvent SetAgentPreset / SetModel): applied at
    // the server's next turn boundary, answered like a command (the
    // CommandResult arrives as the tab's notice). `model_ref` "" is back to
    // the default model.
    void SendSetAgentPreset(const std::string& session_id, const std::string& preset_name);
    void SendSetModel(const std::string& session_id, const std::string& model_ref);

    // Ctrl-style interrupt of the tab's in-flight turn, if any: the turn
    // the tab was told runs, never the one after it (SessionState::
    // RequestCancel). `whatever_runs`: the session's work, whichever turn
    // that is now (stopping a member from the unit tree).
    void SendCancel(const std::string& session_id, bool whatever_runs = false);
    // Cancels ONE queued (accepted, not yet started) turn by its
    // TurnQueuedEvent id. Always answered by a TurnCanceledEvent for that id;
    // removed=false (already popped) is reported as a notice -- the message
    // must run.
    void SendCancelQueuedTurn(const std::string& session_id, std::uint64_t turn_id);
    // Tab- or view-keyed variant for view helpers (a chat pane holds its
    // view id, and may exist before its session does): resolves the session
    // at click time; a sessionless one has nothing queued, so it no-ops.
    void SendCancelQueuedTurnByTab(const std::string& tab_id, std::uint64_t turn_id);

    // permission.cycle (shift+tab): a client-native wire event, like
    // SendCancel/SendRewind -- no command, no confirmation modal (the
    // keybinding IS the confirmation). The server applies it on its reader
    // (an atomic flip, like SetPaused -- no turn-boundary wait) and
    // announces it back via SessionMetadataEvent, which is what the
    // {permission_mode} status segment refreshes from. On an accepted
    // send the requested mode becomes the tab's desired state (see
    // Snapshot::desired_permission_mode): the pending marker and the next
    // press's cycle source until that metadata event confirms it. Recorded
    // before the send, so a confirmation that beats the call's return finds
    // it; a failed send puts the previous one back, unless the failure
    // errored the tab (OnError drops every pending marker).
    void SendSetRunMode(const std::string& session_id, v1::PermissionRunMode mode);

    // session.pause (alt+p, /pause // /resume): a client-native wire event,
    // like SendSetRunMode -- no command, no confirmation (the keybinding IS
    // the confirmation). Applied READER-SIDE (an atomic flip), so there is no
    // turn-boundary wait; the requested state is the tab's desired_paused
    // until the confirming SessionMetadataEvent lands, so a second alt+p
    // before it toggles from what the first asked for. A failed send as
    // SendSetRunMode's.
    void SendSetPaused(const std::string& session_id, bool paused);

    // turn.background (alt+b): asks the server to move the session's running
    // backgroundable tool calls to the background (BackgroundToolCalls, a
    // reader-side event like pause). Sends only when this tab shows at least
    // one such call; returns how many it shows (0 = nothing sent), so the
    // caller can say what happened instead of swallowing the press.
    std::size_t SendBackgroundTools(const std::string& session_id);

    // What RequestPaused did with the focused tab's pause state.
    enum class PauseToggle {
        SentPause,        // SetPaused(true) went out; the turn stops at its
                          // next tool-call return
        SentPauseIdle,    // SetPaused(true) went out with no turn running:
                          // nothing to wait for, paused at once
        SentResume,       // SetPaused(false) went out; the server enqueues the
                          // seedless continuation iff the last turn ended
                          // Paused (Session::SetPaused's resume kick)
        AlreadyPaused,    // /pause on a paused session -- nothing sent
        AlreadyRunning,   // /resume on an unpaused session -- nothing sent
        NoSession         // the focused tab has no session; nothing sent
    };

    // The /pause // /resume decision, extracted so its guard is testable:
    // the current state comes from the FOCUSED TAB's snapshot (GetDetails is
    // tab-id keyed -- the typed command must not look it up by session id,
    // which can never match a tab and always reads unpaused), while the wire
    // event targets the focused SESSION. Idempotent: a toggle whose wanted
    // state matches the current one sends nothing.
    PauseToggle RequestPaused(bool want_paused);

    // Rewind is a client-native wire event (a oneof sibling of cancel/attach),
    // not a routed command -- sent directly like SendCancel, never through
    // SendCommand. Exactly one of target_seq/redo is meaningful: pass a seq
    // to rewind to it (see RewindRequest in session_service.proto for the
    // "discard from target_seq onward" semantics), or std::nullopt with
    // redo=true to restore the most recently discarded tail.
    void SendRewind(const std::string& session_id, std::optional<int64_t> target_seq, bool redo);

    // The same wire event's `step` action: undo the model's newest step (its
    // reply and that reply's tool results). The SERVER resolves the position
    // -- no client-side scan, so a trimmed scrollback window cannot misname it.
    void SendStepBack(const std::string& session_id);

    // The client has no other way to let a user target a rewind -- raw
    // transcript seq numbers are never surfaced in the UI. Scans the tab's
    // current scrollback window backward for the n-th (1 = most recent)
    // TEXT-BEARING ROLE_USER message and returns its seq, or nullopt if
    // fewer than n user turns are present in the loaded window. A user turn
    // is the SERVER's IsRewindTarget predicate, mirrored: a User row whose
    // first non-empty TextBlock is not a server-written notice
    // (common::IsServerNoticeText). Counting bare User rows, or those notices,
    // would let /rewind N target an injected subagent completion or a task's
    // result -- positions the user never typed, refused server-side.
    std::optional<int64_t> FindRewindTargetSeq(const std::string& session_id, int n);

    // Asynchronously re-fetches the scrollback window for a tab and applies
    // it (T2: this used to run the GetMessages RPC synchronously on the
    // FTXUI loop thread, including from inside a Renderer lambda -- a merely
    // slow server stalled the whole UI for up to the RPC's 2s deadline on
    // every frame that changed transcript_version).
    //   newest=true: bring the window up to date -- the rows after its
    //     newest seq, merged onto it (up to kMaxScrollbackPagesPerRefresh
    //     pages), or the freshest page when it holds nothing or a resync's
    //     replace is pending.
    //   newest=false: page OLDER via the keyset cursor (scroll-up "load more").
    // Returns immediately; enqueues the fetch on the async RPC worker
    // (rpc_queue.hpp). The result publishes into SessionState under its own
    // mutex and bumps refresh_seq (Snapshot) so the caller can tell a
    // resolved attempt from one still in flight, and BumpUiVersion() so the
    // pump's next tick redraws from it.
    void RequestScrollback(const std::string& session_id, bool newest);

    // Asynchronously resolves @-mention path suggestions (T2: this used to
    // run SuggestPaths synchronously on the loop thread, inside the prompt
    // editor's own Renderer lambda, on the keystroke after every '@' -- a
    // merely slow server stalled typing for up to the RPC's 250 ms deadline).
    // `on_result` runs on the RPC worker thread with the resolved list
    // (empty on any failure -- the same "closes the list" behaviour the
    // synchronous call had) and must not block; it is the caller's job to
    // recognize a stale answer (the `suggest` lambda in app.cpp keys its
    // in-flight tracking on session id + prefix).
    void RequestSuggestPaths(const std::string& session_id, const std::string& prefix,
                             int32_t limit, std::function<void(std::vector<std::string>)> on_result);

    // The same for a SESSIONLESS tab: `project_root` scopes the request
    // directly (SuggestPathsForRoot), no session row involved.
    void RequestSuggestPathsForRoot(const std::string& project_root, const std::string& prefix,
                                    int32_t limit,
                                    std::function<void(std::vector<std::string>)> on_result);

    // Asynchronously fetches the /-command catalog (ListCommands) scoped to
    // `session_id` (its own project root, server-resolved) or, when that is
    // empty, `project_root`. `on_result` runs on the RPC worker with the
    // response, or nullopt on any failure, and must not block; BumpUiVersion
    // follows so the next frame reads what it published.
    void RequestListCommands(const std::string& session_id, const std::string& project_root,
                             std::function<void(std::optional<v1::ListCommandsResponse>)> on_result);

    // --- User answers to pending prompts (UI calls these; routes ClientEvents back) ---

    // Each returns whether the answer went out: a refused send keeps the
    // request pending (and its modal up) for a retry.
    // deny_message / stop_turn refine a DENY (the server ignores both on ALLOW).
    bool AnswerPermission(const std::string& session_id, const std::string& request_id,
                         v1::PermissionDecision decision, std::vector<std::string> granted_keys,
                         std::string deny_message = {}, bool stop_turn = false);

    bool AnswerConfirmation(const std::string& session_id, const std::string& request_id,
                            const std::string& chosen_option);
    // `answer_json` rides only with PROMPT_OUTCOME_ANSWERED.
    bool AnswerPluginPrompt(const std::string& session_id, const std::string& request_id,
                            v1::PromptOutcome outcome, const std::string& answer_json = {});

    // --- Focus (tab cycling lives in keybinding_dispatch: NextVisibleTab) ---
    void SetFocusedTab(const std::string& tab_id);

    // --- Desired agent/model state (/agent, /model on ANY tab) ---

    // Sets the tab's desired agent/model (unresolved refs; validated by the
    // caller -- /model refs are shape-checked client-side, preset names are
    // validated server-side at create or at the turn-start convergence).
    // The choice is the same state on every tab:
    //   * sessionless tab: rides the CreateSessionRequest when ConnectSlot
    //     creates the session (the first message),
    //   * sessioned tab: converges at the NEXT TURN START, where
    //     SubmitChatTurn sends the core switch (SetAgentPreset / SetModel)
    //     ahead of the turn when the desired value differs from the wire
    //     metadata's effective one -- selection never mutates a live session
    //     directly, so swapping fifteen times costs zero server traffic until
    //     a message is sent. No /-command is involved: the switch works
    //     whatever command plugins the server loads.
    // Either way the status bar reflects the choice immediately (the desired
    // pair in SessionState::Snapshot). Returns false only when the tab does
    // not exist.
    // `is_default`: return to settings.json default_model (see
    // SessionState::DesiredModelIsDefault); `model_ref` is then its ref, or
    // empty when unknown.
    bool StageModel(const std::string& tab_id, const std::string& model_ref,
                    bool is_default = false);
    // `is_default`: follow settings.json default_agent_preset (see
    // SessionState::DesiredAgentIsDefault); `preset_name` is then its name,
    // or empty when unknown.
    bool StageAgentPreset(const std::string& tab_id, const std::string& preset_name,
                          bool is_default = false);

    // Selection persistence, wired by the TUI to its LastSelectionStore (the
    // headless client wires nothing: scripts stay deterministic). Both run
    // outside the state lock: `picked` on the thread that staged the pick
    // (the UI's), `dropped` on the thread whose connect found the pick
    // unhonored -- the RPC worker, or a blocking opener's -- so it must be
    // safe off the UI thread.
    struct SelectionHooks {
        // The user staged an agent and/or model: nullopt = that field
        // unchanged; "" = back to the default.
        std::function<void(const std::optional<std::string>& agent,
                           const std::optional<std::string>& model)>
            picked;
        // A create carrying a REMEMBERED selection started without part of it
        // (the server could not resolve it): forget those fields.
        std::function<void(bool agent, bool model)> dropped;
    };
    void SetSelectionHooks(SelectionHooks hooks);

    // Runs `action` on the RPC worker once the tab's session exists (creating
    // it if needed; single-flight per tab, queued actions share one create).
    // On a sessioned tab, runs inline. `action` receives the session id and
    // must not block.
    void OnTabEnsureSession(const std::string& tab_id,
                            std::function<void(const std::string& session_id)> action);

    // Runs `line` as a SESSIONLESS command (the server's RunSessionlessCommand
    // RPC, executed on the async RPC worker) and surfaces the result on the
    // tab's notice line -- the same display/view_hint routing an on-stream
    // command result gets. Only for tabs without a session; a sessioned tab
    // uses the ordinary SubmitCommand path.
    void RunSessionlessCommand(const std::string& tab_id, const std::string& line);

    // Surfaces `message` on the tab's notice line (a kStatus command-result
    // shape, so the frame renders it like any other outcome). The staging
    // paths (/agent //model on a sessionless tab) report through this.
    void TabNotice(const std::string& tab_id, const std::string& message);

    // Drops the tab's notice line immediately, if one is showing. For the
    // client-native commands (bare /help, /keymap, bare /theme //agent
    // //model opening a picker) that answer by opening an overlay rather than
    // setting a fresh notice -- SubmitCommand/RunSessionlessCommand clear on
    // their own already, since they always produce a new outcome to show.
    // Returns whether there was a notice to clear; see SessionState::ClearNotice.
    bool ClearTabNotice(const std::string& tab_id);

    // Closes the tab's persistent notice (SessionState::DismissPersistentNotice):
    // its [x] clicked, or notice.dismiss. Returns whether there was one.
    bool DismissTabPersistentNotice(const std::string& tab_id);

    // One tick toward the tab's notice self-expiry; see
    // SessionState::TickNotice. Called from TabMaintenance::Run for whichever
    // tab is focused -- GetStateByTab is private, so this is the seam a view
    // helper reaches through rather than reaching into SessionState directly.
    void TickTabNotice(const std::string& tab_id);

    // The tab-less screen's notice line: what a refusal or confirmation says
    // when no tab is open to carry it (a trust answer that failed to save, a
    // mistyped /theme on the welcome screen) -- with only per-tab notices,
    // those were dropped and the prompt just vanished. Expires like a tab's
    // notice (TickAppNotice, from TabMaintenance::Run while no tab is
    // focused); a focused tab's own line takes over, and the pass clears it.
    void AppNotice(const std::string& message);
    // Returns whether there was one to clear.
    bool ClearAppNotice();
    void TickAppNotice(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    std::optional<CommandNotice> CurrentAppNotice() const;

    // --- Rendering ---
    // in render order. `include_tool_output`: see TakeLightSnapshot -- pass
    // true only when about to render the running-tools panel.
    std::vector<TabSnapshot> GetAllTabs(bool include_tool_output = false) const;

    // The focused tab's session id ("" when no tabs, or when the focused tab
    // has no session yet). The session-keyed senders target it.
    std::string FocusedSessionId() const;

    // What scopes the focused tab's /-command catalog: its session id once
    // one exists, else the project root its first message would create the
    // session with (pending_create). Both empty with no focused tab.
    struct CommandScope {
        std::string session_id;
        std::string project_root;
    };
    CommandScope FocusedCommandScope() const;

    // What a tab's session will be (or was) created with: the desired
    // selection over the tab's pending create options. `model_default` and
    // `agent_default` are the staged "back to the default". `sessioned` = a
    // session already exists.
    struct TabSelection {
        bool exists = false;
        bool sessioned = false;
        std::string project_root;
        std::string agent;
        std::string model;
        bool model_default = false;
        bool agent_default = false;
    };
    TabSelection SelectionFor(const std::string& tab_id) const;

    // The focused tab's TAB id ("" when no tabs) -- the UI's handle for it,
    // valid whether or not a session exists yet.
    std::string FocusedTabId() const;
    // The focused tab's shown member's VIEW id ("" when no tabs).
    std::string FocusedViewId() const;
    // Tab `tab_id`'s shown member's VIEW id ("" for no such tab).
    std::string ViewOf(const std::string& tab_id) const;

    // True while the focused tab has a tool mid-call. The render pump polls
    // this every tick (see app.cpp's pump lambda) to force a repaint even
    // with no wire event to bump UiVersion -- a foreground tool that goes
    // quiet for a while (a long `sleep`, a silent build step) otherwise
    // produces no events at all, freezing even the spinner. Cheap: a scan,
    // not a snapshot copy (SessionState::HasRunningTool).
    bool FocusedTabHasRunningTool() const;

    // FocusedTabHasRunningTool's elapsed-time counterpart -- see
    // SessionState::FastestRunningToolElapsedMs.
    std::optional<std::chrono::milliseconds> FocusedTabFastestRunningToolElapsedMs() const;

    // True while ANY tab is busy (SessionState::IsBusy): the tab bar draws a
    // spinner for every busy tab, not only the focused one. Polled by the
    // render pump only when a spinner frame is actually due.
    bool AnyTabBusy() const;

    // Closes (drops) every tab's stream. The ~AppState safety net, not a user
    // verb -- ctrl+w closes ONE tab (CloseTab), quit detaches (DetachAllTabs),
    // and the close confirmation's terminate path goes through
    // EndTabSessions{TERMINATE} + CloseTab.
    void CloseAllTabs();

    // Detaches every tab: the TUI's quit path. Every session this client was
    // attached to keeps running server-side; a turn in flight completes
    // unattended, and the session is resumable/re-attachable afterward.
    void DetachAllTabs();

    // Quit has begun (call before StopRpcQueue): a connect that fails from
    // here on -- the one StopRpcQueue joins, say -- records what it dropped
    // for SendBacklogsBeforeDetach to return, since no frame will show its
    // notice.
    void BeginQuit() { quitting_.store(true, std::memory_order_release); }

    // Quit's "detach" for what the user typed that is not on the wire yet:
    // a slot's backlog whose connect StopRpcQueue discarded (or never ran)
    // connects now and goes out, so the DetachAllTabs after it leaves the
    // server running it, as detach promises. Call between StopRpcQueue and
    // DetachAllTabs, off any UI loop. The connects run concurrently, each
    // bounded by its own deadline (kCreateDeadline). Returns one line per
    // backlog dropped since BeginQuit (this call begins it too) because its
    // connect failed, saying why.
    std::vector<std::string> SendBacklogsBeforeDetach();

    // --- E5 extension seams (host-owned; both optional) ----------------------

    // The shared plugin-attention block (docs/EXTENSIBILITY.md 4.2): a plugin
    // raise WINS over core derivation until cleared; the glyph stays '!'.
    // Called once before any reader thread exists; not thread-of-use safe, the
    // block itself is.
    void SetPluginAttention(plugins::AttentionState* attention) {
        plugin_attention_ = attention;
    }

    // Wakes the 20 Hz pump for state published OUTSIDE any AppState mutator
    // -- PickerController's async fetch completions, e.g. (ARCHITECTURE.md
    // review: picker RPCs used to run synchronously on the loop thread, up to
    // 15 s for a model-discovery refresh). Every ordinary AppState mutation
    // already bumps this same counter at its own entry point; a caller with
    // no AppState state of its own to mutate has no other way to get the same
    // wake. Safe from any thread, like every AppState method that names no
    // thread of its own.
    void NotifyExternalUpdate() { BumpUiVersion(); }

    // Memory bounds for every SessionState created AFTER this call
    // (OpenTab/AttachTab). 0 leaves that bound at its built-in default.
    // RunTui applies ui.json's values right after construction, before any
    // tab can open.
    void SetUiBounds(int scrollback_max_messages, int tool_output_buffer_bytes);

    // DEEP snapshot of ONE tab -- the focused tab, for the frame. The pre-R
    // frame deep-copied EVERY tab (under each tab's lock) two to three times
    // per frame; with the light tab list (GetAllTabs -> TakeLightSnapshot)
    // and this, a frame copies the focused tab once. Keyed by TAB id (the
    // focused handle may be a sessionless tab).
    SessionState::Snapshot GetDetails(const std::string& tab_id) const;

    // Monotonic UI revision, bumped by every mutating entry point. The 20 Hz
    // pump posts a redraw ONLY when this moved (plus a low-rate floor for the
    // editor's debounce gate) -- an idle TUI previously repainted the full
    // frame 20 times per second no matter what.
    uint64_t UiVersion() const {
        return ui_version_.load(std::memory_order_acquire);
    }

    // A hash of every slot's (id, SessionState::ToolsVersion) -- a group's
    // members included -- "did anything the running-tools panel renders
    // change on ANY tab". The panel's render
    // cache keys on this (plus the tab count and the theme epoch, see
    // frame_renderer.hpp) instead of UiVersion, so text/thinking deltas --
    // which bump UiVersion once per wire event but change nothing the panel
    // shows -- no longer trigger the panel's rebuild-and-fetch. Locks mtx_
    // (the tabs vector), like GetAllTabs next to which the caller already
    // runs; each per-tab read is a lock-free atomic load.
    uint64_t ToolsVersion() const;

    // Joins the async RPC worker (rpc_queue.hpp; RequestScrollback and
    // friends). Call once, after the render pump stops posting frames and
    // BEFORE CloseAllTabs() -- a queued job's completion callback touches
    // SessionState/AppState the same way a reader thread's dispatch does,
    // and CloseAllTabs() tears down the very tabs a straggling job would
    // publish into.
    // Also drains the stream closer (see closer_): every queued Detach/Close
    // runs before this returns, so no stream thread outlives AppState.
    void StopRpcQueue() {
        rpc_queue_.Stop();
        bulk_queue_.Stop();
        closer_.Stop();
    }

    // True if any queue StopRpcQueue() joins has a job queued or running --
    // callable before it to decide whether its join (unbounded against
    // whatever job is currently executing) is worth warning about; see
    // RpcQueue::Busy. All three: a bulk ListModels refresh or a stream
    // closer's Detach blocks the join just the same.
    bool RpcQueueBusy() const {
        return rpc_queue_.Busy() || bulk_queue_.Busy() || closer_.Busy();
    }

    // True if any slot has actions waiting for its ConnectSlot to land
    // (SubmitChatTurn/SubmitCommand/OnTabEnsureSession's queued closures),
    // or still being drained onto the wire once it has. A tab's state reads
    // Idle until its first queued message is sent: GetAllTabs counts its
    // unit's backlog in TabSnapshot::unit_busy, which AnyWorkInFlight
    // (keybinding_dispatch.hpp) reads; this covers every slot, a closed
    // tab's connect still queued among them. Quit's
    // StopRpcQueue() DISCARDS the RPC queue rather than draining it (see
    // rpc_queue.hpp), so without this a message typed into a sessionless tab
    // moments before quit was silently dropped with no confirmation shown;
    // the confirmation's "detach" sends it (SendBacklogsBeforeDetach). A
    // first message still waiting on its tab's selection check or a choice
    // (NoteSelectionCheck) counts too, on an open tab.
    bool HasQueuedWork() const;

    // A first message on `tab_id` waits on the picker -- its selection check
    // (the agent/model listings are out), then a choice, asked or queued
    // behind another tab's -- `begun`; or no longer does. Queued work
    // the tab's close and quit ask about, like a backlog: TabSnapshot's
    // unit_busy and HasQueuedWork count it while the tab is open. The
    // message itself stays the picker's (SettleChecksAtClose). Loop thread.
    void NoteSelectionCheck(const std::string& tab_id, bool begun);

    // Escape hatch: runs an arbitrary job on the same async RPC worker,
    // off the loop thread. For a call site that needs a blocking AppState
    // method itself (AttachTab/ResumeTab, whose CreateSession/Attach RPCs
    // carry 5s deadlines; ConnectSlot likewise) run off-thread, without
    // widening that method's own contract
    // -- every AppState method's locking (bar the few that name their
    // thread) is already safe from any thread,
    // so this relocates WHERE it runs rather than changing what it does or
    // returns, which matters here because the blocking tab openers'
    // synchronous contract is load-bearing for the existing E2E
    // test suite (app_state_test.cpp) and for callers that legitimately
    // need it immediately (headless mode, tests).
    //
    // `must_run` defaults to TRUE: everything routed through this hatch
    // today resolves a latch or a user action (ConnectSlot's queued
    // sends, the picker's DeleteSession) and must never be dropped by the
    // queue's eviction (rpc_queue.hpp). A genuinely droppable keystroke-
    // class job (RequestSuggestPaths) submits directly with must_run=false.
    //
    // `lane`: kBulk for listing-sized work a user waits on only inside its own
    // overlay (picker fetches, ListModels' up-to-15 s discovery refresh, a
    // delete). One FIFO worker ran those ahead of the first message's
    // ConnectSlot, @-mention suggestions and scrollback refreshes; the bulk
    // lane is its own worker, so a slow listing delays only other listings.
    enum class RpcLane { kInteractive, kBulk };
    void RunOnRpcQueue(std::function<void()> job, bool must_run = true,
                       RpcLane lane = RpcLane::kInteractive) {
        (lane == RpcLane::kBulk ? bulk_queue_ : rpc_queue_).Submit(std::move(job), must_run);
    }

private:
    // One session this client may hold a stream to, whichever tabs show it --
    // a popped-out member and its unit's tab share one. Keyed by its VIEW id
    // ("v<n>"). A slot without a stream is a sessionless tab's (its session
    // is created by the first message), a stored member's transcript (a
    // message resumes it), or one being attached.
    struct SessionSlot {
        std::string slot_id;
        std::string session_id;                   // empty until the session exists
        std::shared_ptr<SessionState> state;      // never replaced for the slot's life
        std::shared_ptr<SessionClient::Stream> stream;

        // How ConnectSlot brings the session in: Attach (a member known to be
        // open -- an attach the server refuses leaves a stored view), else
        // the CreateOptions (a create, or resume_session_id's resume).
        bool attach = false;
        // The attach drives from the start (a fork this client made); else
        // AttachModeForLocked decides.
        bool attach_driver = false;
        SessionClient::CreateOptions pending_create;

        // Single-flight connect (the per-slot form of the queue-and-create
        // pattern that used to live in RunTui's create_session_and_run).
        // `ensuring` is set by whichever thread runs ConnectSlot; `pending` is
        // pushed by any thread under mtx_ and drained once the connect
        // resolves. A failed connect drops the pending actions -- their
        // senders see the slot's visible error notice.
        bool ensuring = false;
        std::vector<std::function<void(const std::string& session_id)>> pending;

        // True from the moment the connect resolves (the stream becomes
        // visible) until the drained backlog is on the wire. Gates the
        // sessioned fast paths: a submit landing in the attach window would
        // otherwise overtake the still-pending backlog, and the server --
        // receiving the LATER-queued message first -- starts ITS turn, so the
        // backlog entries arrive mid-turn and are STEERED (injected) instead
        // of running their own turns. FIFO submission order is the contract
        // the stacked-sends guarantee rests on.
        bool draining = false;

        // When the last reason to keep it went (SweepSlots); nullopt while one
        // holds.
        std::optional<std::chrono::steady_clock::time_point> released_at;

        // The stream died on the transport (WireOnClosed) and the slot comes
        // back on its own (ReconnectSlots); input is refused meanwhile.
        struct Reconnect {
            bool active = false;
            bool queued = false;      // a reconnect job holds it
            bool connecting = false;  // its ConnectSlot is next (ReconnectSlot)
            bool failed = false;      // gave up; the next submit starts over
            bool driver = false;      // the dead stream drove: the new one does
            bool turn_lost = false;   // a turn ran when it died
            // Made since a stream of this slot last delivered an event: one
            // that dies before any counts on, so a server that dies again
            // at once is not retried for ever.
            int attempts = 0;
            std::chrono::steady_clock::time_point due{};
            std::string error;        // the last connect's refusal (ConnectSlot)
        };
        Reconnect reconnect;
    };

    // One tab: a unit and the member it shows.
    struct Tab {
        std::string tab_id;
        UnitKind kind = UnitKind::kSession;
        std::string unit_id;      // the root session ("" while sessionless), or the group
        bool popped_out = false;
        std::string title;        // a group's name (a session unit's is its root's)
        std::string root_slot;    // a session unit's root: kept attached
        std::string shown_slot;   // the member its chat shows
        int selection_checks = 0;   // first messages waiting on one (NoteSelectionCheck)
    };

    // One unit's WatchSessions call, on a thread of its own.
    struct UnitWatch {
        std::shared_ptr<SessionClient::CallCanceller> cancel;
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> ended;   // the call returned
    };

    // Applies a ServerEvent from a slot's own stream to that slot's state
    // (`target`; null once the slot is gone -- a late event of a detached
    // stream goes nowhere). Handles derived state (state_, tokens, pending
    // modals) and the launch announcements.
    void DispatchToSlot(const std::shared_ptr<SessionState>& target, const v1::ServerEvent& event);

    // Lock order: mtx_ before a SessionState's own lock, never the reverse
    // (GetAllTabs, GetDetails and EndTabSessions read a state under mtx_). A
    // per-frame poll still copies the state pointers out and reads them
    // unlocked, so a slow state never holds the app lock.
    mutable std::mutex mtx_;
    std::vector<Tab> tabs_;             // render order
    std::list<SessionSlot> slots_;     // a list: a slot's address survives another's coming and going
    uint64_t next_tab_seq_ = 0;    // tab_id minting ("t1", "t2", ...)
    uint64_t next_slot_seq_ = 0;   // view id minting ("v1", "v2", ...)
    std::string focused_id_;       // the focused tab ("" => none)
    SelectionHooks selection_hooks_;
    std::optional<CommandNotice> app_notice_;   // AppNotice; under mtx_

    // What the client knows of every open unit's members (unit_index.hpp).
    UnitIndex index_;
    // Blocking launches heard since the last ApplyFollows: launcher -> its
    // newest blocking run. Bounded by the member index.
    std::map<std::string, std::string> follows_;
    bool follow_ = true;
    // One watch per unit top / group ("r:<top>", "g:<group>"), for every open
    // tab's unit that has members.
    std::map<std::string, UnitWatch> watches_;
    // Streams an attach refusal let go of while the closer was stopping
    // (shutdown): the teardown closes them.
    std::vector<std::shared_ptr<SessionClient::Stream>> refused_streams_;

    // ui.json bounds (0 = built-in default), applied to every new SessionState.
    int scrollback_max_messages_ = 0;
    int tool_output_buffer_bytes_ = 0;

    std::atomic<uint64_t> ui_version_{0};
    void BumpUiVersion() { ui_version_.fetch_add(1, std::memory_order_acq_rel); }
    // Bumps on scope exit, i.e. AFTER the mutation the bump announces. A
    // bump at a method's entry let the pump post, and TabMaintenance latch
    // the new version, before the change landed -- that frame rendered the
    // old state and nothing re-rendered it until an unrelated event.
    struct UiVersionBumpOnExit {
        AppState& app;
        ~UiVersionBumpOnExit() { app.BumpUiVersion(); }
    };

    // T2: the async unary RPC worker backing RequestScrollback (and, over
    // time, the other calls app.cpp used to make on the loop thread). One
    // queue for the whole app, not per tab -- a single worker gives FIFO
    // ordering for free, so e.g. a queued delete can never race ahead of a
    // list queued after it.
    RpcQueue rpc_queue_;
    RpcQueue bulk_queue_;   // see RunOnRpcQueue's `lane`
    // Stream teardown off the loop thread: Stream::Close/Detach join the
    // reader and writer (Detach waits up to ~2 s each on a wedged server),
    // and CloseTab/EndTabSessions used to pay that on the UI thread -- the
    // whole TUI froze for seconds per stream in a group. The tab leaves the
    // model at once; its stream closes here, in FIFO order (a group's
    // Detach runs before its Close). Drained, not discarded, on stop.
    RpcQueue closer_{kStreamCloserQueueCapacity, /*drain_on_stop=*/true};

    std::shared_ptr<SessionClient> client_;
    std::function<grpc::Status()> server_recovery_;   // SetServerRecovery; under mtx_

    // E5 seams (see the setters above).
    plugins::AttentionState* plugin_attention_ = nullptr;

    // Teardown latch (fix for "subagent attached concurrently with quit is
    // never detached"): set as the FIRST act of CloseAllTabs/DetachAllTabs,
    // BEFORE the slots are drained. Every path that would open a stream
    // (ConnectSlot, a watch's attach) checks it, so nothing opens a stream
    // that no teardown will ever detach.
    std::atomic<bool> shutting_down_{false};
    // BeginQuit: a connect that fails from then on records what it dropped
    // in quit_failures_ (guarded by mtx_), since its notice is never drawn.
    std::atomic<bool> quitting_{false};
    std::vector<std::string> quit_failures_;

    // --- Lookups: unlocked, mutex held by caller ---
    Tab* FindTabLocked(const std::string& tab_id);
    const Tab* FindTabLocked(const std::string& tab_id) const;
    SessionSlot* FindSlotLocked(const std::string& slot_id);
    const SessionSlot* FindSlotLocked(const std::string& slot_id) const;
    // The slot a tab-keyed call means: a tab id names its shown member's
    // slot, a view id its own.
    SessionSlot* SlotForLocked(const std::string& id);
    const SessionSlot* SlotForLocked(const std::string& id) const;
    // Session-keyed (wire routing, the senders): only slots with a session.
    SessionSlot* FindSlotBySession(const std::string& session_id);
    const SessionSlot* FindSlotBySession(const std::string& session_id) const;
    std::shared_ptr<SessionClient::Stream> GetStream(const std::string& session_id);

    // A new slot (fresh state, bounded), appended; returns its id.
    std::string NewSlotLocked(const std::string& session_id);
    // The slot for member `session_id`, made when there is none: attached
    // when the index has it open, else a stored view. Seeds its label.
    std::string MemberSlotLocked(const std::string& session_id);
    // Whether a slot without a stream still has to be connected (an attach
    // or a resume not tried yet, nothing in flight).
    static bool NeedsConnect(const SessionSlot& slot);
    // Whether a slot holds actions not on the wire yet: queued for its
    // connect, or the connect's backlog still draining (`draining`; its
    // stream is up and its queue moved off, so `pending` alone misses it).
    static bool SlotHasBacklog(const SessionSlot& slot) {
        return !slot.pending.empty() || slot.draining;
    }
    // Whether `session_id` is in tab `tab`'s unit, as the index knows it.
    bool InUnitLocked(const Tab& tab, const std::string& session_id) const;
    // The unit's rows, the root first (TabSnapshot::members).
    std::vector<MemberRow> UnitRowsLocked(const Tab& tab) const;
    // A session unit as the store has it -- its top and every session under
    // it, live or ended: the kUnitListingMaxMembers most recently active, the
    // top always, and none whose launcher chain the cap cut -- into the
    // member index, oldest first: a tab opened on a unit knows its members before
    // any of them launches again. `top` is the unit's top ("" when
    // `session_id` is taken to top its own; one the listing says sits under
    // another top lists that top's unit). Blocking (the listing); the lock is
    // taken only to record it. Whether the top was listed live.
    bool ListUnit(const std::string& session_id, std::string top);
    // Starts the watch of tab `tab_id`'s unit when it has members besides
    // its root.
    void WatchIfMembers(const std::string& tab_id);
    // Drops from a capped unit listing every row whose launcher chain
    // reaches neither `top` nor a member the index has.
    void DropUnreachableLocked(std::vector<v1::SessionSummary>& rows,
                               const std::string& top) const;
    // StopMember's TERMINATE on the stream it now holds: the closer ends
    // it, the member index marks it gone, and a tab showing it gets a stored
    // view in a fresh slot (resumed by a message) -- the old slot, and the
    // stream's last events with it, go.
    void TerminateAttached(const std::string& session_id);
    // Why a slot stays: a tab's root or shown member, a connect or backlog in
    // flight, or a question waiting on the user.
    bool SlotNeededLocked(const SessionSlot& slot) const;
    // How an attach slot's stream attaches: a driver for a fork, and for a
    // run under a unit top this client drives (a tab it started); an
    // observer otherwise -- watching takes nothing from whoever drives it,
    // and the first input here promotes it.
    AttachMode AttachModeForLocked(const SessionSlot& slot) const;
    // Every slot no tab needs and nothing else keeps, erased now; their
    // streams are returned for the caller to close outside the lock.
    std::vector<std::shared_ptr<SessionClient::Stream>> DropUnneededSlotsLocked();
    // The watch a tab's unit takes ("" none yet: sessionless).
    std::string WatchKeyLocked(const Tab& tab) const;
    // Starts the watch for tab `tab`'s unit unless it is running.
    void EnsureWatchLocked(const Tab& tab);
    // Watches no open tab's unit takes any more, moved out for the caller
    // to stop outside the lock.
    std::vector<UnitWatch> TakeUnusedWatchesLocked();
    // Cancels and joins (closer_ when it runs, else inline).
    void StopWatches(std::vector<UnitWatch> watches);
    // The watch thread's body and its event handler.
    void RunWatch(const std::string& key, const v1::WatchSessionsRequest& request,
                  const std::shared_ptr<SessionClient::CallCanceller>& cancel);
    void OnWatchEvent(const v1::WatchSessionsRequest& request, const v1::SessionStatusEvent& event);
    // Starts connecting slots on the RPC worker.
    void ConnectLater(const std::vector<std::string>& slot_ids);

    // Not the UI thread: brings slot `slot_id`'s session in -- creates the
    // session for a sessionless tab (Stream::Open with the staged
    // create-options), resumes a stored one, or attaches an open member --
    // registers the stream, then drains the slot's pending actions. Returns
    // the session id ("" on refusal, with the error surfaced visibly on the
    // slot; an attach refused leaves a stored view, quietly).
    // `for_queued`: the connect is only for the slot's pending actions --
    // with none left (a failed connect ahead of it dropped them, its notice
    // saying so), it makes no session and returns "" with nothing more to
    // say.
    std::string ConnectSlot(const std::string& slot_id, bool for_queued = false);

    // Kicks ConnectSlot onto the RPC worker for the actions just queued on
    // the slot (callers hold no lock).
    void RunEnsure(const std::string& slot_id);

    // How a send the stream REFUSED is reported: kError marks the tab
    // errored (OnError); kKeepPending only raises a notice (OnSendFailed),
    // leaving the prompt being answered up for a retry -- clearing it would
    // strand the server worker parked on the answer.
    enum class SendRefusal { kError, kKeepPending };
    // The shared shape of every outbound ClientEvent: resolve the session's
    // stream (a stream-less tab says so), refuse an ended session, let `fill`
    // build the event (false: nothing to send), send it, surface a refusal.
    // `what` completes "cannot <what>: ...". Bumps UiVersion on the way out.
    // True when the event went out.
    bool SendOnStream(const std::string& session_id, const std::string& what,
                      const std::function<bool(v1::ClientEvent&)>& fill,
                      SendRefusal refusal = SendRefusal::kError);
    // An answered prompt: clear it and re-derive the tab's state (the worker
    // was parked on this answer; nothing else moves the tab off Waiting).
    void ResolvePending(const std::string& session_id, const std::string& request_id);
    // Refuses VISIBLY when the tab's session has ended (wire SessionEnded /
    // stream close): the server drops everything for a terminated session --
    // usually silently -- so a send into it must not be queued. Returns true
    // (and surfaces the error on the tab) when sending must stop. `verb`
    // words the refusal ("send", "answer", "cancel").
    bool RefuseIfEnded(const std::string& session_id, const char* verb);
    // OWNING copy: a raw pointer here escaped the lock and could be destroyed
    // by CloseTab (which erases the TabEntry and drops the shared_ptr) while
    // the reader thread was still between the lookup and the call.
    std::shared_ptr<SessionState> GetState(const std::string& session_id) const;
    // TAB-keyed variant (a sessionless tab has no session id to look up by).
    std::shared_ptr<SessionState> GetStateByTab(const std::string& tab_id) const;

    // Applies the resolved ui.json bounds (0 = built-in default) to a
    // freshly constructed SessionState -- identical in OpenTab and AttachTab.
    void ApplyUiBounds(SessionState& state) const;
    // Wires the stream's on-closed handler (transport-death vs. attach-refusal
    // vs. clean-close routing) to the slot's own state: a stream closing after
    // its slot was swept tells nobody (a newer slot of the session is not
    // its).
    // An `attached` stream the server refuses turns its slot into a stored
    // view instead (no error: the member ended, its transcript stays).
    // A stream that died on the transport makes its slot reconnect
    // (ReconnectSlots) instead.
    void WireOnClosed(SessionClient::Stream& stream, const std::weak_ptr<SessionState>& state,
                      const std::string& slot_id, bool attached);
    // WireOnClosed's transport death: lets the dead stream go and arms the
    // slot's reconnect. False when the slot is not the stream's any more, has
    // no session, or the client is going (the death is then an error).
    bool BeginReconnect(SessionClient::Stream& stream, SessionState& state,
                        const std::string& slot_id);
    // One reconnect job (ReconnectSlots): the server brought back once, then
    // each slot's attempt.
    void RunReconnects(const std::vector<std::string>& slot_ids);
    // One slot's attempt, after the recovery said `server`: attach (live) or
    // resume (stored) through ConnectSlot.
    void ReconnectSlot(const std::string& slot_id, const grpc::Status& server);
    // A failed attempt: the next one scheduled from `now`, or -- the attempts
    // spent, or `give_up` -- the tab says it gave up.
    void RetryOrGiveUp(const std::string& slot_id, const std::string& reason,
                       std::chrono::steady_clock::time_point now, bool give_up = false);
    // A reconnecting slot's refusal of input (the Submit* entries); a slot
    // that gave up starts over. Caller holds mtx_; returns the state to tell
    // (null when not reconnecting) and whether it started over.
    std::shared_ptr<SessionState> RefuseWhileReconnectingLocked(SessionSlot& slot,
                                                                bool& restarted);
    // A stream whose events land in `state`.
    std::shared_ptr<SessionClient::Stream> MakeSlotStream(const std::shared_ptr<SessionState>& state);
};

// An ErrorEvent as the notice line shows it: the message, its taxonomy
// (category, HTTP status) when the server stated one, and "[non-retryable]"
// only for a categorized failure -- a session error (a hook's rejection, a
// full backlog) carries no category, and tagging it called every one of
// them a provider failure not worth retrying.
std::string ErrorEventText(const v1::ErrorEvent& error);

}  // namespace minimal::client
