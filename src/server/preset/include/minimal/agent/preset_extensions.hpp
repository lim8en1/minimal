#pragma once

// What plugins see of preset resolution: the picker summary, the per-plugin
// state binder, the per-root environment and context a definition builder,
// prompt appendix or implied tool list reads, the registry those are
// registered in, and PresetCatalog --
// the read side of the preset registry a command needs. Split out of
// agent_preset_registry.hpp,
// which holds the whole settings and permissions model and stays core's.

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "minimal/llm/context_section.hpp"
#include "minimal/agent/preset_fwd.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/config/preset_state.hpp"
#include "minimal/llm/types.hpp"

namespace minimal::config {
class ProjectTrust;
class ProvidersConfig;
}  // namespace minimal::config

namespace minimal::agent {

// What a listing of presets carries: its key, description and color, and
// the plugins' prepared states for it -- what a definition builder listing
// child presets reads of each, through the binder's contract (the subagents
// plugin names a node preset's contracts beside it: the node plugin's
// ContractOf). See ListAvailable() below.
struct AgentPresetSummary {
    std::string name;  // the preset KEY (file stem), what a spawn or /agent names
    std::string description;
    std::string color;  // "#rrggbb" from frontmatter; empty = theme default
    // Each plugin's state, bound as a resolve binds it (AgentPreset::
    // plugin_states): a preset whose states do not bind is not listed.
    config::PresetStates states;
    // The frontmatter `name:` (required), for display beside the key; it
    // need not match it.
    std::string display_name;
};

// Per-root environment the definition builders read: material that varies by
// project root but not by preset, memoized once per canonical root and shared
// by every builder run under it. Plain data, so a builder stays a pure
// function of (preset, env) and the tools layer never enters the picture.
struct PresetToolEnv {
    // Presets a child session may run, for the root: every parseable,
    // non-disabled agents/*.md, project shadowing preserved, `hidden` and
    // `mode: subagent` INCLUDED -- that is independent of picker visibility.
    // Name is the preset KEY (file stem), what ChildSpec::agent_preset takes.
    std::vector<AgentPresetSummary> available_agents;
};

// Everything a definition builder may read. `preset_key` is carried separately
// from the preset because it is NOT the same string: presets are addressed by
// their file stem everywhere a spawn or /agent names one, while
// AgentPreset::name is the frontmatter display value, which need not match
// (see ListAvailable's stem-keying note).
// `project_root` is the root the preset resolves for (empty: no project
// scope). A preset resolves the same for a child session as for any other:
// a child's role is its own preset's, never its parent's. `preset_state` is
// the state the plugin that registered the builder, appendix or implied list
// bound for this preset (PresetStateBinder), null when it bound none; another
// plugin's is reached only through that plugin's contract, with
// preset.plugin_states.
struct PresetToolContext {
    const AgentPreset& preset;
    const std::string& preset_key;
    const PresetToolEnv& env;
    const std::filesystem::path& project_root;
    const void* preset_state;
};

// What a plugin's state binder is handed: its OWN entry, nothing of any
// other plugin's. `options` are that entry's options, null when the preset
// gives none (or has no entry for the plugin).
struct PresetStateContext {
    const std::string& preset_key;
    const nlohmann::json* options;
};

// Makes a plugin's prepared state for one preset (config/preset_state.hpp):
// its options parsed, checked and turned into whatever its code reads --
// memory the scopes the preset reads and writes, node its compiled
// contract. Runs once per preset resolve, for every preset, whether or not it
// has an entry for the plugin (options null then), and again for every preset
// a listing carries (AgentPresetSummary::states; a resolve scans the listing
// too, so a cold resolve binds its own preset twice) -- before the preset's
// implied tools, definition builders and appendices, which read the result.
// Returns the state, or null for none. Throws (a std::exception) naming the
// problem for options it refuses -- by their key, `plugins: <plugin>:
// options...`: the preset then fails to resolve, its name prefixed, and a
// listing leaves it out. Pure and thread-safe: resolves run concurrently.
// The state is immutable once returned; work that needs more than the
// options (a permission layer, the project root) reads that at use.
using PresetStateBinder = std::function<config::PresetState(const PresetStateContext&)>;

// Returns the definition the named tool advertises TO THIS PRESET: the
// builder's one shot at a preset-scoped description/schema. Runs once per
// (preset, root) inside ResolveUncached -- lazily, with the rest of the
// resolve -- and its result rides AgentPreset::tool_definition_overrides.
// A definition with an EMPTY name means "this preset does not get the tool"
// (the skill tool with no skill allowed): the request leaves it out.
using PresetToolDefinitionBuilder =
    std::function<llm::ToolDefinition(const PresetToolContext&)>;

// Blocks appended to a preset's system prompt at resolve time (the skills
// plugin's preloaded skill bodies), each framed by core like a context
// section (llm::RenderContextSection): appended text is often a file someone
// else wrote, and unframed it reads as the preset's own. A section with an
// empty body is skipped; none: nothing appended.
using PresetPromptAppendix =
    std::function<std::vector<llm::ContextSection>(const PresetToolContext&)>;

// The registering plugin's own tools this preset gets whatever its entry's
// enabled_tools says: the node plugin's submit_result and report_failure for a preset that
// declares an output schema, which cannot work without either. Names are the
// tools' registered names; core maps each to the plugin's permission key
// (qualified when another plugin registers the name too) and adds it to
// AgentPreset::tools before the definition builders run. A name the plugin
// did not register adds nothing. Implying offers a tool, never permits it:
// calls still go through the permission rules, so a deny refuses them.
// Only for tools that act on the session's own turn, never on the world.
using PresetImpliedTools = std::function<std::vector<std::string>(const PresetToolContext&)>;

// What plugins add to preset resolution: per-plugin state binders, per-tool
// definition builders, system-prompt appendices and implied tools. Filled
// during plugin load (minimal_plugin_register_preset_extensions), read-only
// afterwards.
class PresetExtensionRegistry {
public:
    // One binder per plugin: a second from the same plugin throws
    // std::logic_error (its load fails).
    void SetStateBinder(PresetStateBinder binder);
    void AddDefinitionBuilder(std::string tool_name, PresetToolDefinitionBuilder builder);
    void AddPromptAppendix(PresetPromptAppendix appendix);
    void AddImpliedTools(PresetImpliedTools implied);

    struct Binder {
        std::string plugin;
        PresetStateBinder bind;
    };
    struct Builder {
        std::string plugin;
        std::string tool_name;
        PresetToolDefinitionBuilder build;
    };
    struct Appendix {
        std::string plugin;
        PresetPromptAppendix render;
    };
    struct Implied {
        std::string plugin;
        PresetImpliedTools list;
    };
    const std::vector<Binder>& binders() const { return binders_; }
    const std::vector<Builder>& builders() const { return builders_; }
    const std::vector<Appendix>& appendices() const { return appendices_; }
    const std::vector<Implied>& implied() const { return implied_; }

    // Plugin-loader bookkeeping (registration window and rollback).
    void SetAttribution(std::string plugin_name) { attribution_ = std::move(plugin_name); }
    void ClearAttribution() { attribution_.clear(); }
    void RemoveByAttribution(std::string plugin_name);
    std::vector<std::string> OwnedBy(const std::string& plugin_name) const;

private:
    std::vector<Binder> binders_;
    std::vector<Builder> builders_;
    std::vector<Appendix> appendices_;
    std::vector<Implied> implied_;
    std::string attribution_;
};

// The preset registry's read side, as commands use it (/agent, /model,
// /compact's prompt, the trust commands). AgentPresetRegistry implements it.
class PresetCatalog {
public:
    virtual ~PresetCatalog() = default;

    // `preset_name` resolved for `project_root`, `for_child` on the child path
    // (the preset's own `model:` applies), `model_override` applied.
    // Throws std::runtime_error naming what exists when it does not resolve.
    virtual AgentPreset Resolve(const std::string& preset_name,
                                const std::filesystem::path& project_root = {},
                                bool for_child = false,
                                const std::optional<common::ModelRef>& model_override =
                                    std::nullopt) const = 0;
    // prompts/<name>.md's body (a bare file name; throws otherwise or when
    // missing).
    virtual std::string ResolveCompressionPrompt(const std::string& name) const = 0;
    // settings.json default_model when it resolves, else the only model, else
    // nullopt.
    virtual std::optional<common::ModelRef> DefaultModel() const = 0;
    // The agent preset a new session for `project_root` starts on:
    // settings.json default_agent_preset when it resolves, else the only
    // preset, else nullopt (/agent default).
    virtual std::optional<std::string> DefaultAgentPreset(
        const std::filesystem::path& project_root) const = 0;
    // Null when no trust store is wired (tests, tools).
    virtual config::ProjectTrust* project_trust() const = 0;
    virtual const config::ProvidersConfig& providers() const = 0;
};

}  // namespace minimal::agent
