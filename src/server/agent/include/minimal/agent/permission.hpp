#pragma once

// The permissions of core's own tool, spawn_subagent: its default, and what an
// operator or a preset may set over it (the standard slice shape --
// minimal/tools/permission_spec.hpp; its owner is "core").

#include "minimal/agent/agent_preset.hpp"
#include "minimal/tools/permission_spec.hpp"

namespace minimal::agent {

// Spawning is allowed: a child can never do more than its parent -- its run
// mode is clamped and every rule of the parent is its ceiling -- and a
// preset's allowed_subagents says which presets it may spawn at all. What a
// child runs is gated like anything the parent runs.
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{std::string(kSpawnSubagentToolName), tools::PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::agent
