// commands-md -- markdown-defined /-commands, as one plugin.
//
// Discovery: the global config dir's commands/ plus the project's
// .minimal/commands/. The nearest directory wins a stem collision -- the same
// nearest-first rule project-local agents and skills follow.
//
// An edited command file runs its new text at its next invocation (the
// command re-reads a file whose stamp moved); minimal_plugin_register_reloadables
// reports edits, broken files, and files a restart would add or drop.
//
// TWO SEPARATE HOOKS, because they run at two different times against two
// different registries:
//   * minimal_plugin_register_commands -- the GLOBAL config dir only, once at
//     startup, into the process-wide CommandRegistry. There is no project
//     root yet at startup (commands register before any session exists), so
//     this hook cannot see one -- which is exactly why project-local
//     discovery used to be anchored on the SERVER PROCESS's own cwd instead,
//     a workaround that broke entirely under the client's normal auto-spawn
//     path (server_spawn.cpp chdir()s to "/" before exec).
//   * minimal_plugin_register_project_commands -- the PROJECT's own dirs,
//     called lazily per project root (ProjectCommandSource), into a FRESH
//     registry scoped to that root alone -- and called AGAIN when
//     minimal_plugin_project_commands_fingerprint (the dirs' and files'
//     mtimes) changes, so editing a project command needs no restart. Never shares a registry with the
//     global hook: a project command may shadow a global PROMPT SHORTHAND of
//     the same name for sessions rooted there, never a harness/LLM command
//     (commands::ProjectMayShadow, applied at lookup).
//
// Template logic is deliberately ALL here, plugin-local (consumer-first rule):
// the argument split and shell handling promote to a shared
// header only when a second real consumer appears.

#include <algorithm>
#include <filesystem>
#include <string>

#include "commands_md.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/config/project_dirs.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/plugins/plugin_abi.h"

namespace {

// The one global, trusted discovery dir -- the operator's own config, not
// working-tree-supplied content. Registered once, at startup.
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

// The global commands registered at startup, which the registry owns for
// the process's life: what the reloadable refresh re-reads.
std::vector<const minimal::commands::Command*>& GlobalCommands() {
    static std::vector<const minimal::commands::Command*> commands;
    return commands;
}

void LoadInto(minimal::commands::CommandRegistry& registry,
             const std::vector<minimal::commands_md::CommandDir>& dirs,
             std::vector<const minimal::commands::Command*>* loaded = nullptr) {
    std::vector<const minimal::commands::Command*> offered;
    for (auto& command : minimal::commands_md::LoadCommands(dirs)) {
        offered.push_back(command.get());
        registry.Register(std::move(command));
    }
    if (loaded == nullptr) return;
    // Only what the registry kept: one it refused (a duplicate name) is
    // destroyed by Register, and the refresh must not reach it.
    for (const auto& entry : registry.All()) {
        if (std::find(offered.begin(), offered.end(), entry.command) != offered.end()) {
            loaded->push_back(entry.command);
        }
    }
}

}  // namespace

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("commands-md")

void minimal_plugin_register_commands(
    minimal::commands::CommandRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    LoadInto(registry, GlobalCommandDirs(), &GlobalCommands());
}

// An edited global command runs its new text at its next invocation on its
// own; the refresh says so at /reload, and names the files a restart would
// add or drop. Project commands need none: their per-root registry is
// rebuilt on the fingerprint below.
void minimal_plugin_register_reloadables(minimal::agent::ReloadRegistry& registry,
                                         const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("commands", [](const minimal::agent::ReloadScope&) {
        return minimal::commands_md::ReloadCommands(GlobalCommands(), GlobalCommandDirs());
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
