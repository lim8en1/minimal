#pragma once

// The plugins.json / client-plugins.json file format, the per-plugin config
// files beside them (plugins.d/, client-plugins.d/), and plugin-file discovery,
// shared by the server and client plugin hosts. The two files are the same
// document shape (an `enabled`-toggled list keyed by (provenance, file), aliases,
// and any other top-level key carried through untouched), so there is one
// implementation and fixes cannot drift between hosts; each host passes a PluginConfigFormat for what genuinely
// differs (the file's name for messages, which bundled plugins ship disabled,
// extra "this key was renamed" checks).
//
// Lives in common because the client cannot link server core.

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/plugin_config_label.hpp"

namespace minimal::common {

enum class PluginProvenance { Bundled, User };

// What plugin discovery hands the loader for one plugin file.
struct PluginFileCandidate {
    std::filesystem::path file{};
    PluginProvenance provenance = PluginProvenance::User;
    bool enabled = false;
    // The plugin's own configuration, verbatim from its plugins.d file ({}
    // when the file does not exist). Each plugin owns the shape of its own
    // file; the server loader refuses keys only in the file of a plugin that
    // declares no settings (CheckSettingsFreeConfig).
    nlohmann::json config = nlohmann::json::object();
    // Set when the plugins.d file exists but could not be read (invalid JSON,
    // not an object, unreadable), fully worded. The loader fails the plugin
    // with it -- the same outcome as the plugin's own parser refusing a value.
    std::optional<std::string> config_error{};
    // Set instead of the two above when the host keys the file by the
    // plugin's declared name (PluginConfigFormat::by_declared_name): the
    // directory the loader reads <name>.json from, once the plugin has said
    // its name (ReadPluginConfigFile).
    std::filesystem::path config_dir{};
};

// <dir>/<name>.json into `candidate` -- config, or config_error -- labelled
// "<dir_label>/<name>.json". An absent or empty file is {}.
void ReadPluginConfigFile(const std::filesystem::path& dir, const std::string& dir_label,
                          const std::string& name, PluginFileCandidate& candidate);

struct PluginConfigFile {
    struct Entry {
        std::string file;  // basename, resolved against its provenance directory
        // Absent in a hand-written entry: discovery resolves it by file name
        // (an error when both directories ship that name), then persists it.
        std::optional<PluginProvenance> provenance;
        // Absent: the discovery default (bundled on unless marked
        // disabled-by-default, user off), persisted once resolved.
        std::optional<bool> enabled;
        // The entry's "//" comment keys, written back with it (as
        // alias_comments below).
        nlohmann::json comments = nlohmann::json::object();
    };
    std::vector<Entry> plugins;

    // Fully-qualified "plugin.original_name" -> surface name. Applied at
    // registration, before collision checking, so aliasing is itself a valid way
    // to resolve a collision.
    std::map<std::string, std::string> aliases;
    // The "//" comment keys inside "aliases", which the name map above does
    // not hold: written back into that object, so the rewrite on every start
    // does not delete the user's notes there (see `preserved`).
    nlohmann::json alias_comments = nlohmann::json::object();

    // "retire_missing_bundled": whether discovery drops a bundled entry whose
    // file the bundled dir no longer holds (`retired` below). Always written
    // back, true unless the file said false, so the switch is in plain sight
    // in every file the hosts write. false is for several builds sharing one
    // config dir (an installed server and a build-tree one) whose plugin sets
    // differ: each would otherwise retire the other's entries, and a plugin
    // the user disabled would come back enabled with its recreated entry.
    bool retire_missing_bundled = true;

    // EVERY OTHER TOP-LEVEL KEY, carried through untouched. The file is rewritten
    // on every start (discovery persists what it found), and the serializer
    // rebuilds the document from these fields -- anything it did not know about
    // would be silently deleted on the next boot, in a file the user is invited
    // to edit.
    nlohmann::json preserved = nlohmann::json::object();

    // Set when the text could not be parsed at all (invalid JSON or a non-object
    // top level). The caller must warn and skip the rewrite: persisting the
    // degraded-to-empty default over the user's actual bytes would destroy every
    // enablement decision in a hand-edited file.
    bool malformed = false;
    // Per-entry problems (a wrong type, an unknown field, an ambiguous
    // provenance), fully worded. Never silently defaulted: a plugin the user
    // disabled must not come back because its entry had a typo. The server
    // treats any as fatal; the client warns.
    std::vector<std::string> problems;
    // The entries that had a problem but still named their file: the file,
    // its provenance and its "enabled", each when that much read cleanly.
    // Discovery gives the matching file this value -- or DISABLED -- rather
    // than the default: a plugin the user turned off must not come back
    // because its entry has a typo. Matched by (provenance, file) like a
    // good entry, so a broken user-side entry never enables the bundled
    // plugin of the same name, nor the reverse.
    struct BrokenEntry {
        std::string file;
        std::optional<PluginProvenance> provenance;
        std::optional<bool> enabled;
    };
    std::vector<BrokenEntry> broken;
    // Filled by discovery: the files of bundled entries it dropped because
    // the bundled plugin dir no longer ships them (a plugin removed in an
    // upgrade), unless retire_missing_bundled is false. The host says so when
    // it writes the file back -- once, since the entries are gone after that.
    std::vector<std::string> retired;
};

// What differs between hosts.
struct PluginConfigFormat {
    // The file's name, for warnings ("plugins.json", "client-plugins.json").
    std::string file_label = "plugins.json";
    // "plugin" / "client plugin", for the discovery warnings.
    std::string noun = "plugin";
    // The per-plugin config directory's name (kPluginConfigDirName /
    // kClientPluginConfigDirName), for messages, and where it is. An empty
    // path reads no per-plugin files: every candidate gets {}.
    std::string config_dir_label = kPluginConfigDirName;
    std::filesystem::path config_dir;
    // The per-plugin file is named for the plugin's DECLARED name, which only
    // the loader learns (the client's modules are minimal_<x>.so for plugin
    // <x>): discovery then hands each candidate the directory, not the file.
    bool by_declared_name = false;
};

// A bundled plugin that ships present but DISABLED (it spends the user's
// tokens or data on its own initiative) says so itself: its build drops this
// marker beside the module (minimal_add_plugin(... DISABLED_BY_DEFAULT)), so
// no host keeps a list of plugin names. Consulted only when a file has no
// plugins.json entry yet.
inline constexpr const char* kDisabledByDefaultSuffix = ".disabled-by-default";

PluginConfigFile ParsePluginConfigFile(const std::string& json_text,
                                       const PluginConfigFormat& format);

// The entry that governs (file, provenance), matched as discovery matches
// it: the one naming that provenance, else one naming none; nullptr when
// neither exists. A toggle writes this row alone -- stamping every row for
// the file would turn a provenance-less row beside a qualified one into a
// second entry for the same (file, provenance), which the next parse refuses.
PluginConfigFile::Entry* GoverningEntry(PluginConfigFile& config, const std::string& file,
                                        PluginProvenance provenance);
const PluginConfigFile::Entry* GoverningEntry(const PluginConfigFile& config,
                                              const std::string& file,
                                              PluginProvenance provenance);
std::string SerializePluginConfigFile(const PluginConfigFile& config);

// Finds the plugin files under `bundled_dir` (recursively, so the build tree's
// one-subdirectory-per-plugin layout works like the flat installed one) and
// `user_dir` (flat), adds an entry to `config` for each one it has not seen
// (bundled: enabled unless a kDisabledByDefaultSuffix marker sits beside
// it; user: disabled), and returns one candidate per file, bundled first,
// each carrying its format.config_dir/<stem>.json -- or, by_declared_name,
// the directory alone. Drops a bundled entry whose file the bundled dir no
// longer holds (config.retired), when that dir was scanned whole and
// holds any plugin and the file does not opt out (retire_missing_bundled);
// user entries are never dropped. Never throws on a
// filesystem error: a mid-scan failure just ends that scan early.
std::vector<PluginFileCandidate> DiscoverPluginFiles(const std::filesystem::path& bundled_dir,
                                                     const std::filesystem::path& user_dir,
                                                     PluginConfigFile& config,
                                                     const PluginConfigFormat& format);

}  // namespace minimal::common
