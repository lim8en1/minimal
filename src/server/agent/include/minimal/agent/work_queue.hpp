#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "minimal/commands/command_context.hpp"
#include "minimal/commands/command_dispatcher.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/agent/turn_sender.hpp"
#include "minimal/tools/permission_inspector.hpp"

namespace minimal::agent {

// One item of work for the session worker. A variant rather than two queues,
// because the ORDER between a turn and a command matters and two queues have no
// order between them -- `/model x` typed before a turn must apply before it.
struct QueuedCommand {
    std::string request_id{};  // echoed on CommandResult
    std::string name{};
    commands::CommandArgs args{};
    // Set by Session::SubmitFenced when IT raised the pause: the
    // session's pause epoch at that moment. The worker lifts the pause once
    // the command has run -- only if the epoch is unchanged, i.e. nobody
    // paused, resumed or cancelled since (see there).
    std::optional<std::uint64_t> resume_if_pause_epoch{};
    // Set by Session::SubmitFenced for a compaction: the session's compaction count when
    // the command was accepted. A different count at the boundary means
    // another compaction (auto, overflow) already folded the history, and
    // the command is answered without running.
    std::optional<std::uint64_t> compactions_at_submit{};
    // The client stream that sent it (turn_sender.hpp): a turn the command
    // submits through SessionControl (a commands-md expansion) is that
    // client's, for a cancel's queue flush.
    TurnSender sender = kNoSender;
};

// One traversal request for the session worker. A rewind cuts the ACTIVE
// transcript before target_seq (the target must be an active, text-bearing
// user message); a redo restores the tail the most recent rewind discarded; a
// step cuts before the newest active assistant message, resolved on the worker.
// See ARCHITECTURE.md "Session traversal" and the RewindRequest proto comment
// for the mark/fork/reclaim model.
struct QueuedRewind {
    std::int64_t target_seq = -1;  // meaningful only when neither redo nor step
    bool redo = false;
    bool step = false;
};

// One client-driven run-mode change (shift+tab) is NOT a work item: like
// pause (SetPausedEvent), it is applied on the reader thread by flipping the
// executor's atomic. It was queued to the worker once, on the theory that
// SetRunMode was worker-thread-only -- but the state is a single atomic enum
// whose reads are lock-free from any thread, so the queue bought a
// turn-boundary delay and no safety. See Session::SetRunMode.

// The explicit-resume kick (SetPausedEvent{paused=false} with a turn that
// ended STOP_REASON_PAUSED and nothing else queued). Runs the seedless wake
// turn: the model continues from the persisted tool results the paused turn
// left behind -- possibly answering a steered message that flushed after it.
// Enqueued only when no turn is running or queued, so it can never double-run
// behind a real turn; a turn that was merely requeued by auto-resume clears
// the pending continuation at pop instead.
struct QueuedResume {};

// A plugin's permission check for a non-tool subject, marshalled onto the
// session worker -- the only thread that may touch the executor's grant state
// (Session::CheckPermission). The submitter blocks on `answer`; an item that
// never runs (session ended) breaks the promise, which the submitter reads
// as a denial.
struct GateJob {
    tools::SubjectCheck check;
    std::promise<tools::SubjectVerdict> answer;
};
struct QueuedGateCheck {
    std::shared_ptr<GateJob> job;
};

// A continued task's preset and model (core.child_sessions): applied on the
// worker before the task's turn runs, and STICKY like /agent and /model --
// the task is the new preset's work in the same context. Defined in
// session.hpp; carried by pointer so the queue needs no preset type.
struct TaskSwitch;

// A user turn, optionally carrying PER-TURN model/agent overrides. Applied for
// this turn only, on the worker at turn pop -- the sticky session preset, the
// session's model_override_, and every metadata event are untouched. The model
// rides as its RAW "<provider>/<model>" string and is split and resolved at
// pop: an unknown or malformed ref fails the turn with a named error, never a
// silent fall-back, and the reader never blocks on resolution. (A seeded
// task's task_switch is the exception: sticky, above.)
struct QueuedTurn {
    std::string text;
    std::string model;         // raw "<provider>/<model>"; empty = keep the session's
    std::string agent_preset;  // empty = keep the session's own
    // Written by another session's model, not typed by a user
    // (Session::SubmitSeededTurn); sent_by is that session, stored on the
    // turn's message.
    bool seeded = false;
    std::string sent_by;
    // A seeded task's switch (Session::BeginTask); null: none.
    std::shared_ptr<const TaskSwitch> task_switch;
    // Server-assigned at submit (per-session monotonic), announced to every
    // subscriber by TurnQueuedEvent: what lets a client cancel THIS queued
    // turn before it runs, and correlate a cancel with its optimistic echo.
    std::uint64_t turn_id = 0;
    // The submitting client's correlation id (UserChatTurn.request_id, or
    // the CommandInvocation.request_id of the /-command that submitted it),
    // echoed on TurnQueued and on a refusal; empty: none.
    std::string request_id;
    // Never steered into a running turn (UserChatTurn.own_turn): a client
    // that reports this turn's outcome needs its start and end.
    bool own_turn = false;
    // The client stream that sent it (turn_sender.hpp): what scopes a
    // CancelTurn{include_queued} flush to the canceller's own turns.
    TurnSender sender = kNoSender;
};

// A client's pick of the session's sticky agent preset or model: the wire's
// core verbs (SetAgentPreset / SetModel), what a picker applies with no
// /-command involved. Queued like a mutating command, so it lands at a turn
// boundary in submission order -- a pick sent just before a turn that queues
// applies to that turn (one steered into a running turn rides that turn).
// Runs core's switch (commands/session_selection.hpp) and is
// answered by a CommandResult under request_id.
struct QueuedSelection {
    enum class Target { kAgentPreset, kModel };
    std::string request_id;
    Target target = Target::kAgentPreset;
    // The preset's name, or "<provider>/<model>" ("" = back to the default
    // model). Split and resolved on the worker, like a turn's overrides.
    std::string value;
};

// The catalog answers the session's model differently now (a refresh landed:
// Session::RefreshModel): the worker re-resolves it and takes the new
// limits at this boundary. Pushed to the front, so it lands at the next
// boundary rather than behind queued turns; one at a time. Owes nobody an
// answer.
struct QueuedModelRefresh {};

using WorkItem = std::variant<QueuedTurn, QueuedCommand, QueuedRewind, QueuedResume,
                              QueuedGateCheck, QueuedSelection, QueuedModelRefresh>;

// The session worker's queue: ONE ordered, bounded queue for turns, commands
// and rewinds (two queues would have no order between them, so `/model x` typed
// before a turn could apply after it).
//
// The bound is a ceiling against a runaway producer, not a tuning knob: one
// turn can run for minutes, so a client streaming turns could otherwise enqueue
// faster than they are consumed and grow memory without limit. Beyond it the
// submit is refused (TryPush false) and the caller answers on the wire.
//
// NOT thread-safe: the owner guards every call with its own mutex.
class WorkQueue {
public:
    bool empty() const { return items_.empty(); }
    std::size_t size() const { return items_.size(); }
    bool full() const { return items_.size() >= kMaxQueuedWorkItems; }

    // False (nothing queued) when full.
    bool TryPush(WorkItem item) {
        if (full()) return false;
        items_.push_back(std::move(item));
        return true;
    }
    // Ahead of everything queued (a steered turn re-queued: it was meant for
    // the running turn, so it comes before what waits behind that turn).
    bool TryPushFront(WorkItem item) {
        if (full()) return false;
        items_.push_front(std::move(item));
        return true;
    }
    std::size_t room() const { return full() ? 0 : kMaxQueuedWorkItems - items_.size(); }

    // PAUSE HOLD: while paused only non-turn work may run -- commands and
    // rewinds -- so /agent, /model and a rewind all execute against a paused
    // session while its turns wait IN PLACE (not reordered around). The
    // resume kick is a turn too: a pause landing after the unpause that
    // queued it holds it like any other.
    static bool HeldWhilePaused(const WorkItem& item) {
        return std::holds_alternative<QueuedTurn>(item) ||
               std::holds_alternative<QueuedResume>(item);
    }
    bool HasRunnable(bool paused) const {
        if (items_.empty()) return false;
        if (!paused) return true;
        for (const auto& item : items_) {
            if (!HeldWhilePaused(item)) return true;
        }
        return false;
    }

    // The next runnable item: the front when not paused, else the first
    // item a pause does not hold (held turns stay where they are). nullopt
    // when none.
    std::optional<WorkItem> PopRunnable(bool paused) {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (paused && HeldWhilePaused(*it)) continue;
            WorkItem item = std::move(*it);
            items_.erase(it);
            return item;
        }
        return std::nullopt;
    }

    // Calls `visit` with each queued turn, in queue order (a resync's
    // snapshot of what is still waiting).
    template <typename Visit>
    void ForEachTurn(Visit&& visit) const {
        for (const auto& item : items_) {
            if (const auto* turn = std::get_if<QueuedTurn>(&item)) visit(*turn);
        }
    }

    // Removes the queued turn with this id; false when it is not queued.
    // A seeded turn is never removed: it is another session's task, which
    // owns the session until it runs (a cancel of the running task ends it,
    // and its owner hears so).
    bool RemoveTurn(std::uint64_t turn_id) {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            const auto* turn = std::get_if<QueuedTurn>(&*it);
            if (turn == nullptr || turn->turn_id != turn_id || turn->seeded) continue;
            items_.erase(it);
            return true;
        }
        return false;
    }

    // Removes every queued TURN a flush by `flusher` takes (FlushTakes: its
    // own and the no-sender ones; every one for kNoSender), returning their
    // ids in queue order. Commands and rewinds stay: a queued /model the user
    // asked for one submission ago is not silently undone by cancelling the
    // queue's messages. Nor does a seeded task (RemoveTurn), or another
    // client's turn.
    std::vector<std::uint64_t> RemoveAllTurns(TurnSender flusher) {
        std::vector<std::uint64_t> dropped;
        for (auto it = items_.begin(); it != items_.end();) {
            if (const auto* turn = std::get_if<QueuedTurn>(&*it);
                turn != nullptr && !turn->seeded && FlushTakes(flusher, turn->sender)) {
                dropped.push_back(turn->turn_id);
                it = items_.erase(it);
            } else {
                ++it;
            }
        }
        return dropped;
    }

    // Removes a queued resume kick (SetPaused(false)'s seedless
    // continuation); false when none is queued. A cancel withdraws it: the
    // continuation is the cancelled turn's.
    bool RemoveResume() {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (!std::holds_alternative<QueuedResume>(*it)) continue;
            items_.erase(it);
            return true;
        }
        return false;
    }

    // Empties the queue, returning every item in queue order (Terminate
    // answers each one).
    std::vector<WorkItem> TakeAll() {
        std::vector<WorkItem> taken(std::make_move_iterator(items_.begin()),
                                    std::make_move_iterator(items_.end()));
        items_.clear();
        return taken;
    }

private:
    std::deque<WorkItem> items_;
};

}  // namespace minimal::agent
