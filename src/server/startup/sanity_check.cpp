#include "minimal/startup/sanity_check.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/llm/token_counter.hpp"
#include "minimal/llm/variant_params.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/pattern_match.hpp"
#include "minimal/tools/permission_advisor.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_source.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/startup/config_migration.hpp"
#include "minimal/startup/policy.hpp"

namespace minimal::startup {

using namespace minimal::config;
namespace {

CheckResult Fatal(const std::string& check, const std::string& message) {
    return {CheckSeverity::Fatal, check, message};
}

CheckResult Warning(const std::string& check, const std::string& message) {
    return {CheckSeverity::Warning, check, message};
}

std::string JoinNames(const std::vector<std::string>& names) {
    if (names.empty()) return "nothing";
    if (names.size() == 1) return names.front();
    std::string out = names.front();
    for (std::size_t i = 1; i + 1 < names.size(); ++i) out += ", " + names[i];
    return out + " and " + names.back();
}

}  // namespace

StartupSanityCheck::StartupSanityCheck(const ConfigBundle& bundle, SanityCheckInputs inputs)
    : bundle_(bundle), inputs_(std::move(inputs)) {
    if (inputs_.registries.tools == nullptr || inputs_.registries.providers == nullptr) {
        throw std::invalid_argument("StartupSanityCheck needs the tool and provider registries");
    }
}

std::vector<CheckResult> StartupSanityCheck::RunAll() {
    std::vector<CheckResult> results;
    // Order matters only for readability: EVERY check runs regardless of what
    // the earlier ones found -- that is the linter property. The checks read
    // whatever the bundle managed to load.
    auto append = [&results](std::vector<CheckResult> more) {
        results.insert(results.end(), std::make_move_iterator(more.begin()),
                       std::make_move_iterator(more.end()));
    };
    append(check_providers());
    append(check_presets());
    append(check_plugin_warnings());
    append(check_directories());
    append(check_plugins());
    append(check_name_collisions());
    append(check_naming_model());
    append(check_hooks());
    append(check_advisor());
    append(check_compaction_strategy());
    append(check_compaction_keep_recent());
    append(check_compaction_model());
    append(check_fallback_models());
    append(check_token_counters());
    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_providers() {
    std::vector<CheckResult> results;
    if (!bundle_.providers_loaded) return results;  // already Fatal under config_parse

    // A provider is a CONNECTION and the addressable unit is <provider>/<model>,
    // so this walks models rather than entries: a provider whose backend no
    // plugin registered makes every model under it unusable, and saying so once
    // per model is what tells the user which references are dead.
    const auto kinds = inputs_.registries.providers->kinds();
    // Every declared model, not the picker's listing: a whitelist or
    // blacklist hides a model from /model, never from resolution, so a
    // filtered model is as usable as a listed one.
    const auto refs = bundle_.providers.DeclaredModelRefs();
    bool any_usable = false;
    std::unordered_map<std::string, bool> backend_reported;
    // Left out at parse (ProvidersConfig::unavailable_entries): once each,
    // naming the entry and what it is missing.
    for (const auto& [name, backend] : bundle_.providers.unavailable_entries()) {
        backend_reported[name] = true;
        results.push_back(Warning("usable_provider",
                                  "providers.json provider '" + name + "': backend '" + backend +
                                      "' is not registered by any loaded plugin (its plugin is "
                                      "disabled or not installed); the entry is unavailable"));
    }

    for (const auto& ref_text : refs) {
        const auto ref = common::SplitModelRef(ref_text);
        if (!ref) continue;  // truly malformed; ParseProvidersConfig rejects those
        const auto model = bundle_.providers.Resolve(*ref);
        if (model == nullptr) continue;

        const bool registered =
            std::find(kinds.begin(), kinds.end(), model->backend) != kinds.end();
        if (!registered) {
            // Once per provider, not once per model: five models behind one dead
            // backend is one problem, and five copies of it buries the others.
            // A discover-entry's static models are the discover loop's to
            // report: its message also says discovery cannot run.
            const auto entry = bundle_.providers.provider_entries().find(ref->provider);
            const bool discover_entry =
                entry != bundle_.providers.provider_entries().end() && entry->second.discover;
            if (!discover_entry && !backend_reported[ref->provider]) {
                backend_reported[ref->provider] = true;
                results.push_back(Warning("usable_provider",
                                          "providers.json provider '" + ref->provider +
                                              "': backend '" + model->backend +
                                              "' is not registered by any loaded plugin"));
            }
            continue;
        }
        any_usable = true;
    }

    // Discover-entries (track N): addressable through their backend's catalog
    // even with no static model. Checked STRUCTURALLY -- which plugins
    // registered what -- never by probing, because discovery is fetched lazily
    // at first resolve, never at startup. A discover-entry with a registered
    // backend counts as usable: whether the catalog actually answers is a
    // runtime condition, reported at first resolve and by ListModels'
    // discovery refresh (the /model picker's ctrl+r).
    for (const auto& [name, entry] : bundle_.providers.provider_entries()) {
        if (!entry.discover) continue;
        const bool backend_registered =
            std::find(kinds.begin(), kinds.end(), entry.backend) != kinds.end();
        if (!backend_registered) {
            if (!backend_reported[name]) {
                backend_reported[name] = true;
                results.push_back(Warning(
                    "usable_provider", "providers.json provider '" + name + "': backend '" +
                                           entry.backend +
                                           "' is not registered by any loaded plugin; discovery "
                                           "cannot run and its static models do not resolve"));
            }
            continue;
        }
        const bool catalog_registered =
            inputs_.registries.model_catalogs != nullptr && inputs_.registries.model_catalogs->Has(entry.backend);
        // Usable through discovery only with a catalog to discover from: its
        // static models, if any, were counted with the static refs above.
        if (catalog_registered) any_usable = true;
        if (!catalog_registered) {
            results.push_back(
                Warning("usable_provider",
                        "providers.json provider '" + name + "': sets \"discover\": true but no "
                        "loaded plugin registers a model catalog for backend '" +
                            entry.backend +
                            "'; discovery will fail at first resolve (its static models, if any, "
                            "still resolve)"));
        }
    }
    if (!any_usable) {
        // Static models none, discover-entries some: the catalog is what is
        // missing, not models in the file.
        const bool discover_only =
            refs.empty() &&
            std::any_of(bundle_.providers.provider_entries().begin(),
                        bundle_.providers.provider_entries().end(),
                        [](const auto& entry) { return entry.second.discover; });
        // A harness that cannot talk to an LLM is useless, not degraded -- the
        // same standard as a failed bundled plugin.
        const std::string available = kinds.empty() ? "none" : JoinNames(kinds);
        results.push_back(Fatal(
            "usable_provider",
            discover_only
                ? "no usable model: its providers only discover their models, and no loaded "
                  "plugin registers a model catalog for their backends (warned above)"
            : refs.empty() && bundle_.providers.unavailable_entries().empty()
                ? "no usable model: providers.json defines none at all -- add a provider with a "
                  "nested \"models\" object, and a backend a loaded plugin registers (available "
                  "kinds: " +
                      available + "). See providers.example.json."
                : "no usable model: none of the configured providers uses a registered backend "
                  "(available kinds: " +
                      available + ")"));
    }

    // default_model's shape and resolution are check_presets' (fatal: every
    // primary session runs on it). The one case left here is the one that
    // check cannot judge: a model under a discover-entry, unverifiable without
    // a network call -- worth a heads-up, since a typo'd discovered id is as
    // likely as a static one.
    if (bundle_.settings_loaded && !bundle_.settings.default_model.empty()) {
        if (const auto ref = common::SplitModelRef(bundle_.settings.default_model);
            ref && bundle_.providers.Resolve(*ref) == nullptr) {
            const auto entry = bundle_.providers.provider_entries().find(ref->provider);
            if (entry != bundle_.providers.provider_entries().end() && entry->second.discover) {
                results.push_back(Warning(
                    "usable_provider",
                    "settings.json default_model '" + bundle_.settings.default_model +
                        "' is not in provider '" + ref->provider +
                        "'s static model list; it may only resolve through discovery, which this "
                        "check cannot verify without a network call -- confirm it after startup"));
            }
        }
    }

    // A kind two plugins both register: the first wins silently -- make it loud.
    // The registries' own collision record is reported as Fatal by
    // check_name_collisions; a Warning for the same kind would say "the first
    // wins" right beside an error saying the server cannot start.
    const auto fatal_elsewhere = [](const auto* registry, const std::string& kind) {
        if (registry == nullptr) return false;
        for (const auto& collision : registry->collisions()) {
            if (collision.kind == kind) return true;
        }
        return false;
    };
    std::unordered_map<std::string, std::string> kind_owner;
    for (const auto& record : inputs_.plugin_records) {
        if (record.status != plugins::LoadStatus::Loaded) continue;
        const auto label = record.name.empty() ? record.file.filename().string() : record.name;
        for (const auto& kind : record.Registered("provider")) {
            const auto [it, inserted] = kind_owner.try_emplace(kind, label);
            if (!inserted && !fatal_elsewhere(inputs_.registries.providers, kind)) {
                results.push_back(Warning("provider_kinds", "provider kind '" + kind + "' is registered by both " +
                                     it->second + " and " + label + "; the first wins"));
            }
        }
    }

    // Same for catalogs (track N): they share the provider kind string, but are
    // a separate namespace -- a duplicate catalog silently determines what
    // "discover": true lists.
    std::unordered_map<std::string, std::string> catalog_owner;
    for (const auto& record : inputs_.plugin_records) {
        if (record.status != plugins::LoadStatus::Loaded) continue;
        const auto label = record.name.empty() ? record.file.filename().string() : record.name;
        for (const auto& kind : record.Registered("catalog")) {
            const auto [it, inserted] = catalog_owner.try_emplace(kind, label);
            if (!inserted && !fatal_elsewhere(inputs_.registries.model_catalogs, kind)) {
                results.push_back(Warning("provider_catalogs",
                                          "model catalog for kind '" + kind +
                                              "' is registered by both " + it->second + " and " +
                                              label + "; the first wins"));
            }
        }
    }

    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_presets() {
    std::vector<CheckResult> results;
    const auto agents_dir = inputs_.config_dir / "agents";

    // Parse every preset EAGERLY: AgentPresetRegistry loads them lazily, which
    // is exactly why a broken one stayed silent until the first session.
    std::error_code ec;
    if (std::filesystem::is_directory(agents_dir, ec)) {
        // increment(ec), not the range-for. `directory_iterator(dir, ec)` only makes
    // CONSTRUCTION non-throwing; the range-for's operator++ is the throwing
    // overload, so one unreadable entry threw straight out of RunAll and skipped
    // every later check -- breaking the linter property this class documents
    // ("EVERY check runs regardless of what the earlier ones found").
    // skill_registry.cpp:153 already had the right shape.
    // A stat failure on one entry is that entry's problem, named; on the
    // directory itself it is said as such, not as an empty agents/.
    auto it = std::filesystem::directory_iterator(agents_dir, ec);
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto& entry = *it;
            if (entry.path().extension() != ".md") continue;
            std::error_code entry_ec;
            const bool regular = entry.is_regular_file(entry_ec);
            const auto preset_name = entry.path().stem().string();
            if (entry_ec) {
                results.push_back(Warning("presets", "agents/" + preset_name +
                                                         ".md: cannot be read: " +
                                                         entry_ec.message()));
                continue;
            }
            if (!regular) continue;
            try {
                auto frontmatter = agent::LoadAgentPresetFrontmatter(entry.path());
                // `disable: true` refuses every resolve: such a preset is no
                // more available than a missing one, to any check below.
                if (!frontmatter.disable) presets_[preset_name] = std::move(frontmatter);
            } catch (const std::exception& e) {
                results.push_back(Warning("presets", "agents/" + preset_name + ".md: " + e.what()));
            }
        }
        if (ec) {
            results.push_back(Warning("presets", "agents/ could not be listed: " + ec.message()));
        }
    }

    if (presets_.empty()) {
        // No session can be created at all -- the cold-start case. Loud by
        // design: there is no onboarding wizard, just a check with a reason.
        results.push_back(Fatal("presets", "no agent preset available -- create agents/<name>.md "
                             "(frontmatter: name; body: system prompt; not disable: true) -- "
                             "bundled/agents/ has examples"));
    }

    // Whether `model_text` resolves the way AgentPresetRegistry would resolve
    // it: <provider>/<model>-shaped, defined (or on a discover entry), and on a
    // backend some loaded plugin registers.
    const auto model_problem = [this](const std::string& model_text) -> std::optional<std::string> {
        if (!bundle_.providers_loaded) return std::nullopt;  // config_parse already names it
        // SplitModelRef, matching AgentPresetRegistry::Resolve and
        // ParseAgentPresetFrontmatter's own shape check (see their comments).
        const auto ref = common::SplitModelRef(model_text);
        if (!ref) return "model '" + model_text + "' is not <provider>/<model>";
        // A discover-entry's backend kind can be checked without the model
        // resolving -- the model list is a runtime answer the check never
        // probes.
        std::string discover_backend;
        if (auto entry = bundle_.providers.provider_entries().find(ref->provider);
            entry != bundle_.providers.provider_entries().end() && entry->second.discover) {
            discover_backend = entry->second.backend;
        }
        const auto model = bundle_.providers.Resolve(*ref);
        if (model == nullptr && discover_backend.empty()) {
            return "names unknown model '" + model_text + "'";
        }
        const auto kinds = inputs_.registries.providers->kinds();
        const std::string& backend = model != nullptr ? model->backend : discover_backend;
        if (std::find(kinds.begin(), kinds.end(), backend) == kinds.end()) {
            return "model '" + model_text + "' needs backend '" + backend +
                   "', which no loaded plugin registers";
        }
        return std::nullopt;
    };

    // Both defaults are optional: unset, a new session uses the only preset /
    // model there is, or the client asks the user to pick (and remembers the
    // pick). A value that is SET but broken is a typo worth naming -- it
    // falls back the same way, so it warns rather than blocks.
    if (bundle_.settings_loaded && !bundle_.settings.default_agent_preset.empty() &&
        presets_.find(bundle_.settings.default_agent_preset) == presets_.end()) {
        results.push_back(Warning("presets", "settings.json default_agent_preset '" +
                                                 bundle_.settings.default_agent_preset +
                                                 "' names no loadable agents/*.md; new sessions "
                                                 "fall back to the only preset, or ask"));
    }
    if (bundle_.settings_loaded && !bundle_.settings.default_model.empty()) {
        if (auto problem = model_problem(bundle_.settings.default_model)) {
            results.push_back(Warning("presets", "settings.json default_model " + *problem +
                                                     "; new sessions fall back to the only "
                                                     "model, or ask"));
        }
    }

    for (const auto& [preset_name, raw] : presets_) {
        // A preset's `model:` applies when it runs as a child session:
        // unresolvable here, a child of it runs on the caller's default
        // model, else its parent's.
        if (!raw.model.empty()) {
            if (auto problem = model_problem(raw.model)) {
                results.push_back(Warning(
                    "presets", "agent preset '" + preset_name + "': its child-session model " +
                                   *problem +
                                   "; children of it use the subagents default model, else "
                                   "their parent's"));
            }
        }
        // The shape AgentPresetRegistry::LoadCompressionPromptFile enforces:
        // a bare file name, or every resolve of the preset throws.
        const std::string& prompt = raw.compression_prompt;
        if (prompt.find_first_of("/\\") != std::string::npos || prompt == "." || prompt == "..") {
            results.push_back(Warning("presets", "agent preset '" + preset_name +
                                                     "': compression_prompt must be a file name "
                                                     "in prompts/, got '" + prompt + "'"));
        } else if (!prompt.empty() &&
            !std::filesystem::exists(inputs_.config_dir / "prompts" / (raw.compression_prompt + ".md"), ec)) {
            results.push_back(Warning("presets", "agent preset '" + preset_name +
                                 "': compression prompt 'prompts/" + raw.compression_prompt + ".md' not found"));
        }
    }

    // The default compaction prompt: absence degrades every session's compaction
    // to a log line, and making that loud is this check's job (ARCHITECTURE.md,
    // "Bundled assets").
    if (!std::filesystem::exists(inputs_.config_dir / "prompts" / "compression.md", ec)) {
        results.push_back(Warning("presets", "prompts/compression.md not found -- compaction is disabled "
                             "for every preset that does not override it"));
    }

    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_plugin_warnings() {
    // Problems a plugin found in its own configuration (report_warning):
    // printed beside core's findings, under the plugin's name, so a plugin
    // that owns a config file is as loud about it as core is about its own.
    std::vector<CheckResult> results;
    for (const auto& record : inputs_.plugin_records) {
        if (record.status != plugins::LoadStatus::Loaded) continue;
        for (const auto& warning : record.warnings) {
            results.push_back(Warning(record.name, warning));
        }
    }
    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_directories() {
    std::vector<CheckResult> results;
    auto check_dir = [](const std::filesystem::path& path, const char* what) -> std::optional<std::string> {
        std::error_code ec;
        if (!std::filesystem::is_directory(path, ec) || ec) {
            return std::string(what) + " '" + path.string() + "' does not exist or is not a directory";
        }
        if (::faccessat(AT_FDCWD, path.c_str(), W_OK, AT_EACCESS) != 0) {
            return std::string(what) + " '" + path.string() + "' is not writable";
        }
        return std::nullopt;
    };

    // The server's own footprint. project_root itself is per-session (the client
    // supplies its cwd in CreateSessionRequest), so it is validated there, not
    // here -- see SessionServiceImpl::CreateSession.
    if (auto problem = check_dir(inputs_.config_dir, "config dir")) {
        results.push_back(Fatal("directories", *problem));
    }
    if (auto problem = check_dir(common::DataDir(), "data dir")) {
        results.push_back(Fatal("directories", *problem + " -- the session database and logs live there"));
    }
    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_plugins() {
    std::vector<CheckResult> results;
    // Two .so files declaring the same minimal_plugin_name are one plugin
    // twice as far as everything downstream is concerned: the data dir under
    // plugin_data_root, the storage namespace, and every attribution key are
    // all keyed by the declared name, so the second load silently shares (and
    // corrupts) the first's state, and collision diagnostics blame one plugin
    // for both. Name resolution cannot see this -- it receives already-loaded
    // attributions -- so it is checked here, against the records, naming both
    // files the way the provider-kind fatal below names both claimants.
    std::unordered_map<std::string, std::string> name_owner;
    for (const auto& record : inputs_.plugin_records) {
        if (record.status != plugins::LoadStatus::Loaded || record.name.empty()) continue;
        const auto [it, inserted] = name_owner.try_emplace(record.name, record.file.string());
        if (!inserted) {
            results.push_back(Fatal(
                "plugins", "plugin name '" + record.name + "' is declared by both " + it->second +
                               " and " + record.file.string() +
                               " -- they would share one data dir and storage namespace; "
                               "rename one of them (minimal_plugin_name)"));
        }
    }
    for (const auto& record : inputs_.plugin_records) {
        // Loaded is fine. Disabled is a DELIBERATE choice -- the documented
        // tool-replacement flow -- and its practical impact (no provider kind,
        // no preset tools) is caught by usable_provider/presets instead.
        if (record.status == plugins::LoadStatus::Loaded || record.status == plugins::LoadStatus::Disabled) {
            continue;
        }
        const auto label = record.name.empty() ? record.file.filename().string() : record.name;
        const std::string provenance =
            record.provenance == plugins::Provenance::Bundled ? "bundled" : "user";
        const std::string message = "plugin '" + label + "' (" + provenance + "): " +
                                    std::string(plugins::ToString(record.status)) +
                                    (record.error.empty() ? "" : ": " + record.error);
        // Severity splits by provenance: losing tools-fs or provider-openai is a
        // useless harness, not a degraded one; a user plugin is swappable.
        if (record.provenance == plugins::Provenance::Bundled) {
            results.push_back(Fatal("plugins", message));
        } else {
            results.push_back(Warning("plugins", message));
        }
    }
    return results;
}

namespace {
// An empty attribution means core registered it itself, which reads badly as ''.
std::string PluginLabel(const std::string& plugin_name) {
    return plugin_name.empty() ? std::string("the harness itself") : "plugin '" + plugin_name + "'";
}
}  // namespace

std::vector<CheckResult> StartupSanityCheck::check_name_collisions() {
    std::vector<CheckResult> results;
    const auto& resolution = inputs_.name_resolution;

    for (const auto& collision : resolution.collisions) {
        std::vector<std::string> owners;
        for (const auto& plugin_name : collision.claimants) {
            owners.push_back(plugin_name.empty() ? "core" : plugin_name);
        }
        const std::string by = JoinNames(owners);
        std::string message;
        switch (collision.space) {
            case plugins::NameSpace::kTool:
                message = "tool name '" + collision.surface + "' is provided by " + by +
                          " -- disable one plugin, or give one of them an aliases entry";
                break;
            case plugins::NameSpace::kCommand:
                message = "command name '/" + collision.surface + "' is provided by " + by +
                          " -- disable one plugin, or give one of them an aliases entry";
                break;
            case plugins::NameSpace::kService:
                message = "service name '" + collision.surface + "' is provided by " + by +
                          " -- disable one of the plugins";
                break;
            case plugins::NameSpace::kHookPoint:
                message = "hook point '" + collision.surface + "' is registered by " + by +
                          " -- disable one of the plugins";
                break;
        }
        results.push_back(Fatal("name_collisions", message));
    }

    // A plugin's replaceable commands (commands-md's files) yield to the
    // code's: a warning, since a user's file must not stop the server. The
    // set reports the same conflict again at each rescan.
    if (const commands::CommandRegistry* registry = inputs_.registries.commands) {
        const auto warn = [&](const std::string& surface, const std::string& plugin,
                              const std::string& holder) {
            results.push_back(Warning(
                "name_collisions", "command name '/" + surface + "' from plugin '" + plugin +
                                       "' is taken by " + PluginLabel(holder) +
                                       ", whose command runs -- rename it, or give it an "
                                       "aliases entry"));
        };
        for (const auto& set : registry->replaceable()) {
            for (const auto& conflict : set->conflicts()) {
                warn(conflict.surface, set->plugin(), conflict.holder);
            }
            // A code command a plugin loaded after the set's fill registered:
            // it wins the lookup, and the set learns of it at its next
            // Replace.
            for (const auto& entry : set->Current()->All()) {
                if (registry->Find(entry.surface) == nullptr) continue;
                std::string holder;
                for (const auto& attribution : registry->attributions()) {
                    if (attribution.surface_name == entry.surface) {
                        holder = attribution.plugin_name;
                        break;
                    }
                }
                warn(entry.surface, set->plugin(), holder);
            }
        }
    }

    for (const auto& key : resolution.dangling_aliases) {
        results.push_back(Warning("aliases", "aliases key '" + key +
                                  "' resolves to nothing registered (typo, or the providing plugin is disabled)"));
    }
    for (const auto& key : resolution.core_aliases) {
        results.push_back(Warning("aliases", "aliases key '" + key +
                                  "' names a core registration, which cannot be aliased -- "
                                  "ignored"));
    }
    for (const auto& key : resolution.slot_aliases) {
        results.push_back(Warning("aliases", "aliases key '" + key +
                                  "' names a service or hook point, which cannot be aliased "
                                  "(aliases rename tools and commands) -- ignored"));
    }
    // A tool renamed into a reserved namespace (mcp__...) is never offered:
    // those names are a tool group's, which presets reach only through tool
    // sources. Fatal like a collision, rather than a tool that silently
    // vanishes.
    if (inputs_.registries.tools != nullptr) {
        const auto& tools = *inputs_.registries.tools;
        const auto names_tool = [&tools](const std::string& key) {
            return std::any_of(tools.attributions().begin(), tools.attributions().end(),
                               [&key](const tools::ToolRegistry::Attribution& attr) {
                                   return attr.plugin_name + "." + attr.tool_name == key;
                               });
        };
        for (const auto& [key, alias] : inputs_.plugin_config.aliases) {
            if (!names_tool(key)) continue;  // a command's alias, or dangling
            if (const auto owner = tools.ReservedOwnerOf(alias)) {
                results.push_back(Fatal(
                    "name_collisions",
                    "aliases key '" + key + "' renames a tool to '" + alias +
                        "', a name reserved by " + PluginLabel(*owner) +
                        " for its tool groups -- pick another alias"));
            }
        }
    }

    // Dotted plugin names that actually COMPOSE ambiguously: ("a.b","c") and
    // ("a","b.c") both form the stable identity "a.b.c", so no alias or rule
    // can address one claimant without governing both. Fatal like a surface
    // collision -- the Register-time dot warning alone left the resolution
    // order-dependent. Renaming one of the plugin files (or aliasing within
    // one plugin) is the fix.
    for (const auto& identity : resolution.ambiguous_identities) {
        results.push_back(Fatal(
            "name_collisions",
            "stable identity '" + identity +
                "' is composed ambiguously by two or more registered names (a plugin name "
                "containing a dot collides across ('a.b','c') and ('a','b.c')) -- rename one of "
                "the plugins"));
    }

    // The kind-keyed registries (AttributedRegistry): first registration wins
    // and the loser is recorded. Fatal, like tool and command collisions --
    // otherwise which implementation serves a kind depends on plugin load
    // order, and there is no alias mechanism for a kind, so disabling one
    // plugin is the only fix.
    const auto report = [&](const char* what, const auto& collisions) {
        for (const auto& collision : collisions) {
            results.push_back(Fatal("name_collisions",
                                    std::string(what) + " '" + collision.kind +
                                        "' is registered by both " +
                                        PluginLabel(collision.first_plugin) + " and " +
                                        PluginLabel(collision.second_plugin) +
                                        " -- disable one of them; kinds cannot be aliased"));
        }
    };
    report("provider kind", inputs_.registries.providers->collisions());
    if (inputs_.registries.model_catalogs != nullptr) {
        report("model catalog kind", inputs_.registries.model_catalogs->collisions());
    }
    if (inputs_.registries.metadata_catalogs != nullptr) {
        report("metadata catalog kind", inputs_.registries.metadata_catalogs->collisions());
    }
    if (inputs_.registries.variant_params != nullptr) {
        report("variant params kind", inputs_.registries.variant_params->collisions());
    }
    if (inputs_.registries.token_counters != nullptr) {
        report("token counter", inputs_.registries.token_counters->collisions());
    }
    if (inputs_.registries.compaction_strategies != nullptr) {
        report("compaction strategy", inputs_.registries.compaction_strategies->collisions());
    }
    if (inputs_.registries.tool_sources != nullptr) {
        report("tool source", inputs_.registries.tool_sources->collisions());
    }
    // Permission models: one per plugin (a second from the same plugin is a
    // collision), and a model may only claim its own plugin's tools --
    // ruling on another plugin's tools is exactly the power the seam
    // withholds (tools/permission_model.hpp).
    if (inputs_.registries.permission_models != nullptr) {
        report("permission model", inputs_.registries.permission_models->collisions());
        for (const auto& error :
             inputs_.registries.permission_models->ValidateClaims(*inputs_.registries.tools)) {
            results.push_back(Fatal("name_collisions", error));
        }
    }

    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_naming_model() {
    std::vector<CheckResult> results;
    const auto& resolution = inputs_.name_resolution;

    // The valid permission keys.
    std::unordered_set<std::string> valid_keys;
    for (const auto& [surface, key] : resolution.permission_keys) valid_keys.insert(key);
    const auto* models = inputs_.registries.permission_models;

    // permissions.json is no longer read: rules left in it would silently
    // stop applying, so its presence is named with the way out.
    std::error_code ec;
    if (std::filesystem::exists(inputs_.config_dir / "permissions.json", ec)) {
        results.push_back(Warning("naming_model",
                                  "permissions.json is no longer read -- its rules do not apply; "
                                  "run `minimal-server --migrate-config` to move them into "
                                  "plugins.d and settings.json"));
    }

    // plugins: entries name a LOADED plugin, and their enabled_tools the
    // tools it registers: anything else offers nothing, which is a typo, a
    // disabled plugin, or a tool the plugin registers only when configured.
    const auto keys_by_plugin = inputs_.registries.tools->PermissionKeysByPlugin();
    const agent::ToolPermissionKeys tool_keys{
        std::vector<std::string>(valid_keys.begin(), valid_keys.end()), keys_by_plugin};
    for (const auto& [preset_name, raw] : presets_) {
        for (const auto& [plugin, entry] : raw.plugins) {
            const auto record = std::find_if(
                inputs_.plugin_records.begin(), inputs_.plugin_records.end(),
                [&](const plugins::PluginRecord& r) {
                    return r.name == plugin && r.status == plugins::LoadStatus::Loaded;
                });
            if (record == inputs_.plugin_records.end()) {
                results.push_back(Warning("naming_model", "agent preset '" + preset_name +
                                      "': plugins entry '" + plugin +
                                      "' names no loaded plugin; it gives nothing"));
                continue;
            }
            if (record->Registered("tool").empty() && entry.permissions.is_null() &&
                entry.options.is_null()) {
                // An entry for a plugin whose tools arrive later (mcp's,
                // through its tool source) carries its permissions or options.
                results.push_back(Warning("naming_model", "agent preset '" + preset_name +
                                      "': plugins entry '" + plugin +
                                      "' registers no tools; it gives none"));
                continue;
            }
            if (!entry.enabled_tools) continue;
            const auto owned = keys_by_plugin.find(plugin);
            for (const auto& tool : *entry.enabled_tools) {
                const bool registered =
                    owned != keys_by_plugin.end() &&
                    std::any_of(owned->second.begin(), owned->second.end(),
                                [&](const std::string& key) {
                                    return key == tool || key == plugin + "." + tool;
                                });
                if (registered) continue;
                // Another plugin's tool fails the preset's resolve, which
                // names its owner (below): one diagnostic, not two.
                const bool elsewhere = std::any_of(
                    keys_by_plugin.begin(), keys_by_plugin.end(), [&](const auto& other) {
                        return std::any_of(other.second.begin(), other.second.end(),
                                           [&](const std::string& key) {
                                               return key == tool ||
                                                      key == other.first + "." + tool;
                                           });
                    });
                if (elsewhere) continue;
                // A name 1.2 split away (checklist) names the tools that
                // replaced it: "registers no tool" alone sent the user
                // looking for a typo. A split that kept the name (grep) is
                // missing for another reason, its plugin's.
                const auto successors = SplitToolSuccessors(tool);
                std::string replaced;
                if (std::find(successors.begin(), successors.end(), tool) == successors.end()) {
                    for (const auto& successor : successors) {
                        replaced += (replaced.empty() ? "" : ", ") + successor;
                    }
                }
                results.push_back(Warning(
                    "naming_model",
                    "agent preset '" + preset_name + "': plugins: " + plugin +
                        ": enabled_tools names '" + tool + "', which the plugin does not "
                        "register; it offers nothing" +
                        (replaced.empty() ? std::string()
                                          : " -- 1.2 split it: list " + replaced + " instead")));
            }
        }
    }

    // What each preset's entries resolve to: a tool listed under another
    // plugin's entry, tool-source options the source refuses, or options a
    // plugin's state binder refuses (or nothing reads) fail that preset's
    // resolve -- named here, before the first session. The members the
    // options name must be ones the source knows.
    for (const auto& [preset_name, raw] : presets_) {
        agent::ResolvedPresetPlugins resolved;
        try {
            resolved = agent::ResolvePresetPlugins(raw.plugins, tool_keys,
                                                   inputs_.registries.tool_sources);
            (void)agent::BindPresetStates(raw.plugins, preset_name,
                                          inputs_.registries.preset_extensions, tool_keys,
                                          inputs_.registries.tool_sources);
        } catch (const std::exception& e) {
            results.push_back(Warning("presets", "agents/" + preset_name + ".md: " + e.what()));
            continue;
        }
        for (const auto& [source_name, members] : resolved.tool_sources) {
            const auto source = inputs_.registries.tool_sources->Find(source_name);
            if (source == nullptr) continue;
            const auto known = source->Members();
            for (const auto& member : members) {
                if (std::find(known.begin(), known.end(), member) == known.end()) {
                    results.push_back(Warning("naming_model",
                                              "agent preset '" + preset_name + "': tool source '" +
                                                  source_name + "' has no member '" + member +
                                                  "'"));
                }
            }
        }
    }

    // Permission slices: the operator's (plugins.d "permissions") and every
    // preset's (its plugins: entries' permissions) must parse against the owning
    // plugin's spec or model -- a malformed one fails that preset's resolve,
    // so it is named here, before the first session; a slice for a plugin
    // that governs no tools governs nothing. Models then lint what parses
    // (names that match nothing), and a registered tool nobody governs asks.
    if (models != nullptr) {
        const nlohmann::json& operators = inputs_.operator_permission_slices;
        const auto owns_permissions = [models](const std::string& name) {
            return models->FindSpec(name) != nullptr || models->Has(name);
        };
        for (const auto& [name, slice] : operators.items()) {
            (void)slice;
            if (!owns_permissions(name)) {
                results.push_back(Warning("naming_model", "plugins.d/" + name +
                                                              ".json: permissions governs no "
                                                              "tool -- the plugin has none"));
            }
        }
        // The operator's slices alone first: malformed, they fail EVERY
        // session's resolve, which the per-preset check below reported as a
        // warning blaming each preset in turn -- a server that started and
        // then refused every session.
        bool operators_ok = true;
        try {
            (void)models->BuildPolicy(operators, nlohmann::json::object(),
                                      /*preset_trusted=*/true, keys_by_plugin);
            (void)models->Bind(operators, nlohmann::json::object(), /*preset_trusted=*/true);
        } catch (const std::exception& e) {
            operators_ok = false;
            results.push_back(Fatal("naming_model", "plugins.d permissions: " +
                                                        std::string(e.what())));
        }
        for (const auto& [preset_name, raw] : presets_) {
            if (!operators_ok) break;  // said once, above
            try {
                const nlohmann::json slices = agent::PresetPermissionSlices(raw.plugins);
                (void)models->BuildPolicy(operators, slices, /*preset_trusted=*/true,
                                          keys_by_plugin);
                (void)models->Bind(operators, slices, /*preset_trusted=*/true);
            } catch (const std::exception& e) {
                results.push_back(
                    Warning("presets", "agents/" + preset_name + ".md: " + e.what()));
            }
        }
        for (const auto& name : models->kinds()) {
            const auto* model = models->FindEntry(name);
            if (model == nullptr || *model == nullptr) continue;
            const nlohmann::json operator_slice =
                operators.contains(name) ? operators.at(name) : nlohmann::json();
            const auto lint = [&](const nlohmann::json& preset_slice) {
                try {
                    return (*model)->LintSlices(operator_slice, preset_slice);
                } catch (...) {
                    return std::vector<std::string>{};  // a lint is never worth a startup failure
                }
            };
            if (!operator_slice.is_null()) {
                for (const auto& finding : lint(nullptr)) {
                    results.push_back(Warning("naming_model", "plugins.d/" + name +
                                                                  ".json: permissions: " + finding));
                }
            }
            for (const auto& [preset_name, raw] : presets_) {
                const auto entry = raw.plugins.find(name);
                if (entry == raw.plugins.end() || entry->second.permissions.is_null()) continue;
                for (const auto& finding : lint(entry->second.permissions)) {
                    results.push_back(Warning("naming_model", "agent preset '" + preset_name +
                                                                  "': plugins: " + name + ": " +
                                                                  finding));
                }
            }
        }
        for (const auto& tool : models->UnclaimedTools(*inputs_.registries.tools)) {
            results.push_back(Warning("naming_model",
                                      "tool '" + tool + "' has no permission spec or model in "
                                      "its plugin; every call to it asks"));
        }
    }

    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_advisor() {
    std::vector<CheckResult> results;
    if (!bundle_.settings_loaded) return results;  // already Fatal; nothing to judge
    const auto& permissions = bundle_.settings.permissions;
    if (permissions.advisor) {
        const bool resolved = inputs_.registries.permission_advisors != nullptr &&
                              inputs_.registries.permission_advisors->Has(*permissions.advisor);
        if (!resolved) {
            results.push_back(Warning(
                "advisor", "settings.json permissions.advisor names '" + *permissions.advisor +
                               "' but no loaded plugin registered one (typo, or the providing "
                               "plugin is disabled); prompts fall through to the human"));
        }
    } else if (permissions.advisor_inherit) {
        results.push_back(Warning(
            "advisor", "settings.json permissions.advisor_inherit is set but names no advisor; "
                       "the flag is inert"));
    }
    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_compaction_strategy() {
    std::vector<CheckResult> results;
    if (!bundle_.settings_loaded) return results;  // already Fatal under config_parse

    const std::string& name = bundle_.settings.compaction.compaction_strategy;
    // "summarize" is core's own built-in, registered directly in main.cpp
    // before plugin load -- it resolves even when
    // inputs_.registries.compaction_strategies is null (a test harness that
    // never wires the registry).
    const bool resolved =
        name == "summarize" ||
        (inputs_.registries.compaction_strategies != nullptr && inputs_.registries.compaction_strategies->Has(name));
    if (!resolved) {
        results.push_back(Warning(
            "compaction_strategy", "settings.json compaction.compaction_strategy names '" + name +
                                       "' but no loaded plugin registered it (typo, or the "
                                       "providing plugin is disabled); compaction falls back to "
                                       "the built-in 'summarize' strategy"));
    }
    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_compaction_keep_recent() {
    std::vector<CheckResult> results;
    if (!bundle_.settings_loaded) return results;  // already Fatal under config_parse

    const auto keep_recent = bundle_.settings.compaction.compaction_keep_recent_tokens;
    if (keep_recent <= 0) return results;  // 0 = unset (replace_percent governs); nothing to compare

    // Only FixedTokens has a value comparable without a session's resolved
    // model: PercentOfWindow and WindowBuffer resolve against
    // context_window_tokens, a property of whichever model a session ends
    // up running -- not decidable from settings.json alone at startup.
    const auto& trigger = bundle_.settings.compaction.context_compaction_trigger;
    if (trigger.kind == CompactionTriggerSettings::Kind::FixedTokens &&
        keep_recent >= trigger.tokens) {
        results.push_back(Warning(
            "compaction_keep_recent_tokens",
            "settings.json compaction.compaction_keep_recent_tokens (" + std::to_string(keep_recent) +
                ") is not smaller than the fixed compaction trigger (" +
                std::to_string(trigger.tokens) +
                " tokens); a strategy that keeps that budget finds no cut to make, so "
                "auto-compaction is skipped each time it fires and the context is not folded"));
    }
    return results;
}

// What a settings.json model reference that does not resolve now means: a
// miss under a static provider (the setting is ignored: `consequence`), or,
// under a discover-entry, a model only its catalog can confirm -- the same
// carve-out the default_model check makes. nullopt: it resolves.
std::optional<std::string> StartupSanityCheck::UnresolvedModelRef(
    const config::ModelRef& ref, const std::string& what, const std::string& consequence) const {
    if (bundle_.providers.Resolve(ref) != nullptr) return std::nullopt;
    const auto entry = bundle_.providers.provider_entries().find(ref.provider);
    if (entry != bundle_.providers.provider_entries().end() && entry->second.discover) {
        return what + " is not in provider '" + ref.provider +
               "'s static model list; it may only resolve through discovery, which this check "
               "cannot verify without a network call -- confirm it after startup";
    }
    return what + " resolves to nothing in providers.json; " + consequence;
}

std::vector<CheckResult> StartupSanityCheck::check_compaction_model() {
    std::vector<CheckResult> results;
    if (!bundle_.settings_loaded) return results;  // already Fatal under config_parse

    const std::string& ref_text = bundle_.settings.compaction.compaction_model;
    if (ref_text.empty()) return results;  // compact on the session's own model: normal

    // Same shape check SessionRegistry::ApplyCompactionModel applies at session
    // creation (SplitModelRef, so a discovered catalog's slash-bearing model
    // id is accepted here too) -- run here so the misconfiguration surfaces at
    // startup with the rest, not on the first compaction of the first long
    // session.
    const auto ref = common::SplitModelRef(ref_text);
    if (!ref) {
        results.push_back(
            Warning("compaction_model", "settings.json compaction.compaction_model is '" + ref_text +
                                            "'; not a <provider>/<model> reference -- compaction "
                                            "behaves as if it were unset"));
        return results;
    }
    if (!bundle_.providers_loaded) return results;  // providers.json already Fatal under config_parse
    if (auto problem = UnresolvedModelRef(*ref, "settings.json compaction.compaction_model '" +
                                                    ref_text + "'",
                                          "compaction behaves as if it were unset")) {
        results.push_back(Warning("compaction_model", std::move(*problem)));
    }
    return results;
}

// Warned, never refused: a discovered model may resolve only once its catalog
// answers, and a turn skips an entry that does not resolve when it falls back
// (the parser already refused a malformed one).
std::vector<CheckResult> StartupSanityCheck::check_fallback_models() {
    std::vector<CheckResult> results;
    if (!bundle_.settings_loaded || !bundle_.providers_loaded) return results;
    const auto default_ref = common::SplitModelRef(bundle_.settings.default_model);
    for (const auto& text : bundle_.settings.fallback_models) {
        const auto ref = common::SplitModelRef(text);
        if (!ref) continue;
        if (default_ref && ref->str() == default_ref->str()) {
            results.push_back(Warning(
                "fallback_models",
                "settings.json fallback_models lists the default model '" + text +
                    "'; a turn on it never falls back to itself, so the entry is skipped then"));
            continue;
        }
        if (auto problem = UnresolvedModelRef(*ref, "settings.json fallback_models entry '" +
                                                        text + "'",
                                              "a turn that falls back skips it")) {
            results.push_back(Warning("fallback_models", std::move(*problem)));
        }
    }
    return results;
}

// Token counters are advisory: a session is correct without one, so a name no
// plugin registers, or a counter that cannot serve an entry's backend, warns
// and never refuses startup. Without the registry (a test harness) there is
// nothing to check against.
std::vector<CheckResult> StartupSanityCheck::check_token_counters() {
    std::vector<CheckResult> results;
    const llm::TokenCounterRegistry* counters = inputs_.registries.token_counters;
    if (counters == nullptr) return results;
    const auto loaded = [counters] {
        std::string out;
        for (const auto& name : counters->kinds()) out += (out.empty() ? "" : ", ") + name;
        return out.empty() ? std::string("none") : out;
    };
    const std::string default_counter =
        bundle_.settings_loaded ? bundle_.settings.tokens.counter : std::string();
    if (!default_counter.empty() && !counters->Has(default_counter)) {
        results.push_back(Warning(
            "token_counter", "settings.json tokens.counter names '" + default_counter +
                                 "' but no loaded plugin registered it (loaded: " + loaded() +
                                 "); a model that names no counter of its own is then known "
                                 "only from what its backend reports"));
    }
    if (!bundle_.providers_loaded) return results;

    // One line per (where, counter): the entry's, and a model's own where it
    // names another.
    std::set<std::string> said;
    const auto check = [&](const std::string& where, const std::string& name,
                           const config::ResolvedModel* model, const config::ProviderEntry& entry) {
        if (name.empty() || !said.insert(where + '\0' + name).second) return;
        const auto counter = counters->Find(name);
        if (counter == nullptr) {
            // The default's own line above covers an inherited default.
            if (name == default_counter) return;
            results.push_back(Warning("token_counter",
                                      where + ": token_counter '" + name +
                                          "' is not registered by any loaded plugin (loaded: " +
                                          loaded() + "); counting falls back to tokens.counter"));
            return;
        }
        const std::string& backend = model != nullptr ? model->backend : entry.backend;
        const llm::ProviderConfig& connection =
            model != nullptr ? model->provider : entry.connection;
        try {
            if (auto problem = counter->CheckModel(backend, connection)) {
                results.push_back(Warning("token_counter", where + ": token counter '" + name +
                                                               "': " + *problem));
            }
        } catch (const std::exception& error) {
            results.push_back(Warning("token_counter", where + ": token counter '" + name +
                                                           "' check failed: " + error.what()));
        } catch (...) {
            results.push_back(Warning("token_counter", where + ": token counter '" + name +
                                                           "' check failed: a non-standard "
                                                           "exception"));
        }
    };
    for (const auto& [name, entry] : bundle_.providers.provider_entries()) {
        check("providers.json provider '" + name + "'", entry.token_counter.value_or(default_counter),
              nullptr, entry);
    }
    for (const auto& ref_text : bundle_.providers.DeclaredModelRefs()) {
        const auto ref = common::SplitModelRef(ref_text);
        if (!ref) continue;
        const auto model = bundle_.providers.Resolve(*ref);
        const auto entry = bundle_.providers.provider_entries().find(ref->provider);
        if (model == nullptr || entry == bundle_.providers.provider_entries().end()) continue;
        // Only a model that names a counter other than its entry's.
        if (!model->token_counter || model->token_counter == entry->second.token_counter) continue;
        // Named by its wire id: an @effort variant is its base's model, and
        // says nothing the base's line does not.
        check("providers.json provider '" + ref->provider + "' model '" +
                  model->provider.model_name + "'",
              *model->token_counter, model.get(), entry->second);
    }
    return results;
}

std::vector<CheckResult> StartupSanityCheck::check_hooks() {
    std::vector<CheckResult> results;
    if (bundle_.hooks.hooks.empty()) return results;  // no hooks.json, or none -- both normal

    // Structural warnings that do not need the point registry.
    for (const auto& action : bundle_.hooks.hooks) {
        if (action.command.find_first_not_of(" \t\n\r\v\f") == std::string::npos) {
            results.push_back(Warning("hooks", "action on '" + action.on +
                                  "': command is whitespace only and will fail open"));
        }
    }

    // Point-relative warnings. These need the dispatcher because the point is
    // code -- core's or a plugin's -- and the check is deliberately structural:
    // it reads which points REGISTERED, never fires one. Run before Configure,
    // whose own warnings are the runtime backstop. Shared with Configure via
    // DescribeActionWarnings so the two can never drift.
    if (inputs_.registries.hooks == nullptr) return results;

    for (const auto& action : bundle_.hooks.hooks) {
        for (const auto& warning : inputs_.registries.hooks->DescribeActionWarnings(action)) {
            results.push_back(Warning("hooks", warning));
        }
    }
    return results;
}

namespace {

// A settings.json that failed to load falls back to the default path: the
// config_parse Fatal already names that problem, and the database check
// reports whether the database itself is sound.
std::filesystem::path SessionDbPathOf(const ConfigBundle& bundle) {
    return session::ResolveSessionDbPath(bundle.settings_loaded ? bundle.settings.session_db_path
                                                                : std::string{});
}

}  // namespace

std::unique_ptr<session::SessionDatabase> OpenSessionDatabase(const ConfigBundle& bundle,
                                                              std::vector<CheckResult>& problems) {
    const auto db_path = SessionDbPathOf(bundle);
    try {
        auto db = std::make_unique<session::SessionDatabase>(db_path);
        if (db->journal_mode() != "wal") {
            problems.push_back(Warning(
                "session_db", "session database '" + db_path.string() + "' runs in '" +
                                  db->journal_mode() +
                                  "' journal mode: it could not switch to WAL (the filesystem "
                                  "may not support it). Readers no longer run beside the "
                                  "writer: they contend for its locks, and can wait on or fail "
                                  "against a write in progress"));
        }
        return db;
    } catch (const std::exception& e) {
        problems.push_back(
            Fatal("session_db", "session database '" + db_path.string() + "': " + e.what()));
        return nullptr;
    }
}

void CheckSessionDatabase(const ConfigBundle& bundle, std::vector<CheckResult>& problems) {
    auto probe = session::ProbeSessionDatabase(SessionDbPathOf(bundle));
    if (probe.problem) problems.push_back(Fatal("session_db", std::move(*probe.problem)));
    if (probe.note) problems.push_back(Warning("session_db", std::move(*probe.note)));
}

}  // namespace minimal::startup
