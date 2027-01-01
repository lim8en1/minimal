#pragma once

// The subagents plugin's settings: plugins.d/subagents.json. What a preset
// may spawn is its permissions for this plugin (permission.hpp); it takes no
// options.
//
// plugins.d/subagents.json (all live):
//   max_concurrent  children of one session running at once (4)
//   max_depth       how deep children nest; 1 = a subagent spawns nothing (1)
//   max_per_run     children running at once under one top-level session,
//                   enforced once max_depth > 1 (8)
//   default_model   "<provider>/<model>" for a child whose preset declares no
//                   model and whose spawn names none; "" = the parent's model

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

}  // namespace minimal::subagents
