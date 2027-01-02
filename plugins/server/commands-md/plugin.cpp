// commands-md -- markdown-defined /-commands, as one plugin.
//
// Discovery: the global config dir's commands/ plus the project's
// .minimal/commands/. The nearest directory wins a stem collision -- the same
// nearest-first rule project-local agents and skills follow.
//
// An edited command file runs its new text at its next invocation (the
// command re-reads a file whose stamp moved).
//
// TWO SEPARATE HOOKS, because they run at two different times against two
// different registries:
//   * minimal_plugin_register_replaceable_commands -- the GLOBAL config dir
//     only, into this plugin's replaceable set, filled at startup and
//     rescanned by minimal_plugin_register_reloadables' `commands` refresh
//     (each session start and /reload) when the directory's fingerprint
//     moved: a file added or removed needs no restart. There is no project
//     root at startup (commands register before any session exists), so
//     this hook cannot see one -- which is exactly why project-local
//     discovery used to be anchored on the SERVER PROCESS's own cwd instead,
//     a workaround that broke entirely under the client's normal auto-spawn
//     path (server_spawn.cpp chdir()s to "/" before exec). A global file
//     named like a built-in command is left out, with a startup warning.
//   * minimal_plugin_register_project_commands -- the PROJECT's own dirs,
//     called lazily per project root (ProjectCommandSource), into a FRESH
//     registry scoped to that root alone -- and called AGAIN when
//     minimal_plugin_project_commands_fingerprint (the dirs' and files'
//     mtimes) changes, so editing a project command needs no restart. Never shares a registry with the
//     global hook: a project command may shadow a global PROMPT SHORTHAND of
//     the same name for sessions rooted there, never a harness/LLM command
//     (commands::ProjectMayShadow, applied at lookup).
//
// What binds the arguments and runs a source is plugin-local (consumer-first
// rule): it promotes to a shared header only when a second real consumer
// appears. The templates are the SDK's (common/template.hpp).

#include <filesystem>
#include <memory>
#include <string>

#include "commands_md.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/config/project_dirs.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/plugins/plugin_abi.h"

namespace {

// The one global, trusted discovery dir -- the operator's own config, not
// working-tree-supplied content. Rescanned when it changed.
std::vector<minimal::commands_md::CommandDir> GlobalCommandDirs() {
    return {{minimal::common::ConfigDir() / "commands", /*trusted=*/true}};
}

// Project-local command directories for ONE root, nearest first, bounded the
// same way the agents/skills walk is: `project_root` and its ancestors up to
// the git root. Reused here through config::ProjectDirs so the three
// discovery surfaces cannot disagree about what "the project" is. Each is
// untrusted (see MdCommandSpec::trusted): working-tree-supplied content a
// command file there did not ask the operator to trust.
std::vector<minimal::commands_md::CommandDir> ProjectCommandDirs(
    const std::filesystem::path& project_root) {
    std::vector<minimal::commands_md::CommandDir> dirs;
    if (project_root.empty()) return dirs;
    const minimal::config::ProjectDirs project(project_root);
    for (const auto& dir : project.dirs()) {
        dirs.push_back({minimal::common::ProjectLocalDir(dir) / "commands", /*trusted=*/false});
    }
    return dirs;
}

// The global commands' set, opened at registration. Process lifetime, like
// the plugin handle and the registry that owns the set.
std::unique_ptr<minimal::commands_md::GlobalCommandSet>& GlobalCommands() {
    static std::unique_ptr<minimal::commands_md::GlobalCommandSet> commands;
    return commands;
}

void LoadInto(minimal::commands::CommandRegistry& registry,
              const std::vector<minimal::commands_md::CommandDir>& dirs) {
    for (auto& command : minimal::commands_md::LoadCommands(dirs)) {
        registry.Register(std::move(command));
    }
}

}  // namespace

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("commands-md")

void minimal_plugin_register_replaceable_commands(
    minimal::commands::ReplaceableCommands& set,
    const minimal::plugins::PluginRegistrationContext&) {
    GlobalCommands() =
        std::make_unique<minimal::commands_md::GlobalCommandSet>(set, GlobalCommandDirs());
    // A broken file was logged by the load; a name a built-in holds is the
    // startup check's warning.
    (void)GlobalCommands()->Refresh();
}

// The global commands rescanned -- added, removed, edited -- when their
// directory changed, at each session start and /reload. Project commands
// need none: their per-root registry is rebuilt on the fingerprint below.
void minimal_plugin_register_reloadables(minimal::agent::ReloadRegistry& registry,
                                         const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("commands", [](const minimal::agent::ReloadScope&) {
        if (!GlobalCommands()) return minimal::agent::ReloadReport{};
        return GlobalCommands()->Refresh();
    });
}

void minimal_plugin_register_project_commands(
    minimal::commands::CommandRegistry& registry, const std::filesystem::path& project_root,
    const minimal::plugins::PluginRegistrationContext&) {
    LoadInto(registry, ProjectCommandDirs(project_root));
}

void minimal_plugin_describe_project_content(
    const std::filesystem::path& project_root,
    std::vector<minimal::config::ProjectContentCount>& out) {
    // What a /trust-directory grant would enable, counted by LoadCommands'
    // own rules: a raw *.md count claimed dotfiles, directories and shadowed
    // stems too.
    const std::size_t count =
        minimal::commands_md::CountCommandFiles(ProjectCommandDirs(project_root));
    out.push_back({"command", "commands", count});
}

void minimal_plugin_project_commands_fingerprint(const std::filesystem::path& project_root,
                                                 std::string& out) {
    try {
        out = minimal::commands_md::FingerprintCommandDirs(ProjectCommandDirs(project_root));
    } catch (...) {
        out.clear();   // the ABI forbids throwing; an unreadable dir reads as "no commands"
    }
}

}  // extern "C"
