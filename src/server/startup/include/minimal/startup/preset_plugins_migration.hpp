#pragma once

// `--migrate-config`'s preset step for the one `plugins:` map: a preset's
// `tools:` list, `plugins:` list, `tool_config:` and `tool_sources:` become
// one entry per plugin -- `{enabled_tools, permissions, options}`
// (config/preset_plugins.hpp).
//
//   - `plugins:` list: `- X` is `X: {}`, `- X: <slice>` is `X: {permissions:
//     <slice>}`.
//   - each `tools:` name goes to its plugin's enabled_tools (unless that
//     plugin is listed whole), its slice to that entry's permissions under the
//     tool's name. Exact: enabled_tools is written even when it lists every
//     tool the plugin has now, as `tools:` pinned it. `"*"` is every loaded
//     tool plugin listed whole, with a note.
//   - `tool_config.<namespace>` is the owning plugin's options (python ->
//     tools-python; node and memory are their plugins' own); an entry made
//     for options alone gets `enabled_tools: []`, as `tool_config` exposed no
//     tool. `tool_config.subagents.allowed` grants, so it is the subagents
//     entry's permissions (AllowedAsPermissions, below).
//   - `tool_sources.mcp` is `mcp`'s options.servers, `.sdk` `sdk-tools`'
//     options.toolsets.
//
// Edited in the text where it can be, so comments survive: an old entry's
// own lines (its comments among them) move under the new entry, re-indented,
// and a comment above an old key or item goes above the entry it fed. What
// the text edit cannot carry (a flow list, a tool slice merged into its
// plugin's) is emitted as YAML, with a note, as is a comment that went with
// something left out. A tool or source no loaded plugin and no bundled one
// claims is left out, with a note; a tool_config namespace none reads
// becomes an entry of its own name, with a note to rename it.

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <yaml-cpp/yaml.h>

namespace minimal::startup {

// Who registers what, for placing a `tools:` name: the loaded plugins'
// tools first, then the tools the bundled plugins registered when this
// shape went (a preset naming a tool of a plugin that did not load).
class PresetPluginOwners {
public:
    // `loaded`: plugin -> the tools it registered (ToolRegistry::
    // PermissionKeysByPlugin before aliases). Empty: the bundled table alone.
    explicit PresetPluginOwners(std::map<std::string, std::vector<std::string>> loaded = {});

    // The plugins registering `tool` (several: a contested name).
    std::vector<std::string> OwnersOf(const std::string& tool) const;
    // The plugin reading the old `tool_config.<ns>`, nullopt when unknown.
    std::optional<std::string> OwnerOfNamespace(const std::string& ns) const;
    // Every plugin that registers tools, for `tools: ["*"]`.
    std::vector<std::string> ToolPlugins() const;

private:
    std::map<std::string, std::vector<std::string>> loaded_;
};

// Whether a frontmatter still holds a key this step rewrites.
bool HasPresetPluginsEraKey(const YAML::Node& frontmatter);

// The preset file `text` (frontmatter and body) in the new shape; nullopt
// when its frontmatter holds none of the old keys. `file` names it in notes.
// Throws std::runtime_error when the old keys cannot be read (a tool listed
// with permissions on both its tools: entry and its plugin's, or twice; a
// tool_sources value that is not a list).
std::optional<std::string> MigratePresetPluginsText(const std::string& text,
                                                    const std::string& file,
                                                    const PresetPluginOwners& owners,
                                                    std::vector<std::string>& notes);

// `--migrate-config`'s step for the subagents entry's interim
// `options.allowed` (the one plugins map's first form): the list moves to
// the entry's permissions, where it grants -- the list form when the entry
// has none (`[explore]`: those start without asking, every other is
// denied; `[]` is `deny`), else merged into its slice so each target keeps
// what it got. Edited in the text where the entry is a block under a block
// plugins map, its comments moved above it; else the frontmatter is emitted
// whole, with a note. The result's notes say what the new precedence
// changes: the preset's list beats an operator's rule on a target it names.

// Whether a frontmatter's subagents entry still holds options.allowed.
bool HasSubagentsAllowedOption(const YAML::Node& frontmatter);

// The preset file `text` with the subagents entry converted; nullopt when it
// holds no options.allowed. Throws std::runtime_error when `allowed` is not
// a list of preset names, or cannot be merged with the entry's permissions
// (a list beside it).
std::optional<std::string> MigrateSubagentsAllowedText(const std::string& text,
                                                       const std::string& file,
                                                       std::vector<std::string>& notes);

}  // namespace minimal::startup
