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
                other_turn_ = false;
                return true;
            }
            // A turn the server started itself, woken by the run's own work
            // ending: the run's to follow, as on a session of its own.
            if (wake_is_own) {
                in_turn_ = true;
                other_turn_ = false;
                return true;
            }
            in_turn_ = false;
            other_turn_ = true;
            return false;
        }

        case v1::ServerEvent::kTurnCompleted:
            if (!in_turn_) {
                other_turn_ = false;
                return false;
            }
            in_turn_ = false;
            own_done_ = true;
            // A turn of the run's that failed with the results of its
            // detached work unanswered is rewoken by the server (when the
            // failure was transient): that turn is the run's too.
            if (error_in_turn_ && detached_) wake_owed_ = true;
            error_in_turn_ = false;
            return true;

        case v1::ServerEvent::kCommandResult:
            return results_.count(event.command_result().request_id()) != 0;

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
                    detached_ = true;
                    own_tasks_.insert(task.tool_use_id());
                } else if (own_tasks_.erase(task.tool_use_id()) != 0) {
                    wake_owed_ = true;
                }
                return true;
            }
            if (own_tasks_.count(task.tool_use_id()) != 0) {
                if (!started) {
                    own_tasks_.erase(task.tool_use_id());
                    wake_owed_ = true;
                }
                return true;
            }
            if (started && other_turn_) foreign_tasks_.insert(task.tool_use_id());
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
                foreign_runs_[id] = launched.owned();
                return false;
            }
            if (own_runs_.count(id) != 0 || own_runs_.count(by) != 0 || Ambient()) {
                if (in_turn_ && launched.owned()) detached_ = true;
                own_runs_[id] = launched.owned();
                return true;
            }
            if (other_turn_) foreign_runs_[id] = launched.owned();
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
                return true;
            }
            if (const auto it = foreign_runs_.find(id);
                it != foreign_runs_.end() && it->second &&
                foreign_runs_.count(ended.launched_by_session_id()) == 0) {
                foreign_wake_owed_ = true;
            }
            return false;
        }

        case v1::ServerEvent::kResyncRequired:
            // Another client was attached first: on a shared session that is
            // the normal start, not a gap in anything of the run's.
            if (event.resync_required().reason() == "late_attach") return false;
            Repair(event.resync_required());
            return true;

        default:
            // Output, tool activity, prompts, notices, metadata: the run's
            // while its turn runs, another client's while theirs does.
            return Ambient();
    }
}

void OwnTurnScope::Repair(const v1::ResyncRequiredEvent& resync) {
    // Nothing of the run's is out yet: nothing of it can have been lost.
    if (!submitted_) return;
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
    // is whether a wake turn runs now -- taken as the run's when its turns
    // left work running, since what woke it went by in the gap -- and the
    // settle ends the run either way.
    const bool running = resync.has_turn_in_flight() && resync.turn_in_flight();
    in_turn_ = detached_ && running && resync.running_turn_id() == 0;
    other_turn_ = running && !in_turn_;
    wake_owed_ = false;
    foreign_wake_owed_ = false;
}

}  // namespace minimal::client
