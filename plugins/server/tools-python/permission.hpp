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
    return {.tools = {{"python_exec", PermissionMode::Ask},
                      {"python_interrupt", PermissionMode::Ask},
                      {"python_restart", PermissionMode::Ask},
                      {"python_input", PermissionMode::Ask},
                      {"python_tasks", PermissionMode::AlwaysAllow},
                      {"python_output", PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::tools_python
