#pragma once

// The plugin's one piece of state: every open session's background tasks,
// built purely from SessionObserver::OnBackgroundTask -- whichever plugin ran
// the task (bash, python, a future one), the event is the same, so this index
// needs no knowledge of its producers.
//
// In memory only: a background task dies with its session (and with the
// server), so there is nothing a restart or a resume could show. Records are
// dropped on OnSessionEnded; finished ones are pruned to the newest
// kMaxFinishedPerSession.
//
// Keyed by (tool, task id): ids are minted per producer, so two producers'
// ids may collide; the stamped tool name separates them.
//
// Threading: Apply/EraseSession run on the observer dispatch thread; List and
// SessionIds on gRPC handler threads and the push hub's worker. One mutex.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/tools/background_task_event.hpp"
#include "policy.hpp"

namespace minimal::tasks {

using State = tools::BackgroundTaskEvent::State;

// One task as consumers see it. `elapsed_ms` is computed at read time: the
// running time so far, or the whole run once finished. Elapsed rather than a
// wall-clock start, so a consumer on another machine never meets clock skew.
// The last two are the in-process view only (wait_tasks), never on the wire:
// when the index saw the task end, and whether wait_tasks already handed its
// result to the model.
struct TaskView {
    std::string id, tool_use_id, tool, label;
    int pid = 0;
    State state = State::kStarted;
    std::int64_t elapsed_ms = 0;
    std::optional<std::chrono::steady_clock::time_point> ended_at;
    bool result_claimed = false;
};

// The wire spelling of a state ("running", "completed", "failed",
// "timed_out", "killed") -- the endpoint's and the /tasks listing's.
const char* StateName(State state);

// A task's label on one line: its first non-blank line, controls folded, cut
// to kWaitLabelChars, trailing spaces dropped, with "..." when anything was
// left out -- wait_tasks' and /tasks' quote of it.
std::string LabelLine(const std::string& label);

nlohmann::json TaskJson(const TaskView& task);
nlohmann::json TasksJson(const std::vector<TaskView>& tasks);

class TaskIndex {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    explicit TaskIndex(Clock now = [] { return std::chrono::steady_clock::now(); },
                       std::size_t max_finished = kMaxFinishedPerSession)
        : now_(std::move(now)), max_finished_(max_finished) {}

    // Records the event. True when the session's list changed: a repeated
    // terminal event (or one for a task already terminal) is not a change.
    bool Apply(const std::string& session_id, const tools::BackgroundTaskEvent& event);

    // Running tasks first (oldest first: the long-runners on top), then
    // finished ones newest first. Empty for an unknown session.
    std::vector<TaskView> List(const std::string& session_id) const;

    // Sessions holding at least one record.
    std::vector<std::string> SessionIds() const;

    // True when the session held records.
    bool EraseSession(const std::string& session_id);

    // wait_tasks took the task's result out of the injection queue and gave
    // it to the model: a later wait reports it delivered without looking for
    // it again. False for a task the index does not hold.
    bool MarkResultClaimed(const std::string& session_id, const std::string& tool,
                           const std::string& task_id);

private:
    struct Record {
        std::string id, tool_use_id, tool, label;
        int pid = 0;
        State state = State::kStarted;
        std::chrono::steady_clock::time_point started_at;
        std::optional<std::chrono::steady_clock::time_point> ended_at;
        bool result_claimed = false;
    };

    void PruneLocked(std::vector<Record>& records) const;

    Clock now_;
    std::size_t max_finished_;
    mutable std::mutex mutex_;
    std::map<std::string, std::vector<Record>> sessions_;
};

}  // namespace minimal::tasks
