#pragma once

// A preset's `plugins:` map, as parsed: one entry per plugin the preset
// uses. Split out of agent_preset_frontmatter.hpp because the startup check
// and the migration read it too.
//
//   plugins:
//     <plugin>:                  # null / {} = all its tools, no permissions, no options
//       enabled_tools: [...]     # the tools offered; absent = every tool it registers
//       permissions: ...         # its permission slice, in its own spec's or model's shape
//       options: {...}           # per-preset behaviour, verbatim, the plugin's own schema
//
// Core reads the first two (AgentPresetRegistry) and never interprets
// `options`: it hands each plugin's options to that plugin alone, once per
// resolve -- its state binder (agent::PresetStateBinder), which makes them
// the plugin's prepared state (preset_state.hpp), and, for a tool source,
// ToolSource::MembersFor. Nothing reads them after the resolve.

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::config {

struct PresetPluginEntry {
    // Bare tool names, as the plugin registered them. nullopt: all of them,
    // now and as the plugin adds more; an empty list: none (the entry only
    // configures -- its permissions and options still apply).
    std::optional<std::vector<std::string>> enabled_tools;
    // Verbatim; null when the entry sets none.
    nlohmann::json permissions;
    // Verbatim, a map; null when the entry sets none.
    nlohmann::json options;
};

using PresetPlugins = std::map<std::string, PresetPluginEntry, std::less<>>;

}  // namespace minimal::config
