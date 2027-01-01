#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/config/preset_state.hpp"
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
    // The key it resolved under: the agents/<key>.md file stem, the name
    // Resolve(), /agent, a spawn and a resume address it by -- what a session
    // records (SessionInfo::agent_preset, the row, a message's attribution).
    // Set by the registry's Resolve(); a preset built by hand (a test) has
    // none, and a session records nothing new for it.
    std::string key;
    // The frontmatter `name:`, for display only: it need not match `key`.
    std::string name;
    std::string description;
    // As resolved, unprefixed; a session's copy carries its starter's prefix
    // (ChildSpec::system_prefix) when it is a child.
    std::string system_prompt;
    llm::ProviderConfig provider;  // model_name already reflects preset-override-wins-else-entry
    // The providers.json `provider` field -- the kind string that selects a
    // factory from ProviderFactoryRegistry. Carried here because ProviderConfig
    // holds only connection details (base_url/api_key/model_name), so without it
    // a resolved preset cannot actually construct the provider it describes.
    std::string provider_kind;
    // The permission keys of the tools this preset offers, derived at resolve
    // from its `plugins:` entries (their enabled_tools, else every tool the
    // plugin registers) and the tools plugins imply (PresetImpliedTools).
    std::vector<std::string> tools;
    // Dynamic tool-source members this preset activates, per source name,
    // derived at resolve: each source's ToolSource::MembersFor over its
    // plugin's options (tools/tool_source.hpp). The session activates them
    // and exposes the active groups' tools.
    std::map<std::string, std::vector<std::string>> tool_sources;
    // The request parameters: the resolved providers.json entry's, with
    // preset_parameters merged over them (ApplyModel).
    nlohmann::json parameters = nlohmann::json::object();
    // The preset's own frontmatter `parameters:`, kept apart so a model
    // applied later (--model, /model, a variant) merges them again instead of
    // replacing them with the new model's defaults.
    nlohmann::json preset_parameters = nlohmann::json::object();
    // Also from the providers.json entry. Applies to every request the session
    // makes, summarization included -- a cap the conversation honours and the
    // compactor ignores is how a summary gets truncated.
    std::optional<int> max_tokens;
    // Which <provider>/<model> this resolved from. Carried because the
    // connection plus the model id do not identify it: two providers can serve
    // the same model at the same url with different limits.
    common::ModelRef model_ref;
    // The model's row in its provider's discovered listing
    // (config::ResolvedModel::listing): handed to observers with every billed
    // request (agent::RequestProvider), null when no listing reported it.
    std::shared_ptr<const nlohmann::json> model_listing;
    // True when model_ref came from the preset's own frontmatter `model:`
    // declaration rather than a settings.json default (only ever on the child
    // path: a preset's model applies to it only as a child).
    bool model_declared = false;
    // The preset's own `fallback_models:` (AgentPresetFrontmatter): the models
    // a turn falls back to when its model is unavailable. nullopt: the
    // settings.json list applies; empty: no fallback for this preset.
    // ApplyModel leaves it alone -- it belongs to the preset, not the model.
    std::optional<std::vector<common::ModelRef>> fallback_models;
    // The window the compaction trigger's window-relative strategies (percent /
    // buffer) resolve against, and the status bar's used/max (track E). It rides
    // on the PRESET rather than on LoopConfig because /agent and /model can both
    // switch models mid-session, and the trigger has to track the window
    // actually in use. nullopt means the model declared none, and those
    // strategies never fire -- see compaction_trigger.hpp.
    std::optional<std::int64_t> context_window_tokens;
    // The model's providers.json "token_counter" (config::ResolvedModel): a
    // counter name, "" for none, unset for settings.json's default. On the
    // preset for the same reason as the window: it follows the model in use.
    std::optional<std::string> token_counter;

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
    // PresetExtensionRegistry by plugins and run ONCE at resolve time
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

    // Each plugin's prepared state for this preset, by plugin name
    // (config/preset_state.hpp): what its state binder made of its own
    // `plugins:` entry's options at resolve (PresetStateBinder). The raw
    // options are not kept: core hands each plugin's code its own state
    // (ToolContext::preset_state and its siblings), so a mid-session /agent
    // re-resolve takes effect at the next tool call; another plugin hands
    // this map to the binder's contract, which picks out its own.
    config::PresetStates plugin_states;

    // --- picker visibility, step ceiling, turn ending (agent_preset_frontmatter.hpp)
    // Visibility-only: a child may run any registered preset whatever the
    // mode; mode decides whether the agent picker lists the preset.
    AgentMode mode = AgentMode::All;
    bool hidden = false;    // excluded from the picker listing even with mode All
    std::string color;      // "#rrggbb" for the picker; other values render as the default
    // Ceiling on tool rounds per turn, wherever the preset runs: a child
    // session (its starter may lower it, never raise it), a headless `minimal run`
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
};

// Every permission model a session built from `preset` enforces: the plugin
// models bound to its slices.
inline const tools::PermissionModels& PermissionModelsFor(const AgentPreset& preset) {
    return preset.permission_models;
}

// Stamps a resolved model onto a preset, replacing whatever it resolved to;
// the preset's own preset_parameters stay merged over the model's.
//
// One function because there are two callers with the same obligation: session
// creation applying --model, and /model applying a mid-session switch. Missing a
// field in one of them -- carrying the old max_tokens onto a new model, say --
// is the kind of bug that only shows up as a truncated response much later.
void ApplyModel(AgentPreset& preset, const config::ResolvedModel& model);

}  // namespace minimal::agent
