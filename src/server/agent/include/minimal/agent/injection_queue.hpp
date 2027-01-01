#pragma once

// Cross-thread staging for messages that enter the conversation OUT OF BAND --
// a non-blocking subagent's completion, a background bash task's result -- and
// therefore cannot be appended whenever they finish: landing a message between
// a tool_use and its tool_result is a hard 400 on both wire formats. The
// session worker drains the queue at TURN BOUNDARIES (AgentLoop flushes at the
// start of every turn and after each tool cycle).
//
// WHY IT LIVES IN SESSIONCHANNELS AND NOT ON AGENTLOOP: the producers are
// foreign threads (the child's worker, a background task's watcher), and the
// handles they capture must stay safe past the session's death. The queue is
// owned by SessionChannels -- the shared_ptr block that already travels
// wherever a cross-thread handle needs one -- so a captured shared_ptr keeps
// the (harmless, empty) queue alive after the session is gone and Push simply
// reports refusal after Close. A tool holding `ctx.schedule_injection` across
// an invocation therefore cannot dangle, and it needs no knowledge of Session
// or AgentLoop: neither type is plugin surface.
//
// THREAD CONTRACT: Push/PushSteered/RemoveSteered/RemoveAllSteered/
// TakeSteered/SteeredTurns/HasUserText/ClaimTaskResult are
// callable from ANY thread. DrainAll, Clear and empty
// are session-worker-only (DrainAll via the agent loop's flush; Clear via
// /clear; empty via Session's wake predicate, which holds the session mutex).
// Close is called by Session::Terminate.

#include <cstdint>
#include <deque>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "minimal/common/notice_tags.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/agent/turn_sender.hpp"

namespace minimal::agent {

// A real human prompt (a steering submission, a rewind target, a turn ending
// with something still awaiting a reply) vs. a User-role message that only
// carries the model's own tool answers arriving late (a non-blocking
// subagent's completion, a background task's result). Role alone cannot
// distinguish the two -- both are role User -- so every caller that cares
// about "did a human actually say something here" shares this one check
// rather than reimplementing the role+non-empty-TextBlock scan. By text
// alone: a steered prompt that opens like a server notice reads as one
// here, so a caller that knows the origin (the queue's turn id) checks
// that first.
inline bool IsUserTextMessage(const llm::Message& message) {
    if (message.role != llm::Role::User) return false;
    for (const auto& block : message.content) {
        if (const auto* text = std::get_if<llm::TextBlock>(&block);
            text != nullptr && !text->text.empty()) {
            // Task-result, final-round and turn-end notices are
            // machine-written, not prompts.
            return !common::IsServerNoticeText(text->text);
        }
    }
    return false;
}

// A permission check a message must pass when the worker drains it
// (ToolExecutor::CheckSubject with `owner`'s model) -- how an external
// signal is gated per receiving session without blocking its producer.
struct InjectionGate {
    std::string owner;
    tools::PermissionSubject subject;
    std::string summary;
};

// A steered turn taken off the queue whole (InjectionQueue::TakeSteered).
struct SteeredTurn {
    std::uint64_t turn_id = 0;
    TurnSender sender = kNoSender;
    std::string text;
};

class InjectionQueue {
public:
    // The staging bound. The work queue and the outbound event queue are
    // both documented bounded; this third queue silently was not -- producers
    // are non-blocking subagent completions and background task results (up to
    // 1 MB each) landing on an IDLE parent with wake_on_injection off, which
    // flushes only at the next turn. Over the limit is a REFUSAL, never a
    // queue: the caller logs the loss, the same contract Close has. Bounded by
    // message count (kMaxPendingInjections), shared with the steered turns
    // PushSteered stages.

    // False means the message was NOT staged -- the owning session has
    // terminated (Close ran) or the staging bound is hit. The caller logs the
    // loss, the same contract Session::QueueInjectedMessage has always had.
    bool Push(llm::Message message, std::optional<InjectionGate> gate = std::nullopt) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_) return false;
            if (pending_.size() >= kMaxPendingInjections) return false;
            pending_.push_back(Staged{std::move(message), std::move(gate)});
        }
        return true;
    }

    // A STEERED user turn (Session::SubmitTurn mid-turn), tagged with its
    // TurnQueuedEvent id so CancelQueuedTurn can still withdraw it until the
    // boundary flush takes it -- a message is the user's to take back until
    // the model has it. Same refusal contract as Push. `sender` is the client
    // stream it came on, which scopes RemoveAllSteered's flush.
    bool PushSteered(std::uint64_t turn_id, TurnSender sender, llm::Message message) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return false;
        if (pending_.size() >= kMaxPendingInjections) return false;
        pending_.push_back(Staged{std::move(message), std::nullopt, turn_id, sender});
        return true;
    }

    // Any thread (the reader, answering CancelQueuedTurn). False once the
    // flush has taken it: it reached the history and must stand.
    bool RemoveSteered(std::uint64_t turn_id) {
        if (turn_id == 0) return false;   // 0 tags every out-of-band message
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (it->turn_id == turn_id) {
                pending_.erase(it);
                return true;
            }
        }
        return false;
    }

    // Every steered turn still staged, as (turn id, text), in arrival order --
    // a resync's snapshot of what is still waiting. Any thread.
    std::vector<std::pair<std::uint64_t, std::string>> SteeredTurns() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::pair<std::uint64_t, std::string>> turns;
        for (const auto& staged : pending_) {
            if (staged.turn_id == 0) continue;
            turns.emplace_back(staged.turn_id, llm::TextOf(staged.message));
        }
        return turns;
    }

    // Every steered turn still staged that a flush by `flusher` takes
    // (FlushTakes; every one for kNoSender -- teardown), removed
    // (CancelTurn{include_queued}); their ids, in arrival order. Out-of-band
    // injections stay, and so do other clients' turns.
    std::vector<std::uint64_t> RemoveAllSteered(TurnSender flusher) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::uint64_t> removed;
        std::erase_if(pending_, [&removed, flusher](const Staged& staged) {
            if (staged.turn_id == 0 || !FlushTakes(flusher, staged.sender)) return false;
            removed.push_back(staged.turn_id);
            return true;
        });
        return removed;
    }

    // The oldest `at_most` steered turns still staged, removed whole: what a
    // scoped flush re-queues as turns of their own (Session::
    // WithdrawAllQueuedLocked) rather than leave for a cancelled turn's
    // unwinding loop to drain. Out-of-band injections stay.
    std::vector<SteeredTurn> TakeSteered(std::size_t at_most) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<SteeredTurn> taken;
        std::erase_if(pending_, [&taken, at_most](const Staged& staged) {
            if (staged.turn_id == 0 || taken.size() >= at_most) return false;
            taken.push_back(
                SteeredTurn{staged.turn_id, staged.sender, llm::TextOf(staged.message)});
            return true;
        });
        return taken;
    }

    // Any thread (a tool waiting on background work, ToolContext::
    // claim_task_result). Removes the staged <task-result> notification for
    // `tool_use_id` (llm::MakeTaskResultMessage) and returns it, so a tool
    // that hands the result to the model inline keeps it from arriving a
    // second time -- and from waking an idle session for it. Only an ungated,
    // out-of-band message matches: a steered turn is the user's, and a gated
    // one must pass its gate at the flush. nullopt: none is staged -- not yet
    // (the task still runs: its producer stages the result before reporting
    // the end), no longer (drained into the history), or never (refused).
    std::optional<llm::Message> ClaimTaskResult(const std::string& tool_use_id) {
        if (tool_use_id.empty()) return std::nullopt;
        const std::string opening = llm::TaskResultOpening(tool_use_id);
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (!IsTaskResult(*it, opening)) continue;
            llm::Message claimed = std::move(it->message);
            pending_.erase(it);
            return claimed;
        }
        return std::nullopt;
    }

    // Session worker. Drains everything staged so far, in arrival order,
    // through `sink`. The swap happens under the lock; the sink runs outside
    // it -- AppendAndPersist touches SQLite and must not hold this mutex.
    // A sink taking (llm::Message, const InjectionGate*, bool steered) also
    // sees each message's gate (null: ungated) and whether it is a steered
    // turn -- a person's, whatever its text says; a one-argument sink sees
    // messages only. A sink that throws keeps the message it was handed; the
    // ones behind it go back to the front of the queue, in order, for the
    // next flush.
    template <typename Sink>
    void DrainAll(Sink&& sink) {
        std::deque<Staged> ready;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ready.swap(pending_);
        }
        std::size_t next = 0;
        try {
            for (; next < ready.size(); ++next) {
                Staged& staged = ready[next];
                if constexpr (std::is_invocable_v<Sink&, llm::Message, const InjectionGate*,
                                                  bool>) {
                    sink(std::move(staged.message), staged.gate ? &*staged.gate : nullptr,
                         staged.turn_id != 0);
                } else {
                    sink(std::move(staged.message));
                }
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.insert(pending_.begin(),
                            std::make_move_iterator(ready.begin() + static_cast<long>(next) + 1),
                            std::make_move_iterator(ready.end()));
            throw;
        }
    }

    bool empty() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return pending_.empty();
    }

    // True when the queue holds at least one USER-TEXT message -- i.e. a
    // real-time steering submission (Session routes a mid-turn UserChatTurn
    // here), as opposed to the tool-result-only shapes subagent completions
    // and background task results arrive as. The session worker's wait
    // predicate reads this: a steering message that missed the turn's flush
    // (the model had already finished, or the turn ended paused) must be
    // ANSWERED, so the worker wakes and runs a seedless continuation turn
    // regardless of the wake_on_injection setting -- a user message is
    // explicit intent, which a background result is not.
    bool HasUserText() const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& staged : pending_) {
            // A steered turn is a person's even when its text opens like a
            // server notice.
            if (staged.turn_id != 0 || IsUserTextMessage(staged.message)) return true;
        }
        return false;
    }

    // /clear drops the VIEW of the conversation, and a staged completion is
    // part of that view's future: draining the history without this would
    // replay a subagent result the user just wiped.
    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.clear();
    }

    // Session teardown. Push refuses afterwards. Already-staged messages are
    // still drainable (and will be, by nothing -- the worker is exiting; the
    // messages die with the queue, which is correct for a session nobody is
    // attached to).
    void Close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }

private:
    struct Staged {
        llm::Message message;
        std::optional<InjectionGate> gate;
        std::uint64_t turn_id = 0;   // a steered turn's id; 0: out-of-band
        TurnSender sender = kNoSender;   // a steered turn's client stream
    };
    // A <task-result> notification opening with `opening`: ungated and
    // out-of-band only (ClaimTaskResult says why).
    static bool IsTaskResult(const Staged& staged, const std::string& opening) {
        if (staged.turn_id != 0 || staged.gate.has_value()) return false;
        const llm::Message& message = staged.message;
        if (message.role != llm::Role::User || message.content.size() != 1) return false;
        const auto* text = std::get_if<llm::TextBlock>(&message.content.front());
        return text != nullptr && text->text.starts_with(opening);
    }
    mutable std::mutex mutex_;
    std::deque<Staged> pending_;
    bool closed_ = false;
};

}  // namespace minimal::agent
