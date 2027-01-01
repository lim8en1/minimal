#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <cstdint>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/tools/tool_source.hpp"

namespace minimal::agent {

// The live ToolRegistry's structural tool-name vocabulary, resolved ONCE
// (main.cpp, after ToolRegistry::ApplyAliases) and handed down rather than a
// ToolRegistry& itself -- presets must resolve without consulting
// ToolRegistry directly.
struct ToolPermissionKeys {
    std::vector<std::string> all;  // ToolRegistry::PermissionKeys()
    // ToolRegistry::PermissionKeysByPlugin(): what a preset's `plugins:`
    // entry's tools map to.
    std::map<std::string, std::vector<std::string>> by_plugin;
};

// What core makes of a preset's `plugins:` map: the permission keys of the
// tools it offers, the tool-source members it activates, and its permission
// slices (plugin name -> the entry's `permissions`, the shape
// PermissionModelRegistry::BuildPolicy and Bind take).
struct ResolvedPresetPlugins {
    std::vector<std::string> tools;
    std::map<std::string, std::vector<std::string>> tool_sources;
    nlohmann::json slices = nlohmann::json::object();
};

// Each entry's enabled_tools become the plugin's permission keys (a name two
// plugins register is keyed qualified, "plugin.name"); an entry without
// enabled_tools gives every tool the plugin registers, and a plugin that
// registers none gives none. A name that another plugin registers and this
// one does not is an error naming its owner; a name no plugin registers is
// kept as written and offers nothing until a tool answers to it (a plugin
// may register a tool only when configured: tools-web's web_search). Each
// tool source (`sources`, null: none) whose plugin has an entry is asked
// for its members (ToolSource::MembersFor over that entry's options; it
// throws on malformed ones), and a source's plugin listing tools in
// enabled_tools is an error: its tools come from its members. Throws std::runtime_error.
ResolvedPresetPlugins ResolvePresetPlugins(const config::PresetPlugins& plugins,
                                           const ToolPermissionKeys& keys,
                                           const tools::ToolSourceRegistry* sources);

// The permission slices alone (ResolvedPresetPlugins::slices).
nlohmann::json PresetPermissionSlices(const config::PresetPlugins& plugins);

// Every state binder in `extensions` (null: none) run once over its own
// plugin's entry (PresetStateBinder): the preset's states, by plugin. An
// entry's options nothing reads -- its plugin registers tools (`keys`) but
// neither a binder nor a tool source (`sources`) -- are an error, not
// options dropped unread (std::runtime_error). What a binder throws
// propagates as thrown; the caller names the preset.
config::PresetStates BindPresetStates(const config::PresetPlugins& plugins,
                                      const std::string& preset_key,
                                      const PresetExtensionRegistry* extensions,
                                      const ToolPermissionKeys& keys,
                                      const tools::ToolSourceRegistry* sources);

// Loads providers.json/agents/*.md into fully resolved
// AgentPresets, plus the settings.json handed to it. providers.json and
// settings.json are harness config, read once at startup; agents/*.md and
// prompts/*.md are prompt content, read from disk at every resolve, so an
// edit reaches the next session (see ARCHITECTURE.md's Config section).
class AgentPresetRegistry final : public PresetCatalog {
public:
    // Loads providers.json from config_dir immediately (throws if it is
    // missing/malformed); settings.json arrives pre-parsed
    // via the constructor. agents/*.md files are
    // NOT scanned eagerly: each is read by every Resolve() for that name --
    // per session start and switch, never per tool call.
    // prompts/compression.md is read with it, and is OPTIONAL (empty string
    // if absent).
    //
    // `settings` is passed in rather than parsed here, so the server validates
    // and runs on the same parse (config::LoadConfigBundle in production).
    // `tool_permission_keys` defaults to {} so a caller with no ToolRegistry
    // handy (most tests) keeps compiling -- `plugins:` entries then expand to
    // nothing.
    //
    // `variant_params` defaults to nullptr for the same reason: this
    // constructor's own LoadProvidersConfig call is where a static
    // "variants": [...] entry derives its wire parameters (see
    // VariantParametersFor), and it runs DURING construction, so the registry
    // must arrive as a constructor parameter.
    AgentPresetRegistry(std::filesystem::path config_dir,
                        const config::SettingsConfig& settings,
                        ToolPermissionKeys tool_permission_keys = {},
                        const llm::VariantParamsRegistry* variant_params = nullptr);

    // The production form (main.cpp): every config file already loaded once
    // (config::ConfigBundle), and the model catalog BORROWED from its owner,
    // which also injects the catalog's discovery/metadata/variant hooks. The
    // catalog must outlive this registry.
    AgentPresetRegistry(std::filesystem::path config_dir,
                        const config::SettingsConfig& settings,
                        const config::ProvidersConfig& providers,
                        ToolPermissionKeys tool_permission_keys = {});

    // Throws if agents/<preset_name>.md doesn't exist, or its `provider`
    // doesn't resolve (a providers.json entry, or "default" with no
    // settings.json default_provider). The returned preset always has an
    // unprefixed system_prompt -- a child's prefix is a session-level fact its
    // starter layers on (ChildSessionService::Start).
    // BY VALUE: a preset is per-session state a session then mutates
    // (--model, /agent). Read from disk on every call: a broken edit throws
    // naming the preset and the reason, and the caller refuses the start.
    //
    // project_root anchors project-local discovery: <dir>/agents/<name>.md is
    // searched along the ProjectDirs walk (nearest git worktree root included)
    // BEFORE config_dir/agents/<name>.md, so a project can override a global
    // preset by name (the shadowing is logged once per resolve). An empty
    // project_root -- the default, and what every global-only caller passes
    // -- means no project scope. Extensions (builders, prompt appendices) see
    // the same root.
    //
    // `for_child` marks a resolve for a child session, where the preset's own
    // `model:` applies. Nothing of the parent enters it: a child's role is its
    // own preset's.
    //
    // model_override, when given, is what the CALLER already decided the
    // session's model is (--model, /model, a fork's pinned choice, or a
    // spawn's inherited override) -- it outranks both the preset's own
    // `model:` and settings.json's default_model, and its resolution failure
    // (unknown model) is reported in terms of the override the user actually
    // named, not a placeholder default_model they never touched. This is the
    // difference between "the user's model choice failed to resolve" and "the
    // session cannot start because of a settings.json value nobody asked
    // about": without this, an unresolvable default_model throws here before
    // the caller's own ResolveModel-style override application ever runs.
    AgentPreset Resolve(
        const std::string& preset_name, const std::filesystem::path& project_root = {},
        bool for_child = false,
        const std::optional<config::ModelRef>& model_override = std::nullopt) const override;

    // A peek at whether agents/<preset_name>.md declares its own `model:`
    // frontmatter field that this machine can serve -- the path search, the
    // frontmatter parse and a lookup of that one model, none of Resolve()'s
    // skill or permission resolution. The lookup is ResolveCached, as a
    // session start makes it: it never fetches a catalog or asks the metadata
    // catalog, and a discover entry's model nothing cached lists is taken on
    // trust (the backend refuses it at the first request if it does not
    // serve it). For a caller that needs
    // model_declared to DECIDE which model_override to pass a subsequent
    // Resolve() (e.g. a child start falling back to the parent's model
    // only when the preset has none of its own): peeking here first means
    // that one Resolve() call is the only full resolve paid for, instead of
    // resolving once speculatively and again once model_declared is known.
    // Throws the same way Resolve() does for an unknown preset name.
    bool PresetDeclaresModel(const std::string& preset_name,
                             const std::filesystem::path& project_root = {}) const;

    // The same cheap peek for the preset's `retention:` class, and whether
    // the file that declares it is project-local (whose retention is ignored
    // -- the caller says so). retention_class is "" when the preset names
    // none. Throws like Resolve() for an unknown preset.
    struct DeclaredRetention {
        std::string retention_class;
        bool from_project = false;
    };
    DeclaredRetention PresetRetention(const std::string& preset_name,
                                      const std::filesystem::path& project_root = {}) const;

    // Lists every agents/*.md file's name + description WITHOUT resolving its
    // model/provider -- for a picker to show, not for the loop to run. A picker
    // listing one bad preset must not fail to show the rest, so a file that
    // fails to parse is logged and skipped rather than thrown. Sorted by name
    // for a deterministic picker order. A non-empty project_root merges the
    // project-local agents/ directories into the listing (project shadows
    // global on name collision).
    std::vector<AgentPresetSummary> ListAvailable(
        const std::filesystem::path& project_root = {}) const;

    // How many project roots the listings hold now (at most
    // kMaxCachedPresetRoots). Tests only.
    std::size_t CachedRootCountForTesting() const {
        std::lock_guard<std::mutex> lock(cache_mu_);
        return root_use_.size();
    }

    // Resolves a compression prompt BY NAME -- the per-invocation override
    // /compact <name> uses. Same rules a preset frontmatter `compression_prompt:`
    // value follows: a bare file name (no '/' or '\\', never "." or "..") naming
    // prompts/<name>.md under the config dir; the frontmatter body is returned.
    // Throws with the reason on an invalid name or a missing file; the caller
    // decides whether that is a command error or something louder.
    std::string ResolveCompressionPrompt(const std::string& name) const override;

    // The text of prompts/<name>.md, verbatim (plain Markdown, no
    // frontmatter): what a child's system prompt starts with
    // (ChildSpec::system_prefix_prompt). Read from disk on every call, so an
    // edit reaches the next child, resume or /reload. An absent file is no
    // prefix (""); an invalid name or an unreadable file throws, naming the
    // prompt and never its path (the path goes to the log).
    std::string LoadPrefixPrompt(const std::string& name) const;

    // Project-local agents are only discovered for roots `trust` allows; for the
    // others a session resolves exactly as if it had no project root (global and
    // bundled presets only). Null (the default) applies no gate. Startup only:
    // call before the registry is shared; `trust` must outlive it. No cache
    // invalidation is needed on a trust change -- the root is reduced to "no
    // project" BEFORE every resolve and listing lookup, so a revoked root never
    // reads a listing built while it was trusted.
    void SetProjectTrust(config::ProjectTrust* trust) { trust_ = trust; }
    // The same object, for the /trust-directory commands (which grant and
    // revoke). Null when no gate is configured.
    config::ProjectTrust* project_trust() const override { return trust_; }

    // The plugins' state binders, builders and prompt appendices, consulted
    // on every resolve (and the binders on every listing scan). Startup-only,
    // before the first Resolve(); must outlive this registry. Null: none.
    void SetExtensions(const PresetExtensionRegistry* extensions) { extensions_ = extensions; }

    // The plugins' tool sources, asked at every resolve for the members a
    // preset's options name (ResolvePresetPlugins). Same startup-only rule;
    // must outlive this registry. Null: no preset activates any.
    void SetToolSources(const tools::ToolSourceRegistry* sources) { tool_sources_ = sources; }

    // The plugins' permission specs and models every resolved preset binds
    // its slices to (AgentPreset::permission_mode / permission_models), and
    // the operator's slices: plugin name -> the "permissions" member of its
    // plugins.d/<plugin>.json. Same startup-only rule as the builders above:
    // set after plugin load, before the first Resolve(). The registry must
    // outlive this one. Null (the default) binds nothing: every tool asks.
    void SetPermissionModels(const tools::PermissionModelRegistry* models,
                             nlohmann::json operator_slices = nlohmann::json::object()) {
        permission_models_ = models;
        operator_slices_ = std::move(operator_slices);
    }

    // The model catalog this registry resolves presets against. Exposed
    // rather than re-loaded by callers who need to resolve a model the USER
    // named (--model, /model): two loads would be two sources of truth.
    const config::ProvidersConfig& providers() const override { return providers_; }
    // The model a primary session runs on when none was chosen (`/model
    // default` returns to it): settings.json default_model when it resolves,
    // else the ONLY model configured (static or already discovered; variants
    // of one model count once), else nullopt -- several candidates and no
    // usable setting means the user picks.
    // Resolves through ResolveCached: no catalog fetch.
    std::optional<config::ModelRef> DefaultModel() const override;
    // The same rule over a listing ListModels already took (`refs`,
    // ModelRefs()): DefaultModel() answers as ListedDefaultModel(ModelRefs())
    // would, so the default the picker advertises is the one a session
    // starts on.
    std::optional<config::ModelRef> ListedDefaultModel(const std::vector<std::string>& refs) const;
    // The same rule for the agent preset of a new session: settings.json
    // default_agent_preset when it names a resolvable preset, else the only
    // picker-visible preset for `project_root`, else nullopt.
    std::optional<std::string> DefaultAgentPreset(
        const std::filesystem::path& project_root = {}) const override;
    // "a, b, c" -- what a "pick one" error lists.
    std::string DescribeAgentPresets(const std::filesystem::path& project_root = {}) const;

    // Replaces settings.json's default_agent_preset and default_model, as
    // /config saved them: every new session -- and every resolve that falls
    // back to the default model -- takes them from now on; a live session
    // keeps its own. Any thread.
    void SetDefaults(std::string default_agent_preset, std::string default_model);

    // settings.json `fallback_models`: the models a turn falls back to when
    // its model is unavailable, for a preset that names none of its own.
    // Read when a turn falls back, not when a session starts, so /config's
    // edit (SetFallbackModels) reaches a long-lived session. Any thread.
    std::vector<config::ModelRef> FallbackModels() const;
    void SetFallbackModels(std::vector<std::string> fallback_models);

private:
    // settings.json default_model when a session could start on it, else
    // nullopt: the first half of both rules above.
    std::optional<config::ModelRef> ConfiguredDefaultModel() const;
    // The only model in `refs` (variants count once), else nullopt.
    static std::optional<config::ModelRef> OnlyModel(const std::vector<std::string>& refs);

    // Exactly one of `owned` / `borrowed` is set.
    AgentPresetRegistry(std::filesystem::path config_dir,
                        const config::SettingsConfig& settings,
                        std::unique_ptr<config::ProvidersConfig> owned,
                        const config::ProvidersConfig* borrowed,
                        ToolPermissionKeys tool_permission_keys);

    AgentPreset ResolveUncached(
        const std::string& preset_name, const std::filesystem::path& project_root,
        bool for_child, const std::optional<config::ModelRef>& model_override) const;

    // Project-local-shadows-global path search shared by ResolveUncached and
    // PresetDeclaresModel. Throws "unknown agent preset" if neither exists.
    // Does NOT log the shadow warning -- ResolveUncached does that itself
    // (it already needs from_project for the check), so a peek stays silent
    // and the warning still fires exactly once per real resolve.
    std::filesystem::path FindPresetPath(const std::string& preset_name,
                                         const std::filesystem::path& project_root,
                                         bool& from_project) const;

    // The shared loader behind a preset frontmatter `compression_prompt:` value
    // and ResolveCompressionPrompt(): validates the bare-filename rule (the name
    // becomes a path into prompts/, and presets and clients are untrusted
    // content -- '/' or '\\' would climb out and read an arbitrary *.md into
    // the summarization prompt), then reads prompts/<name>.md and returns the
    // frontmatter body. Throws on violation or missing file, naming the prompt
    // and never its path (the path goes to the log). A non-empty
    // `error_context` prefixes the message -- the preset name where one
    // exists, so a resolve failure for preset X is attributable to X.
    std::string LoadCompressionPromptFile(const std::string& name,
                                          const std::string& error_context) const;

    // The one merged agents/ scan both listings run, parameterized by
    // visibility: the picker listing hides `hidden` and `mode: subagent`
    // presets; the spawnable listing includes them, because spawn addresses
    // presets by key whatever the picker shows. Disabled and malformed files
    // are skipped exactly the same by both.
    // Cached per (canonical root, visibility), revalidated by stat: see
    // listing_cache_.
    std::vector<AgentPresetSummary> ListPresets(const std::filesystem::path& project_root,
                                                bool picker_visibility) const;
    // The uncached scan behind it.
    std::vector<AgentPresetSummary> ScanPresets(const std::filesystem::path& project_root,
                                                bool picker_visibility) const;
    // What a listing for `project_root` was computed from: every agents/
    // directory the scan reads, and each *.md in it by name, mtime, size and
    // permissions. Stat-only -- far cheaper than the parse it guards.
    std::string ListingFingerprint(const std::filesystem::path& project_root) const;

    // The shared per-root builder inputs, from ListPresets' revalidated cache.
    PresetToolEnv EnvFor(const std::filesystem::path& project_root) const;

    std::filesystem::path config_dir_;
    // Set only by the self-contained constructors; providers_ refers to it
    // then, and to the borrowed catalog otherwise.
    std::unique_ptr<config::ProvidersConfig> owned_providers_;
    const config::ProvidersConfig& providers_;
    config::SettingsConfig settings_;
    // settings_'s default_agent_preset, default_model and fallback_models,
    // which /config replaces while sessions start (SetDefaults,
    // SetFallbackModels): read only through these.
    std::string DefaultAgentPresetSetting() const;
    std::string DefaultModelSetting() const;
    mutable std::mutex defaults_mu_;
    ToolPermissionKeys tool_permission_keys_;
    const tools::PermissionModelRegistry* permission_models_ = nullptr;
    nlohmann::json operator_slices_ = nlohmann::json::object();
    const PresetExtensionRegistry* extensions_ = nullptr;
    const tools::ToolSourceRegistry* tool_sources_ = nullptr;
    // ListPresets' results by (canonical root, picker visibility), each with
    // the ListingFingerprint it was scanned at: a listing is reused only
    // while nothing it read changed, so a preset added or edited mid-run is
    // listed at once -- without re-parsing every agents/*.md on each picker
    // open and agent-list RPC. GUARDED by cache_mu_.
    struct CachedListing {
        std::string fingerprint;
        std::vector<AgentPresetSummary> listed;
    };
    mutable std::map<std::pair<std::filesystem::path, bool>, CachedListing> listing_cache_;
    // `project_root`, or empty when its project-local content may not load.
    std::filesystem::path EffectiveRoot(const std::filesystem::path& project_root) const {
        return trust_ == nullptr || trust_->Allows(project_root) ? project_root
                                                                 : std::filesystem::path{};
    }
    config::ProjectTrust* trust_ = nullptr;

    // Guards listing_cache_ and the root LRU below: listings are asked for
    // from gRPC handlers and session workers alike.
    mutable std::mutex cache_mu_;
    // Each canonical root the listing cache holds, by when it was last used:
    // past kMaxCachedPresetRoots the least recent one's entries go.
    // GUARDED by cache_mu_.
    mutable std::map<std::filesystem::path, std::uint64_t> root_use_;
    mutable std::uint64_t root_clock_ = 0;
    void TouchRootLocked(const std::filesystem::path& root) const;
};

}  // namespace minimal::agent
