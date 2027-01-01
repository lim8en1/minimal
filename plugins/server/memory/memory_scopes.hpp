#pragma once

// Per-preset memory scopes: the preset's options for this plugin, which it
// owns.
//
//   plugins:
//     memory:
//       options:
//         scopes:
//           global: read          # off | read | read_write
//           project: read_write
//
// off: the scope's facts and learned skills are not in the session's memory
// at all -- not shown, not read, not saved or forgotten. read: shown and
// read, never saved or forgotten. read_write (the default for both): all of
// it. The model meets the result, never the setting: each tool's `scope`
// enum lists the scopes it may use there, a tool no scope is left for is not
// offered, and the Memory section speaks only of what the session can do.

#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "memory_files.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/llm/types.hpp"

namespace minimal::skills {
class LearnedVisibility;
}

namespace minimal::memory {

struct MemoryRuntime;

// The plugin's name: the key of its entry in a preset's plugins map.
inline constexpr const char* kPluginName = "memory";

// Parses the options a preset gives this plugin (ToolContext::options,
// PresetToolContext::options, ContextRequest::options; null: none, the
// defaults). Strict: anything but `scopes`, a scope other than global and
// project, or a value other than off, read and read_write throws
// std::runtime_error naming the key.
ScopeRules ParseScopeRules(const nlohmann::json* options);
// The same from a preset's whole plugins map: this plugin's own entry only
// (the skills plugin's LearnedVisibility hands the map).
ScopeRules ScopeRulesOf(const config::PresetPlugins& plugins);

// The three tools' definitions for a preset's rules (memory_tools.cpp): each
// `scope` enum lists only the scopes that tool may use -- memory_read the
// ones read, memory_save and memory_forget the ones written. An EMPTY name
// when none is left: the preset is not offered the tool.
llm::ToolDefinition MemorySaveDefinition(const ScopeRules& rules);
llm::ToolDefinition MemoryReadDefinition(const ScopeRules& rules);
llm::ToolDefinition MemoryForgetDefinition(const ScopeRules& rules);

// The preset-scoped definition of one memory tool, from the preset's options.
// Throws for malformed options, naming the preset: it then does not resolve.
agent::PresetToolDefinitionBuilder MakeScopedDefinitionBuilder(
    llm::ToolDefinition (*definition)(const ScopeRules&));

// What the skills plugin asks before listing a learned skill
// (minimal/ext/skills/learned_visibility.hpp): whether its scope is one the
// preset reads. Shared: the deleter is the concrete type's, the interface's
// destructor is not public.
std::shared_ptr<skills::LearnedVisibility> MakeLearnedVisibility(
    std::shared_ptr<MemoryRuntime> runtime);

}  // namespace minimal::memory
