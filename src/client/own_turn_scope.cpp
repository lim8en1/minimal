#include "minimal/client/own_turn_scope.hpp"

#include <algorithm>

namespace minimal::client {

bool OwnTurnScope::Observe(const v1::ServerEvent& event) {
    switch (event.payload_case()) {
        case v1::ServerEvent::kSessionEnded:
            session_ended_ = true;
            in_turn_ = false;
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
            return in_turn_;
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
            if (turn_id_ && id == *turn_id_ && !started_) {
                started_ = true;
                in_turn_ = true;
                return true;
            }
            // A turn the server started itself, after the run's turn left
            // work running: its result waking the session, the run's to
            // follow as on a session of its own.
            if (id == 0 && started_ && detached_) {
                in_turn_ = true;
                return true;
            }
            in_turn_ = false;
            return false;
        }

        case v1::ServerEvent::kTurnCompleted:
            if (!in_turn_) return false;
            in_turn_ = false;
            return true;

        case v1::ServerEvent::kCommandResult:
            return results_.count(event.command_result().request_id()) != 0;

        case v1::ServerEvent::kSessionIdle:
            return started_ && !in_turn_;

        case v1::ServerEvent::kBackgroundTask:
            if (in_turn_) {
                if (event.background_task().state() == v1::BackgroundTaskEvent::STARTED) {
                    detached_ = true;
                }
                return true;
            }
            return started_ && detached_;

        case v1::ServerEvent::kSessionLaunched:
            if (in_turn_) {
                if (event.session_launched().owned()) detached_ = true;
                return true;
            }
            // A run below one of the run's own (a child's child) announces
            // itself whenever it starts.
            return started_ && detached_;

        case v1::ServerEvent::kSessionLaunchEnded:
            return in_turn_ || (started_ && detached_);

        case v1::ServerEvent::kResyncRequired: {
            const auto& resync = event.resync_required();
            // Another client was attached first: on a shared session that is
            // the normal start, not a gap in anything of the run's.
            if (resync.reason() == "late_attach") return false;
            // A real gap: the edges it swallowed may be the run's own.
            if (resync.has_turn_in_flight() && turn_id_) {
                const auto& queued = resync.snapshot().queued_turns();
                const bool still_queued =
                    std::any_of(queued.begin(), queued.end(), [this](const auto& turn) {
                        return turn.turn_id() == *turn_id_;
                    });
                if (!started_ && !still_queued && resync.turn_in_flight()) {
                    started_ = true;   // it started inside the gap
                    in_turn_ = true;
                } else if (in_turn_ && !resync.turn_in_flight()) {
                    // It ended inside the gap, its TurnCompletedEvent with
                    // it: nothing more of it will come to wait for.
                    in_turn_ = false;
                    ended_in_gap_ = true;
                }
            }
            return true;
        }

        default:
            // Output, tool activity, prompts, notices, metadata: the run's
            // while its turn runs, another client's otherwise.
            return in_turn_;
    }
}

}  // namespace minimal::client
