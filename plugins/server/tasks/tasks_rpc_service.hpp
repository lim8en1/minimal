#pragma once

// The plugin's unary method, provided as "tasks.rpc" and answered verbatim by
// the endpoint's Call (tasks_endpoint.hpp) -- the UI data path any consumer (the
// TUI's tasks-view, a web frontend, a script) reads over PluginCall.
//
//   list {"session_ids": [...]} -> {"sessions":[{"session_id": ..., "tasks":[TaskJson...]}]}
//        only the named sessions that have tasks; `session_ids` omitted ->
//        every session with tasks. TaskJson (task_index.hpp):
//        {id, tool_use_id, tool, label, pid, state, elapsed_ms}, state one of
//        "running" "completed" "failed" "timed_out" "killed".
//
// Threading: Handle runs on gRPC handler threads; the index locks itself.

#include "minimal/plugins/plugin_rpc.hpp"
#include "task_index.hpp"

namespace minimal::tasks {

class TasksRpcService : public plugins::PluginRpcHandler {
public:
    // Borrowed; process lifetime.
    explicit TasksRpcService(const TaskIndex& index) : index_(index) {}

    Reply Handle(const std::string& method, std::string_view json_payload) override;

private:
    const TaskIndex& index_;
};

}  // namespace minimal::tasks
