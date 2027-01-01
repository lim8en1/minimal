#include "minimal/client/own_turn_scope.hpp"

#include <algorithm>

namespace minimal::client {

bool OwnTurnScope::Observe(const v1::ServerEvent& event) {
    switch (event.payload_case()) {
        case v1::ServerEvent::kSessionEnded:
            session_ended_ = true;
            in_turn_ = false;
            other_turn_ = false;
            return true;

        case v1::ServerEvent::kTurnQueued:
            if (!request_id_.empty() && event.turn_queued().request_id() == request_id_) {
                turn_id_ = event.turn_queued().turn_id();
                // The server announces the acceptance after it lets the turn
                // go, so an idle worker may start it first: that start went by
                // unclaimed. Claimed now -- the run is not left waiting on an
                // edge that already came.
                if (const auto it = unclaimed_starts_.find(*turn_id_);
                    !started_ && !finished() && it != unclaimed_starts_.end()) {
                    started_ = true;
                    wake_turn_ = false;
                    // Ended already: the run's turn is done, not running --
                    // and whatever started after it (another client's turn,
                    // still running) keeps other_turn_ as its start set it.
                    in_turn_ = !it->second;
                    own_done_ = it->second;
                    if (in_turn_) other_turn_ = false;
                }
                unclaimed_starts_.clear();
                return true;
            }
            return false;

        case v1::ServerEvent::kError: {
            // A refusal names its submission; one naming another's is theirs.
            const auto& refused = event.error().request_id();
            if (!refused.empty()) {
                if (refused != request_id_) return false;
                refused_ = true;
                return true;
            }
            if (in_turn_) error_in_turn_ = true;
            return Ambient();
        }

        case v1::ServerEvent::kTurnCanceled:
            // Withdrawn before it ran (another client's cancel, a queue
            // flush). removed=false: it was already popped, and runs.
            if (turn_id_ && event.turn_canceled().turn_id() == *turn_id_ && !started_) {
                if (event.turn_canceled().removed()) withdrawn_ = true;
                return true;
            }
            return false;

        case v1::ServerEvent::kTurnStarted: {
            const auto id = event.turn_started().turn_id();
            // Whichever turn this is, it takes the results staged so far:
            // a wake after it is owed only by work that ends from here on.
            const bool wake_is_own = id == 0 && WakeIsOwn();
            wake_owed_ = false;
            foreign_wake_owed_ = false;
            error_in_turn_ = false;
            if (turn_id_ && id == *turn_id_ && !started_) {
                started_ = true;
                in_turn_ = true;
                wake_turn_ = false;
                other_turn_ = false;
                return true;
            }
            // A turn the server started itself, woken by the run's own work
            // ending: the run's to follow, as on a session of its own.
            if (wake_is_own) {
                in_turn_ = true;
                wake_turn_ = true;
                other_turn_ = false;
                return true;
            }
            in_turn_ = false;
            other_turn_ = true;
            // Possibly the run's own, started ahead of its announcement.
            if (submitted_ && !turn_id_ && id != 0) unclaimed_starts_[id] = false;
            return false;
        }

        case v1::ServerEvent::kTurnCompleted:
            if (!in_turn_) {
                other_turn_ = false;
                // The run's own perhaps, ended before its announcement: kept,
                // marked ended. Turns run one at a time and their ids rise,
                // so it is the highest.
                if (!unclaimed_starts_.empty()) unclaimed_starts_.rbegin()->second = true;
                return false;
            }
            in_turn_ = false;
            own_done_ = true;
            // A wake turn of the run's that failed with the results it woke
            // for unanswered is rewoken by the server (when the failure was
            // transient): that turn is the run's too. Its submitted turn
            // takes no results -- nothing of the run's was staged yet.
            if (error_in_turn_ && wake_turn_) wake_owed_ = true;
            wake_turn_ = false;
            error_in_turn_ = false;
            return true;

        case v1::ServerEvent::kCommandResult:
            // Answered: no longer awaited (Repair reads what still is).
            return results_.erase(event.command_result().request_id()) != 0;

        case v1::ServerEvent::kConfirmationRequest: {
            // A command's question names the command: the run's own command
            // asks it whoever's turn runs now, and waits on the answer.
            const auto& command = event.confirmation_request().command_request_id();
            if (!command.empty()) return results_.count(command) != 0;
            return Ambient();
        }

        case v1::ServerEvent::kSessionIdle:
            return own_done_ && !in_turn_;

        case v1::ServerEvent::kBackgroundTask: {
            const auto& task = event.background_task();
            const bool started = task.state() == v1::BackgroundTaskEvent::STARTED;
            // Another client's task ends whenever it does -- inside the
            // run's turn too: never the run's, and its result wakes for them.
            if (!started && foreign_tasks_.erase(task.tool_use_id()) != 0) {
                foreign_wake_owed_ = true;
                return false;
            }
            if (in_turn_) {
                if (started) {
                    own_tasks_.insert(task.tool_use_id());
                    return true;
                }
                if (own_tasks_.erase(task.tool_use_id()) != 0) {
                    wake_owed_ = true;
                    return true;
                }
                // The end of a task no turn of the run's started (one from
                // before the run attached): not the run's.
                foreign_wake_owed_ = true;
                return false;
            }
            if (own_tasks_.count(task.tool_use_id()) != 0) {
                if (!started) {
                    own_tasks_.erase(task.tool_use_id());
                    wake_owed_ = true;
                }
                return true;
            }
            if (started && other_turn_) foreign_tasks_.insert(task.tool_use_id());
            // The end of a task no turn of the run's started, outside any
            // turn: not the run's, and neither is the wake it brings -- as
            // inside the run's turn above.
            if (!started) foreign_wake_owed_ = true;
            return false;
        }

        case v1::ServerEvent::kSessionLaunched: {
            const auto& launched = event.session_launched();
            const auto& id = launched.session_id();
            const auto& by = launched.launched_by_session_id();
            // Lineage first: a run below one already known (a child's child)
            // announces itself whenever it starts, a continued one again,
            // and belongs where its launcher does, whichever turn runs now.
            if (foreign_runs_.count(id) != 0 || foreign_runs_.count(by) != 0) {
                if (launched.owned() && foreign_runs_.count(by) == 0) foreign_waiting_.insert(id);
                foreign_runs_[id] = launched.owned();
                return false;
            }
            if (own_runs_.count(id) != 0 || own_runs_.count(by) != 0 || Ambient()) {
                if (launched.owned() && own_runs_.count(by) == 0) own_waiting_.insert(id);
                own_runs_[id] = launched.owned();
                return true;
            }
            if (other_turn_) {
                if (launched.owned()) foreign_waiting_.insert(id);
                foreign_runs_[id] = launched.owned();
            }
            return false;
        }

        case v1::ServerEvent::kSessionLaunchEnded: {
            const auto& ended = event.session_launch_ended();
            const auto& id = ended.session_id();
            // Only an owned run launched here wakes this session (a deeper
            // one wakes its own launcher; an unowned one hands nobody a
            // result): not one under a run of the session's.
            if (const auto it = own_runs_.find(id); it != own_runs_.end()) {
                if (it->second && own_runs_.count(ended.launched_by_session_id()) == 0) {
                    wake_owed_ = true;
                }
                own_waiting_.erase(id);
                return true;
            }
            if (const auto it = foreign_runs_.find(id);
                it != foreign_runs_.end() && it->second &&
                foreign_runs_.count(ended.launched_by_session_id()) == 0) {
                foreign_wake_owed_ = true;
            } else if (it == foreign_runs_.end() &&
                       ended.launched_by_session_id() == event.session_id()) {
                // A run of this session's that no turn here was seen
                // launching (from before the run attached): whatever it
                // wakes is not the run's.
                foreign_wake_owed_ = true;
            }
            foreign_waiting_.erase(id);
            return false;
        }

        case v1::ServerEvent::kResyncRequired:
            // Another client was attached first: on a shared session that is
            // the normal start, not a gap in anything of the run's -- but a
            // turn it says is running is theirs, and no start of it follows.
            if (event.resync_required().reason() == "late_attach") {
                const auto& resync = event.resync_required();
                if (!in_turn_ && resync.has_turn_in_flight() && resync.turn_in_flight()) {
                    other_turn_ = true;
                }
                return false;
            }
            Repair(event.resync_required());
            return true;

        default:
            // Output, tool activity, prompts, notices, metadata: the run's
            // while its turn runs, another client's while theirs does.
            return Ambient();
    }
}

void OwnTurnScope::Repair(const v1::ResyncRequiredEvent& resync) {
    // Nothing of the run's is out yet -- no turn, no switch awaiting its
    // result: nothing of it can have been lost. Or its end is already known
    // (refused, withdrawn, the session over): a later gap loses none of it,
    // and must not turn that end into a lost one.
    if ((!submitted_ && results_.empty()) || refused_ || withdrawn_ || session_ended_) return;
    // A start the gap may have ended, or announced: none is claimable now.
    unclaimed_starts_.clear();
    // Before its turn's end was seen, the gap may hold any of its edges --
    // its acceptance, its start, its end -- and nothing on the stream can
    // say which for certain. The run ends there, as an error, rather than
    // guess an outcome or wait on an edge that is gone.
    if (!own_done_) {
        in_turn_ = false;
        other_turn_ = false;
        error_in_turn_ = false;
        wake_owed_ = false;
        foreign_wake_owed_ = false;
        ended_in_gap_ = true;
        return;
    }
    // After it (a run waiting out its detached work): what the gap leaves
    // is whether a wake turn runs now. What woke it went by in the gap, so
    // it is a guess: the run's when its own work was still out or owed a
    // wake (its end may be in the gap) -- or, on its own session, when no
    // other client's was. The settle ends the run either way.
    // A wake turn of the run's running at the gap is most likely the one
    // still running. With no turn running, nothing took what was owed: a
    // wake owed before the gap is owed still. Work merely still out owes
    // nothing yet -- its end, when seen, does; owing for it now would claim
    // whatever wake comes next, another client's too.
    const bool running = resync.has_turn_in_flight() && resync.turn_in_flight();
    const bool own_out = wake_owed_ || !own_tasks_.empty() || !own_waiting_.empty();
    const bool foreign_out =
        foreign_wake_owed_ || !foreign_tasks_.empty() || !foreign_waiting_.empty();
    const bool own_wake_running = in_turn_ && wake_turn_;
    in_turn_ = running && resync.running_turn_id() == 0 &&
               (own_wake_running || own_out || (owner_ && !foreign_out));
    wake_turn_ = in_turn_;
    other_turn_ = running && !in_turn_;
    error_in_turn_ = false;
    wake_owed_ = !running && wake_owed_;
    foreign_wake_owed_ = !running && foreign_wake_owed_;
}

}  // namespace minimal::client
