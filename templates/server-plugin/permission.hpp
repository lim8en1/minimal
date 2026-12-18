#pragma once

// The permissions of @PLUGIN_NAME@'s tools: their defaults, and the keys an
// operator (plugins.d/@PLUGIN_NAME@.json "permissions") or a preset
// (`plugins: - @PLUGIN_NAME@: {...}`) may set over them. Declare them here and
// nowhere else, so what your tools may do is never a hunt. The standard slice
// shape -- default, allow/ask/deny patterns, out_of_workdir -- is
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

// The example tool only greets: nothing outside the session changes, so it
// runs without asking. A tool that runs commands or writes files should ask.
inline minimal::tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{"@PLUGIN_NAME@_hello", minimal::tools::PermissionMode::AlwaysAllow}}};
}
