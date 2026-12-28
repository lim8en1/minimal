#pragma once

// The permissions of tools-python's tools: their defaults, and the keys an
// operator (plugins.d/tools-python.json "permissions") or a preset (`plugins:
// - tools-python: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::tools_python {

// Running and stopping code asks; reading what a run printed does not.
inline tools::PermissionSpec MakePermissionSpec() {
    using tools::PermissionMode;
    return {.tools = {{.tool = "python_exec", .mode = PermissionMode::Ask},
                      {.tool = "python_interrupt", .mode = PermissionMode::Ask},
                      {.tool = "python_restart", .mode = PermissionMode::Ask},
                      {.tool = "python_input", .mode = PermissionMode::Ask},
                      {.tool = "python_tasks", .mode = PermissionMode::AlwaysAllow},
                      {.tool = "python_output", .mode = PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::tools_python
