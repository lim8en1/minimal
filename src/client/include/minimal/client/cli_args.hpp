#pragma once

// `minimal`'s command line, parsed as a value.
//
// Separated from main() because argv handling is exactly the kind of code that
// is never exercised until a user types something slightly unusual -- and when
// it went wrong here it went wrong SILENTLY: `-p` took whatever token came next
// even when that token was another flag, and unrecognised arguments were dropped
// without a word. `minimal -p --server unix:///x "do the thing"` therefore sent
// the model the prompt "--server", ignored the target, ignored the real prompt,
// and reported that it could not reach the default socket. Every part of that is
// individually plausible, which is what made it take a while to see.
//
// Two rules follow, and they are the whole design:
//   1. A value-taking flag never accepts a flag-shaped value. Use --flag=value
//      when the value legitimately starts with a dash.
//   2. Anything unrecognised is an error. Silence is what let rule 1 hide.

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/client/command_line.hpp"

namespace minimal::client {


struct HeadlessOptions {
    std::string prompt;
    // `-p -`: the prompt is stdin, read to EOF when the run starts (parsing
    // stays pure). `--print=-` is the literal text "-", the '=' form's usual
    // "this really is text" meaning.
    bool prompt_from_stdin = false;
    // `--prompt-file PATH`: the prompt is the file's content, read when the
    // run starts, verbatim as `-p -` reads stdin. Absolute: resolved at parse,
    // against where minimal started (as --server is), not --workdir.
    std::string prompt_file;
    std::string server;  // already a gRPC target; empty means the default socket
    std::string agent_preset;
    // "<provider>/<model>", validated at parse so a typo fails before a server
    // is contacted. Empty means the preset's own model.
    std::string model;
    // Set when the prompt was a /-command rather than text.
    std::optional<CommandInvocationText> command;
    // Non-empty means resume this stored session instead of creating a new one.
    // Mutually exclusive with agent_preset: the stored session keeps its preset.
    std::string resume_session_id;
    // Signal subscriptions for the session, comma-separated selectors
    // ("ci/build.completed", "reminder", "sessions"). Validated server-side at
    // session start; works on resume too (subscriptions never persist).
    std::vector<std::string> signals;
    // --max-steps: ceiling on rounds per turn, replacing the preset's `steps`
    // (the flag takes N >= 1; 0 = not given, the preset's stands). Sent on
    // create and resume alike.
    int max_steps = 0;
    // --plugin-option PLUGIN.KEY=VALUE, gathered per plugin: plugin name ->
    // a JSON object as text, sent as CreateSessionRequest.plugin_options.
    std::map<std::string, std::string> plugin_options;
    bool jsonl = false;
    // --output-format result: stdout carries ONLY the turn's structured result
    // (TurnCompletedEvent.result_json) and a newline; a turn without one exits
    // kNoResult. Diagnostics go to stderr.
    bool result_only = false;
    // --output-format json: a machine-readable listing, valid only alongside
    // --list-sessions (a turn's output formats stay text|jsonl).
    bool list_json = false;
    // --list-sessions: list every project's sessions, not just the cwd's.
    bool all_dirs = false;
    bool bypass = false;
    // When nothing is listening on a unix-socket target, the client starts one
    // (see server_spawn.hpp). --no-autospawn restores the old "cannot reach"
    // error; a non-unix target never spawns regardless.
    bool autospawn = true;
    // Connect to a server of a different build instead of refusing (see
    // CheckServerBuild). The diagnostic still prints.
    bool allow_version_mismatch = false;
};

struct ParsedArgs {
    enum class Action { Tui, Headless, ListSessions, Usage, Version, Error };

    Action action = Action::Tui;
    HeadlessOptions headless;
    // --workdir: the directory to run in, as if minimal had been started
    // there -- the new session's project root (AGENTS.md and its trust,
    // .minimal/, the commands listed, where --list-sessions looks). For a
    // caller that cannot cd first (an agent's tool call). Tilde-expanded, not
    // yet checked: main changes into it before anything else runs. Other
    // relative paths on the command line (--server, --prompt-file) stay
    // relative to where minimal was started. Empty: the current directory.
    std::string workdir;
    // Set when action == Error. Already formatted for stderr, possibly several
    // lines: the second line is usually the fix, which is the part that was
    // missing when this silently did the wrong thing.
    std::string error;
};

ParsedArgs ParseArgs(int argc, const char* const* argv);


// A --server value to a gRPC target.
//
// Accepts a bare filesystem path, because `minimal-server --listen` takes one
// and having the two halves of the same pair disagree is a trap: --listen
// /tmp/x.sock pairs with --server unix:///tmp/x.sock, and getting it wrong
// produced a gRPC resolver error naming neither flag. A value that already has a
// scheme, or that looks like host:port, is passed through untouched.
std::string ResolveServerTarget(std::string_view value);

// The default endpoint when --server is absent: <data dir>/server.sock. Matches
// common::DefaultSocketPath() and rpc::SocketTarget() on the server side.
std::string DefaultServerTarget();


std::string UsageText();

}  // namespace minimal::client
