#pragma once

// `minimal-server --migrate-config [--dry-run]`: rewrites a config dir written
// for the category permission model (permissions.json; presets'
// `allowed_tools`, `permission_mode`, `permission:`, `plugin_permissions`) into
// the per-plugin one (plugins.d/<plugin>.json "permissions", settings.json
// "permissions", presets' `tools:`/`plugins:` entries).
//
// Not a reinterpretation: for every tool a preset exposes, the old rules are
// resolved the way the category engine resolved them (a frozen table of the
// old tool categories lives in the .cpp), compared with what the plugin's
// spec plus the migrated operator slices now give, and only the difference
// is written onto the preset's entries. What cannot be carried over exactly
// is reported, never silently dropped.
//
// Also providers.json: the platform keys core no longer reads on an entry
// (openrouter_app_id, model_info, max_tokens_field) become the backend's
// "dialect" and "options", and what the openai backend once did for every
// entry, now its openrouter dialect's, stays where it was needed (an
// openrouter.ai entry gets the dialect; elsewhere its parameters, which would
// now be body fields, are dropped).
// And plugins.d/tools-web.json: a search API configured before backends were
// plugins gets "search.backend": "searxng", and its "search.auth" becomes
// "search.options.auth".
//
// And settings.json's server lifetime keys: server.idle_shutdown_seconds
// becomes server.idle_grace_ms (0 stays "never exit"; the old default goes
// for the new one), and server.discovery_warmup_timeout_seconds goes (its 0
// becomes server.discovery_warmup: false). Its `memory` section becomes
// `compaction`, except scrollback_page_size, which goes to `sessions`; and
// context_contributors.disabled goes, what it named reported (a plugin's
// sections go with the plugin now).
//
// And what the removed opencode compatibility read at run time: an
// opencode-shaped providers.json entry (npm, options.baseURL/apiKey/headers,
// models.<id>.limit/options/name) becomes core's shape; settings.json's
// small_model becomes compaction.compaction_model; a preset's top-level
// temperature/top_p/reasoningEffort move under `parameters:`; a command
// file's $ARGUMENTS, $1..$9 and !`cmd` become {{ args }}, positions and
// declared `sh` sources (commands/ in place; the config dir's
// .opencode/commands/ into commands/). A project's own files (`project_root`
// and its ancestors up to the git root) are reported, never rewritten.
//
// And commands-md's bodies, templates now: a body in the placeholder syntax
// before that ({name}, {output:s.f}, {x|json}) is rewritten as the template
// that renders the same (command_body_migration.hpp); a project's are
// reported.
//
// And what moved from core into the subagents plugin: settings.json's
// max_concurrent_subagents and default_subagent_model become
// plugins.d/subagents.json's max_concurrent and default_model (a limit of 0,
// which turned spawning off, becomes the plugin disabled in plugins.json); a
// preset's allowed_subagents becomes the subagents entry's permissions list;
// hooks.json's core.subagent_started / core.subagent_completed become
// subagents.started / subagents.completed; a permissions.json or preset rule
// on spawn_subagent by name becomes the subagents plugin's spawn default. A
// value the plugin would refuse (a limit that is not a whole number, a model
// that is not <provider>/<model>) leaves settings.json as it is, with the
// reason; a value plugins.d/subagents.json already holds wins, with a note.
// Project presets are reported.
//
// And 1.2's tool shapes: a preset's `tools:` list or a plugins.d
// "permissions" rule naming a tool that was split (checklist, wait_tasks,
// python_output, python_interrupt, grep) names the tools that took over its
// operations; the timeouts tools-bash and tools-python no longer read
// (core's tools.auto_detach_s and tools.max_runtime_s replaced them) are
// removed from their plugins.d files. A preset is edited in its text, so its
// comments survive; a split name carrying a permission slice there is left
// to the user, with a note.
//
// And the TUI's keybindings.json, for 1.2's tab per unit of work:
// group.next / group.previous become member.next / member.previous (unless
// the new name has an entry already); tab.filter_group and tab.filter_agents
// go, their keys freed. A key the user chose is kept; one still on its 1.1
// default -- group.previous's alt+left, group.next's alt+right, and in the
// same file turn.background's alt+b: the prompt's word motion -- takes the
// 1.2 default. Each change is a
// note, and so is a key this step set that another action in the file also
// holds, or that is word motion.
//
// And the plugins 1.2 renamed or reshaped: the bundled session-titler is
// auto-naming (plugins.d/session-titler.json renamed -- refused when
// auto-naming.json exists too -- and its plugins.json entry moved with
// `enabled` kept);
// plugins.d/memory.json's writes_prompt goes, the answer it gave memory_save
// and memory_forget kept as their "permissions"; and a client plugin's
// client-plugins.d/<module stem>.json is renamed for the plugin's name
// (MigrationHost::bundled_client_plugin_dir), never over an existing file.
//
// And presets' one plugins map (preset_plugins_migration.hpp): a preset's
// `tools:`, `plugins:` list, `tool_config:` and `tool_sources:` become one
// `plugins:` entry per plugin, edited in the text so comments survive; a
// project's presets are reported.
//
// And, last, a preset frontmatter key starting with "//" (a comment in a JSON
// file, an error in the YAML): each one, in the config dir's presets and the
// project's, is reported, never rewritten.

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minimal/tools/permission_model.hpp"

namespace minimal::startup {

struct MigrationReport {
    // Files rewritten or renamed (or, under dry_run, that would be), by
    // their new path, with their new contents: every change but
    // permissions.json's retirement, which only a clean run with one does.
    // The install's dry run reads this list to decide whether to migrate.
    std::vector<std::pair<std::filesystem::path, std::string>> files;
    // What was carried over differently or not at all, what was renamed or
    // moved, and what is left to do by hand (a project's files among it).
    // Not a change by itself: the install's trigger reads `files`.
    std::vector<std::string> notes;
    // Files that could not be migrated; they are left untouched.
    std::vector<std::string> errors;
};

// What the server knows beyond the config dir.
struct MigrationHost {
    // False when no plugin loaded: the permission migration, which carries
    // each rule onto the plugin that now governs it, is skipped (said in a
    // note) and every conversion that needs no plugin still runs.
    bool plugins_loaded = true;
    // The bundled client plugins (BundledClientPluginDir): a
    // client-plugins.d/<module stem>.json named for one of their modules is
    // renamed to its plugin's name. Empty: not looked for.
    std::filesystem::path bundled_client_plugin_dir{};
    // The loaded plugins' tools (plugin -> tool names), for placing a
    // preset's `tools:` names on their plugins' entries. Empty: the bundled
    // plugins' tools as they were when presets moved to one plugins map.
    std::map<std::string, std::vector<std::string>> tools_by_plugin{};
};

// Migrates `config_dir` in place. Every rewritten file is first copied to
// `<file>.pre-migrate`; permissions.json is renamed to
// permissions.json.pre-migrate; a client settings file named for its module
// is renamed for its plugin (MigrationHost). Without plugins
// (MigrationHost::plugins_loaded false) the permission half is skipped. `models` must hold every plugin's spec and
// model (the server's, after plugin load). `dry_run`: write nothing.
// `project_root` (empty: none) is only read, for the report.
MigrationReport MigrateConfig(const std::filesystem::path& config_dir,
                              const tools::PermissionModelRegistry& models, bool dry_run,
                              const std::filesystem::path& project_root = {},
                              const MigrationHost& host = {});

// The tools a 1.2 split turned the tool `name` into -- itself among them when
// the split kept the name (grep: grep, grep_files) -- and empty when `name`
// was not split. What the migration writes for it, and what the startup check
// names for a preset it did not rewrite.
std::vector<std::string> SplitToolSuccessors(std::string_view name);

}  // namespace minimal::startup
