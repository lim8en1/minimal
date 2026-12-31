#pragma once

// The permissions of the scheduler's tools: their defaults, and the keys an
// operator (plugins.d/scheduler.json "permissions") or a preset (`plugins:
// - scheduler: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::scheduler {

// All free. Scheduling grants nothing: the prompt comes back to the same
// session, under its preset, and every tool call of the turn it starts is
// gated then as it would be now -- what it adds is a turn later, as a
// non-blocking spawn_subagent adds one beside (allowed from a preset that
// lists its target). The preset listing this plugin is that word here; the
// bounds (policy.hpp) cap how much a session can set up. Listing and
// cancelling a session's own schedules change nothing else. An operator who
// wants each schedule confirmed sets the scheduling tools to `ask`.
inline tools::PermissionSpec MakePermissionSpec() {
    return {.tools = {{"schedule_prompt_after", tools::PermissionMode::AlwaysAllow},
                      {"schedule_prompt_at", tools::PermissionMode::AlwaysAllow},
                      {"schedule_recurring_prompt", tools::PermissionMode::AlwaysAllow},
                      {"list_schedules", tools::PermissionMode::AlwaysAllow},
                      {"cancel_schedule", tools::PermissionMode::AlwaysAllow}}};
}

}  // namespace minimal::scheduler
