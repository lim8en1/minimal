#pragma once

// The permissions of checklist's tools: their defaults, and the keys an
// operator (plugins.d/checklist.json "permissions") or a preset (`plugins:
// - checklist: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::checklist {

// The session's own task list: nothing outside the session changes.
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{"checklist", tools::PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::checklist
