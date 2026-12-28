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
#include "minimal/common/logger.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/config/project_dirs.hpp"

namespace minimal::agent {

nlohmann::json PresetPermissionSlices(
    const tools::PermissionModelRegistry& models, const AgentPresetFrontmatter& raw,
    const std::map<std::string, std::vector<std::string>>& keys_by_plugin) {
    nlohmann::json slices = raw.plugin_slices;
    for (const auto& [tool, slice] : raw.tool_slices.items()) {
        const auto owner = models.OwnerOfTool(tool, keys_by_plugin);
        if (!owner) throw std::runtime_error("tools: '" + tool + "' is governed by no plugin");
        if (models.FindSpec(*owner) == nullptr) {
            throw std::runtime_error("tools: '" + tool + "' takes its permissions on the plugin "
                                     "entry: plugins: [{" + *owner + ": ...}]");
        }
        nlohmann::json& plugin_slice = slices[*owner];
        if (plugin_slice.is_string()) plugin_slice = nlohmann::json{{"default", plugin_slice}};
        if (plugin_slice.is_null()) plugin_slice = nlohmann::json::object();
        // A standard slice is a mode or a map; anything else is the plugin
        // entry's own error to report, and indexing it by name is not ours.
        if (!plugin_slice.is_object()) {
            throw std::runtime_error("plugins: the " + *owner + " entry must be a mode or a map, "
                                     "so tools: '" + tool + "' cannot add to it");
        }
        // The spec names the tool bare; a contested one is listed qualified.
        const std::string prefix = *owner + ".";
        const std::string name = tool.rfind(prefix, 0) == 0 ? tool.substr(prefix.size()) : tool;
        if (plugin_slice.contains(name)) {
            throw std::runtime_error("tools: '" + tool + "' has permissions on both its tools: "
                                     "entry and its plugins: " + *owner + " entry");
        }
        plugin_slice[name] = slice;
    }
    return slices;
}

namespace {

std::string ReadFileRequired(const std::filesystem::path& path, const std::string& what) {
    common::ReadFileResult result = common::ReadFile(path);
    if (result.status == common::ReadFileResult::Status::kNotFound) {
        throw std::runtime_error(what + " not found: " + path.string());
    }
    if (!result.ok()) throw std::runtime_error(what + ": " + result.error);
    return std::move(result.contents);
}

}  // namespace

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
      tool_permission_keys_(std::move(tool_permission_keys)) {
    // Both optional at this phase -- a real deployment's absence is the
    // startup sanity check's job to flag, not this constructor's.
    subagent_prefix_ = common::ReadFileOrEmpty(config_dir_ / "prompts" / "subagent.md");
    default_compression_prompt_ =
        config::parse_frontmatter_markdown(common::ReadFileOrEmpty(config_dir_ / "prompts" / "compression.md")).body;
}

AgentPreset AgentPresetRegistry::Resolve(
    const std::string& preset_name, const std::filesystem::path& requested_root,
    const AgentPreset* parent, const std::optional<config::ModelRef>& model_override) const {
    const std::filesystem::path project_root = EffectiveRoot(requested_root);
    if (parent != nullptr || model_override.has_value()) {
        // The clamp input varies per parent, so no cache: resolve fresh every
        // time (spawn is rare; a resolve is frontmatter reads plus a model
        // lookup, not a turn). A model_override is likewise per-caller state,
        // not a property of (preset_name, root) worth caching.
        return ResolveUncached(preset_name, project_root, parent, model_override);
    }

    // The cache key canonicalizes the root: two sessions giving the same
    // directory through different symlinks must share one cache entry, not
    // resolve past each other forever.
    std::filesystem::path canonical = project_root;
    if (!canonical.empty()) {
        std::error_code ec;
        auto resolved = std::filesystem::weakly_canonical(canonical, ec);
        if (!ec) canonical = std::move(resolved);
    }

    // What a session starting now would run, by the same rule ResolveUncached
    // picks it (no parent, no override: the default selection). A preset is
    // cached only when built on exactly this snapshot, and served only while
    // it still is: a refresh publishing a new window -- or a new listing that
    // changes which model the default selection picks at all, with no
    // default_model configured -- rebuilds it.
    const auto current_model = [this]() -> std::shared_ptr<const config::ResolvedModel> {
        const auto selected = DefaultModel();
        return selected ? providers_.ResolveCached(*selected) : nullptr;
    };

    std::optional<CachedPreset> hit;
    {
        std::lock_guard<std::mutex> lock(cache_mu_);
        if (auto it = cache_.find({preset_name, canonical}); it != cache_.end()) hit = it->second;
    }
    if (hit && current_model() == hit->model) return std::move(hit->preset);

    // Resolved OUTSIDE the lock: ResolveUncached reads files and can throw, and
    // holding the cache mutex across disk I/O would serialize every concurrent
    // session creation behind one preset parse. The cost is that two threads
    // racing the same unseen preset may both parse it -- harmless, since the
    // result is a pure function of files that do not change at runtime, and the
    // insert below keeps whichever landed first so every later caller still sees
    // one consistent value.
    std::shared_ptr<const config::ResolvedModel> used;
    AgentPreset resolved = ResolveUncached(preset_name, canonical, nullptr, std::nullopt, &used);
    // A model taken on trust (ResolveCached, nothing listed yet) is this
    // session's, not the cache's: the next listing may give it a window, a
    // cap or a ladder, and a later session must see that. Judged by the very
    // snapshot the preset was built from -- a second lookup could meet a
    // listing published meanwhile and cache a window-less preset for good.
    if (used == nullptr || used->provisional) return resolved;
    // Built on a snapshot a refresh has replaced meanwhile: this session's,
    // not the cache's -- a racing resolve that built on the new one must not
    // be overwritten by it.
    if (current_model() != used) return resolved;

    std::lock_guard<std::mutex> lock(cache_mu_);
    // insert_or_assign: an entry found stale above is replaced; a racing
    // resolve of the same state stores the same answer.
    cache_.insert_or_assign(std::make_pair(preset_name, std::move(canonical)),
                            CachedPreset{resolved, std::move(used)});
    return resolved;
}

std::vector<AgentPresetSummary> AgentPresetRegistry::ListPresets(
    const std::filesystem::path& project_root, const bool picker_visibility) const {
    // Cached per (canonical root, visibility) and revalidated by stat on
    // every call: every agent-list RPC (and the default preset fallback
    // beside it) used to re-read and re-parse every agents/*.md, and a cache
    // that trusted the files never to change hid a preset added mid-run until
    // a restart. Computed outside the lock like EnvFor; a racing scan of the
    // same state stores the same answer.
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
            return it->second.listed;
        }
    }
    auto listed = ScanPresets(project_root, picker_visibility);
    std::lock_guard<std::mutex> lock(cache_mu_);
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
            // preset it shadows must not be listed either.
            if (record != nullptr) record->insert(id);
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
                merged.try_emplace(id, AgentPresetSummary{id, raw.description, raw.color});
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
    return ListedDefaultModel(providers_.ModelRefs());
}

std::optional<config::ModelRef> AgentPresetRegistry::ListedDefaultModel(
    const std::vector<std::string>& refs) const {
    // One rule for both: what the picker advertises is what a session starts
    // on. The setting stands when a session could start on it -- decided by
    // ResolveCached, as a session start decides it (no fetch, no metadata
    // lookup, so a listing may ask it too), never by the listing's own
    // membership: the picker's whitelist/blacklist filter what it shows, not
    // what serves, and an @effort the listing cannot judge is ResolveCached's
    // to accept or refuse. Else the only model the listing shows.
    if (!settings_.default_model.empty()) {
        if (const auto ref = config::SplitModelRef(settings_.default_model);
            ref && providers_.ResolveCached(*ref) != nullptr) {
            return ref;
        }
    }
    return OnlyModel(refs);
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

std::optional<std::string> AgentPresetRegistry::DefaultAgentPreset(
    const std::filesystem::path& project_root) const {
    if (!settings_.default_agent_preset.empty()) {
        try {
            bool from_project = false;
            const auto path = FindPresetPath(settings_.default_agent_preset,
                                             EffectiveRoot(project_root), from_project);
            if (!LoadAgentPresetFrontmatter(path).disable) {
                return settings_.default_agent_preset;
            }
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

void AgentPresetRegistry::SetDefinitionBuilder(std::string tool_name,
                                               PresetToolDefinitionBuilder builder) {
    std::lock_guard<std::mutex> lock(cache_mu_);
    definition_builders_[std::move(tool_name)] = std::move(builder);
}

const PresetToolEnv& AgentPresetRegistry::EnvFor(const std::filesystem::path& project_root) const {
    // Same canonicalization the preset cache applies: symlinks must not
    // fragment the memo.
    std::filesystem::path canonical = project_root;
    if (!canonical.empty()) {
        std::error_code ec;
        auto resolved = std::filesystem::weakly_canonical(canonical, ec);
        if (!ec) canonical = std::move(resolved);
    }

    {
        std::lock_guard<std::mutex> lock(cache_mu_);
        if (auto it = env_cache_.find(canonical); it != env_cache_.end()) return it->second;
    }

    // Computed OUTSIDE the lock, exactly like the preset cache: directory
    // scans behind the mutex would serialize concurrent resolves, and a race
    // is harmless -- both threads scan immutable files, and the insert below
    // keeps whichever landed first so every caller sees one consistent env.
    PresetToolEnv env;
    env.available_agents = ListPresets(project_root, /*picker_visibility=*/false);

    std::lock_guard<std::mutex> lock(cache_mu_);
    return env_cache_.emplace(std::move(canonical), std::move(env)).first->second;
}

void ApplyModel(AgentPreset& preset, const config::ResolvedModel& model) {
    preset.model_ref = model.ref;
    preset.provider_kind = model.backend;
    preset.provider = model.provider;
    preset.parameters = model.parameters;
    preset.max_tokens = model.max_tokens;
    preset.context_window_tokens = model.context_window_tokens;
}

std::filesystem::path AgentPresetRegistry::FindPresetPath(
    const std::string& preset_name, const std::filesystem::path& project_root,
    bool& from_project) const {
    if (preset_name.empty() || preset_name == "." || preset_name == ".." ||
        preset_name.find('/') != std::string::npos) {
        throw std::runtime_error("invalid agent preset name: '" + preset_name + "'");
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
        throw std::runtime_error("unknown agent preset: '" + preset_name + "'");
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
            "subagent runs on its fallback model",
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
    const AgentPreset* parent, const std::optional<config::ModelRef>& model_override,
    std::shared_ptr<const config::ResolvedModel>* used_model) const {
    // Shadowing is logged once per (name, root) because the cache makes
    // ResolveUncached run once per key -- FindPresetPath itself stays silent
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
        throw std::runtime_error("agent preset '" + preset_name + "' is disabled");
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
            throw std::runtime_error("unknown model '" + model_override->str() +
                                     "'; providers.json defines " +
                                     config::DescribeModels(providers_) +
                                     config::DescribeDiscovery(providers_, model_override->provider));
        }
    } else {
        // A preset's own `model:` applies only when it runs AS A SUBAGENT (the
        // spawn path, the only caller passing `parent`): a cheap explorer, a
        // fast reviewer. A primary session runs the user's choice, else
        // settings.default_model -- switching agents never switches models.
        const bool as_subagent = parent != nullptr;
        std::string model_text;
        if (as_subagent && !raw.model.empty()) {
            model_text = raw.model;
        } else if (const auto fallback = DefaultModel()) {
            model_text = fallback->str();
        } else if (!settings_.default_model.empty()) {
            // Set but unresolvable, with no only-model to fall back to: the
            // resolve below fails naming it and why (a typo, or a catalog
            // that did not answer) -- "no model chosen" hid both.
            model_text = settings_.default_model;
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
    preset.model_declared = parent != nullptr && !raw.model.empty();
    ApplyModel(preset, *resolved_model);
    if (used_model != nullptr) *used_model = resolved_model;
    // Preset parameters (temperature, top_p, reasoning_effort, ...) override
    // the model config's defaults: an agent declaring `parameters:
    // {temperature: 0.1}` means it, whatever providers.json says about the
    // model.
    for (auto& [key, value] : raw.extra_parameters.items()) {
        preset.parameters[key] = value;
    }
    preset.tools = raw.tools;
    // `plugins:` groups expand HERE, into plain permission keys, so every
    // downstream consumer (the request's tool list, the subagent
    // intersection, the policy) sees one ordinary allowed list. A plugin that
    // is not loaded contributes nothing; the sanity check warns about it.
    for (const auto& plugin : raw.plugins) {
        const auto group = tool_permission_keys_.by_plugin.find(plugin);
        if (group == tool_permission_keys_.by_plugin.end()) continue;
        for (const auto& key : group->second) {
            if (std::find(preset.tools.begin(), preset.tools.end(), key) ==
                preset.tools.end()) {
                preset.tools.push_back(key);
            }
        }
    }
    // Spawn allowlist, resolved: "*" expands to no restriction (nullopt);
    // anything else carries verbatim -- an explicit EMPTY list stays empty,
    // meaning no spawns at all (the tool is withheld downstream and every
    // spawn request refused). Unlike allowed_skills, unknown entries are
    // warned about rather than dropped: absence-is-deny would make a typo
    // silently SHRINK the set, and naming it is the fail-loud direction.
    // The check itself runs below, where the spawnable listing is at hand.
    if (raw.allowed_subagents.has_value()) {
        if (std::find(raw.allowed_subagents->begin(), raw.allowed_subagents->end(), "*") !=
            raw.allowed_subagents->end()) {
            preset.allowed_subagents = std::nullopt;  // explicit "all"
        } else {
            preset.allowed_subagents = raw.allowed_subagents;
        }
    }
    preset.tool_sources = raw.tool_sources;
    // Per-tool plugin config rides verbatim; namespaced slices are delivered
    // per-invocation by the agent loop (ToolContext::tool_config).
    preset.tool_config = raw.tool_config;
    // Permissions: every plugin's spec resolved over the operator's slices
    // (plugins.d) and this preset's own (its `plugins:` / `tools:` entries),
    // and every plugin model bound to the same slices. A project-local preset
    // (repo-shipped agents/*.md, discovered ahead of config_dir per the walk
    // above) is untrusted content: it may narrow what the operator allows but
    // never widen it.
    if (permission_models_ != nullptr) {
        try {
            const nlohmann::json slices =
                PresetPermissionSlices(*permission_models_, raw, tool_permission_keys_.by_plugin);
            preset.permission_mode =
                permission_models_->BuildPolicy(operator_slices_, slices, !from_project,
                                                tool_permission_keys_.by_plugin);
            preset.permission_models =
                permission_models_->Bind(operator_slices_, slices, !from_project);
        } catch (const std::exception& e) {
            throw std::runtime_error("agent preset '" + preset_name + "': " + e.what());
        }
    }
    preset.run_mode = settings_.permissions.default_run_mode;  // apply_run_mode() is applied once, downstream, by ToolExecutor
    preset.is_subagent = false;

    if (!raw.compression_prompt.empty()) {
        preset.compression_prompt =
            LoadCompressionPromptFile(raw.compression_prompt, "agent preset '" + preset_name + "'");
        preset.custom_compression_prompt = true;
    } else {
        preset.compression_prompt = default_compression_prompt_;
    }
    // The NAME travels verbatim; resolving it against the strategy registry is
    // the loop's job at compaction time (the registry is still filling here --
    // plugins register after presets load -- and /agent re-resolution must
    // pick up strategies registered later). An unknown name is not a load
    // error: it warns once per session at first use and degrades to the
    // settings-level strategy, the same policy as an unresolved
    // memory.compaction_strategy.
    preset.compaction_strategy = raw.compaction_strategy;

    // --- Preset-scoped extensions: implied tools, definitions, appendices -----
    // Run ONCE here, on the frozen preset the cache is about to hold (and on
    // the uncached spawn path too, where an extension MUST re-run: `parent`
    // changes what a child may have). The builders' per-root inputs come
    // memoized from EnvFor, so N presets of one root scan agents/ once; a
    // deployment with no extension and no allowlisted preset skips the scan
    // entirely.
    std::map<std::string, PresetToolDefinitionBuilder> builders;
    {
        std::lock_guard<std::mutex> lock(cache_mu_);
        builders = definition_builders_;
    }
    if (extensions_ != nullptr) {
        for (const auto& entry : extensions_->builders()) builders[entry.tool_name] = entry.build;
    }
    // Appendices read the same PresetToolContext builders do, env included:
    // an appendix handed an empty env would silently render different text
    // than the same plugin code sees as a builder.
    const bool has_appendices = extensions_ != nullptr && !extensions_->appendices().empty();
    const bool has_implied = extensions_ != nullptr && !extensions_->implied().empty();
    const bool need_listing =
        has_appendices || has_implied || !builders.empty() ||
        (preset.allowed_subagents.has_value() && !preset.allowed_subagents->empty());
    if (need_listing) {
        const PresetToolEnv& env = EnvFor(project_root);
        // Implied tools first: they are part of the allowed list every
        // appendix and builder below reads. A plugin implies only its own
        // tools, named as registered; the permission key is looked up among
        // the plugin's keys, where a contested name is already qualified.
        if (has_implied) {
            const PresetToolContext ctx{preset, preset_name, env, project_root, parent};
            const auto add_once = [](std::vector<std::string>& list, const std::string& key) {
                if (std::find(list.begin(), list.end(), key) == list.end()) list.push_back(key);
            };
            for (const auto& entry : extensions_->implied()) {
                const auto owned = tool_permission_keys_.by_plugin.find(entry.plugin);
                if (owned == tool_permission_keys_.by_plugin.end()) continue;
                for (const auto& name : entry.list(ctx)) {
                    const std::string qualified = entry.plugin + "." + name;
                    const auto key = std::find_if(
                        owned->second.begin(), owned->second.end(),
                        [&](const std::string& k) { return k == name || k == qualified; });
                    if (key == owned->second.end()) continue;
                    add_once(preset.tools, *key);
                    add_once(preset.implied_tools, *key);
                }
            }
        }
        if (has_appendices) {
            const PresetToolContext ctx{preset, preset_name, env, project_root, parent};
            for (const auto& appendix : extensions_->appendices()) {
                for (const auto& section : appendix.render(ctx)) {
                    if (section.body.empty()) continue;
                    if (!preset.system_prompt.empty()) preset.system_prompt += "\n\n";
                    preset.system_prompt += llm::RenderContextSection(section);
                }
            }
        }
        // The typo warning promised above: an allowlist entry naming no
        // preset. The child could never resolve the name anyway ("unknown
        // agent preset" at spawn), but saying so at load points at the FILE.
        if (preset.allowed_subagents.has_value()) {
            for (const auto& entry : *preset.allowed_subagents) {
                const bool known = std::any_of(
                    env.available_agents.begin(), env.available_agents.end(),
                    [&entry](const AgentPresetSummary& summary) {
                        return summary.name == entry;
                    });
                if (!known) {
                    common::DefaultLogger().warn(
                        "agent preset '{}': allowed_subagents entry '{}' matches no agent preset",
                        preset_name, entry);
                }
            }
        }
        for (auto& [tool_name, builder] : builders) {
            preset.tool_definition_overrides[tool_name] =
                builder(PresetToolContext{preset, preset_name, env, project_root, parent});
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
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        name == ".." || name == ".") {
        throw std::runtime_error(error_context + ": compression_prompt must be a file name, got '" +
                                 name + "'");
    }
    const std::filesystem::path prompt_path = config_dir_ / "prompts" / (name + ".md");
    return config::parse_frontmatter_markdown(ReadFileRequired(prompt_path, "compression prompt")).body;
}

std::string AgentPresetRegistry::ResolveCompressionPrompt(const std::string& name) const {
    return LoadCompressionPromptFile(name, "compression prompt '" + name + "'");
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

void PresetExtensionRegistry::RemoveByAttribution(const std::string& plugin_name) {
    const auto owned = [&](const auto& entry) { return entry.plugin == plugin_name; };
    builders_.erase(std::remove_if(builders_.begin(), builders_.end(), owned), builders_.end());
    appendices_.erase(std::remove_if(appendices_.begin(), appendices_.end(), owned),
                      appendices_.end());
    implied_.erase(std::remove_if(implied_.begin(), implied_.end(), owned), implied_.end());
}

std::vector<std::string> PresetExtensionRegistry::OwnedBy(const std::string& plugin_name) const {
    std::vector<std::string> out;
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
