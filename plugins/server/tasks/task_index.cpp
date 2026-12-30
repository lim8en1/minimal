#include "task_index.hpp"

#include <algorithm>
#include <string_view>
#include <utility>

#include "minimal/common/utf8.hpp"
#include "policy.hpp"

namespace minimal::tasks {

namespace {

bool IsTerminal(State state) { return state != State::kStarted; }

}  // namespace

std::string LabelLine(const std::string& label) {
    // The first line with something on it; its controls (a CR, an escape)
    // fold to spaces, or they would break the row too.
    constexpr std::string_view kBlank = " \t\r\n\v\f";
    std::string_view rest(label);
    const std::size_t start = rest.find_first_not_of(kBlank);
    rest = start == std::string_view::npos ? std::string_view() : rest.substr(start);
    const std::string_view first = rest.substr(0, rest.find('\n'));
    const std::string_view after = rest.substr(first.size());
    const std::string kept = common::TruncateCodePoints(first, kWaitLabelChars);
    std::string cut = common::FoldControls(kept);
    while (!cut.empty() && cut.back() == ' ') cut.pop_back();
    // "..." only when something was left out: more of the line, or more lines.
    const bool line_cut = kept.size() < first.size();
    if (line_cut || after.find_first_not_of(kBlank) != std::string_view::npos) cut += "...";
    return cut;
}

const char* StateName(State state) {
    switch (state) {
        case State::kStarted:
            return "running";
        case State::kCompleted:
            return "completed";
        case State::kFailed:
            return "failed";
        case State::kTimedOut:
            return "timed_out";
        case State::kKilled:
            return "killed";
    }
    return "running";
}

nlohmann::json TaskJson(const TaskView& task) {
    return {{"id", task.id},       {"tool_use_id", task.tool_use_id},
            {"tool", task.tool},   {"label", task.label},
            {"pid", task.pid},     {"state", StateName(task.state)},
            {"elapsed_ms", task.elapsed_ms}};
}

nlohmann::json TasksJson(const std::vector<TaskView>& tasks) {
    auto out = nlohmann::json::array();
    for (const auto& task : tasks) out.push_back(TaskJson(task));
    return out;
}

bool TaskIndex::Apply(const std::string& session_id, const tools::BackgroundTaskEvent& event) {
    if (session_id.empty() || event.task_id.empty()) return false;
    const auto now = now_();
    std::lock_guard<std::mutex> lock(mutex_);
    auto& records = sessions_[session_id];
    auto it = std::find_if(records.begin(), records.end(), [&event](const Record& r) {
        return r.id == event.task_id && r.tool == event.tool_name;
    });

    if (it == records.end()) {
        // A terminal event for a task never seen started (an observer
        // notification dropped under load) still gets a row: the operator's
        // question is "what ran", and its elapsed time reads as 0.
        Record record;
        record.id = event.task_id;
        record.tool_use_id = event.tool_use_id;
        record.tool = event.tool_name;
        record.label = event.command;
        record.pid = event.pid;
        record.state = event.state;
        record.started_at = now;
        if (IsTerminal(event.state)) record.ended_at = now;
        records.push_back(std::move(record));
        PruneLocked(records);
        return true;
    }

    // Terminal is final: a duplicated terminal event, or a STARTED arriving
    // late, changes nothing.
    if (IsTerminal(it->state) || !IsTerminal(event.state)) return false;
    it->state = event.state;
    it->ended_at = now;
    PruneLocked(records);
    return true;
}

void TaskIndex::PruneLocked(std::vector<Record>& records) const {
    std::vector<std::size_t> finished;
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (records[i].ended_at.has_value()) finished.push_back(i);
    }
    if (finished.size() <= max_finished_) return;
    // Oldest-ended first; the excess goes.
    std::stable_sort(finished.begin(), finished.end(), [&records](std::size_t a, std::size_t b) {
        return *records[a].ended_at < *records[b].ended_at;
    });
    std::vector<bool> drop(records.size(), false);
    for (std::size_t i = 0; i < finished.size() - max_finished_; ++i) drop[finished[i]] = true;
    std::vector<Record> kept;
    kept.reserve(records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (!drop[i]) kept.push_back(std::move(records[i]));
    }
    records = std::move(kept);
}

std::vector<TaskView> TaskIndex::List(const std::string& session_id) const {
    const auto now = now_();
    std::vector<Record> records;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(session_id);
        if (it == sessions_.end()) return {};
        records = it->second;
    }
    std::stable_sort(records.begin(), records.end(), [](const Record& a, const Record& b) {
        const bool a_running = !a.ended_at.has_value();
        const bool b_running = !b.ended_at.has_value();
        if (a_running != b_running) return a_running;
        if (a_running) return a.started_at < b.started_at;
        return *a.ended_at > *b.ended_at;
    });

    std::vector<TaskView> out;
    out.reserve(records.size());
    for (const auto& record : records) {
        const auto end = record.ended_at.value_or(now);
        out.push_back(TaskView{
            record.id, record.tool_use_id, record.tool, record.label, record.pid, record.state,
            std::chrono::duration_cast<std::chrono::milliseconds>(end - record.started_at)
                .count(),
            record.ended_at, record.result_claimed});
    }
    return out;
}

std::vector<std::string> TaskIndex::SessionIds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    for (const auto& [id, records] : sessions_) {
        if (!records.empty()) out.push_back(id);
    }
    return out;
}

bool TaskIndex::EraseSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return false;
    const bool had_records = !it->second.empty();
    sessions_.erase(it);
    return had_records;
}

bool TaskIndex::MarkResultClaimed(const std::string& session_id, const std::string& tool,
                                  const std::string& task_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return false;
    for (auto& record : it->second) {
        if (record.id == task_id && record.tool == tool) {
            record.result_claimed = true;
            return true;
        }
    }
    return false;
}

}  // namespace minimal::tasks
