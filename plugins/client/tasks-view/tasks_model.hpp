#pragma once

// The tasks-view plugin's pure data layer: the wire shape of the tasks
// server plugin's payloads, decoded into plain structs, plus the formatters
// both UI surfaces read. Header-only and host-free so tests compile it in
// directly (checklist_model.hpp's pattern).
//
// The paired server plugin is plugins/server/tasks:
//   "list" {"session_ids":[...]} -> {"sessions":[{session_id, tasks:[...]}]}
//   "changes" push               -> {"type":"tasks", session_id, tasks:[...]}
// A task is {id, tool_use_id, tool, label, pid, state, elapsed_ms}.

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::tasks_view {

enum class State { Running, Completed, Failed, TimedOut, Killed };

struct Task {
    std::string id, tool_use_id, tool, label;
    int pid = 0;
    State state = State::Running;
    // As of the answer; the feed advances a running task's by the time since.
    std::int64_t elapsed_ms = 0;
};

inline State ParseState(const std::string& name) {
    if (name == "completed") return State::Completed;
    if (name == "failed") return State::Failed;
    if (name == "timed_out") return State::TimedOut;
    if (name == "killed") return State::Killed;
    return State::Running;
}

inline const char* StateLabel(State state) {
    switch (state) {
        case State::Running:
            return "running";
        case State::Completed:
            return "done";
        case State::Failed:
            return "failed";
        case State::TimedOut:
            return "timed out";
        case State::Killed:
            return "killed";
    }
    return "running";
}

// nullopt: not well-formed enough to trust (not an object, no "tasks" array,
// an entry without a string id) -- the caller leaves its cache alone. An
// EMPTY array is a real answer: the session has no tasks (any more).
inline std::optional<std::vector<Task>> ParseTasks(const nlohmann::json& body) {
    if (!body.is_object()) return std::nullopt;
    const auto tasks = body.find("tasks");
    if (tasks == body.end() || !tasks->is_array()) return std::nullopt;
    std::vector<Task> out;
    out.reserve(tasks->size());
    for (const auto& entry : *tasks) {
        if (!entry.is_object() || !entry.contains("id") || !entry.at("id").is_string()) {
            return std::nullopt;
        }
        Task task;
        task.id = entry.at("id").get<std::string>();
        const auto string_field = [&entry](const char* key) {
            const auto it = entry.find(key);
            return it != entry.end() && it->is_string() ? it->get<std::string>() : std::string();
        };
        task.tool_use_id = string_field("tool_use_id");
        task.tool = string_field("tool");
        task.label = string_field("label");
        task.state = ParseState(string_field("state"));
        if (const auto pid = entry.find("pid"); pid != entry.end() && pid->is_number_integer()) {
            task.pid = pid->get<int>();
        }
        if (const auto ms = entry.find("elapsed_ms");
            ms != entry.end() && ms->is_number_integer()) {
            task.elapsed_ms = ms->get<std::int64_t>();
        }
        out.push_back(std::move(task));
    }
    return out;
}

inline int CountRunning(const std::vector<Task>& tasks) {
    int running = 0;
    for (const auto& task : tasks) {
        if (task.state == State::Running) ++running;
    }
    return running;
}

// "42s", "3m07s", "1h02m": compact, fixed shape per magnitude.
inline std::string FormatElapsed(std::int64_t elapsed_ms) {
    using namespace std::chrono;
    const auto total = duration_cast<seconds>(milliseconds(elapsed_ms < 0 ? 0 : elapsed_ms));
    const auto h = duration_cast<hours>(total);
    const auto m = duration_cast<minutes>(total - h);
    const auto s = total - h - m;
    const auto two = [](auto n) {  // zero-padded to two digits
        std::string digits = std::to_string(n.count());
        return digits.size() < 2 ? "0" + digits : digits;
    };
    if (h.count() == 0 && m.count() == 0) return std::to_string(s.count()) + "s";
    if (h.count() == 0) return std::to_string(m.count()) + "m" + two(s) + "s";
    return std::to_string(h.count()) + "h" + two(m) + "m";
}

// The {tasks} segment's text: "bg N" while N tasks run. Nothing running ->
// "" (the unfilled-segment rule: finished tasks are the panel's business,
// the status bar shows what is happening now).
inline std::string FormatSegmentText(const std::vector<Task>& tasks) {
    const int running = CountRunning(tasks);
    if (running == 0) return {};
    return "bg " + std::to_string(running);
}

}  // namespace minimal::tasks_view
