#include "background_registry.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <utility>

#include "minimal/sidecar/drain.hpp"

namespace minimal::tools_bash {
namespace {

using minimal::sidecar::PipeSink;
using minimal::sidecar::TaskRegistry;
using tools::BackgroundTaskEvent;

// The watcher body. Runs detached under the shared registry's containment
// wrapper; owns its state through the registry's shared TaskState and owned
// copies of the launch handles, so a session dying underneath it is a handled
// condition, never a dangle.
//
// Lifecycle: drain stdout+stderr (capped; streamed live) and DISCARD the state
// channel (a background task's final cwd/env is stale by the time it reports;
// adopting it would stomp what foreground calls set up in between -- but the
// channel must still be drained, or a child blocked writing a full pipe never
// reaches its own exit), reap, classify, stage the result, emit the lifecycle
// event -- the last two through TaskRegistry::Finish, so the ordering is the
// shared one.
void WatchBackgroundTask(TaskRegistry::TaskState& task,
                         minimal::sidecar::Launched launched, const BashSettings& settings,
                         std::int64_t timeout_ms, const TaskRegistry::WatchHandles& handles,
                         tools::ToolOutputSpill& spill, bool adopted, std::atomic<bool>& reaped) {
    common::Logger& logger = handles.logger ? *handles.logger : common::DefaultLogger();

    std::vector<PipeSink> sinks(2);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = settings.max_output_bytes;
    // Live channel to the operator, keyed to the original tool_use_id; lossy
    // by design, the capped record lives in the sink.
    sinks[0].emit = handles.emit_output;
    // Past the cap the whole stream goes to a project-local file, exactly as
    // for a foreground command: the capped record alone would leave the
    // model no way to see the middle of a long build log.
    sinks[0].spill = [&spill](std::string_view chunk) { spill.Append(chunk); };
    sinks[1].mode = PipeSink::Mode::kDiscard;
    // Same exemption as the synchronous path (bash_tool.cpp): the state
    // channel is internal bookkeeping a daemon inherits by accident, never
    // evidence that the task's OWN stdio was left un-redirected.
    sinks[1].detect_detached_grandchild = false;

    minimal::sidecar::DrainOptions options;
    options.timeout_ms = timeout_ms;

    // Fail fast when a grandchild holds the output pipe after the shell exits
    // (the `nohup cmd &` trap): idle-after-reap ends the run in ~2 s with the
    // teaching note appended to the injected result, turning a would-be 600 s
    // "timed out" into a prompt completion-with-note.
    options.idle_after_reap_ms = kIdleAfterReap.count();

    // session_lifetime is the ONLY stop source (no turn CancelToken is held).
    // DrainAndReap has reaped (or given up on) the shell and forgotten its
    // pgid when it returns -- and when it throws: a throwing emit or spill
    // sink unwinds through its own kill+reap+forget. Either way the pid may
    // be recycled from here, so the containment cleanup must not kill it.
    minimal::sidecar::DrainOutcome outcome;
    try {
        outcome = minimal::sidecar::DrainAndReap(
            std::move(launched), std::move(sinks), options,
            [&] { return TaskRegistry::SessionGone(handles); });
    } catch (...) {
        reaped.store(true, std::memory_order_release);
        throw;
    }
    reaped.store(true, std::memory_order_release);

    // Classification. Session death wins over the deadline (the drain loop
    // checks it first too): "the session ended" is the more useful report for
    // the one case where nobody is listening to the other.
    auto exit = BackgroundTaskEvent::State::kStarted;  // kStarted == still running
    if (outcome.cancelled) {
        exit = BackgroundTaskEvent::State::kKilled;
    } else if (outcome.timed_out) {
        exit = BackgroundTaskEvent::State::kTimedOut;
    } else if (outcome.io_error) {
        exit = BackgroundTaskEvent::State::kFailed;
    } else if (outcome.reap_error) {
        // ECHILD: the pid was reaped out from under us; the status is
        // meaningless and must not read as a clean exit.
        exit = BackgroundTaskEvent::State::kFailed;
    } else if (WIFSIGNALED(outcome.wait_status)) {
        exit = BackgroundTaskEvent::State::kFailed;
    } else {
        const int code =
            WIFEXITED(outcome.wait_status) ? WEXITSTATUS(outcome.wait_status) : -1;
        exit = code == 0 ? BackgroundTaskEvent::State::kCompleted
                         : BackgroundTaskEvent::State::kFailed;
    }

    const auto duration_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - task.started_at)
            .count();
    switch (exit) {
        case BackgroundTaskEvent::State::kCompleted:
            logger.info("bash[{}] background {} ok: '{}' ({} ms)", task.session_id, task.id,
                        task.label, duration_ms);
            break;
        case BackgroundTaskEvent::State::kKilled:
            logger.warn("bash[{}] background {}: session ended; '{}' killed ({} ms)",
                        task.session_id, task.id, task.label, duration_ms);
            break;
        default:
            logger.warn("bash[{}] background {} ended (state {}{}{}): '{}' ({} ms)",
                        task.session_id, task.id, static_cast<int>(exit),
                        outcome.io_error ? "; reading output: " : "",
                        outcome.io_error ? outcome.io_error_message : std::string(), task.label,
                        duration_ms);
            break;
    }

    std::string output = outcome.sinks[0].text;
    if (outcome.sinks[0].total > static_cast<std::size_t>(settings.max_output_bytes)) {
        spill.Finish();
        output += "\n" + spill.Note(static_cast<std::size_t>(settings.max_output_bytes),
                                    outcome.sinks[0].total);
        // A ctrl+alt+b-moved command: its own file, so "the full output" there is
        // only this part's -- the call's result had the rest, and names its
        // own file if that part was cut.
        if (adopted && spill.ok()) {
            output += "\n[the saved file starts where the command moved to the background; what it "
                      "printed before is in the call's own result]";
        }
    }
    // Same advisory as the synchronous path, on top of the shell's own status
    // (state stays kCompleted/kFailed per the shell's real exit). With no
    // note, the text is returned verbatim.
    const std::string grandchild_note =
        outcome.detached_grandchild
            ? "[a process this task left running is holding the output pipe; the process "
              "group was killed. Fully redirect the child's stdio inside the task: cmd > log "
              "2>&1 < /dev/null &]"
            : "";
    const auto with_output = [&](const std::string& footer) {
        return ComposeResult(output, footer, grandchild_note);
    };
    std::string text;
    bool is_error = false;
    switch (exit) {
        case BackgroundTaskEvent::State::kCompleted:
            text = with_output("[background task " + task.id + " completed]");
            break;
        case BackgroundTaskEvent::State::kFailed: {
            is_error = true;
            // The read failure first, as the state above decided: the
            // process it leaves is killed, and its signal is not the cause.
            if (outcome.io_error) {
                text = with_output("[background task " + task.id +
                                   " failed reading output: " + outcome.io_error_message + "]");
            } else if (outcome.reap_error) {
                text = with_output("[could not determine exit status (process already reaped)]");
            } else if (WIFSIGNALED(outcome.wait_status)) {
                text = with_output(
                    SignalFooter(WTERMSIG(outcome.wait_status), settings, logger));
            } else {
                const int code =
                    WIFEXITED(outcome.wait_status) ? WEXITSTATUS(outcome.wait_status) : -1;
                text = with_output("[exit status: " + std::to_string(code) + "]");
            }
            break;
        }
        case BackgroundTaskEvent::State::kTimedOut:
            is_error = true;
            text = with_output("[timed out after " + FormatDuration(timeout_ms) +
                               "; process group killed]");
            break;
        default:
            break;  // kStarted/kKilled: unreachable here
    }

    TaskRegistry::Finish(task, handles, exit, std::move(text), is_error);
}

}  // namespace

std::optional<BackgroundTaskRegistry::StartedTask> BackgroundTaskRegistry::Start(
    const std::string& session_id, const std::string& command, const SessionShellState& state,
    const BashSettings& settings, std::int64_t timeout_ms, WatchHandles handles,
    tools::ToolOutputSpill spill, std::string* error) {
    // Cheap pre-check: the AUTHORITATIVE limit check happens inside
    // TaskRegistry::Start, but only after the fork+exec below has already
    // happened -- a session already at the limit paid for a spawn (and any
    // side effects a short-lived command completes before the immediate
    // SIGKILL) just to be told it never ran. This can still race a
    // concurrent Start (TOCTOU: nothing is held between the two checks), so
    // the real enforcement stays where it is; this only skips the common
    // case of "already full" outright.
    if (settings.max_background_tasks > 0 &&
        registry_.CountRunning(session_id) >=
            static_cast<std::size_t>(settings.max_background_tasks)) {
        *error = "background task limit reached (" +
                 std::to_string(settings.max_background_tasks) +
                 " running); wait for one to finish";
        return std::nullopt;
    }

    // Same launch shape as the synchronous path -- BuildLaunchSpec
    // (bash_process.cpp) is the ONE place that shape is expressed now,
    // shared with LaunchProcess. A background task's final cwd/env is stale
    // by the time it reports, so the state channel is drained and discarded
    // here rather than parsed, but it is still the identical spec otherwise.
    auto launched =
        minimal::sidecar::Launch(BuildLaunchSpec(
            WrapCommand(command), state, settings, timeout_ms,
            handles.logger ? *handles.logger : common::DefaultLogger()));
    if (!launched.ok) {
        (handles.logger ? *handles.logger : common::DefaultLogger())
            .warn("bash[{}]: failed to start the shell: {}", session_id, launched.spawn_error);
        *error = kShellNotStarted;
        return std::nullopt;
    }
    // Degraded backstops (host caps RLIMIT_* below the request) still start:
    // say so, or a capped host's background tasks run silently weaker than
    // asked. The handles' logger mirrors the watcher's resolution below.
    if (!launched.warnings.empty() && handles.logger != nullptr) {
        handles.logger->warn("bash[{}]: rlimit backstops clamped by the host: {}", session_id,
                             launched.warnings);
    }
    return Watch(session_id, command,
                 std::make_shared<minimal::sidecar::Launched>(std::move(launched)), settings,
                 timeout_ms, std::move(handles), std::move(spill), /*give_back=*/false, error);
}

std::optional<BackgroundTaskRegistry::StartedTask> BackgroundTaskRegistry::Adopt(
    const std::string& session_id, const std::string& command,
    minimal::sidecar::Launched& launched, const BashSettings& settings, std::int64_t timeout_ms,
    WatchHandles handles, tools::ToolOutputSpill spill, std::string* error) {
    auto box = std::make_shared<minimal::sidecar::Launched>(std::move(launched));
    auto started = Watch(session_id, command, box, settings, timeout_ms, std::move(handles),
                         std::move(spill), /*give_back=*/true, error);
    // Refused: the body never ran, so the process is still in the box.
    if (!started) launched = std::move(*box);
    return started;
}

std::optional<BackgroundTaskRegistry::StartedTask> BackgroundTaskRegistry::Watch(
    const std::string& session_id, const std::string& command,
    std::shared_ptr<minimal::sidecar::Launched> box, const BashSettings& settings,
    std::int64_t timeout_ms, WatchHandles handles, tools::ToolOutputSpill spill, bool give_back,
    std::string* error) {
    const int pid = box->pid;
    TaskRegistry::StartArgs args;
    args.session_id = session_id;
    args.label = command;
    args.pid = pid;
    args.id_prefix = "bg";
    args.max_running = static_cast<std::size_t>(settings.max_background_tasks);
    // The watcher's process handles are non-copyable (ScopedFd members), and
    // the registry's Body is a std::function (copyable callable). Wrap them:
    // the shared_ptr IS the watcher's ownership of the process handles, the
    // same lifetime story the registry uses for its TaskState.
    auto reaped = std::make_shared<std::atomic<bool>>(false);
    auto body_ran = std::make_shared<std::atomic<bool>>(false);
    // Boxed for the same reason as the process handles: the spill is move-only.
    auto spill_box = std::make_shared<tools::ToolOutputSpill>(std::move(spill));
    args.body = [box, settings, timeout_ms, reaped, body_ran, spill_box, give_back](
                    TaskRegistry::TaskState& task,
                    const TaskRegistry::WatchHandles& watch_handles) {
        body_ran->store(true, std::memory_order_release);
        WatchBackgroundTask(task, std::move(*box), settings, timeout_ms, watch_handles,
                            *spill_box, /*adopted=*/give_back, *reaped);
    };
    // Covers two teardown paths that never reach the body: a REFUSAL, where
    // `args` is destroyed with its body never run (nobody drains, kills,
    // reaps, or forgets the pgid -- the refusal is the answer, the child it
    // already bought is not), and an ABNORMAL WATCHER EXIT, where a throw out
    // of the body skips the drain-and-reap's own kill+reap+forget. Both leave
    // the same residue -- a live process group plus a stale pgid registration,
    // which pid reuse turns into a wrong-target kill at process exit -- so one
    // best-effort, idempotent cleanup covers both. Not once the watcher's own
    // reap ran: a throw AFTER it would otherwise kill a pid that may already
    // belong to an unrelated process.
    //
    // give_back (Adopt): a refusal or a failed watcher creation never ran the
    // body, and the process belongs to the caller again -- a foreground
    // command the operator only asked to stop WAITING on must not die because
    // the background had no room for it. Once the body ran, the watcher owns
    // it and the abnormal-exit kill applies as for any task.
    args.cleanup = [pid, reaped, body_ran, give_back] {
        if (give_back && !body_ran->load(std::memory_order_acquire)) return;
        if (reaped->load(std::memory_order_acquire)) return;
        try {
            sidecar::TerminateGroup(pid);  // kill, bounded reap, forget the pgid
        } catch (...) {
        }
    };
    args.handles = std::move(handles);

    auto id = registry_.Start(std::move(args), error);
    if (!id) return std::nullopt;
    return StartedTask{*id, pid};
}

std::vector<BackgroundTaskRegistry::TaskInfo> BackgroundTaskRegistry::List(
    const std::string& session_id) {
    std::vector<TaskInfo> out;
    for (const auto& info : registry_.List(session_id)) {
        out.push_back(TaskInfo{info.id, info.label, info.pid, info.state, info.elapsed_ms});
    }
    return out;
}

std::size_t BackgroundTaskRegistry::CountRunning(const std::string& session_id) {
    return registry_.CountRunning(session_id);
}

void BackgroundTaskRegistry::EraseSession(const std::string& session_id) {
    registry_.EraseSession(session_id);
}

bool BackgroundTaskRegistry::WaitForWatchers(std::chrono::milliseconds bound) {
    return registry_.WaitForWatchers(bound);
}

}  // namespace minimal::tools_bash
