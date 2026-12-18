#pragma once

// The permissions of tool-ask's tools: their defaults, and the keys an
// operator (plugins.d/tool-ask.json "permissions") or a preset (`plugins:
// - tool-ask: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::tool_ask {

// Asking the user a question is the user's prompt already.
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{"ask_user", tools::PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::tool_ask
