#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/config/context_contributor_settings.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/tools/permission.hpp"

namespace minimal::agent {

// How a preset may be surfaced (`mode`). VISIBILITY-ONLY by
// design: `spawn_subagent` accepts any registered preset, and mode never gates
// spawnability -- a primary preset spawned as a child runs exactly like a
// dedicated subagent. What mode decides is whether the preset appears in the
// top-level agent picker (Subagent: no).
enum class AgentMode {
    All,        // default: picker-visible and spawnable
    Primary,    // picker-visible (spawnable, as always)
    Subagent,   // spawnable but hidden from the agent picker
};

// How a preset's turn may end. Summarizer/compaction requests never inherit
// anything but Auto.
enum class PresetToolChoice {
    // The model ends a round however it likes.
    Auto,
    // Every main-loop request demands a tool call, so the model cannot end a
    // round in prose: the turn ends only through a tool that finishes it
    // (tools::ToolResult::turn_result -- the node plugin's submit_result) or
    // the turn ceiling.
    Required,
    // Rounds are free, but the turn must END through a tool call: a round
    // that ends it in prose gets one reminder and one more request that
    // demands a call. The same contract as Required for one extra request,
    // instead of a forced call on every request (which also rules out
    // Anthropic's extended thinking).
    Final,
};

// Raw, unresolved decode of one agents/*.md file -- no cross-file lookups (no
// providers.json/permissions.json/settings.json access here). That composition
// is AgentPresetRegistry's job.
//
// Strict: an unknown key is an error, and a removed one an error naming its
// replacement. Provider request parameters go under `parameters:`.
struct AgentPresetFrontmatter {
    std::string name;                              // required
    std::string description;                       // optional, default ""
    // ONE field, "<provider>/<model>". Was two (`provider` plus an optional
    // `model` override), which gave the same concept two syntaxes -- the preset
    // said `provider: local` + `model: qwen4` while /model and --model said
    // `local/qwen4`. Empty means "use settings.default_model".
    std::string model;
    // tools: [<tool> | {<tool>: <permissions>}] -- the tools this preset is
    // offered. Default empty (fail closed; "*" must be explicit).
    std::vector<std::string> tools;
    // plugins: [<plugin> | {<plugin>: <permissions>}] -- every tool those
    // plugins register, added to `tools` at resolve (AgentPresetRegistry).
    std::vector<std::string> plugins;
    // The permission slices written on those entries, verbatim: plugin ->
    // slice, tool -> slice. Validated against the owning plugin's spec or
    // model when the preset resolves (permission_spec.hpp). Empty objects
    // when none.
    nlohmann::json plugin_slices = nlohmann::json::object();
    nlohmann::json tool_slices = nlohmann::json::object();
    // tool_sources: {<source>: [members]} -- the dynamic tool-source members
    // (tools/tool_source.hpp) this preset allows.
    std::map<std::string, std::vector<std::string>> tool_sources;
    // Allowlist of agent preset keys THIS preset may spawn via spawn_subagent
    // (agents/<name>.md file stems -- the names a spawn request's agent_preset
    // accepts, not the frontmatter display `name:`). Absent = every spawnable
    // preset; an explicit list may contain "*" (= all); an explicit empty list
    // means no spawns at all -- the tool is withheld downstream, the same rule
    // as a definition builder withholding a tool. Enforced by SubagentManager::Spawn and
    // reflected in the spawn tool's per-preset description (the registry's
    // definition builder filters its listing with exactly this list).
    std::optional<std::vector<std::string>> allowed_subagents;
    std::string compression_prompt;                 // filename under prompts/, "" = use default
    // Optional override of memory.compaction_strategy for THIS agent: the name
    // of a registered CompactionStrategy kind ("summarize" = free-text head,
    // "structured" = the forced record_summary tool-call format). Resolved
    // against the strategy registry at each compaction attempt -- see
    // AgentLoop::Compact. Empty = the settings-level strategy stands; a name
    // nothing registered warns once per session and degrades the same way
    // (a typo must not brick compaction).
    std::string compaction_strategy;
    std::string body;                               // system prompt text, unresolved (no prompts/subagent.md prefix)

    // --- visibility, step ceiling, turn ending, parameters, tool config ---------
    AgentMode mode = AgentMode::All;
    bool disable = false;   // preset refuses to load (Resolve throws; listing skips)
    bool hidden = false;    // excluded from the agent picker listing, still spawnable
    std::string color;      // "#rrggbb" for the picker; anything else is ignored client-side
    // Ceiling on the subagent's tool rounds when THIS preset is spawned as a
    // child (a spawn request may lower it, never raise it). nullopt = unbounded.
    std::optional<int> steps;
    // `retention: <class>`: the retention class a session started on this
    // preset is stored under (settings sessions.retention_classes; "keep" is
    // built in). A class NAME only -- durations live in settings. Shape-checked
    // here; whether the class exists is checked when a session starts on it
    // (an unknown class refuses the start). Ignored, with a notice, for a
    // project-local preset: a repository must not decide how long the user's
    // transcripts live. "" = not set.
    std::string retention;
    // `tool_choice: auto | required | final` (PresetToolChoice).
    PresetToolChoice tool_choice = PresetToolChoice::Auto;
    // The preset's provider parameters (`parameters:`), merged OVER the
    // resolved model's parameters at registry resolve time (a preset's value
    // beats the model's default).
    nlohmann::json extra_parameters = nlohmann::json::object();
    // Per-tool/per-plugin configuration, keyed by the namespace a tool's
    // config_namespace() claims: `tool_config: {python: {venv: ".venv"}}`.
    // Carried VERBATIM -- core never interprets a slice's contents; the plugin
    // that claims the namespace owns its schema. A structural (non-passthrough)
    // key, so it can never leak into extra_parameters and reach the provider
    // as a request parameter.
    nlohmann::json tool_config = nlohmann::json::object();
    // `context_contributors: {enable: [...]} | {disable: [...]}`: which
    // plugins' context sections this preset's sessions get (narrowing only;
    // see config::ContextContributorSelection). Absent = the operator's set.
    config::ContextContributorSelection context_contributors;
};

// Pure. Throws std::runtime_error on a missing `name`, a `model` that is not
// <provider>/<model> (validated here so a typo fails at load rather than at the
// first turn), a malformed `tools:`/`plugins:` entry, or any removed or
// unknown field.
AgentPresetFrontmatter ParseAgentPresetFrontmatter(const config::ParsedFrontmatter& parsed);

// Thin: reads the file, splits frontmatter/body, then parses. Throws if the
// file is missing.
AgentPresetFrontmatter LoadAgentPresetFrontmatter(const std::filesystem::path& path);

}  // namespace minimal::agent
