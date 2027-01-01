#pragma once

// The plugin's only input: background task events from every producer
// (SessionObserver::OnBackgroundTask), folded into the index, plus session
// end, which drops the session's records -- its tasks are being killed, and
// no event for them follows. Each change marks the session dirty for the
// push hub and wakes that session's waiting wait_tasks calls. The destructor
// is the hub's teardown hook (the observer registry
// releases observers at host shutdown, while the index is still alive).

#include "minimal/agent/session_observer.hpp"
#include "task_index.hpp"
#include "task_waiters.hpp"
#include "tasks_hub.hpp"

namespace minimal::tasks {

class TasksObserver final : public agent::SessionObserver {
public:
    // Borrowed; process lifetime.
    TasksObserver(TaskIndex& index, TasksHub& hub, TaskWaiters& waiters)
        : index_(index), hub_(hub), waiters_(waiters) {}
    ~TasksObserver() override { hub_.Shutdown(); }

    void OnBackgroundTask(const agent::SessionInfo& info,
                          const tools::BackgroundTaskEvent& event) override {
        if (!index_.Apply(info.session_id, event)) return;
        hub_.MarkDirty(info.session_id);
        waiters_.Notify(info.session_id);
    }

    void OnSessionEnded(const agent::SessionInfo& info) override {
        if (!index_.EraseSession(info.session_id)) return;
        hub_.MarkDirty(info.session_id);
        waiters_.Notify(info.session_id);
    }

    // The backstop for a dropped OnSessionEnded: without it the session's
    // rows stayed in the index for the server's life.
    void OnSessionDeleted(const std::string& session_id) override {
        if (!index_.EraseSession(session_id)) return;
        hub_.MarkDirty(session_id);
        waiters_.Notify(session_id);
    }

private:
    TaskIndex& index_;
    TasksHub& hub_;
    TaskWaiters& waiters_;
};

}  // namespace minimal::tasks
