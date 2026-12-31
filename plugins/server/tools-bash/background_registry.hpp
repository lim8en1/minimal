#pragma once

// Background bash: tasks whose process OUTLIVES the tool call that started it.
//
// The accounting-and-delivery spine (id minting, per-session records, the
// STARTED-before-watch ordering, event emission, result injection, the
// terminal-state-stored-LAST quiescence guarantee, and the containment
// wrapper around the detached watcher) is the SHARED sidecar TaskRegistry,
// which any non-blocking tool uses. What remains here is bash's own watcher
// body: drain the merged output (capped, streamed live), discard the state
// channel, reap, classify, and report.
//
// CANCELLATION SEMANTICS, deliberately asymmetric (now enforced by the shared
// registry's contract):
//   - CancelTurn does NOT touch a background task. Outliving the turn that
//     started it is the mode's entire purpose, and the watcher therefore
//     holds NO turn CancelToken.
//   - Session TERMINATION does. The watcher polls ToolContext::session_lifetime,
//     which expires with the session, and killpg + reaps on expiry. There is
//     no synchronous kill hook at teardown -- SessionObserver::OnSessionEnded
//     is dispatched fire-and-forget -- so the expiry poll (one atomic load per
//     100 ms slice) is the mechanism, and a killed task can lag termination by
//     at most one slice. The same accepted asymmetry as the killpg window.
//   - Server process exit is covered by the process-global pgid sweep in the
//     sidecar core (an atexit handler), since detached watchers die with the
//     process and their setsid'd children would otherwise be orphaned.

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "minimal/sidecar/task_registry.hpp"
#include "minimal/tools/tool_output_spill.hpp"

#include "bash_process.hpp"
#include "bash_session_state.hpp"
#include "bash_settings.hpp"

namespace minimal::tools_bash {

class BackgroundTaskRegistry {
public:
    // The lifetime-safe handles a watcher needs (sidecar's, verbatim: the
    // fields and their lifetime guarantees are the shared contract).
    using WatchHandles = minimal::sidecar::TaskRegistry::WatchHandles;

    struct StartedTask {
        std::string id;
        int pid = 0;
    };

    // Launches the process and detaches its watcher. nullopt (with *error set)
    // on refusal: the per-session task limit, or a spawn failure. Runs on the
    // session worker (it is a tool call); the fork is the same machinery the
    // synchronous path uses. `spill` receives the whole output once it passes
    // max_output_bytes, as for a foreground command (opened only then, so on
    // a refusal it is destroyed unopened).
    std::optional<StartedTask> Start(const std::string& session_id, const std::string& command,
                                     const SessionShellState& state, const BashSettings& settings,
                                     std::int64_t timeout_ms, WatchHandles handles,
                                     tools::ToolOutputSpill spill, std::string* error);

    // A FOREGROUND command the operator moved to the background (ctrl+alt+b): the
    // process is already running, handed back by a DrainAndReap handoff, and
    // its watcher takes over from here under `timeout_ms`. On refusal (the
    // task limit, or no watcher thread) nullopt with *error set and
    // `launched` left untouched -- never killed: the caller resumes waiting
    // on it in the foreground.
    //
    // `spill`: as for Start, but it gets only the output from here on, and
    // opening it truncates whatever file it names -- so it must name a file
    // no earlier spill of this tool_use_id uses (ToolOutputSpill::For(ctx)
    // is the foreground part's, which the call's result may already name).
    // The task's result says the file starts at the move.
    std::optional<StartedTask> Adopt(const std::string& session_id, const std::string& command,
                                     minimal::sidecar::Launched& launched,
                                     const BashSettings& settings, std::int64_t timeout_ms,
                                     WatchHandles handles, tools::ToolOutputSpill spill,
                                     std::string* error);

    struct TaskInfo {
        std::string id, command;
        int pid = 0;
        minimal::tools::BackgroundTaskEvent::State state =
            minimal::tools::BackgroundTaskEvent::State::kStarted;
        std::int64_t elapsed_ms = 0;
    };

    // Every task this session started, running ones first, finished ones
    // retained (sidecar TaskRegistry::List). The operator's listing is the
    // tasks plugin's, built from task events.
    std::vector<TaskInfo> List(const std::string& session_id);

    std::size_t CountRunning(const std::string& session_id);

    // Session teardown (BashSessionObserver::OnSessionEnded). Dropping the
    // records is safe while watchers still run: they hold their own
    // shared_ptrs and write only to those.
    void EraseSession(const std::string& session_id);

    // Shutdown, once every session has ended: waits for the watchers to wind
    // down (sidecar TaskRegistry::WaitForWatchers); true if none is left.
    bool WaitForWatchers(std::chrono::milliseconds bound);

private:
    // Start and Adopt's shared tail: register the task and hand the process
    // to its watcher. `give_back` = a refusal must not kill the process (it
    // stays in *box for the caller); otherwise refusal kills it, as a task
    // that never started must not leave a live group behind. `spill` is moved
    // into the watcher (Start's and Adopt's contract) and destroyed unopened
    // if the body never runs.
    std::optional<StartedTask> Watch(const std::string& session_id, const std::string& command,
                                     std::shared_ptr<minimal::sidecar::Launched> box,
                                     const BashSettings& settings, std::int64_t timeout_ms,
                                     WatchHandles handles, tools::ToolOutputSpill spill,
                                     bool give_back, std::string* error);

    minimal::sidecar::TaskRegistry registry_;
};

}  // namespace minimal::tools_bash
