#pragma once

// A preset's `plugins:` map, as parsed: one entry per plugin the preset
// uses. Split out of agent_preset_frontmatter.hpp because the tools layer
// hands it on too (PermissionInspector::Explain), and a contract header that
// reads its own plugin's entry (the node plugin's contracts, memory's learned
// skill visibility) needs this and nothing else.
//
//   plugins:
//     <plugin>:                  # null / {} = all its tools, no permissions, no options
//       enabled_tools: [...]     # the tools offered; absent = every tool it registers
//       permissions: ...         # its permission slice, in its own spec's or model's shape
//       options: {...}           # per-preset behaviour, verbatim, the plugin's own schema
//
// Core reads the first two (AgentPresetRegistry) and never interprets
// `options`: it delivers each plugin's options to that plugin's own code
// (ToolContext::options, PresetToolContext::options, ContextRequest::options,
// TurnGateRequest::options, ToolSource::MembersFor).

#include <map>
#include <optional>
#include <string>
#include <string_view>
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

// The options the preset gives `plugin`, or null when it gives none (no
// entry, or an entry without options).
inline const nlohmann::json* PresetOptionsOf(const PresetPlugins& plugins,
                                             std::string_view plugin) {
    const auto it = plugins.find(plugin);
    if (it == plugins.end() || it->second.options.is_null()) return nullptr;
    return &it->second.options;
}

}  // namespace minimal::config
