#pragma once

// The permissions of the subagents plugin's tool: its default, and the key an
// operator (plugins.d/subagents.json "permissions") or a preset (`plugins:
// - subagents: {...}`) may set over it. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::subagents {

// Spawning is allowed: a child can never do more than its parent -- its run
// mode is clamped and every rule of every session above it is its ceiling --
// and a preset's tool_config.subagents.allowed says which presets it may
// spawn at all. What a child runs is gated like anything its parent runs.
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{"spawn_subagent", tools::PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::subagents
