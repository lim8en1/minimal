#include "minimal/common/plugin_config.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/json_config_loader.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::common {
namespace {

constexpr const char* kBundled = "bundled";
constexpr const char* kUser = "user";
// Top-level: whether discovery retires missing bundled entries
// (PluginConfigFile::retire_missing_bundled).
constexpr const char* kRetireMissingBundled = "retire_missing_bundled";

bool IsPluginFile(const std::filesystem::path& path) {
    const auto ext = path.extension().string();
    return ext == ".so" || ext == ".dylib";
}

// One plugin's config file: {} when it does not exist (or is empty), the
// object when it parses, an error otherwise.
void LoadPluginConfig(const PluginConfigFormat& format, const std::filesystem::path& module,
                      PluginFileCandidate& candidate) {
    if (format.config_dir.empty()) return;
    if (format.by_declared_name) {
        candidate.config_dir = format.config_dir;
        return;
    }
    ReadPluginConfigFile(format.config_dir, format.config_dir_label, module.stem().string(),
                         candidate);
}

}  // namespace

void ReadPluginConfigFile(const std::filesystem::path& dir, const std::string& dir_label,
                          const std::string& name, PluginFileCandidate& candidate) {
    candidate.config = nlohmann::json::object();
    candidate.config_error.reset();
    const std::string label = PluginConfigLabel(dir_label, name);
    // The name is the plugin's own word: one that is no file name (a path
    // separator, "..") must not reach outside the directory.
    if (name.empty() || name == "." || name == ".." ||
        name.find_first_of("/\\") != std::string::npos) {
        candidate.config_error = label + ": the plugin's name cannot name a settings file";
        return;
    }
    try {
        nlohmann::json loaded = config::LoadJsonConfig<nlohmann::json>(
            dir / (name + ".json"), label, config::AbsencePolicy::kDefaultOnMissing,
            config::EmptyFilePolicy::kTreatAsAbsent, [&](const nlohmann::json& doc) {
                if (!doc.is_object()) {
                    throw config::ConfigError(label + ": must be a JSON object");
                }
                return doc;
            });
        if (loaded.is_object()) candidate.config = std::move(loaded);  // absent: null -> {}
    } catch (const config::ConfigError& error) {
        candidate.config_error = error.what();
    }
}

PluginConfigFile ParsePluginConfigFile(const std::string& json_text,
                                       const PluginConfigFormat& format) {
    PluginConfigFile config;
    if (json_text.empty()) return config;

    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        config.malformed = true;  // the host reports it and skips the rewrite
        return config;
    }
    const std::string& label = format.file_label;
    const auto problem = [&](const std::exception& error) {
        config.problems.emplace_back(error.what());
    };

    if (const auto it = parsed.find("plugins"); it != parsed.end()) {
        if (!it->is_array()) {
            config.problems.push_back(label + ": plugins: must be a list of plugin entries");
        } else {
            for (std::size_t index = 0; index < it->size(); ++index) {
                const auto& item = (*it)[index];
                const std::string segment = "plugins[" + std::to_string(index) + "]";
                try {
                    if (!item.is_object()) {
                        throw config::ConfigError(label + ": " + segment + ": must be an object");
                    }
                    config::Reader reader(item, label, segment);
                    PluginConfigFile::Entry entry;
                    entry.file = reader.RequireString("file");
                    if (const auto provenance = reader.MaybeEnum("provenance", {kBundled, kUser})) {
                        entry.provenance = *provenance == kBundled ? PluginProvenance::Bundled
                                                                   : PluginProvenance::User;
                    }
                    entry.enabled = reader.MaybeBool("enabled");
                    for (const auto& [key, value] : item.items()) {
                        if (config::IsCommentKey(key)) entry.comments[key] = value;
                    }
                    if (reader.Has("config")) {
                        // The client's file is named for the plugin, which
                        // the list file does not know.
                        const std::string where =
                            format.by_declared_name
                                ? format.config_dir_label + "/<the plugin's name>.json"
                                : PluginConfigLabel(
                                      format.config_dir_label,
                                      std::filesystem::path(entry.file).stem().string());
                        reader.Fail("config", "per-plugin config moved to its own file, " + where +
                                                  " -- put this object there");
                    }
                    reader.Finish();
                    // A second entry for the same (provenance, file): discovery
                    // takes the first match, while the hosts' toggles and their
                    // "what does the file say" reads walk every row, so boot and
                    // the /config view would disagree. A problem (the file is
                    // then never rewritten), and the copy is dropped so every
                    // reader of `plugins` sees the first entry alone.
                    const bool duplicate = std::any_of(
                        config.plugins.begin(), config.plugins.end(),
                        [&](const PluginConfigFile::Entry& e) {
                            return e.file == entry.file && e.provenance == entry.provenance;
                        });
                    if (duplicate) {
                        throw config::ConfigError(label + ": " + segment + ": a second entry for '" +
                                                  entry.file +
                                                  "' with the same provenance -- remove one");
                    }
                    config.plugins.push_back(std::move(entry));
                } catch (const config::ConfigError& error) {
                    problem(error);
                    if (item.is_object() && item.contains("file") && item.at("file").is_string()) {
                        PluginConfigFile::BrokenEntry broken{item.at("file").get<std::string>(),
                                                             std::nullopt, std::nullopt};
                        if (const auto p = item.find("provenance");
                            p != item.end() && p->is_string()) {
                            if (*p == kBundled) broken.provenance = PluginProvenance::Bundled;
                            if (*p == kUser) broken.provenance = PluginProvenance::User;
                        }
                        if (item.contains("enabled") && item.at("enabled").is_boolean()) {
                            broken.enabled = item.at("enabled").get<bool>();
                        }
                        config.broken.push_back(std::move(broken));
                    }
                }
            }
        }
    }

    if (const auto it = parsed.find("aliases"); it != parsed.end()) {
        try {
            config::Reader root(parsed, label);
            if (auto aliases = root.MaybeStringMap("aliases")) {
                config.aliases = {aliases->begin(), aliases->end()};
                for (const auto& [key, value] : it->items()) {
                    if (config::IsCommentKey(key)) config.alias_comments[key] = value;
                }
            }
        } catch (const config::ConfigError& error) {
            problem(error);
        }
    }

    if (const auto it = parsed.find(kRetireMissingBundled); it != parsed.end()) {
        if (it->is_boolean()) {
            config.retire_missing_bundled = it->get<bool>();
        } else {
            config.problems.push_back(label + ": " + kRetireMissingBundled +
                                      ": must be true or false");
            // Unreadable is not permission: no entry is retired on a guess
            // (and with a problem the file is not rewritten either).
            config.retire_missing_bundled = false;
        }
    }

    // Anything this parser does not model is kept verbatim, so serializing back
    // does not silently delete it. See PluginConfigFile::preserved.
    for (const auto& [key, value] : parsed.items()) {
        if (key == "plugins" || key == "aliases" || key == kRetireMissingBundled) continue;
        config.preserved[key] = value;
    }
    return config;
}

const PluginConfigFile::Entry* GoverningEntry(const PluginConfigFile& config,
                                              const std::string& file,
                                              PluginProvenance provenance) {
    const PluginConfigFile::Entry* loose = nullptr;
    for (const auto& entry : config.plugins) {
        if (entry.file != file) continue;
        if (entry.provenance == provenance) return &entry;
        if (!entry.provenance && loose == nullptr) loose = &entry;
    }
    return loose;
}

PluginConfigFile::Entry* GoverningEntry(PluginConfigFile& config, const std::string& file,
                                        PluginProvenance provenance) {
    return const_cast<PluginConfigFile::Entry*>(
        GoverningEntry(std::as_const(config), file, provenance));
}

std::string SerializePluginConfigFile(const PluginConfigFile& config) {
    // Starts from what was read, so unmodelled keys survive the round trip --
    // when that is an object: a caller holding a malformed file keeps its raw
    // text there, and indexing a string would throw.
    nlohmann::json out =
        config.preserved.is_object() ? config.preserved : nlohmann::json::object();
    out["plugins"] = nlohmann::json::array();
    for (const auto& entry : config.plugins) {
        nlohmann::json item = entry.comments.is_object() ? entry.comments : nlohmann::json::object();
        item["file"] = entry.file;
        // Written once known: a hand-written entry that omitted them gets the
        // resolved values persisted, so the next edit starts from the truth.
        if (entry.provenance) {
            item["provenance"] = *entry.provenance == PluginProvenance::Bundled ? kBundled : kUser;
        }
        if (entry.enabled) item["enabled"] = *entry.enabled;
        out["plugins"].push_back(std::move(item));
    }
    // Only when non-empty: an always-present empty key is noise in a file the
    // user is invited to edit, and would resurrect "aliases": {} on the very
    // boot after an operator removed their last one.
    if (!config.aliases.empty() || !config.alias_comments.empty()) {
        nlohmann::json aliases = config.alias_comments;
        for (const auto& [key, surface] : config.aliases) aliases[key] = surface;
        out["aliases"] = std::move(aliases);
    }
    // Always written, the default included: a setting nobody can see is one
    // nobody knows to turn off.
    out[kRetireMissingBundled] = config.retire_missing_bundled;
    return out.dump(2) + "\n";
}

std::vector<PluginFileCandidate> DiscoverPluginFiles(const std::filesystem::path& bundled_dir,
                                                     const std::filesystem::path& user_dir,
                                                     PluginConfigFile& config,
                                                     const PluginConfigFormat& format) {
    struct Found {
        std::filesystem::path path;
        std::string file;
        PluginProvenance provenance;
    };
    std::vector<Found> found;

    // Constructed with an error_code, but the range-based-for form still calls the
    // THROWING operator++ on every step -- a permission-denied or
    // concurrently-removed subdirectory mid-scan would throw filesystem_error
    // uncaught and crash startup. Manual iteration via the error_code-taking
    // `increment()` keeps every step non-throwing; a mid-scan error just ends that
    // scan early. Returns whether the scan saw the whole directory: no
    // iteration error, and the type of every entry named like a plugin read
    // (one that could not be stat'ed may be a plugin, so the scan does not
    // vouch for its absence).
    auto scan = [&](const std::filesystem::path& dir, PluginProvenance provenance,
                    bool recurse) -> bool {
        std::error_code ec;
        if (dir.empty() || !std::filesystem::is_directory(dir, ec)) return false;
        bool every_entry_read = true;
        const auto collect = [&](auto it) {
            const decltype(it) end;
            for (; !ec && it != end; it.increment(ec)) {
                std::error_code file_ec;
                const bool regular = it->is_regular_file(file_ec);
                if (file_ec && IsPluginFile(it->path())) every_entry_read = false;
                if (regular && IsPluginFile(it->path())) {
                    found.push_back({it->path(), it->path().filename().string(), provenance});
                }
            }
        };
        if (recurse) {
            collect(std::filesystem::recursive_directory_iterator(dir, ec));
        } else {
            collect(std::filesystem::directory_iterator(dir, ec));
        }
        return !ec && every_entry_read;
    };

    // Recurse for bundled so the build tree (one subdirectory per plugin) works the
    // same as the flat installed layout.
    const bool bundled_complete = scan(bundled_dir, PluginProvenance::Bundled, /*recurse=*/true);
    scan(user_dir, PluginProvenance::User, /*recurse=*/false);

    // A bundled entry whose file this build no longer ships (a plugin removed
    // in an upgrade) is retired: kept, it would sit in the file forever, and
    // a user-dir plugin that later took the name would not inherit it anyway
    // (entries match by provenance). Only on a scan that saw the whole
    // bundled dir and found plugins in it -- a missing or unreadable dir is
    // not "nothing ships", and dropping every entry then would re-enable,
    // once the dir is back, every plugin the user had turned off. User
    // entries, and entries naming no provenance, are never touched: those
    // are the user's to remove. A file saying "retire_missing_bundled":
    // false keeps every entry (several builds sharing one config dir).
    const bool any_bundled = std::any_of(found.begin(), found.end(), [](const Found& item) {
        return item.provenance == PluginProvenance::Bundled;
    });
    if (config.retire_missing_bundled && bundled_complete && any_bundled) {
        const auto retired = [&](const PluginConfigFile::Entry& entry) {
            return entry.provenance == PluginProvenance::Bundled &&
                   std::none_of(found.begin(), found.end(), [&](const Found& item) {
                       return item.provenance == PluginProvenance::Bundled &&
                              item.file == entry.file;
                   });
        };
        for (const auto& entry : config.plugins) {
            if (retired(entry)) config.retired.push_back(entry.file);
        }
        config.plugins.erase(std::remove_if(config.plugins.begin(), config.plugins.end(), retired),
                             config.plugins.end());
    }
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
        if (a.provenance != b.provenance) return a.provenance == PluginProvenance::Bundled;
        return a.file < b.file;
    });

    std::vector<PluginFileCandidate> candidates;
    candidates.reserve(found.size());

    for (const auto& item : found) {
        // Both directories ship this basename. Scanned over `found`, not
        // config.plugins: the persisted list keeps entries for files that
        // have since been deleted.
        const bool in_both = std::any_of(found.begin(), found.end(), [&](const Found& e) {
            return e.file == item.file && e.provenance != item.provenance;
        });
        // Keyed by (provenance, file), NOT file alone: a user-dir plugin that
        // happens to share a basename with a bundled one must never match the
        // bundled entry and inherit its enabled:true -- that dlopened and ran a
        // plugin nobody opted into, with no plugins.json edit. Two independent
        // entries let the user toggle each side separately, which is also what the
        // collision warning below tells them to do.
        auto existing = std::find_if(config.plugins.begin(), config.plugins.end(),
                                     [&](const PluginConfigFile::Entry& e) {
                                         return e.file == item.file &&
                                                e.provenance == item.provenance;
                                     });
        // An entry that names no provenance claims the file by name -- unless
        // both directories ship that name, where guessing could enable a
        // plugin nobody opted into: that is a named problem instead.
        if (existing == config.plugins.end()) {
            existing = std::find_if(config.plugins.begin(), config.plugins.end(),
                                    [&](const PluginConfigFile::Entry& e) {
                                        return e.file == item.file && !e.provenance;
                                    });
            if (existing != config.plugins.end()) {
                if (in_both) {
                    // Reported once, from the bundled side (sorted first).
                    if (item.provenance == PluginProvenance::Bundled) config.problems.push_back(
                        format.file_label + ": the entry for '" + item.file +
                        "' names no provenance, and both a bundled and a user plugin of that "
                        "name exist -- add \"provenance\": \"bundled\" or \"user\"");
                    existing = config.plugins.end();
                    continue;
                }
                existing->provenance = item.provenance;
            }
        }

        // Provenance decides the default, mechanically: shipped-with-this-build
        // is trusted, dropped-in-later is opt-in -- except a bundled plugin
        // whose build marked it disabled-by-default (kDisabledByDefaultSuffix).
        // Once an entry says `enabled`, the user's choice governs and this
        // default is never consulted again.
        std::error_code marker_ec;
        const auto marker =
            item.path.parent_path() / (item.path.stem().string() + kDisabledByDefaultSuffix);
        // A marker that cannot be stat'ed (EACCES, a race) counts as present:
        // a stat hiccup must not switch on a plugin its build ships off.
        const bool marker_absent = !std::filesystem::exists(marker, marker_ec) && !marker_ec;
        const bool default_enabled =
            item.provenance == PluginProvenance::Bundled && marker_absent;
        if (existing == config.plugins.end()) {
            PluginConfigFile::Entry entry;
            entry.file = item.file;
            entry.provenance = item.provenance;
            // Its entry is there but broken: what it said, else off -- never
            // the default, which would re-enable a plugin the user disabled.
            // Matched like a good entry: by (provenance, file), else by file
            // when it named no provenance -- and then, if both directories
            // ship the name, off for both rather than a guess that could
            // enable a plugin nobody opted into.
            const auto broken_for = [&](bool by_provenance) {
                return std::find_if(config.broken.begin(), config.broken.end(),
                                    [&](const PluginConfigFile::BrokenEntry& e) {
                                        return e.file == item.file &&
                                               (by_provenance ? e.provenance == item.provenance
                                                              : !e.provenance);
                                    });
            };
            if (const auto exact = broken_for(true); exact != config.broken.end()) {
                entry.enabled = exact->enabled.value_or(false);
            } else if (const auto loose = broken_for(false); loose != config.broken.end()) {
                entry.enabled = in_both ? false : loose->enabled.value_or(false);
            }
            config.plugins.push_back(entry);
            existing = std::prev(config.plugins.end());
        }
        if (!existing->enabled) existing->enabled = default_enabled;

        // The same basename discovered from BOTH directories: both files still load
        // (each under its own independent entry), which is a guaranteed name
        // collision the user cannot see coming from the config file alone.
        // `in_both` scans `found`, so a stale entry for a deleted file never
        // warns, and each side of a real collision sees the other.
        if (in_both) {
            common::DefaultLogger().warn(
                "{} '{}' exists both bundled and in the user plugin dir; both will load and the "
                "names will collide -- disable one of the two in {}",
                format.noun, item.file, format.file_label);
        }

        // Same basename found TWICE within the SAME provenance -- realistic for the
        // recursive bundled scan (a build misconfiguration, or a copy-pasted plugin
        // subdirectory). Both files are still discovered and dlopen'd, but they
        // share ONE entry (matched by (provenance, file)), so the user cannot
        // disable one without the other; without this warning there is no
        // explanation for why toggling one entry affects two plugins.
        const bool also_same_provenance =
            std::any_of(found.begin(), found.end(), [&](const Found& e) {
                return e.path != item.path && e.file == item.file &&
                       e.provenance == item.provenance;
            });
        if (also_same_provenance) {
            common::DefaultLogger().warn(
                "{} '{}' was found more than once under the same provenance ({}) at {}; they "
                "share one {} entry and its enabled toggle -- rename one of the files to tell "
                "them apart",
                format.noun, item.file,
                item.provenance == PluginProvenance::Bundled ? kBundled : kUser,
                item.path.string(), format.file_label);
        }

        PluginFileCandidate candidate{item.path, item.provenance, *existing->enabled};
        // Only for a plugin that will load: a disabled plugin's file is not
        // its host's business, and a broken one must not fail a plugin the
        // user switched off.
        if (candidate.enabled) LoadPluginConfig(format, item.path, candidate);
        candidates.push_back(std::move(candidate));
    }

    return candidates;
}

}  // namespace minimal::common
