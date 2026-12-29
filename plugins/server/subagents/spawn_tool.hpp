#pragma once

// spawn_subagent: a task run by a child session, started through core's
// child-session service (core.child_sessions) -- core runs the child under
// its own preset with its parent's stance (the run mode) and owns it while
// its task runs; this plugin decides everything else:
//
//   - whether this session may spawn it: its preset's allow-list
//     (tool_config.subagents.allowed), the spawn permission per target
//     preset (spawn_permission_model.hpp), and the limits (max_concurrent,
//     max_depth, max_per_run: SpawnTree);
//   - the child's model when the call names none: the session's
//     /subagent-model choice, then the child preset's own, then
//     default_model, then the parent's;
//   - the child's prompt prefix (prompts/subagent.md), its round budget line,
//     and, for a node preset, its JSON input (checked against the preset's
//     input schema before anything starts);
//   - what the parent reads: the child's answer as the tool result
//     (blocking), or a background task whose <task-result> arrives later
//     (non-blocking); the subagents.started / subagents.completed hooks;
//   - channels: the parent and the child subscribed to each other through
//     core.signals, so either can message the other.

#include <memory>
#include <string>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/common/live_value.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/tool.hpp"
#include "model_choices.hpp"
#include "spawn_tree.hpp"
#include "subagents_config.hpp"

namespace minimal::subagents {

struct SpawnDeps {
    // Where core.child_sessions, core.signals and node.contracts are found,
    // lazily per call. Null: the tool reports that subagents are unavailable.
    plugins::ServiceRegistry* services = nullptr;
    std::shared_ptr<common::LiveValue<SubagentsConfig>> config{};
    std::shared_ptr<SpawnTree> tree{};
    std::shared_ptr<ModelChoices> choices{};
    // prompts/subagent.md's text, prepended to every child's system prompt;
    // "" for none.
    std::string system_prefix{};
    hooks::HookPoint started{};
    hooks::HookPoint completed{};
};

std::unique_ptr<tools::Tool> MakeSpawnTool(SpawnDeps deps);

// The tool's static definition: what a preset with no builder run sees, and
// what the builder below starts from.
tools::ToolSpec SpawnSpec();

// The preset-scoped half of the tool's presentation (a definition builder):
// the static schema with (a) the preset's own default named in the
// description -- omitted when the preset may not spawn ITSELF, since the
// tool would refuse the very default being advertised -- (b) the presets it
// may spawn (the spawnable scan filtered by its allow-list), each node
// preset with its input and output schemas while they fit the listing
// budget, and (c) a JSON-schema enum of exactly the names a call may carry.
// An allow-list that names nothing withholds the tool (an empty name).
// `services` finds node.contracts; null lists no schemas.
agent::PresetToolDefinitionBuilder MakeSpawnDefinitionBuilder(plugins::ServiceRegistry* services);

}  // namespace minimal::subagents
