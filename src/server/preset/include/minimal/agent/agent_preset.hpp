#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/llm/provider_config.hpp"
#include "minimal/llm/types.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_model.hpp"

namespace minimal::config {
struct ResolvedModel;
}  // namespace minimal::config

namespace minimal::agent {

// The resolved preset the loop programs against -- config precedence chains are
// applied once at load/switch time, never re-resolved per tool call. Populated
// by AgentPresetRegistry::Resolve(); see agent_preset_registry.hpp for how each
// field is computed from providers.json/settings.json/permissions.json/agents/*.md.
struct AgentPreset {
    std::string name;
    std::string description;
    std::string system_prompt;  // prompts/subagent.md prefix (if any) already concatenated
    llm::ProviderConfig provider;  // model_name already reflects preset-override-wins-else-entry
    // The providers.json `provider` field -- the kind string that selects a
    // factory from ProviderFactoryRegistry. Carried here because ProviderConfig
    // holds only connection details (base_url/api_key/model_name), so without it
    // a resolved preset cannot actually construct the provider it describes.
    std::string provider_kind;
    std::vector<std::string> tools;  // permission keys; {"*"} means all registered
    // RESOLVED spawn allowlist, from the frontmatter's allowed_subagents:
    // nullopt = every spawnable preset (the field was absent, or named "*");
    // a present list -- possibly EMPTY -- is the exact set of preset keys a
    // spawn_subagent call may name. Enforced by SubagentManager::Spawn; the
    // empty case also withholds the tool entirely (AgentLoop::BuildChatRequest),
    // the same fail-closed rule as a definition builder withholding a tool.
    std::optional<std::vector<std::string>> allowed_subagents;
    // Dynamic tool-source members this preset allows, per source name
    // (tools/tool_source.hpp); the session activates them and exposes the
    // active groups' tools.
    std::map<std::string, std::vector<std::string>> tool_sources;
    nlohmann::json parameters = nlohmann::json::object();  // from the resolved providers.json entry, not preset frontmatter
    // Also from the providers.json entry. Applies to every request the session
    // makes, summarization included -- a cap the conversation honours and the
    // compactor ignores is how a summary gets truncated.
    std::optional<int> max_tokens;
    // Which <provider>/<model> this resolved from. Carried because the
    // connection plus the model id do not identify it: two providers can serve
    // the same model at the same url with different limits.
    common::ModelRef model_ref;
    // True when model_ref came from the preset's own frontmatter `model:`
    // declaration rather than a settings.json default. A spawn consults this
    // to keep "the child inherits its parent's model" from clobbering an
    // explicit per-agent declaration.
    bool model_declared = false;
    // The window the compaction trigger's window-relative strategies (percent /
    // buffer) resolve against, and the status bar's used/max (track E). It rides
    // on the PRESET rather than on LoopConfig because /agent and /model can both
    // switch models mid-session, and the trigger has to track the window
    // actually in use. nullopt means the model declared none, and those
    // strategies never fire -- see compaction_trigger.hpp.
    std::optional<std::int64_t> context_window_tokens;

    tools::PermissionPolicy permission_mode;
    // Every registered plugin permission model, bound to this preset's
    // slices (permission_model.hpp). Empty when no plugin registers a model.
    tools::PermissionModels permission_models;
    tools::PermissionRunMode run_mode = tools::PermissionRunMode::Normal;
    std::string compression_prompt;  // loaded text, not a filename
    // True when compression_prompt came from the preset's own
    // `compression_prompt:` frontmatter rather than the bundled default: a
    // custom prompt describes its own output shape, so compaction runs it as
    // free text even under the structured strategy.
    bool custom_compression_prompt = false;
    // prompts/compression-structured.md: the instruction the structured
    // strategy appends (it asks for a record_summary call). Empty when the
    // file is missing -- the structured strategy then runs as free text.

    // The resolved `compaction_strategy:` frontmatter, verbatim: a NAME, not a
    // strategy object -- the preset cache is built before the strategy
    // registry is fully loaded, and the loop resolves the name at each
    // compaction attempt against the registry Session borrows (see
    // AgentLoop::Compact). Empty = the settings-level strategy stands.
    std::string compaction_strategy;

    // Preset-scoped tool definitions, produced by the builders registered on
    // AgentPresetRegistry (SetDefinitionBuilder) and run ONCE at resolve time
    // -- their results ride the frozen preset, so a definition is computed
    // lazily per (preset, project root) and static for every session running
    // it. Keyed by the name the tool DECLARED: OfferedToolDefinitions
    // (request_builder.cpp) looks each offered tool up through the registry's
    // OriginalNameFor, so an aliased tool gets its definition too, under its
    // surface name; an empty-named definition withholds the tool. Constant per
    // session, so the request prefix the provider's prompt cache keys on
    // never shifts; core tools not covered by a builder keep their static
    // spec() definition, and MCP definitions are never overridden.
    std::map<std::string, llm::ToolDefinition> tool_definition_overrides;

    // The permission keys plugins implied at resolve
    // (PresetExtensionRegistry::AddImpliedTools), already in `tools` above.
    // Kept apart so the spawn-time clamp to the parent's tools can keep them:
    // the preset cannot work without them, and they act only on its own turn.
    std::vector<std::string> implied_tools;

    // Per-tool/per-plugin configuration from the preset's `tool_config`
    // frontmatter map, VERBATIM ({namespace: {...}}). Delivered per-invocation
    // to each tool as ToolContext::tool_config (its own config_namespace()
    // slice), so a mid-session /agent re-resolve takes effect at the next tool
    // call. Core interprets nothing; the claiming plugin owns its slice.
    nlohmann::json tool_config = nlohmann::json::object();

    // --- picker visibility, step ceiling, turn ending (agent_preset_frontmatter.hpp)
    // Visibility-only: spawn_subagent accepts any registered preset whatever
    // the mode; mode decides whether the agent picker lists the preset.
    AgentMode mode = AgentMode::All;
    bool hidden = false;    // excluded from the picker listing even with mode All
    std::string color;      // "#rrggbb" for the picker; other values render as the default
    // Ceiling on tool rounds per turn, wherever the preset runs: a subagent
    // (spawn requests may lower it, never raise it), a headless `minimal -p`
    // run nobody is watching, a TUI tab. nullopt = unbounded. The last round
    // is for the answer (AgentLoop).
    std::optional<int> steps;
    // `tool_choice:` (AgentPresetFrontmatter::tool_choice).
    PresetToolChoice tool_choice = PresetToolChoice::Auto;
    // `context_contributors` (AgentPresetFrontmatter::context_contributors).
    // Applied once, when the session's context is assembled with the preset
    // it starts with: the context is frozen for the prompt cache, so a
    // mid-session /agent does not re-filter it.
    config::ContextContributorSelection context_contributors;

    // Set for any session with a non-null parent_session_id. Drives the
    // unconditional exclusion of the subagent-spawn tool -- see
    // AgentLoop::BuildChatRequest.
    bool is_subagent = false;
};

// Every permission model a session built from `preset` enforces: the plugin
// models bound to its slices.
inline const tools::PermissionModels& PermissionModelsFor(const AgentPreset& preset) {
    return preset.permission_models;
}

// Stamps a resolved model onto a preset, replacing whatever it resolved to.
//
// One function because there are two callers with the same obligation: session
// creation applying --model, and /model applying a mid-session switch. Missing a
// field in one of them -- carrying the old max_tokens onto a new model, say --
// is the kind of bug that only shows up as a truncated response much later.
void ApplyModel(AgentPreset& preset, const config::ResolvedModel& model);

// The one tool name the loop treats specially. Excluding it is a hard rule keyed
// on is_subagent, not a preset field, so a misconfigured preset cannot reopen
// recursion.
inline constexpr const char* kSpawnSubagentToolName = "spawn_subagent";

}  // namespace minimal::agent
