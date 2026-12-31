#pragma once

// The subagents plugin's settings: plugins.d/subagents.json, and a preset's
// `tool_config: {subagents: {...}}` slice.
//
// plugins.d/subagents.json (all live):
//   max_concurrent  children of one session running at once (4)
//   max_depth       how deep children nest; 1 = a subagent spawns nothing (1)
//   max_per_run     children running at once under one top-level session,
//                   enforced once max_depth > 1 (8)
//   default_model   "<provider>/<model>" for a child whose preset declares no
//                   model and whose spawn names none; "" = the parent's model
//
// tool_config.subagents (per preset):
//   allowed         preset keys this preset may spawn; ["*"] or absent =
//                   every preset, [] = none (the tool is not offered)

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/model_ref.hpp"
#include "policy.hpp"

namespace minimal::subagents {

inline constexpr const char* kPluginName = "subagents";
inline constexpr const char* kSpawnToolName = "spawn_subagent";
// The prompt every child's system prompt starts with: prompts/subagent.md
// under the config dir, read by core whenever the child's prompt is built.
inline constexpr const char* kSystemPrefixPrompt = "subagent";
// The tool's slice of a preset's tool_config (Tool::config_namespace).
inline constexpr const char* kConfigNamespace = "subagents";
// This plugin's hook points (observe-only).
inline constexpr const char* kStartedPoint = "subagents.started";
inline constexpr const char* kCompletedPoint = "subagents.completed";

struct SubagentsConfig {
    std::int64_t max_concurrent = kDefaultMaxConcurrent;
    std::int64_t max_depth = kDefaultMaxDepth;
    std::int64_t max_per_run = kDefaultMaxPerRun;
    std::optional<common::ModelRef> default_model{};
};

// Throws config::ConfigError naming the field (the plugin's own file label).
SubagentsConfig ParseSubagentsConfig(const nlohmann::json& config);

// A preset's spawn allow-list from its tool_config map: nullopt = every
// preset (no slice, no `allowed`, or "*" among it); a list -- possibly
// empty -- is exactly the keys it may spawn. Throws std::invalid_argument
// naming the problem for a malformed slice.
std::optional<std::vector<std::string>> AllowedOf(const nlohmann::json& tool_config);

// The same for the slice alone (ToolContext::tool_config); null = no slice.
std::optional<std::vector<std::string>> AllowedOfSlice(const nlohmann::json* slice);

}  // namespace minimal::subagents
