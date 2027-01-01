#pragma once

// SessionState's components (state.hpp). Plain classes owned by SessionState
// and guarded by ITS mutex: no locking here, every method runs with the
// owner's mtx_ held. The facade keeps the orchestration of events that span
// components (turn end, page apply, rewind, resync) and the derived tab
// state; each component keeps one concern's data and rules.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "minimal/client/session_types.hpp"
#include "minimal/v1/session_service.pb.h"
#include "minimal/common/units.hpp"
#include "minimal/client/session_state_policy.hpp"

namespace minimal::client {

// The modal requests a session can be parked on, shown one at a time:
// presented FIFO, whatever their kind. A request arriving while another is
// shown waits its turn -- it used to drop the one shown, which nothing then
// answered, and a worker parked on it waited forever (concurrent prompts are
// allowed: a parallel-safe tool can prompt from the pool). The same request
// id arriving again (a replay after reattach) replaces its entry in place.
class PendingPrompts {
public:
    using Request = std::variant<PendingPermission, PendingConfirmation, PendingPluginPrompt>;
    // A request and when it arrived: a process-wide sequence, so the prompts
    // of a unit's several sessions order oldest first (AppState::UnitPrompts).
    // A replay keeps its first arrival.
    struct Entry {
        Request request;
        std::uint64_t arrival = 0;
    };

    void SetPermission(PendingPermission request);
    void SetConfirmation(PendingConfirmation request);
    void SetPluginPrompt(PendingPluginPrompt request);

    // Clears whichever pending request has `request_id`; true when one did.
    bool ClearFor(std::string_view request_id);
    void ClearAll();
    // Resync: drops every request `open` does not list (answered or withdrawn
    // inside the gap, its dismissal lost); true when one went.
    bool RetainOnly(const std::set<std::string>& open);
    bool Any() const { return !queue_.empty(); }

    // The request shown now, under its kind's accessor (the others nullopt).
    std::optional<PendingPermission> permission() const;
    std::optional<PendingConfirmation> confirmation() const;
    std::optional<PendingPluginPrompt> plugin_prompt() const;
    // Every request, in arrival order (the one shown first).
    const std::deque<Entry>& entries() const { return queue_; }

private:
    void Push(Request request);
    template <typename T>
    std::optional<T> Front() const {
        if (queue_.empty()) return std::nullopt;
        const T* front = std::get_if<T>(&queue_.front().request);
        return front != nullptr ? std::optional<T>(*front) : std::nullopt;
    }

    std::deque<Entry> queue_;
};

// The session's tool rows (the running-tools panel's data), keyed by
// tool_use_id -- dispatch is parallel, so several rows run at once and finish
// in completion order. A BACKGROUND row is the exception every sweep makes:
// its launching call was acked, but its detached process keeps running until
// its own terminal BackgroundTaskEvent, possibly many turns later
// (IsLiveBackground).
class ToolRunTracker {
public:
    static bool IsLiveBackground(const ToolExecutionState& row) {
        return row.is_background && row.started;
    }

    void SetOutputCap(int bytes) { output_cap_bytes_ = bytes; }

    // A row with this id exists, running or finished (a redelivered start).
    bool Has(std::string_view tool_use_id) const;
    // Opens a running row.
    void Start(const v1::ToolExecutionEvent& evt);
    // Appends live output to the running row's split working buffer (head,
    // then a tail compacted at twice its budget: session_types.hpp); the
    // exact head + marker + tail cap is applied at publish (Copy).
    void OutputDelta(const std::string& tool_use_id, const std::string& chunk);
    enum class Finished { None, Foreground, Background };
    // Records the finish on the running row. A background row stays running:
    // only its own terminal event ends it.
    Finished Finish(const std::string& tool_use_id, const v1::ToolExecutionEvent& evt);
    // Promotes/updates the row, or reopens one; true when it reopened (no
    // row existed).
    bool BackgroundTask(const v1::BackgroundTaskEvent& evt);

    // Turn end: drops every row but live background ones.
    void SweepForTurnEnd();
    // Resync: drops running FOREGROUND rows (a dropped finish event would
    // leave them running forever).
    void SweepForResync();
    // Drops every row `drop` names (the /-command rows' own lifetime rules).
    void EraseIf(const std::function<bool(const ToolExecutionState&)>& drop);

    // MaybeGoIdle's question: a foreground row still running.
    bool AnyForegroundRunning() const;
    bool AnyRunning() const;
    // Running FOREGROUND rows whose tool can move to the background (alt+b).
    std::size_t CountBackgroundable() const;
    // Absent (swept) or no longer running.
    bool Done(std::string_view tool_use_id) const;
    std::optional<std::chrono::milliseconds> FastestRunningElapsed() const;
    const std::vector<ToolExecutionState>& rows() const { return rows_; }
    // The snapshot copy; see ToolRunTracker::Copy.
    std::vector<ToolExecutionState> Copy(bool include_output) const;

    // See SessionState::ToolsVersion. Readable without the owner's lock.
    std::uint64_t Version() const { return version_.load(std::memory_order_acquire); }
    void BumpVersion() { version_.fetch_add(1, std::memory_order_release); }

private:
    std::vector<ToolExecutionState> rows_;
    std::atomic<std::uint64_t> version_{0};
    int output_cap_bytes_ = kDefaultToolOutputBufferBytes;
};

// The transcript window: keyset pages of persisted rows (descending by seq,
// front = newest), bounded at max_messages and kScrollbackWindowMaxBytes
// (whichever binds first), plus what rides with them -- the
// context compactions, the optimistic user-turn echoes the persisted rows
// retire, the "load older" latch, and the refresh bookkeeping the frame's
// refresh state machine reads (refresh_seq / refresh_succeeded / the failure
// streak / the rewind epoch).
class ScrollbackWindow {
public:
    // What an applied page proved persisted: the facade retires the live
    // segments it covers (LiveTurnBuffer::Retire).
    // An assistant text or thinking block the page carries, and its row's seq.
    struct Block {
        std::int64_t seq = -1;
        std::string text;
    };
    struct Coverage {
        // The page was merged: an empty delta or older page is not, while one
        // of rows already held is -- its rows still prove what persisted. A
        // replace (after a resync or redo) is applied even empty: it is the
        // window's new truth.
        bool applied = false;
        std::set<std::string> answered_tool_ids;
        std::vector<Block> assistant_text;
        std::vector<Block> assistant_thinking;
    };

    void SetMaxMessages(int max_messages) { max_messages_ = max_messages; }

    // See SessionState::ApplyScrollbackPage. When `newest`, ends any failure
    // streak and resolves the refresh attempt (refresh_seq) -- only a
    // newest-slice fetch is what the frame's refresh latch waits on, and an
    // older page answering says nothing of it.
    Coverage ApplyPage(const v1::GetMessagesResponse& resp, bool delta, bool newest = true);
    // See SessionState::OnSessionRewound: trims the window (and compactions)
    // to the active transcript, or clears it for a redo; drops the echoes;
    // bumps the rewind epoch. Resolves no refresh: the fetch in flight
    // across it resolves itself (DiscardStale).
    void Rewind(std::int64_t truncated_to_seq, std::int64_t active_last_seq);
    // See SessionState::OnResyncRequired: the next newest fetch REPLACES the
    // window (rows and compactions) instead of merging a delta onto it -- a
    // rewind the gap swallowed reuses seqs, so nothing held can be trusted
    // by seq. Bumps the rewind epoch (an in-flight fetch is stale; the chat
    // view drops what it keyed by seq). With a snapshot, the echoes are
    // reconciled against the turns the server still has queued.
    void Resync(const v1::ResyncSnapshot* snapshot);
    void MergeCompaction(const v1::CompactionEvent& evt);

    // --- the optimistic echoes (Snapshot::pending_user_messages) ---
    void SubmitEcho(const std::string& text);
    void EchoQueued(std::uint64_t turn_id, const std::string& text, bool steered);
    void EchoStarted(std::uint64_t turn_id);
    // Removed: drops the echo. Not removed (already popped): keeps it, and
    // returns true when an echo with that id exists -- the facade says the
    // cancel lost the race.
    bool EchoCanceled(std::uint64_t turn_id, bool removed);
    void ClearEchoes() { echoes_.clear(); }
    const std::vector<PendingUserMessage>& echoes() const { return echoes_; }

    // --- refresh bookkeeping ---
    // A failed attempt. A newest fetch's resolves it and extends the streak
    // (returned); an older page's counts for nothing (0).
    int NoteFailure(bool newest = true);
    // A superseded response (a rewind landed while it was in flight).
    void DiscardStale(bool newest = true);
    std::uint64_t refresh_seq() const { return refresh_seq_; }
    bool refresh_succeeded() const { return refresh_succeeded_; }
    std::uint64_t rewind_epoch() const { return rewind_epoch_; }

    // --- the "load older" latch (SessionState::TryBeginOlderFetch) ---
    bool TryBeginOlderFetch();
    void EndOlderFetch() { older_fetch_pending_ = false; }

    // --- reads ---
    std::int64_t NewestSeq() const { return page_->empty() ? -1 : page_->front().seq(); }
    // The after_seq a newest refresh asks from: NewestSeq, or -1 (a plain
    // newest page) while a resync's replace is pending.
    std::int64_t DeltaCursor() const { return replace_pending_ ? -1 : NewestSeq(); }
    // The server's newest seq as far as the window knows: a resync's last
    // seq until its replace lands (the window may still hold rows a rewind
    // in the gap cut), else NewestSeq. Anything persisted later lands past it.
    std::int64_t PersistedFloor() const { return resync_last_seq_.value_or(NewestSeq()); }
    bool has_earlier() const { return has_earlier_; }
    std::int64_t last_loaded_seq() const { return last_loaded_seq_; }
    bool trimmed() const { return trimmed_; }
    bool gap() const { return gap_; }
    // The rows, shared: what a snapshot holds never changes under it.
    std::shared_ptr<const std::vector<v1::StoredMessage>> page_view() const { return page_; }
    const std::shared_ptr<const std::vector<v1::CompactionEvent>>& compactions_view() const {
        return compactions_shared_;
    }

private:
    template <typename Range>
    void MergeCompactions(const Range& incoming);
    void RetireEchoes(const v1::GetMessagesResponse& resp);
    void ReconcileEchoes(const v1::ResyncSnapshot& snapshot);
    // The rows, to change: copied first while a snapshot still holds them,
    // else changed in place (see page_).
    std::vector<v1::StoredMessage>& MutableRows();
    // The rows, emptied to be refilled: never a copy.
    std::vector<v1::StoredMessage>& ClearedRows();

    // BOUNDED by max_messages_ and kScrollbackWindowMaxBytes: loading older
    // pages beyond either evicts from the newest end and sets trimmed_ -- an
    // unbounded append let a long PageUp materialize a 1M-token transcript in
    // client memory.
    // The window's ONE copy of its rows, shared copy-on-write with the
    // snapshots that hold it (page_view): every change goes through
    // MutableRows/ClearedRows, which copy only while a holder reads the
    // current rows -- so a holder's rows never change, and its pointer is a
    // sound cache key (the chat view's) -- and otherwise change them in
    // place. Before, the window kept a private copy beside the shared one
    // and copied it whole on every apply.
    std::shared_ptr<std::vector<v1::StoredMessage>> page_ =
        std::make_shared<std::vector<v1::StoredMessage>>();
    // Deduplicated on (at_seq, created_at): a live event and the page that
    // later carries the same record are one row. Ascending by at_seq.
    std::vector<v1::CompactionEvent> compactions_;
    std::shared_ptr<const std::vector<v1::CompactionEvent>> compactions_shared_ =
        std::make_shared<const std::vector<v1::CompactionEvent>>();
    std::vector<PendingUserMessage> echoes_;   // FIFO, retired by their persisted rows
    // The newest user row that retired an echo (RetireEchoes): each row
    // retires one, once, however many fetches return it.
    std::int64_t echo_rows_through_ = -1;
    // A TurnStartedEvent that beat its TurnQueuedEvent here (the server emits
    // the ack after the push, and the worker may pop in between): applied
    // when the ack names the echo. Only the newest such id matters.
    std::uint64_t started_before_ack_ = 0;
    std::int64_t last_loaded_seq_ = -1;        // oldest seq held: the next load-older's cursor
    bool has_earlier_ = false;
    bool trimmed_ = false;
    bool gap_ = false;
    int max_messages_ = kDefaultScrollbackWindowMaxMessages;
    bool older_fetch_pending_ = false;
    std::uint64_t refresh_seq_ = 0;
    bool refresh_succeeded_ = false;
    int failures_ = 0;   // consecutive resolved-failed fetches
    std::uint64_t rewind_epoch_ = 0;
    // Resync: the next newest non-delta apply replaces the window.
    bool replace_pending_ = false;
    // Resync: the snapshot's last_seq, what an echo submitted before the
    // replace lands takes as its baseline (the window's own newest may name
    // rows a swallowed rewind cut). Cleared by the replace.
    std::optional<std::int64_t> resync_last_seq_;
};

// The live half of the current turn: the arrival-ordered segments (text,
// thinking, tool markers) the chat view renders while the turn streams, the
// flat text/thinking accumulations retirement matches against, and the turn
// identity (turn_seq / turn_ended) that keys stream recreation and the
// turn-aware clears. Arming a new turn is reported, not acted on: whether a
// turn is IN FLIGHT is the facade's (it spans submit, the terminal events and
// the idle derivation).
class LiveTurnBuffer {
public:
    // Caps: kLiveTextCapBytes and kMaxLiveSegments (client/session_state_policy.hpp). The
    // NEWEST segments are kept; on overflow the live_view_truncated latch
    // stands (the status bar reports it) -- never a synthetic row.

    // Consumes the "last turn ended" flag: true when this starts a new turn
    // (turn_seq bumped, both flat accumulations cleared).
    bool Arm();
    // A text / thinking delta. Arms the turn when it is the turn's first
    // event; returns whether it did.
    bool AppendText(std::string_view text);
    bool AppendThinking(std::string_view text);
    // A tool call's (or reopened background row's) marker in the same
    // arrival-order timeline.
    void PushToolMarker(const std::string& tool_use_id);
    void EndBlock() { is_streaming_ = false; }
    // The stream had a gap (a resync) while a turn ran: the next text/thinking
    // segment may continue a block the gap swallowed the start of
    // (head_missed). `last_seq`: the transcript's newest seq at the gap (the
    // resync snapshot's) -- the block persists past it. A turn's end, a
    // retried attempt and a rewind drop the mark: what streams next starts
    // whole.
    void MarkGap(std::int64_t last_seq) { gap_after_seq_ = last_seq; }
    void EndTurn() {
        is_streaming_ = false;
        turn_ended_ = true;
        gap_after_seq_.reset();
    }

    // Turn end: each Tool marker keeps a copy of its row's final state (the
    // turn-end sweep drops the row; the marker stays until the refresh
    // retires it). Live background rows are skipped: they outlive the turn.
    void CaptureFinalTools(const std::vector<ToolExecutionState>& rows);
    // Content-matched retirement after a page apply (see
    // LiveTurnBuffer::Retire). `tool_done(id)`: whether a
    // tool's marker may retire once its result row is persisted.
    void Retire(const std::set<std::string>& answered_tool_ids,
                const std::vector<ScrollbackWindow::Block>& assistant_text,
                const std::vector<ScrollbackWindow::Block>& assistant_thinking,
                const std::function<bool(const std::string&)>& tool_done);
    // A rewind: the transcript moved under the turn; nothing streamed next
    // continues a block from before it.
    void ForgetGap() { gap_after_seq_.reset(); }
    // The newest transcript seq the window holds, after every page apply and
    // rewind: what a segment opened from now on is stamped with
    // (LiveTurnSegment::opened_after_seq).
    void NotePersistedThrough(std::int64_t seq) { persisted_through_ = seq; }
    // A page applied: what is persisted only grows. An older page evicting
    // the window's newest rows lowers its newest seq, not the transcript's
    // -- taken as the floor, a block of an earlier turn retired a segment
    // opened after it. (A rewind or a resync, which do cut, set it.)
    void RaisePersistedThrough(std::int64_t seq) {
        persisted_through_ = std::max(persisted_through_, seq);
    }
    // A provider retry: drops what the failed attempt streamed -- the
    // current turn's text and thinking segments after its last tool marker
    // -- so the retried reply does not append onto it.
    void DiscardAttempt();
    // Retires the turns up to `turn_seq`, keeping a newer turn's material.
    void ClearIfTurn(std::uint64_t turn_seq);
    // Drops all live material (not the turn identity).
    void Clear();

    std::uint64_t turn_seq() const { return turn_seq_; }
    bool turn_ended() const { return turn_ended_; }
    bool is_streaming() const { return is_streaming_; }
    bool view_truncated() const { return view_truncated_; }
    bool has_text() const { return !text_.empty(); }
    const std::string& flat_text() const { return text_; }
    const std::string& flat_thinking() const { return thinking_; }
    // The snapshot copy: every segment, each text-bearing one with its
    // copy-on-publish view (republished only when it changed).
    std::vector<LiveTurnSegment> CopySegments() const;

private:
    void Trim();
    void PushSegment(LiveTurnSegment::Kind kind, std::uint64_t turn,
                     const std::string& tool_use_id = {});
    void AppendCapped(LiveTurnSegment& segment, std::string_view text);

    // The flat accumulations: CAPPED at kLiveTextCapBytes (track R2) -- further
    // deltas are dropped once the truncation marker is appended.
    std::string text_;
    bool text_truncated_ = false;
    std::string thinking_;
    bool thinking_truncated_ = false;
    std::uint64_t thinking_turn_seq_ = 0;   // the turn the thinking accumulation belongs to
    std::vector<LiveTurnSegment> segments_;
    bool view_truncated_ = false;   // the count cap dropped older segments
    bool is_streaming_ = false;     // a text/thinking block is open
    // MarkGap's seq, until the next text/thinking segment takes it.
    std::optional<std::int64_t> gap_after_seq_;
    std::int64_t persisted_through_ = -1;   // NotePersistedThrough's seq
    std::uint64_t turn_seq_ = 0;    // increments when a NEW TURN's stream starts
    bool turn_ended_ = true;        // armed by the turn's end; consumed by the next turn's first event
};

}  // namespace minimal::client
