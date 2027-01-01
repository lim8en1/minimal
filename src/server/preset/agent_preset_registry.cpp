#include "minimal/agent/agent_preset_registry.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/agent/preset_policy.hpp"
#include "minimal/agent/unknown_selection.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/config/project_dirs.hpp"

namespace minimal::agent {

nlohmann::json PresetPermissionSlices(const config::PresetPlugins& plugins) {
    nlohmann::json slices = nlohmann::json::object();
    for (const auto& [plugin, entry] : plugins) {
        if (!entry.permissions.is_null()) slices[plugin] = entry.permissions;
    }
    return slices;
}

ResolvedPresetPlugins ResolvePresetPlugins(const config::PresetPlugins& plugins,
                                           const ToolPermissionKeys& keys,
                                           const tools::ToolSourceRegistry* sources) {
    ResolvedPresetPlugins out;
    out.slices = PresetPermissionSlices(plugins);
    // Which plugin registers a key, and which plugins a bare name: a tool
    // listed under the wrong entry is named with its owner.
    std::map<std::string, std::string, std::less<>> owner_of_key;
    std::map<std::string, std::vector<std::string>, std::less<>> owners_of_name;
    for (const auto& [plugin, plugin_keys] : keys.by_plugin) {
        const std::string prefix = plugin + ".";
        for (const auto& key : plugin_keys) {
            owner_of_key.emplace(key, plugin);
            const std::string bare =
                key.rfind(prefix, 0) == 0 ? key.substr(prefix.size()) : key;
            owners_of_name[bare].push_back(plugin);
        }
    }
    const auto add_once = [&out](const std::string& key) {
        if (std::find(out.tools.begin(), out.tools.end(), key) == out.tools.end()) {
            out.tools.push_back(key);
        }
    };
    for (const auto& [plugin, entry] : plugins) {
        const auto owned = keys.by_plugin.find(plugin);
        const std::vector<std::string> no_keys;
        const std::vector<std::string>& plugin_keys =
            owned == keys.by_plugin.end() ? no_keys : owned->second;
        std::vector<std::string> source_names;
        if (sources != nullptr) source_names = sources->KeysOwnedBy(plugin);
        if (!entry.enabled_tools) {
            for (const auto& key : plugin_keys) add_once(key);
        } else {
            if (!source_names.empty() && !entry.enabled_tools->empty()) {
                throw std::runtime_error("plugins: " + plugin +
                                         ": its tools come from the members its options name, "
                                         "not from enabled_tools");
            }
            const std::string qualified_prefix = plugin + ".";
            for (const auto& name : *entry.enabled_tools) {
                const auto key = std::find_if(
                    plugin_keys.begin(), plugin_keys.end(), [&](const std::string& k) {
                        return k == name || k == qualified_prefix + name;
                    });
                if (key != plugin_keys.end()) {
                    add_once(*key);
                    continue;
                }
                std::vector<std::string> others;
                if (const auto it = owner_of_key.find(name); it != owner_of_key.end()) {
                    others.push_back(it->second);
                } else if (const auto by_name = owners_of_name.find(name);
                           by_name != owners_of_name.end()) {
                    others = by_name->second;
                }
                if (!others.empty()) {
                    std::string list;
                    for (const auto& other : others) list += (list.empty() ? "" : ", ") + other;
                    throw std::runtime_error("plugins: " + plugin + ": enabled_tools: '" + name +
                                             "' belongs to " + list + ", not " + plugin);
                }
                // Registered by nobody (yet): kept, offering nothing until a
                // tool answers to it. The startup check names it.
                add_once(name);
            }
        }
        for (const auto& source_name : source_names) {
            const auto source = sources->Find(source_name);
            if (source == nullptr) continue;
            static const nlohmann::json kNone;
            std::vector<std::string> members;
            try {
                members = source->MembersFor(entry.options.is_null() ? kNone : entry.options);
            } catch (const std::exception& e) {
                throw std::runtime_error("plugins: " + plugin + ": options: " + e.what());
            }
            if (!members.empty()) out.tool_sources[source_name] = std::move(members);
        }
    }
    return out;
}

config::PresetStates BindPresetStates(const config::PresetPlugins& plugins,
                                      const std::string& preset_key,
                                      const PresetExtensionRegistry* extensions,
                                      const ToolPermissionKeys& keys,
                                      const tools::ToolSourceRegistry* sources) {
    config::PresetStates states;
    std::set<std::string, std::less<>> binding;
    if (extensions != nullptr) {
        for (const auto& binder : extensions->binders()) binding.insert(binder.plugin);
    }
    for (const auto& [plugin, entry] : plugins) {
        if (entry.options.is_null() || binding.count(plugin) != 0) continue;
        const bool sourced = sources != nullptr && !sources->KeysOwnedBy(plugin).empty();
        if (!sourced && keys.by_plugin.count(plugin) != 0) {
            throw std::runtime_error("plugins: " + plugin + ": options: the plugin reads none");
        }
    }
    if (extensions == nullptr) return states;
    // Each binder sees its own entry and nothing else: the options another
    // plugin reads are that plugin's to parse, and its state is reached only
    // through its contract.
    for (const auto& binder : extensions->binders()) {
        const auto entry = plugins.find(binder.plugin);
        const nlohmann::json* options =
            entry == plugins.end() || entry->second.options.is_null() ? nullptr
                                                                      : &entry->second.options;
        config::PresetState state = binder.bind(PresetStateContext{preset_key, options});
        if (state) states.emplace(binder.plugin, std::move(state));
    }
    return states;
}

AgentPresetRegistry::AgentPresetRegistry(std::filesystem::path config_dir,
                                         const config::SettingsConfig& settings,
                                         ToolPermissionKeys tool_permission_keys,
                                         const llm::VariantParamsRegistry* variant_params)
    : AgentPresetRegistry(config_dir, settings,
                          std::make_unique<config::ProvidersConfig>(config::LoadProvidersConfig(
                              config_dir / "providers.json",
                              config::MakeVariantParamsHook(variant_params))),
                          nullptr, std::move(tool_permission_keys)) {}

AgentPresetRegistry::AgentPresetRegistry(std::filesystem::path config_dir,
                                         const config::SettingsConfig& settings,
                                         const config::ProvidersConfig& providers,
                                         ToolPermissionKeys tool_permission_keys)
    : AgentPresetRegistry(config_dir, settings, nullptr, &providers,
                          std::move(tool_permission_keys)) {}

AgentPresetRegistry::AgentPresetRegistry(std::filesystem::path config_dir,
                                         const config::SettingsConfig& settings,
                                         std::unique_ptr<config::ProvidersConfig> owned,
                                         const config::ProvidersConfig* borrowed,
                                         ToolPermissionKeys tool_permission_keys)
    : config_dir_(std::move(config_dir)),
      owned_providers_(std::move(owned)),
      // owned_providers_ is declared (so initialized) first.
      providers_(borrowed != nullptr ? *borrowed : *owned_providers_),
      settings_(settings),
      tool_permission_keys_(std::move(tool_permission_keys)) {}

AgentPreset AgentPresetRegistry::Resolve(
    const std::string& preset_name, const std::filesystem::path& requested_root,
    bool for_child, const std::optional<config::ModelRef>& model_override) const {
    // From the files as they are now, every time: a session start, a spawn
    // and a switch each pay one frontmatter parse and a policy build --
    // milliseconds, never per turn -- and an edited preset, prompt or skill
    // reaches the next session without a restart. A cache here would need a
    // key covering everything a resolve reads (the preset, prompts/, the
    // skills its listing names), not just the preset file.
    return ResolveUncached(preset_name, EffectiveRoot(requested_root), for_child, model_override);
}

void AgentPresetRegistry::TouchRootLocked(const std::filesystem::path& root) const {
    if (const auto it = root_use_.find(root); it != root_use_.end()) {
        it->second = ++root_clock_;
        return;
    }
    if (root_use_.size() >= kMaxCachedPresetRoots) {
        const auto oldest =
            std::min_element(root_use_.begin(), root_use_.end(),
                             [](const auto& a, const auto& b) { return a.second < b.second; });
        const std::filesystem::path gone = oldest->first;
        root_use_.erase(oldest);
        std::erase_if(listing_cache_,
                      [&gone](const auto& entry) { return entry.first.first == gone; });
    }
    root_use_.emplace(root, ++root_clock_);
}

std::vector<AgentPresetSummary> AgentPresetRegistry::ListPresets(
    const std::filesystem::path& project_root, const bool picker_visibility) const {
    // Cached per (canonical root, visibility) and revalidated by stat on
    // every call: every agent-list RPC (and the default preset fallback
    // beside it) used to re-read and re-parse every agents/*.md, and a cache
    // that trusted the files never to change hid a preset added mid-run until
    // a restart. Computed outside the lock; a racing scan of the same state
    // stores the same answer.
    std::filesystem::path canonical = project_root;
    if (!canonical.empty()) {
        std::error_code ec;
        auto resolved = std::filesystem::weakly_canonical(canonical, ec);
        if (!ec) canonical = std::move(resolved);
    }
    auto key = std::make_pair(std::move(canonical), picker_visibility);
    std::string fingerprint = ListingFingerprint(project_root);
    {
        std::lock_guard<std::mutex> lock(cache_mu_);
        if (auto it = listing_cache_.find(key);
            it != listing_cache_.end() && it->second.fingerprint == fingerprint) {
            TouchRootLocked(key.first);
            return it->second.listed;
        }
    }
    auto listed = ScanPresets(project_root, picker_visibility);
    std::lock_guard<std::mutex> lock(cache_mu_);
    TouchRootLocked(key.first);
    listing_cache_[std::move(key)] = CachedListing{std::move(fingerprint), listed};
    return listed;
}

std::string AgentPresetRegistry::ListingFingerprint(
    const std::filesystem::path& project_root) const {
    std::string out;
    const auto stamp = [](std::filesystem::file_time_type time) {
        // Nanoseconds as a long long: libc++'s file_time_type counts in
        // __int128, which std::to_string has no overload for.
        return std::to_string(static_cast<long long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch())
                .count()));
    };
    const auto stamp_dir = [&](const std::filesystem::path& dir) {
        out += dir.string();
        std::error_code ec;
        const auto dir_time = std::filesystem::last_write_time(dir, ec);
        if (ec) {
            out += "|-\n";   // absent or unreadable: a state of its own
            return;
        }
        out += '|' + stamp(dir_time) + '\n';
        // Sorted: the listing order of a directory is not a promise.
        std::vector<std::string> entries;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->path().extension() != ".md") continue;
            std::string line = it->path().filename().string();
            std::error_code stat_ec;
            const auto status = it->status(stat_ec);
            const auto time = std::filesystem::last_write_time(it->path(), stat_ec);
            const auto size = std::filesystem::is_regular_file(status)
                                  ? std::filesystem::file_size(it->path(), stat_ec)
                                  : std::uintmax_t{0};
            if (stat_ec) {
                line += "|?";
            } else {
                line += '|' + std::to_string(size) + '|' +
                        std::to_string(static_cast<unsigned>(status.permissions())) + '|' +
                        stamp(time);
            }
            entries.push_back(std::move(line));
        }
        if (ec) entries.push_back("!" + ec.message());
        std::sort(entries.begin(), entries.end());
        for (const auto& entry : entries) {
            out += entry;
            out += '\n';
        }
    };
    if (!project_root.empty()) {
        const config::ProjectDirs project_dirs(project_root);
        for (const auto& dir : project_dirs.dirs()) {
            stamp_dir(common::ProjectLocalDir(dir) / "agents");
        }
    }
    stamp_dir(config_dir_ / "agents");
    return out;
}

std::vector<AgentPresetSummary> AgentPresetRegistry::ScanPresets(
    const std::filesystem::path& project_root, const bool picker_visibility) const {
    // name -> summary, first (nearest) declaration wins: project presets are
    // inserted before the global scan and shadow a global preset of the same
    // name, matching Resolve()'s lookup order.
    std::map<std::string, AgentPresetSummary> merged;

    // Names the PROJECT declared, whatever their visibility. A project preset
    // that is disabled/hidden/subagent is still the preset Resolve() picks for
    // its name -- it just must not appear in a picker. Reserving the name here
    // (not merely skipping the insert) is what keeps the global scan from
    // listing a DIFFERENT preset under that name: the picker would offer a
    // global preset that Resolve() can never reach, because the project file
    // shadows it by name in every lookup.
    std::set<std::string> project_declared;

    // `record` collects every id a project file claims -- parseable or not:
    // the stem is reserved before parsing (see below); `skip` suppresses ids
    // owned elsewhere (the global scan skips project-owned ids).
    //
    // Keyed on the FILE STEM, not raw.name (the frontmatter display value):
    // Resolve()/ResolveUncached() look presets up by filename, never by the
    // frontmatter `name:` field, which need not match it. Keying the listing
    // (and the shadowing set below) on raw.name meant a preset whose two
    // diverged was offered in the picker under a name Resolve() could never
    // find -- "unknown agent preset" on selection -- and, separately, that a
    // project preset's frontmatter name (rather than its filename) decided
    // whether it shadowed a global preset of the same FILENAME, which is not
    // the rule Resolve() itself applies. The stem is what both picker
    // selection and /agent <name> actually resolve against, so keying on it
    // is what makes every listed entry selectable.
    //
    // Only error_code overloads: an entry that cannot be stat'ed is skipped
    // with a warning, a directory that fails mid-read ends its scan. A throw
    // here failed the whole agent-list RPC and session creation for one bad
    // directory entry.
    auto scan_dir = [&](const std::filesystem::path& agents_dir,
                        std::set<std::string>* record, const std::set<std::string>* skip) {
        std::error_code ec;
        const bool present = std::filesystem::exists(agents_dir, ec);
        if (ec) {
            // Not the same as absent (the normal case): say it, like every
            // other way this scan can come up short.
            common::DefaultLogger().warn("agent presets in {} not listed: {}",
                                         agents_dir.string(), ec.message());
            return;
        }
        if (!present) return;

        std::filesystem::directory_iterator it(agents_dir, ec);
        for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec)) {
            const auto& entry = *it;
            if (entry.path().extension() != ".md") continue;
            std::error_code stat_ec;
            const bool regular = entry.is_regular_file(stat_ec);
            if (stat_ec) {
                common::DefaultLogger().warn("agent preset '{}' skipped in listing: {}",
                                             entry.path().string(), stat_ec.message());
                continue;
            }
            if (!regular) continue;
            const std::string id = entry.path().stem().string();
            // Reserved BEFORE parsing: a project file that fails to parse is
            // still the one Resolve() finds for its name, so the global
            // preset it shadows must not be listed either -- nor a farther
            // project dir's (dirs are scanned nearest first), even when the
            // nearer file is disabled, hidden or broken.
            if (record != nullptr && !record->insert(id).second) continue;
            try {
                const AgentPresetFrontmatter raw =
                    LoadAgentPresetFrontmatter(entry.path());
                // Visibility rules. Picker: disabled presets cannot run at all;
                // `hidden` and `mode: subagent` presets are spawnable but not
                // switchable from the picker (spawn accepts them regardless).
                // Spawnable listing: only `disable` removes a preset -- mode
                // and hidden never gate spawnability.
                if (raw.disable) continue;
                if (picker_visibility && (raw.hidden || raw.mode == AgentMode::Subagent)) continue;
                if (skip != nullptr && skip->count(id) != 0) continue;
                // Bound as a resolve binds them: a preset whose options a
                // plugin's binder refuses (or no plugin reads) does not
                // resolve, so it is not listed.
                merged.try_emplace(
                    id, AgentPresetSummary{id, raw.description, raw.color,
                                           BindPresetStates(raw.plugins, id, extensions_,
                                                            tool_permission_keys_, tool_sources_),
                                           raw.name});
            } catch (const std::exception& error) {
                // One malformed preset must not hide the rest from a listing.
                common::DefaultLogger().warn("agent preset '{}' skipped in listing: {}",
                                             entry.path().string(), error.what());
            }
        }
        if (ec) {
            common::DefaultLogger().warn("agent presets in {} not fully listed: {}",
                                         agents_dir.string(), ec.message());
        }
    };

    if (!project_root.empty()) {
        // Named local for the same reason ResolveUncached names its walk: a
        // range-for over a temporary's member dangles.
        const config::ProjectDirs project_dirs(project_root);
        for (const auto& dir : project_dirs.dirs()) {
            scan_dir(common::ProjectLocalDir(dir) / "agents", &project_declared, nullptr);
        }
    }
    scan_dir(config_dir_ / "agents", nullptr, &project_declared);

    std::vector<AgentPresetSummary> out;
    out.reserve(merged.size());
    for (auto& [name, summary] : merged) out.push_back(std::move(summary));
    return out;  // map order == name order
}

std::optional<config::ModelRef> AgentPresetRegistry::DefaultModel() const {
    // The listing is built only when the setting does not decide: a session
    // start asks this, and a usable default_model needs no sorted ref list.
    if (auto configured = ConfiguredDefaultModel()) return configured;
    return OnlyModel(providers_.ModelRefs());
}

std::optional<config::ModelRef> AgentPresetRegistry::ListedDefaultModel(
    const std::vector<std::string>& refs) const {
    if (auto configured = ConfiguredDefaultModel()) return configured;
    return OnlyModel(refs);
}

std::optional<config::ModelRef> AgentPresetRegistry::ConfiguredDefaultModel() const {
    // One rule for both: what the picker advertises is what a session starts
    // on. The setting stands when a session could start on it -- decided by
    // ResolveCached, as a session start decides it (no fetch, no metadata
    // lookup, so a listing may ask it too), never by the listing's own
    // membership: the picker's whitelist/blacklist filter what it shows, not
    // what serves, and an @effort the listing cannot judge is ResolveCached's
    // to accept or refuse. Else (the callers) the only model the listing shows.
    const std::string setting = DefaultModelSetting();
    if (setting.empty()) return std::nullopt;
    auto ref = config::SplitModelRef(setting);
    if (!ref || providers_.ResolveCached(*ref) == nullptr) return std::nullopt;
    return ref;
}

std::optional<config::ModelRef> AgentPresetRegistry::OnlyModel(
    const std::vector<std::string>& refs) {
    // The only model: variants (<model>@<effort>) are siblings of one model.
    std::optional<std::string> only;
    for (const auto& ref_text : refs) {
        const auto slash = ref_text.find('/');
        if (slash == std::string::npos) continue;
        const std::string base = ref_text.substr(0, slash + 1) +
                                 config::SplitVariantSuffix(ref_text.substr(slash + 1)).first;
        if (only && *only != base) return std::nullopt;  // several: the user picks
        only = base;
    }
    if (!only) return std::nullopt;
    return config::SplitModelRef(*only);
}

void AgentPresetRegistry::SetDefaults(std::string default_agent_preset,
                                      std::string default_model) {
    std::lock_guard<std::mutex> lock(defaults_mu_);
    settings_.default_agent_preset = std::move(default_agent_preset);
    settings_.default_model = std::move(default_model);
}

void AgentPresetRegistry::SetFallbackModels(std::vector<std::string> fallback_models) {
    std::lock_guard<std::mutex> lock(defaults_mu_);
    settings_.fallback_models = std::move(fallback_models);
}

std::vector<config::ModelRef> AgentPresetRegistry::FallbackModels() const {
    std::vector<std::string> texts;
    {
        std::lock_guard<std::mutex> lock(defaults_mu_);
        texts = settings_.fallback_models;
    }
    // Shapes were checked by the settings parser.
    std::vector<config::ModelRef> refs;
    for (const auto& text : texts) {
        if (auto ref = config::SplitModelRef(text)) refs.push_back(*ref);
    }
    return refs;
}

std::string AgentPresetRegistry::DefaultAgentPresetSetting() const {
    std::lock_guard<std::mutex> lock(defaults_mu_);
    return settings_.default_agent_preset;
}

std::string AgentPresetRegistry::DefaultModelSetting() const {
    std::lock_guard<std::mutex> lock(defaults_mu_);
    return settings_.default_model;
}

std::optional<std::string> AgentPresetRegistry::DefaultAgentPreset(
    const std::filesystem::path& project_root) const {
    if (const std::string setting = DefaultAgentPresetSetting(); !setting.empty()) {
        try {
            bool from_project = false;
            const auto path = FindPresetPath(setting, EffectiveRoot(project_root), from_project);
            if (!LoadAgentPresetFrontmatter(path).disable) return setting;
        } catch (const std::exception&) {
            // Missing or broken: the sanity check warned; fall through.
        }
    }
    const auto listed = ListAvailable(project_root);
    if (listed.size() == 1) return listed.front().name;
    return std::nullopt;
}

std::string AgentPresetRegistry::DescribeAgentPresets(
    const std::filesystem::path& project_root) const {
    std::string out;
    for (const auto& preset : ListAvailable(project_root)) {
        out += (out.empty() ? "" : ", ") + preset.name;
    }
    return out.empty() ? "none" : out;
}

std::vector<AgentPresetSummary> AgentPresetRegistry::ListAvailable(
    const std::filesystem::path& project_root) const {
    return ListPresets(EffectiveRoot(project_root), /*picker_visibility=*/true);
}

PresetToolEnv AgentPresetRegistry::EnvFor(const std::filesystem::path& project_root) const {
    // The spawnable listing as the files are now, the same the picker gets:
    // ListPresets' cache revalidates by stat, so N presets of one root still
    // parse agents/ once, and a preset added mid-run is spawnable from the
    // next resolve on -- a memo of its own kept the first scan for good.
    PresetToolEnv env;
    env.available_agents = ListPresets(project_root, /*picker_visibility=*/false);
    return env;
}

void ApplyModel(AgentPreset& preset, const config::ResolvedModel& model) {
    preset.model_ref = model.ref;
    preset.provider_kind = model.backend;
    preset.provider = model.provider;
    preset.parameters = model.parameters;
    // A preset's parameters (temperature, top_p, reasoning_effort, ...) beat
    // the model's defaults, whichever model it runs: an agent declaring
    // `parameters: {temperature: 0.1}` means it, whatever providers.json says.
    for (const auto& [key, value] : preset.preset_parameters.items()) {
        preset.parameters[key] = value;
    }
    preset.max_tokens = model.max_tokens;
    preset.context_window_tokens = model.context_window_tokens;
    preset.token_counter = model.token_counter;
    preset.model_listing = model.listing;
}

std::filesystem::path AgentPresetRegistry::FindPresetPath(
    const std::string& preset_name, const std::filesystem::path& project_root,
    bool& from_project) const {
    if (preset_name.empty() || preset_name == "." || preset_name == ".." ||
        preset_name.find('/') != std::string::npos) {
        throw UnknownSelection(UnknownSelection::Kind::kAgentPreset,
                               "invalid agent preset name: '" + preset_name + "'");
    }

    // Project-local first, then the global config dir -- the nearest
    // declaration wins. An unknown name reports the GLOBAL path: it is the
    // one the operator configured, and the one the error message has always
    // named.
    const std::filesystem::path global_path = config_dir_ / "agents" / (preset_name + ".md");
    std::filesystem::path preset_path;
    from_project = false;
    if (!project_root.empty()) {
        // A NAMED local, not a range-for over a temporary's member: the walk
        // object must outlive the loop. `for (auto dir : Temp(...).dirs())`
        // binds the loop range to a reference INTO a temporary, whose lifetime
        // a returned-reference binding does not extend -- the loop would
        // iterate a destroyed vector.
        const config::ProjectDirs project_dirs(project_root);
        for (const auto& dir : project_dirs.dirs()) {
            const std::filesystem::path candidate =
                common::ProjectLocalDir(dir) / "agents" / (preset_name + ".md");
            std::error_code ec;
            if (std::filesystem::exists(candidate, ec) && !ec) {
                preset_path = candidate;
                from_project = true;
                break;
            }
        }
    }
    if (preset_path.empty()) preset_path = global_path;
    // The error_code overload: an unreadable agents/ is still "unknown agent
    // preset" naming the preset, never a bare filesystem_error.
    std::error_code ec;
    if (!std::filesystem::exists(preset_path, ec) || ec) {
        throw UnknownSelection(UnknownSelection::Kind::kAgentPreset,
                               "unknown agent preset: '" + preset_name + "'");
    }
    return preset_path;
}

bool AgentPresetRegistry::PresetDeclaresModel(const std::string& preset_name,
                                              const std::filesystem::path& requested_root) const {
    bool from_project = false;
    const std::filesystem::path preset_path =
        FindPresetPath(preset_name, EffectiveRoot(requested_root), from_project);
    const std::string model =
        LoadAgentPresetFrontmatter(preset_path).model;
    if (model.empty()) return false;
    // A declared model this machine's providers.json cannot serve (a project
    // preset written elsewhere) is a preference, not a requirement: warn and
    // let the spawn fall through to the next model in its chain.
    const auto ref = config::SplitModelRef(model);
    // Cached only, as a session start resolves it: a spawn never waits on a
    // catalog fetch or a metadata download to decide which model to use.
    if (!ref || providers_.ResolveCached(*ref) == nullptr) {
        common::DefaultLogger().warn(
            "agent preset '{}' declares model '{}', which providers.json does not define; the "
            "subagent runs on the subagents default model, else its parent's",
            preset_name, model);
        return false;
    }
    return true;
}

AgentPresetRegistry::DeclaredRetention AgentPresetRegistry::PresetRetention(
    const std::string& preset_name, const std::filesystem::path& requested_root) const {
    DeclaredRetention declared;
    const std::filesystem::path preset_path =
        FindPresetPath(preset_name, EffectiveRoot(requested_root), declared.from_project);
    declared.retention_class = LoadAgentPresetFrontmatter(preset_path).retention;
    return declared;
}

AgentPreset AgentPresetRegistry::ResolveUncached(
    const std::string& preset_name, const std::filesystem::path& project_root,
    bool for_child, const std::optional<config::ModelRef>& model_override) const {
    // Shadowing is logged per resolve -- FindPresetPath itself stays silent
    // so PresetDeclaresModel's peek doesn't double-log it.
    bool from_project = false;
    const std::filesystem::path preset_path = FindPresetPath(preset_name, project_root, from_project);
    const std::filesystem::path global_path = config_dir_ / "agents" / (preset_name + ".md");
    std::error_code global_ec;
    if (from_project && std::filesystem::exists(global_path, global_ec)) {
        common::DefaultLogger().warn(
            "project agent preset '{}' ({}) shadows the global one", preset_name,
            preset_path.string());
    }
    // Attributed to the preset: a bare parser message reached the client
    // naming neither. Paths go to the log only -- this error can reach the
    // model through a failed spawn. So the file is read HERE: a read error
    // (permissions, over the size cap, vanished since FindPresetPath) names
    // the path, and is reported to the caller without its text; a parse
    // error names fields, never paths, and is passed on.
    AgentPresetFrontmatter raw;
    const auto file = common::ReadFile(preset_path, common::kMaxConfigFileBytes);
    if (!file.ok()) {
        common::DefaultLogger().warn("agent preset '{}' failed to load: {}", preset_name,
                                     file.error);
        throw std::runtime_error("agent preset '" + preset_name + "': its file could not be read");
    }
    try {
        raw = ParseAgentPresetFrontmatter(config::parse_frontmatter_markdown(file.contents));
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("agent preset '{}' ({}) failed to load: {}", preset_name,
                                     preset_path.string(), error.what());
        std::string reason = error.what();
        constexpr std::string_view kPrefix = "agent preset: ";
        if (reason.rfind(kPrefix, 0) == 0) reason.erase(0, kPrefix.size());
        throw std::runtime_error("agent preset '" + preset_name + "': " + reason);
    }
    if (raw.disable) {
        // Refuse rather than resolve: a disabled preset must not run through
        // /agent, spawn, or a default_model reference.
        throw UnknownSelection(UnknownSelection::Kind::kAgentPreset,
                               "agent preset '" + preset_name + "' is disabled");
    }

    // The caller's own model choice outranks everything the preset or
    // settings.json says: it is a decision the caller already made (--model,
    // /model, a fork's pinned choice, a spawn's inherited override), and its
    // resolution failure must be reported in terms of THAT choice, not a
    // default_model the caller never touched. Without this, an unresolvable
    // settings.default_model throws below before a caller's own
    // ResolveModel-style override application ever runs -- the exact bug that
    // made a bad default_model brick session creation even when the caller
    // supplied a working --model. Resolved here (rather than left to the
    // caller, as ResolveModel-style callers also do) so a THROWING preset
    // fails before any of it is committed, and so every caller -- not just
    // the ones that remember to re-apply an override afterward -- gets the
    // rescue.
    std::shared_ptr<const config::ResolvedModel> resolved_model;
    if (model_override.has_value()) {
        resolved_model = providers_.ResolveCached(*model_override);  // starting: never a fetch
        if (!resolved_model) {
            throw UnknownSelection(
                UnknownSelection::Kind::kModel,
                "unknown model '" + model_override->str() + "'; providers.json defines " +
                    config::DescribeModels(providers_) +
                    config::DescribeDiscovery(providers_, model_override->provider));
        }
    } else {
        // A preset's own `model:` applies only when it runs AS A SUBAGENT (the
        // child path, the only caller passing `for_child`): a cheap explorer, a
        // fast reviewer. A primary session runs the user's choice, else
        // settings.default_model -- switching agents never switches models.
        const bool as_subagent = for_child;
        std::string model_text;
        if (as_subagent && !raw.model.empty()) {
            model_text = raw.model;
        } else if (const auto fallback = DefaultModel()) {
            model_text = fallback->str();
        } else if (std::string setting = DefaultModelSetting(); !setting.empty()) {
            // Set but unresolvable, with no only-model to fall back to: the
            // resolve below fails naming it and why (a typo, or a catalog
            // that did not answer) -- "no model chosen" hid both.
            model_text = std::move(setting);
        } else {
            throw std::runtime_error(
                "no model chosen: providers.json defines " + config::DescribeModels(providers_) +
                " -- pick one (/model, --model) or set settings.json default_model");
        }
        const std::string source = model_text == raw.model && as_subagent
                                       ? "agent preset '" + preset_name + "'"
                                       : std::string("the default model");
        const auto ref = config::SplitModelRef(model_text);
        if (!ref) {
            throw std::runtime_error(source + ": model '" + model_text +
                                     "' must be <provider>/<model>, e.g. local/qwen4");
        }
        // A snapshot that never fetches: see ProvidersConfig::ResolveCached.
        resolved_model = providers_.ResolveCached(*ref);
        if (!resolved_model) {
            throw std::runtime_error(source + " names unknown model '" +
                                     model_text + "'; providers.json defines " +
                                     config::DescribeModels(providers_) +
                                     config::DescribeDiscovery(providers_, ref->provider));
        }
    }

    AgentPreset preset;
    preset.key = preset_name;
    preset.name = raw.name;
    preset.description = raw.description;
    preset.mode = raw.mode;
    preset.hidden = raw.hidden;
    preset.color = raw.color;
    preset.steps = raw.steps;
    preset.tool_choice = raw.tool_choice;
    preset.context_contributors = raw.context_contributors;
    // Plugin prompt appendices (preloaded skill bodies) join below, once the
    // preset's permission models are bound -- they read them.
    preset.system_prompt = raw.body;
    preset.model_declared = for_child && !model_override && !raw.model.empty();
    if (raw.fallback_models) {
        // Shapes were checked by the frontmatter parser.
        preset.fallback_models.emplace();
        for (const auto& text : *raw.fallback_models) {
            if (auto ref = config::SplitModelRef(text)) preset.fallback_models->push_back(*ref);
        }
    }
    preset.preset_parameters = raw.extra_parameters;
    ApplyModel(preset, *resolved_model);
    // The `plugins:` entries resolve HERE, into plain permission keys,
    // tool-source members and each plugin's prepared state, so every
    // downstream consumer (the request's tool list, the subagent
    // intersection, the policy, source activation, the plugins' own code)
    // sees resolved values. A plugin that is not loaded contributes nothing;
    // the sanity check warns about it.
    // Permissions: every plugin's spec resolved over the operator's slices
    // (plugins.d) and this preset's own (its entries' `permissions`), and
    // every plugin model bound to the same slices. A project-local preset
    // (repo-shipped agents/*.md, discovered ahead of config_dir per the walk
    // above) is untrusted content: it may narrow what the operator allows but
    // never widen it. Its options are not narrowed: they may not grant.
    try {
        ResolvedPresetPlugins resolved =
            ResolvePresetPlugins(raw.plugins, tool_permission_keys_, tool_sources_);
        preset.tools = std::move(resolved.tools);
        preset.tool_sources = std::move(resolved.tool_sources);
        // Before the implied tools, builders and appendices below: they read it.
        preset.plugin_states = BindPresetStates(raw.plugins, preset_name, extensions_,
                                                tool_permission_keys_, tool_sources_);
        if (permission_models_ != nullptr) {
            preset.permission_mode =
                permission_models_->BuildPolicy(operator_slices_, resolved.slices, !from_project,
                                                tool_permission_keys_.by_plugin);
            preset.permission_models =
                permission_models_->Bind(operator_slices_, resolved.slices, !from_project);
        }
    } catch (const std::exception& e) {
        throw std::runtime_error("agent preset '" + preset_name + "': " + e.what());
    }
    preset.run_mode = settings_.permissions.default_run_mode;  // apply_run_mode() is applied once, downstream, by ToolExecutor

    if (!raw.compression_prompt.empty()) {
        preset.compression_prompt =
            LoadCompressionPromptFile(raw.compression_prompt, "agent preset '" + preset_name + "'");
        preset.custom_compression_prompt = true;
    } else {
        // Optional: an absent file is an empty prompt, which the compactor
        // replaces with its built-in one (the sanity check says so). Read
        // per resolve, like the preset, so an edit reaches the next session.
        const std::filesystem::path path = config_dir_ / "prompts" / "compression.md";
        common::ReadFileResult read = common::ReadFile(path);
        if (read.ok()) {
            preset.compression_prompt = config::parse_frontmatter_markdown(read.contents).body;
        } else if (read.status != common::ReadFileResult::Status::kNotFound) {
            common::DefaultLogger().warn("compression prompt could not be read from {}: {}",
                                         path.string(), read.error);
            throw std::runtime_error("agent preset '" + preset_name +
                                     "': compression prompt 'compression' could not be read");
        }
    }
    // The NAME travels verbatim; resolving it against the strategy registry is
    // the loop's job at compaction time (the registry is still filling here --
    // plugins register after presets load -- and /agent re-resolution must
    // pick up strategies registered later). An unknown name is not a load
    // error: it warns once per session at first use and degrades to the
    // settings-level strategy, the same policy as an unresolved
    // compaction.compaction_strategy.
    preset.compaction_strategy = raw.compaction_strategy;

    // --- Preset-scoped extensions: implied tools, definitions, appendices -----
    // Run ONCE here, on the frozen preset the session will hold. The
    // builders' per-root inputs come from
    // EnvFor, ListPresets' cached listing, so N presets of one unchanged root
    // scan agents/ once; a deployment with no extension skips it entirely.
    // Tool name -> the builder and the plugin that registered it.
    std::map<std::string, const PresetExtensionRegistry::Builder*> builders;
    if (extensions_ != nullptr) {
        for (const auto& entry : extensions_->builders()) builders[entry.tool_name] = &entry;
    }
    // Appendices read the same PresetToolContext builders do, env included:
    // an appendix handed an empty env would silently render different text
    // than the same plugin code sees as a builder.
    const bool has_appendices = extensions_ != nullptr && !extensions_->appendices().empty();
    const bool has_implied = extensions_ != nullptr && !extensions_->implied().empty();
    const bool need_listing = has_appendices || has_implied || !builders.empty();
    if (need_listing) {
        const PresetToolEnv env = EnvFor(project_root);
        // Implied tools first: they are part of the allowed list every
        // appendix and builder below reads. A plugin implies only its own
        // tools, named as registered; the permission key is looked up among
        // the plugin's keys, where a contested name is already qualified.
        if (has_implied) {
            const auto add_once = [](std::vector<std::string>& list, const std::string& key) {
                if (std::find(list.begin(), list.end(), key) == list.end()) list.push_back(key);
            };
            for (const auto& entry : extensions_->implied()) {
                const auto owned = tool_permission_keys_.by_plugin.find(entry.plugin);
                if (owned == tool_permission_keys_.by_plugin.end()) continue;
                const PresetToolContext ctx{
                    preset, preset_name, env, project_root,
                    config::PresetStateOf(preset.plugin_states, entry.plugin)};
                for (const auto& name : entry.list(ctx)) {
                    const std::string qualified = entry.plugin + "." + name;
                    const auto key = std::find_if(
                        owned->second.begin(), owned->second.end(),
                        [&](const std::string& k) { return k == name || k == qualified; });
                    if (key == owned->second.end()) continue;
                    add_once(preset.tools, *key);
                }
            }
        }
        if (has_appendices) {
            for (const auto& appendix : extensions_->appendices()) {
                const PresetToolContext ctx{
                    preset, preset_name, env, project_root,
                    config::PresetStateOf(preset.plugin_states, appendix.plugin)};
                for (const auto& section : appendix.render(ctx)) {
                    if (section.body.empty()) continue;
                    if (!preset.system_prompt.empty()) preset.system_prompt += "\n\n";
                    preset.system_prompt += llm::RenderContextSection(section);
                }
            }
        }
        for (const auto& [tool_name, builder] : builders) {
            preset.tool_definition_overrides[tool_name] = builder->build(
                PresetToolContext{preset, preset_name, env, project_root,
                                  config::PresetStateOf(preset.plugin_states, builder->plugin)});
        }
    }

    return preset;
}

std::string AgentPresetRegistry::LoadCompressionPromptFile(const std::string& name,
                                                           const std::string& error_context) const {
    // The name is used to build a path into prompts/, and presets (and command
    // clients) can be untrusted content: '/' or '\\' would climb into or
    // replace the prompts directory and read an arbitrary *.md into the
    // summarization prompt. A valid value is a bare file name; anything else
    // is the same kind of mistake as an invalid preset name.
    const std::string prefix = error_context.empty() ? std::string() : error_context + ": ";
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        name == ".." || name == ".") {
        throw std::runtime_error(prefix + "compression_prompt must be a file name, got '" + name +
                                 "'");
    }
    const std::filesystem::path prompt_path = config_dir_ / "prompts" / (name + ".md");
    // The refusal can reach the model (a /compact <name> from a tool, a
    // child's preset), so it names the prompt, never the operator's path;
    // the log has the path.
    common::ReadFileResult read = common::ReadFile(prompt_path);
    if (!read.ok()) {
        common::DefaultLogger().warn("compression prompt '{}' could not be read from {}: {}", name,
                                     prompt_path.string(),
                                     read.status == common::ReadFileResult::Status::kNotFound
                                         ? std::string("not found")
                                         : read.error);
        throw std::runtime_error(
            prefix + "compression prompt '" + name + "' " +
            (read.status == common::ReadFileResult::Status::kNotFound ? "not found"
                                                                      : "could not be read"));
    }
    return config::parse_frontmatter_markdown(read.contents).body;
}

std::string AgentPresetRegistry::LoadPrefixPrompt(const std::string& name) const {
    // The same bare-name rule a compression prompt follows: the name becomes
    // a path into prompts/.
    if (name.empty() || name.find('/') != std::string::npos ||
        name.find('\\') != std::string::npos || name == ".." || name == ".") {
        throw std::runtime_error("prompt name must be a file name, got '" + name + "'");
    }
    const std::filesystem::path prompt_path = config_dir_ / "prompts" / (name + ".md");
    common::ReadFileResult read = common::ReadFile(prompt_path);
    if (read.ok()) return std::move(read.contents);
    if (read.status == common::ReadFileResult::Status::kNotFound) return {};
    common::DefaultLogger().warn("prompt '{}' could not be read from {}: {}", name,
                                 prompt_path.string(), read.error);
    throw std::runtime_error("prompt '" + name + "' could not be read");
}

std::string AgentPresetRegistry::ResolveCompressionPrompt(const std::string& name) const {
    // Both refusals name the prompt already.
    return LoadCompressionPromptFile(name, "");
}

void PresetExtensionRegistry::SetStateBinder(PresetStateBinder binder) {
    if (!binder) return;
    const bool taken = std::any_of(binders_.begin(), binders_.end(),
                                   [this](const Binder& entry) { return entry.plugin == attribution_; });
    if (taken) {
        throw std::logic_error("plugin '" + attribution_ + "' set a second preset state binder");
    }
    binders_.push_back({attribution_, std::move(binder)});
}

void PresetExtensionRegistry::AddDefinitionBuilder(std::string tool_name,
                                                   PresetToolDefinitionBuilder builder) {
    if (builder) builders_.push_back({attribution_, std::move(tool_name), std::move(builder)});
}

void PresetExtensionRegistry::AddPromptAppendix(PresetPromptAppendix appendix) {
    if (appendix) appendices_.push_back({attribution_, std::move(appendix)});
}

void PresetExtensionRegistry::AddImpliedTools(PresetImpliedTools implied) {
    if (implied) implied_.push_back({attribution_, std::move(implied)});
}

void PresetExtensionRegistry::RemoveByAttribution(std::string plugin_name) {
    const auto owned = [&](const auto& entry) { return entry.plugin == plugin_name; };
    binders_.erase(std::remove_if(binders_.begin(), binders_.end(), owned), binders_.end());
    builders_.erase(std::remove_if(builders_.begin(), builders_.end(), owned), builders_.end());
    appendices_.erase(std::remove_if(appendices_.begin(), appendices_.end(), owned),
                      appendices_.end());
    implied_.erase(std::remove_if(implied_.begin(), implied_.end(), owned), implied_.end());
}

std::vector<std::string> PresetExtensionRegistry::OwnedBy(const std::string& plugin_name) const {
    std::vector<std::string> out;
    for (const auto& entry : binders_) {
        if (entry.plugin == plugin_name) out.push_back("preset state");
    }
    for (const auto& entry : builders_) {
        if (entry.plugin == plugin_name) out.push_back(entry.tool_name + " definition");
    }
    for (const auto& entry : appendices_) {
        if (entry.plugin == plugin_name) out.push_back("system prompt appendix");
    }
    for (const auto& entry : implied_) {
        if (entry.plugin == plugin_name) out.push_back("implied tools");
    }
    return out;
}

}  // namespace minimal::agent
