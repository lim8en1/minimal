#pragma once

// Private to the `minimal` executable: what its three entry points share --
// main (app.cpp), the headless `minimal run` and `minimal watch` paths
// (headless.cpp), `minimal sessions|group` (sessions_command.cpp) and the TUI
// (tui_app.cpp). app.cpp used to be all three in one 2,300-line file.

#include <memory>
#include <string>
#include <vector>

#include "minimal/client/cli_args.hpp"
#include "minimal/client/session_client.hpp"

namespace minimal::client::app {

// Exit codes are part of the interface: a script piping `minimal run` needs to
// distinguish "the model finished" from "it was cut off" from "the call failed".
enum ExitCode {
    kOk = 0,
    kRefused = 1,     // `minimal plugin call|subscribe`: the plugin turned the call
                      // down -- `minimal plugin`'s code for a refused operation
    kTruncated = 2,   // max_tokens / stop_sequence: output is incomplete
    kModelError = 3,  // an ErrorEvent reached us
    kCancelled = 4,
    kPaused = 5,      // the session was paused mid-turn (unreachable from `minimal run`,
                      // which never sends SetPausedEvent -- mapped so a future
                      // caller cannot mistake suspension for success)
    kNoResult = 6,    // --output-format result: the turn ended without a
                      // structured result (TurnCompletedEvent.result_json)
    kFailed = 7,      // the model reported the task failed
                      // (TurnCompletedEvent.result_failure: a node's
                      // report_failure); the reason goes to stderr
    kGuarded = 8,     // a plugin stopped the turn (STOP_REASON_GUARDED): a
                      // round gate such as a budget, or a stream guard that
                      // cut a looping response off; the reason goes to stderr
    kUsage = 64,
    kRejected = 65,   // EX_DATAERR: the prompt was vetoed (STOP_REASON_REJECTED)
                      // -- a hook, or a turn gate such as a node input contract
    kUnavailable = 69,  // no server, or it refused the session
    kInternalError = 70,  // EX_SOFTWARE: an exception escaped somewhere it shouldn't have
    kOutputLost = 74,     // EX_IOERR: stdout refused a write (closed, full, a reader gone),
                          // so the caller did not get the output; outranks every code
                          // above, which describe output it never saw
};

// The common case for OpenTab: a brand-new session rooted at the cwd, no
// resume, no explicit preset/name. Callers that need those (the startup
// resume path) build CreateOptions by hand instead.
SessionClient::CreateOptions DefaultCreateOptions();

// Every entry point's connect: auto-spawn (if allowed) BEFORE any client
// channel exists -- the probe channel EnsureServerRunning creates holds the
// process's only sockets at that moment, so a forked server inherits nothing
// to hold open -- then dial and wait up to 5 s, hold the server for the
// client's lifetime (SessionClient::HoldServer), then refuse a server of a
// different build (CheckServerBuild) unless allow_version_mismatch. Null
// after printing the one shared diagnostic.
std::shared_ptr<SessionClient> ConnectOrReport(const std::string& target, bool autospawn,
                                               bool allow_version_mismatch);

// `minimal plugin call|subscribe ...` (plugin_rpc_command.cpp): `args` is
// everything after "plugin". The rest of `minimal plugin` is configuration
// (RunPluginCommand).
bool IsPluginRpcCommand(const std::vector<std::string>& args);
int RunPluginRpcCommand(const std::vector<std::string>& args);

int RunHeadless(const HeadlessOptions& options);
// `minimal watch SESSION_ID ...` (headless.cpp): follows a live session as an
// observer. `args` is everything after "watch".
int RunWatch(const std::vector<std::string>& args);
// `minimal sessions ...` / `minimal group ...` (sessions_command.cpp):
// `args` is everything after the subcommand word.
int RunSessionsCommand(const std::vector<std::string>& args);
int RunGroupCommand(const std::vector<std::string>& args);
int RunTui(const ParsedArgs& args);

}  // namespace minimal::client::app
