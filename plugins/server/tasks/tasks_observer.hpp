#pragma once

// The plugin's only input: background task events from every producer
// (SessionObserver::OnBackgroundTask), folded into the index, plus session
// end, which drops the session's records -- its tasks are being killed, and
// no event for them follows. Each change marks the session dirty for the
// push hub. The destructor is the hub's teardown hook (the observer registry
// releases observers at host shutdown, while the index is still alive).

#include "minimal/agent/session_observer.hpp"
#include "task_index.hpp"
#include "tasks_hub.hpp"

namespace minimal::tasks {

class TasksObserver final : public agent::SessionObserver {
public:
    // Borrowed; process lifetime.
    TasksObserver(TaskIndex& index, TasksHub& hub) : index_(index), hub_(hub) {}
    ~TasksObserver() override { hub_.Shutdown(); }

    void OnBackgroundTask(const agent::SessionInfo& info,
                          const tools::BackgroundTaskEvent& event) override {
        if (index_.Apply(info.session_id, event)) hub_.MarkDirty(info.session_id);
    }

    void OnSessionEnded(const agent::SessionInfo& info) override {
        if (index_.EraseSession(info.session_id)) hub_.MarkDirty(info.session_id);
    }

private:
    TaskIndex& index_;
    TasksHub& hub_;
};

}  // namespace minimal::tasks
