#pragma once

#include <string>

namespace minimal::tools {

// Lifecycle of a BACKGROUND task -- work a tool starts (background bash) whose
// process outlives the tool call that spawned it. The tool call itself returns
// an acknowledgment; the task reports here as it changes state, and its result
// reaches the model later via ToolContext::schedule_injection.
//
// Core-neutral on purpose: the plugin that runs the task knows nothing about
// gRPC, and the session maps this onto a wire event the same way it maps
// ToolLifecycleEvent. `tool_use_id` is the ORIGINAL invocation -- output deltas
// keep streaming under it, and a client correlates the two.
// What a background task is, set by its producer: a process this session
// runs (bash, python), which the session's lifetime governs, or a child
// session (a subagent started without waiting), which runs on its own.
enum class BackgroundTaskKind { kProcess, kSession };

struct BackgroundTaskEvent {
    enum class State { kStarted, kCompleted, kFailed, kTimedOut, kKilled };
    std::string task_id;
    std::string tool_use_id;
    // The tool that started the task (its surface name). Filled by core when
    // the event leaves the invocation's ToolContext; producers need not set it.
    std::string tool_name;
    std::string command;
    int pid = 0;
    State state = State::kStarted;
    BackgroundTaskKind kind = BackgroundTaskKind::kProcess;
};

// One of a session's background tasks still running: a STARTED event with no
// terminal one yet (ToolContext::running_tasks).
struct RunningBackgroundTask {
    std::string task_id;
    std::string tool_name;
    std::string command;
    BackgroundTaskKind kind = BackgroundTaskKind::kProcess;
};

}  // namespace minimal::tools
