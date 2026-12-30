#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "minimal/agent/injection_queue.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/tools/background_task_event.hpp"

namespace minimal::agent {

// A background task a turn started (SessionChannels::StartedTasks), and when
// its end was reported: nullopt while it runs.
struct StartedTask {
    tools::RunningBackgroundTask task;
    std::optional<std::chrono::steady_clock::time_point> ended;
};

// Session's domain-only cross-thread state -- the half of what this block used
// to bundle that has nothing to do with the wire. The transport half
// (EventBroadcaster, PendingRequests) split out to rpc::TransportChannels
// (see rpc/transport_channels.hpp) once Session stopped touching either
// directly; this block keeps existing, by shared_ptr, for exactly the same
// reason it always did -- background watcher threads capture it and may
// outlive both the worker and Session itself.
struct SessionChannels {
    // Live background tasks: the size of TrackTask's running set, so a
    // duplicated terminal event (or a duplicated start) changes nothing.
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
    // outliving the session never calls into a dead object. The callback runs
    // under that mutex, so it must not call SetWake/ClearWake, nor wait on a
    // thread that calls Wake.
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
    // makes "no task event after session end" an ordering guarantee. Like the
    // wake, the callback runs under the mutex: it must not set or clear the
    // observer, nor wait on a thread that calls NotifyTaskObserver.
    void SetTaskObserver(std::function<void(const tools::BackgroundTaskEvent&)> forward) {
        std::lock_guard<std::mutex> lock(task_observer_mutex_);
        task_observer_ = std::move(forward);
    }
    void ClearTaskObserver() { SetTaskObserver({}); }
    // The tasks behind background_tasks_live, by tool and id: STARTED adds,
    // a terminal state removes (ToolContext::running_tasks reads them).
    // A start is also logged for TakeStartedTasks, and an end other than a
    // kill makes its result due (ResultDue).
    void TrackTask(const tools::BackgroundTaskEvent& event) {
        std::lock_guard<std::mutex> lock(running_mutex_);
        const auto key = std::make_pair(event.tool_name, event.task_id);
        const auto now = std::chrono::steady_clock::now();
        if (event.state == tools::BackgroundTaskEvent::State::kStarted) {
            running_[key] = {key.second, key.first, event.command, event.tool_use_id};
            started_[key] = StartedTask{running_[key], std::nullopt};
        } else {
            // Only the end of a task still running: a duplicated terminal
            // event would make a result due that was already staged.
            if (const auto it = running_.find(key); it != running_.end()) {
                // Killed means the session is ending: no result follows.
                if (event.state != tools::BackgroundTaskEvent::State::kKilled &&
                    !it->second.tool_use_id.empty()) {
                    PruneDueLocked(now);
                    results_due_[it->second.tool_use_id] = now;
                }
                running_.erase(it);
            }
            if (const auto it = started_.find(key); it != started_.end() && !it->second.ended) {
                it->second.ended = now;
            }
        }
        // Keyed by task, not counted per event: a decrement for a duplicated
        // terminal event would count down another task still running.
        background_tasks_live.store(running_.size(), std::memory_order_release);
    }
    // Every task started since ClearStartedTasks, with when each ended: how
    // the loop knows the tasks its turn started even when one ended before it
    // ever looked -- a producer reports the end before it stages the result,
    // so "not running" alone does not mean "result here", and the end time
    // says how long ago the result was due. One lock with the running set, so
    // no task is ever in one and not yet the other.
    std::vector<StartedTask> StartedTasks() const {
        std::lock_guard<std::mutex> lock(running_mutex_);
        std::vector<StartedTask> out;
        out.reserve(started_.size());
        for (const auto& [key, task] : started_) out.push_back(task);
        return out;
    }
    // The loop clears the log at every turn's start, which bounds it by the
    // tasks one turn starts.
    void ClearStartedTasks() {
        std::lock_guard<std::mutex> lock(running_mutex_);
        started_.clear();
    }
    // A task has ended and its result is not staged yet. A producer reports
    // the end BEFORE it stages the result, and in between the session would
    // read settled -- no task live, nothing queued -- with a wake still owed:
    // a SessionIdleEvent there ended a `minimal run --until-idle` before the
    // turn the result wakes. Held for kTaskResultGrace from the end at most,
    // so a result that never comes holds nothing for long.
    bool ResultDue() {
        std::lock_guard<std::mutex> lock(running_mutex_);
        PruneDueLocked(std::chrono::steady_clock::now());
        return !results_due_.empty();
    }
    // The task result `message` is for, when its task ended and the result
    // is due: what the injection sink settles (ResultArrived) once the
    // message is pushed. Matched before the push, which moves the message.
    std::optional<std::string> DueResultOf(const llm::Message& message) const {
        std::lock_guard<std::mutex> lock(running_mutex_);
        if (results_due_.empty() || message.role != llm::Role::User ||
            message.content.size() != 1) {
            return std::nullopt;
        }
        const auto* text = std::get_if<llm::TextBlock>(&message.content.front());
        if (text == nullptr) return std::nullopt;
        for (const auto& [tool_use_id, ended] : results_due_) {
            if (text->text.starts_with(llm::TaskResultOpening(tool_use_id))) return tool_use_id;
        }
        return std::nullopt;
    }
    // The result was pushed -- staged, or refused for good: due no longer.
    // After the push, so the session reads it due or queued at every instant.
    void ResultArrived(const std::string& tool_use_id) {
        std::lock_guard<std::mutex> lock(running_mutex_);
        results_due_.erase(tool_use_id);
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
    void PruneDueLocked(std::chrono::steady_clock::time_point now) {
        std::erase_if(results_due_,
                      [now](const auto& due) { return now >= due.second + kTaskResultGrace; });
    }

    std::mutex wake_mutex_;
    std::function<void()> wake_;
    mutable std::mutex running_mutex_;
    std::map<std::pair<std::string, std::string>, tools::RunningBackgroundTask> running_;  // by (tool, id)
    std::map<std::pair<std::string, std::string>, StartedTask> started_;  // since ClearStartedTasks
    // When each task whose result is due ended, by the call that started it
    // (its tool_use_id). Bounded: pruned past kTaskResultGrace as one is
    // added and on each read.
    std::map<std::string, std::chrono::steady_clock::time_point> results_due_;
    std::mutex task_observer_mutex_;
    std::function<void(const tools::BackgroundTaskEvent&)> task_observer_;
};

inline std::shared_ptr<SessionChannels> MakeSessionChannels() {
    return std::make_shared<SessionChannels>();
}

}  // namespace minimal::agent
