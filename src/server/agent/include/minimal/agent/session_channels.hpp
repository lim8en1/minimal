#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "minimal/agent/injection_queue.hpp"
#include "minimal/tools/background_task_event.hpp"

namespace minimal::agent {

// Session's domain-only cross-thread state -- the half of what this block used
// to bundle that has nothing to do with the wire. The transport half
// (EventBroadcaster, PendingRequests) split out to rpc::TransportChannels
// (see rpc/transport_channels.hpp) once Session stopped touching either
// directly; this block keeps existing, by shared_ptr, for exactly the same
// reason it always did -- background watcher threads capture it and may
// outlive both the worker and Session itself.
struct SessionChannels {
    // Live background tasks: STARTED increments, a terminal state decrements.
    // Lives HERE, on the shared_ptr block, because the task_event_sink that
    // maintains it is captured by background watchers that may fire after the
    // Session is gone.
    std::atomic<std::size_t> background_tasks_live{0};
    // Cross-thread staging for out-of-band messages (non-blocking subagent
    // completions, background task results), drained at turn boundaries. Lives
    // HERE -- on the shared_ptr block -- because that is exactly the object a
    // cross-thread handle must outlive in order to be safe: a tool's captured
    // schedule_injection holds the channels shared_ptr, so the queue (and the
    // callables' state) survive past the session and Push refuses after
    // Terminate closes it. See injection_queue.hpp.
    InjectionQueue injections;

    // Wakes the session's worker after an injection landed from a foreign
    // thread (a background task's watcher): the wait predicate only re-reads the
    // queue when notified. Set by the Session, cleared before it is destroyed --
    // the mutex makes "call it" and "clear it" mutually exclusive, so a watcher
    // outliving the session never calls into a dead object.
    void SetWake(std::function<void()> wake) {
        std::lock_guard<std::mutex> lock(wake_mutex_);
        wake_ = std::move(wake);
    }
    void ClearWake() { SetWake({}); }
    void Wake() {
        std::lock_guard<std::mutex> lock(wake_mutex_);
        if (wake_) wake_();
    }

    // Forwards a background task's event to the session observers
    // (SessionObserver::OnBackgroundTask). The same set/clear discipline as
    // the wake above, for the same reason -- the forwarder reads the Session
    // (its info snapshot), and the watchers calling it outlive the Session.
    // Terminate clears it BEFORE dispatching OnSessionEnded, which is what
    // makes "no task event after session end" an ordering guarantee.
    void SetTaskObserver(std::function<void(const tools::BackgroundTaskEvent&)> forward) {
        std::lock_guard<std::mutex> lock(task_observer_mutex_);
        task_observer_ = std::move(forward);
    }
    void ClearTaskObserver() { SetTaskObserver({}); }
    // ToolContext::session_lifetime: what every background task a tool starts
    // watches, killing its work when it expires. Its only strong owner is
    // this member. ExpireWork(false) at Terminate ends it for good;
    // ExpireWork(true) stops the session's running background work (bash
    // commands, python interpreters) and hands later calls a fresh one.
    std::weak_ptr<const void> WorkLifetime() const {
        std::lock_guard<std::mutex> lock(work_mutex_);
        return work_lifetime_;
    }
    void ExpireWork(bool renew) {
        std::shared_ptr<const void> expired;
        {
            std::lock_guard<std::mutex> lock(work_mutex_);
            expired = std::move(work_lifetime_);
            // Sticky: once ended, a late stop (a tool still finishing its
            // call) never re-arms it.
            if (!renew) work_ended_ = true;
            if (renew && !work_ended_) work_lifetime_ = std::make_shared<char>(0);
        }
        // Released outside the lock: nothing runs on expiry, but nothing
        // needs the lock for it either.
        expired.reset();
    }

    // The tasks behind background_tasks_live, by tool and id: STARTED adds,
    // a terminal state removes (ToolContext::running_tasks reads them).
    void TrackTask(const tools::BackgroundTaskEvent& event) {
        std::lock_guard<std::mutex> lock(running_mutex_);
        const auto key = std::make_pair(event.tool_name, event.task_id);
        if (event.state == tools::BackgroundTaskEvent::State::kStarted) {
            running_[key] = {key.second, key.first, event.command, event.kind};
        } else {
            running_.erase(key);
        }
    }
    std::vector<tools::RunningBackgroundTask> RunningTasks() const {
        std::lock_guard<std::mutex> lock(running_mutex_);
        std::vector<tools::RunningBackgroundTask> out;
        for (const auto& [key, task] : running_) out.push_back(task);
        return out;
    }
    void NotifyTaskObserver(const tools::BackgroundTaskEvent& event) {
        std::lock_guard<std::mutex> lock(task_observer_mutex_);
        if (task_observer_) task_observer_(event);
    }

private:
    std::mutex wake_mutex_;
    std::function<void()> wake_;
    mutable std::mutex work_mutex_;
    std::shared_ptr<const void> work_lifetime_ = std::make_shared<char>(0);
    bool work_ended_ = false;  // under work_mutex_
    mutable std::mutex running_mutex_;
    std::map<std::pair<std::string, std::string>, tools::RunningBackgroundTask> running_;  // by (tool, id)
    std::mutex task_observer_mutex_;
    std::function<void(const tools::BackgroundTaskEvent&)> task_observer_;
};

inline std::shared_ptr<SessionChannels> MakeSessionChannels() {
    return std::make_shared<SessionChannels>();
}

}  // namespace minimal::agent
