#pragma once

// commands-md -- markdown-defined /-commands, as one plugin.
//
// Every commands/*.md file becomes a PromptShorthandCommand: the file stem is
// the command name, the frontmatter declares parameters and data sources, and
// the body is an INERT template (common/template.hpp). The design rule that
// bounds the whole feature: the body never executes anything.
// All execution lives in declared `sources`, evaluated in declaration order,
// flat and independent; the body renders already-evaluated values, and
// inserted values are never re-evaluated.

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/reload_registry.hpp"
#include "minimal/commands/command.hpp"
#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/common/template.hpp"
#include "policy.hpp"

namespace minimal::commands_md {

// What a source's stdout is: raw text, or JSON, whose parsed value the body
// and a later source's `run:` entries read as `output.<name>`. Either way
// `<name>` is the text.
enum class SourceOutput { kText, kJson };

// output_cap behavior: pause and ask the operator (with a token estimate,
// policy.hpp's kBytesPerToken), or fail outright. Truncation is
// deliberately absent -- half a prompt costs the same as a whole one and does
// half the job.
enum class CapAction { Confirm, Fail };

// Where a template's text starts in its command file, for an error's
// file:line:col.
struct TextPosition {
    std::size_t line = 1;
    std::size_t column = 1;
    // The text is the file's bytes from there (a body; a `run:` entry on one
    // line with no YAML escape before its end), so a position in the
    // template is one in the file. Else only its start is known: an escape
    // or a folded line moves what follows.
    bool verbatim = true;
};

// One `run:` argv entry: a template, compiled at load, rendered to one
// argument -- or to none, when it renders to exactly "" (Source::argv).
struct ArgvEntry {
    common::Template text;
    TextPosition at;
};

struct Source {
    std::string name;
    // Rendered in order against the arguments and the sources before this
    // one; an entry that renders to exactly "" is left out. No shell ever
    // parses one: execve() gets them as they are.
    std::vector<ArgvEntry> argv;
    SourceOutput output = SourceOutput::kText;
    std::vector<std::string> fields;   // expected JSON fields when kJson
    int timeout_seconds = kDefaultTimeoutSeconds;  // 0 = no deadline
    std::size_t cap_tokens = kDefaultCapTokens;    // output cap, estimated tokens
    CapAction on_exceed = CapAction::Confirm;
};

struct MdCommandSpec {
    std::string name;                // file stem
    std::string summary;             // frontmatter description
    std::vector<std::string> args;   // required, bound to positionals in order
    std::vector<std::string> optional;
    std::vector<Source> sources;
    // The body, compiled at load: a template that does not compile fails
    // the file there, never at first use. nullopt = no body, the sole text
    // source's stdout is the prompt.
    std::optional<common::Template> body;
    TextPosition body_at;               // where the body starts in the file
    std::filesystem::path source_file;  // diagnostics only
    // False for a command file discovered from a PROJECT-LOCAL directory (the
    // session's working tree, walked up to the git root -- see ProjectDirs):
    // that is content the working directory supplied, not something the
    // operator configured, the same distinction agent-preset resolution makes
    // for `permission:`. An untrusted command's sources are disclosed and
    // confirmed before ANY of them runs (MdCommand::Execute) -- a repo-shipped
    // commands/*.md must not execute a generator program silently the first
    // time someone types its name. A GLOBAL-config command (the operator's own
    // config_dir/commands/) stays trusted and runs without that extra prompt,
    // matching every other command in the harness.
    bool trusted = true;
    // PER-TURN overrides (`model:`/`agent:` frontmatter): the turn
    // this command submits runs on the given model and/or agent preset; the
    // session's sticky choices are untouched. The model is kept in raw
    // "<provider>/<model>" form (SplitModelRef-shaped; malformed refs fail
    // the turn at pop with a named error). Empty = unset.
    std::string model;
    std::string agent;
};

// Parses one .md file into a spec. Throws std::runtime_error with the reason on
// any structural problem -- a broken command file must not load as a command
// that fails at invocation with a mystery.
MdCommandSpec ParseCommandFile(const std::filesystem::path& path, bool trusted);

// A template error in a command's body or a `run:` entry, placed in its
// FILE: "path:line:col: message", the template's own line:col counted from
// `at`. Where `at` is not verbatim, "path:L:C: message (at l:c in the
// entry)", L:C the entry's start; an error with no position (the output
// cap) "path:L:C: message" at the entry's start, a body's "path: message".
std::string TemplateErrorText(const std::filesystem::path& file, const TextPosition& at,
                              const common::TemplateError& error);

// Builds the command object over a parsed spec. The command re-reads its
// file whenever the file's stamp (mtime, size) moved since its last read --
// first thing at every invocation, and at RefreshCommand -- so an edit runs
// without a restart; a broken or removed file runs nothing and says why.
std::unique_ptr<commands::Command> MakeCommand(MdCommandSpec spec);

// What a command's file is now, after a re-read if it changed.
struct CommandRefresh {
    bool reread = false;  // this call read an edit, and took it
    bool gone = false;    // the file was removed: the command runs nothing
    std::string error;    // the file does not parse: the command runs nothing
};
// The re-read Execute starts with, for a command MakeCommand built;
// nullopt for any other command.
std::optional<CommandRefresh> RefreshCommand(const commands::Command& command);

// One directory to scan, tagged with whether files found there are trusted
// (the operator's own global config) or not (project-local, working-tree
// supplied). See MdCommandSpec::trusted.
struct CommandDir {
    std::filesystem::path path;
    bool trusted = true;
};

// Loads every *.md under the given directories, nearest dir winning a stem
// collision (project shadows global -- `dirs` must therefore list project
// directories BEFORE the global one). Malformed files are warned and skipped:
// one broken command must not hide the rest from the picker.
//
// No registry-collision veto is needed: the global files go to the plugin's
// replaceable set, which leaves out a name a built-in command holds and
// reports it, and the project hook loads into a fresh per-root registry
// that nothing else shares.
// Whether a project command may shadow a GLOBAL name is decided at lookup
// time instead (commands::ProjectMayShadow).
std::vector<std::unique_ptr<commands::Command>> LoadCommands(const std::vector<CommandDir>& dirs);

// How many commands LoadCommands(dirs) would offer, without reading them: the
// same regular, nearest-wins *.md files, minus untypeable names. So it can
// over-count by the files LoadCommands then fails on -- malformed
// frontmatter, or a file that cannot be read (permissions, over the size
// cap): finding either out means reading it, which the trust prompt must not
// do for content it has not been allowed to load. Never throws.
std::size_t CountCommandFiles(const std::vector<CommandDir>& dirs);

// What LoadCommands(dirs) would read, summarized at stat level: each existing
// dir's mtime (catches a file added, removed or renamed) and each *.md file's
// mtime and size (catches an edit). Never parses; never throws. Backs the
// plugin's minimal_plugin_project_commands_fingerprint hook.
std::string FingerprintCommandDirs(const std::vector<CommandDir>& dirs);

// The files LoadCommands(dirs) would try to load: the regular, nearest-wins
// *.md files with typeable names, by command name. Never parses, never logs.
struct CommandFileRef {
    std::string name;
    std::filesystem::path path;
    bool trusted = true;
};
std::vector<CommandFileRef> CommandFiles(const std::vector<CommandDir>& dirs);

// The global commands/ directory's commands, kept in the plugin's
// replaceable set (commands::ReplaceableCommands). Refresh rescans `dirs`
// into the set when their fingerprint (FingerprintCommandDirs) moved since
// the last rescan: at registration, and from the reloadable at each session
// start and /reload -- never at a lookup. A command running from the old set
// finishes; an edited file still runs its new text at its next use without
// a rescan (RefreshCommand). Refreshes are serialized; any thread.
class GlobalCommandSet {
public:
    GlobalCommandSet(commands::ReplaceableCommands& set, std::vector<CommandDir> dirs);

    // What the rescan changed ("/ship added", "/old removed", "/edit
    // re-read") and what it could not load: a broken file, a name a built-in
    // command holds. An unchanged fingerprint repeats the last rescan's
    // problems, which stand until fixed, and changes nothing.
    agent::ReloadReport Refresh();

private:
    commands::ReplaceableCommands& set_;
    const std::vector<CommandDir> dirs_;
    std::mutex mu_;
    bool scanned_ = false;
    std::string fingerprint_;                   // under mu_
    std::map<std::string, std::string> stamps_;  // name -> its file's stamp, under mu_
    std::vector<std::string> problems_;         // under mu_
};

}  // namespace minimal::commands_md
