#pragma once

// `minimal`'s command line, parsed as a value.
//
// Separated from main() because argv handling is exactly the kind of code that
// is never exercised until a user types something slightly unusual -- and when
// it went wrong here it went wrong SILENTLY: the prompt flag took whatever
// token came next even when that token was another flag, and unrecognised
// arguments were dropped without a word. A prompt flag given before
// `--server unix:///x "do the thing"` therefore sent the model the prompt
// "--server", ignored the target, ignored the real prompt, and reported that
// it could not reach the default socket. Every part of that is individually
// plausible, which is what made it take a while to see.
//
// Two rules follow, and they are the whole design:
//   1. A value-taking flag never accepts a flag-shaped value. Use --flag=value
//      when the value legitimately starts with a dash.
//   2. Anything unrecognised is an error. Silence is what let rule 1 hide.
//
// The line is split by mode: `minimal` is the TUI, `minimal run PROMPT` one
// headless run, and the flags that only shape a run belong to `run` -- given
// to the TUI, each is refused by name rather than ignored. The flags both
// take (--server, --workdir, --agent, ...) go before the mode word or after.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/client/command_line.hpp"

namespace minimal::client {


struct HeadlessOptions {
    std::string prompt;
    // `minimal run -`: the prompt is stdin, read to EOF when the run starts
    // (parsing stays pure). `minimal run -- -` is the literal text "-": after
    // `--` the prompt is text, whatever it starts with.
    bool prompt_from_stdin = false;
    // `--prompt-file PATH`: the prompt is the file's content, read when the
    // run starts, verbatim as `minimal run -` reads stdin. Absolute: resolved at parse,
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
    // With agent_preset or model, `minimal run` switches the resumed session
    // first; the TUI refuses the pair.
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
    // Session management (`minimal run` only). The launch link: --parent names
    // the launching session; with neither --parent nor --no-parent, the
    // MINIMAL_SESSION_ID a session's process was started with is used (when
    // it names a session on THIS server -- otherwise dropped with a notice).
    std::string parent_session_id;
    bool no_parent = false;
    // --group: "new:<name>[@<path>]", "<name>", "<name>@<path>" or a ULID;
    // paths already resolved (tilde, symlinks, relative to where minimal
    // started). Overrides MINIMAL_GROUP_ID. Allowed with --resume: the
    // session's own group is a no-op, a session in no group joins it (its
    // class follows the group's only when it was the origin default), any
    // other group is refused.
    std::string group;
    // --retention CLASS: a retention class name; creation only.
    std::string retention_class;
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
    enum class Action { Tui, Headless, Usage, Version, Error };

    Action action = Action::Tui;
    HeadlessOptions headless;
    // The line names `minimal run` (its first positional is `run`): its
    // --help, and the usage printed after its errors -- even one ahead of
    // the word -- are run's (RunUsageText), not the overview.
    bool run = false;
    // --workdir: the directory to run in, as if minimal had been started
    // there -- the new session's project root (AGENTS.md and its trust,
    // .minimal/, the commands listed). For a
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

// A subcommand's command line (`minimal sessions|group|watch|plugin|status-bar
// ...`): the subcommand's name and everything for it. The ones that dial a
// server, sessions, group and watch, take their common flags -- --server
// TARGET and --no-autospawn, and for watch --allow-version-mismatch (sessions
// and group refuse that one as their own unknown flag) -- before the name as
// after it (`minimal --no-autospawn sessions list`); those land right behind
// the subcommand's own command word (watch, which has none: first), so one
// repeated after it still wins. nullopt when argv names no subcommand: the TUI's line and
// `minimal run`'s, both ParseArgs'.
struct SubcommandLine {
    std::string name;
    std::vector<std::string> args;
};
std::optional<SubcommandLine> FindSubcommand(int argc, const char* const* argv);


// A --server value to a gRPC target.
//
// Accepts a bare filesystem path, because `minimal-server --listen` takes one
// and having the two halves of the same pair disagree is a trap: --listen
// /tmp/x.sock pairs with --server unix:///tmp/x.sock, and getting it wrong
// produced a gRPC resolver error naming neither flag. A value that already has a
// scheme, or that looks like host:port, is passed through untouched. Throws
// std::runtime_error, with a message for the user, for a bare word: it is
// neither a path nor a target (gRPC would resolve it as DNS).
std::string ResolveServerTarget(std::string_view value);

// The default endpoint when --server is absent: <data dir>/server.sock. Matches
// common::DefaultSocketPath() and rpc::SocketTarget() on the server side.
std::string DefaultServerTarget();


// `minimal --help`: the modes and the flags they share. Each mode's own
// flags are in its help: RunUsageText (`minimal run --help`) and
// WatchUsageText (`minimal watch --help`).
std::string UsageText();
std::string RunUsageText();
std::string WatchUsageText();

// A --group value with its path part made absolute and resolved like
// --workdir ("~", symlinks), relative to the current directory. Names and
// ULIDs pass through. Shared with `minimal group`.
std::string ResolveGroupRefPath(std::string_view value);

// One `PLUGIN.KEY=VALUE` (--plugin-option, on a run or `minimal group
// create|options`) folded into `options`: plugin name -> its JSON object as
// text, the shape CreateSessionRequest.plugin_options takes. VALUE is JSON
// when it parses (5, true, "x", [..]), else the text itself. With `unset`,
// `text` is `PLUGIN.KEY` alone and the key is set to null (`group options
// --unset`: the server removes it). False with `error` set when malformed.
bool AddPluginOption(std::string_view text, std::map<std::string, std::string>& options,
                     std::string& error, bool unset = false);

// "90m", "12h", "30d", "2w" -> seconds (`minimal sessions prune
// --older-than`); nullopt when malformed. The server's retention-class
// syntax, minus "0".
std::optional<std::int64_t> ParseDurationSeconds(std::string_view text);

}  // namespace minimal::client
