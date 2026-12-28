#pragma once

// The permissions of the tasks plugin's tools: their defaults, and the keys an
// operator (plugins.d/tasks.json "permissions") or a preset (`plugins:
// - tasks: {...}`) may set over it. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::tasks {

// Waiting changes nothing outside the turn: the tasks it waits on were
// started -- and gated -- by their own tools.
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{.tool = "wait_tasks", .mode = tools::PermissionMode::AlwaysAllow},
                      {.tool = "wait_task", .mode = tools::PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::tasks
