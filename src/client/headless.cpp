// The non-interactive client: `minimal -p` (a prompt, run until the session is
// idle; text, JSONL or the structured result on stdout) and
// `minimal --list-sessions`.

#include "client_entry.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "minimal/client/headless_jsonl.hpp"
#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/cli_args.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/client/server_spawn.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/logging_setup.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/client/policy.hpp"

namespace minimal::client::app {

namespace {

using minimal::client::HeadlessOptions;

// ONE WRITE, UNDER ONE LOCK. This was fputs(dump) followed by fputc('\n') --
// two separate stdio calls, each taking stdout's own lock independently -- and
// it is called from the main thread AND from every subagent-attach thread. So
// another thread's line could land between a JSON body and its newline, which
// breaks the "one JSON value per line" contract this file states outright and
// which is the entire point of the format. The mutex covers the flush too, so a
// partially flushed line cannot interleave either.
void PrintJsonLine(const nlohmann::json& value) {
    static std::mutex mu;
    const std::string line = value.dump() + "\n";
    std::lock_guard<std::mutex> lock(mu);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
}


int ExitCodeFor(minimal::v1::StopReason stop_reason) {
    switch (stop_reason) {
        case minimal::v1::STOP_REASON_MAX_TOKENS:
        case minimal::v1::STOP_REASON_STOP_SEQUENCE:
            return kTruncated;
        case minimal::v1::STOP_REASON_CANCELLED:
            return kCancelled;
        case minimal::v1::STOP_REASON_PAUSED:
            return kPaused;
        case minimal::v1::STOP_REASON_REJECTED:
            return kRejected;
        case minimal::v1::STOP_REASON_CONTENT_FILTER:
        case minimal::v1::STOP_REASON_REFUSAL:
            return kModelError;
        case minimal::v1::STOP_REASON_GUARDED:
            return kGuarded;
        default:
            return kOk;
    }
}

// SIGINT/SIGTERM during a turn cancel it through the protocol -- a CancelTurn
// ClientEvent -- instead of killing the process, so the exit code reflects the
// server's own StopReason::Cancelled (exit 4) rather than dying with 130.
//
// The handler itself may only do async-signal-safe work: write one byte to a
// self-pipe. The gRPC write happens on the watcher thread, which
// blocks on the pipe and acts on what it reads: 'c' means a signal arrived,
// 'q' is the main thread's wake so the watcher can be joined once the turn has
// ended on its own.
int g_cancel_pipe[2] = {-1, -1};

void CancelSignalHandler(int) {
    const char byte = 'c';
    const ssize_t ignored = write(g_cancel_pipe[1], &byte, 1);
    (void)ignored;
}

void InstallCancelHandlers() {
    struct sigaction action;
    std::memset(&action, 0, sizeof(action));
    action.sa_handler = CancelSignalHandler;
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
}

void RestoreDefaultHandlers() {
    struct sigaction action;
    std::memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_DFL;
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
}

void CloseCancelPipe() {
    if (g_cancel_pipe[0] != -1) close(g_cancel_pipe[0]);
    if (g_cancel_pipe[1] != -1) close(g_cancel_pipe[1]);
    g_cancel_pipe[0] = g_cancel_pipe[1] = -1;
}

struct PromptRead {
    std::string text;
    bool too_large = false;
    int error = 0;  // errno of a failed read
};

// Reads `in` to EOF, or to one byte past kMaxHeadlessPromptBytes: a stream
// that never ends (a device, a pipe left open) stops there too.
PromptRead ReadPrompt(std::FILE* in) {
    PromptRead read;
    std::vector<char> chunk(BUFSIZ);
    while (true) {
        errno = 0;
        const std::size_t got = std::fread(chunk.data(), 1, chunk.size(), in);
        read.text.append(chunk.data(), got);
        if (read.text.size() > kMaxHeadlessPromptBytes) {
            read.too_large = true;
            return read;
        }
        if (got < chunk.size()) break;
    }
    if (std::ferror(in)) read.error = errno != 0 ? errno : EIO;
    return read;
}

// Text mode's stdout. A provider request that fails mid-stream is retried, and
// the retry streams its response again from the start: printed live, a pipe
// would get the failed attempt's fragment and then the whole response after
// it. So on a pipe each response is held until it completes (message_delta /
// message_stop) and dropped when a retry supersedes it. A terminal keeps live
// streaming -- its reader sees the retry notice on stderr, and nothing parses
// the screen.
class TextOutput {
public:
    explicit TextOutput(bool buffered) : buffered_(buffered) {}

    void Append(const std::string& text) {
        if (buffered_) {
            pending_ += text;
            return;
        }
        std::fputs(text.c_str(), stdout);
        std::fflush(stdout);
    }
    // The response completed, or the turn ended with it (a cancel keeps what
    // the model had said).
    void Commit() {
        if (pending_.empty()) return;
        std::fputs(pending_.c_str(), stdout);
        std::fflush(stdout);
        pending_.clear();
    }
    // A retry supersedes it, or the turn failed with it unfinished.
    void Discard() { pending_.clear(); }

private:
    bool buffered_;
    std::string pending_;
};

// One event, in the chosen output format. jsonl prints every event; text and
// result modes keep stdout for the output and send the reason a run failed (a
// rejected prompt, a provider error) to stderr instead of losing it behind a
// bare exit code. Shared by the direct turn and a command's submitted one.
void PrintTurnEvent(const minimal::v1::ServerEvent& event, bool jsonl, bool result_only,
                    TextOutput& text) {
    if (jsonl) {
        // One JSON value per line, so the stream stays parseable
        // incrementally rather than only once complete.
        PrintJsonLine(minimal::client::ServerEventToJsonLine(event));
    } else if (event.has_error()) {
        text.Discard();
        std::fprintf(stderr, "error: %s\n", event.error().message().c_str());
    } else if (event.has_notice()) {
        if (event.notice().has_retry()) text.Discard();
        // Diagnostics, like an error -- but it fails nothing (TurnOutcome
        // does not count it).
        std::fprintf(stderr, "notice: %s\n", event.notice().message().c_str());
    } else if (result_only) {
        // Nothing streams: stdout is the result alone, written at the end.
    } else if (event.has_stream_event()) {
        // Text mode prints the assistant's words and nothing else.
        const auto& stream = event.stream_event();
        if (stream.has_text_delta()) {
            text.Append(stream.text_delta().text());
        } else if (stream.has_message_delta() || stream.has_message_stop()) {
            text.Commit();
        }
    } else if (event.has_turn_completed()) {
        text.Commit();
    }
}

// How a turn ended, as its events report it: the exit code's inputs.
struct TurnOutcome {
    int exit_code = kOk;
    // An ErrorEvent arrived during the LAST turn (or outside any turn). A
    // detached run spans several turns, and its outcome is the last one's:
    // a wake turn that failed and a later one that recovered is a run that
    // succeeded.
    bool saw_error = false;
    // Set when the server kills the session (SessionEndedEvent): the turn
    // never completed, so the run reports as unavailable rather than hanging
    // or claiming success.
    bool session_ended = false;
    // The turn's structured result (nullopt = it produced none).
    std::optional<std::string> result;
    // The reason the model reported the task failed (nullopt = it did not).
    std::optional<std::string> failure;

    void Observe(const minimal::v1::ServerEvent& event) {
        // A turn's errors arrive after its TurnStartedEvent: a new turn
        // starts with a clean slate.
        if (event.has_turn_started()) saw_error = false;
        if (event.has_stream_event() && event.stream_event().has_message_delta()) {
            exit_code = ExitCodeFor(event.stream_event().message_delta().stop_reason());
        }
        // TurnCompletedEvent WINS, and it is the only source that is always
        // present. ARCHITECTURE.md says the headless exit code derives from
        // the turn's stop reason, and §11.4 changed the server specifically
        // so a cancel inside retry backoff reports Cancelled rather than
        // Unknown -- but that path emits no message_delta at all, so reading
        // only the delta left the exit code at 0 and made that fix
        // unobservable from here.
        if (event.has_turn_completed()) {
            const auto& completed = event.turn_completed();
            exit_code = ExitCodeFor(completed.stop_reason());
            // Hitting the turn ceiling is not success: the work stopped
            // short of an answer, which is the same shape as truncation --
            // unless the last round ended for a more specific reason (a
            // plugin's stop, a refusal), which then stands.
            if (completed.hit_max_turns() && exit_code == kOk) exit_code = kTruncated;
            if (!completed.result_json().empty()) result = completed.result_json();
            if (!completed.result_failure().empty()) failure = completed.result_failure();
        }
        if (event.has_error()) saw_error = true;
        if (event.has_session_ended()) session_ended = true;
    }

    // Once the stream is over: the exit code when the run's outcome overrides
    // the turn's own stop reason, nullopt when that stop reason stands (and
    // `--output-format result` may still add its own rule).
    std::optional<int> Verdict(bool jsonl) const {
        if (session_ended) {
            std::fprintf(stderr, "the session was terminated by the server\n");
            return kUnavailable;
        }
        // A rejected prompt always carries an ErrorEvent with the reason; the
        // rejection is the more specific outcome, so it outranks saw_error.
        if (exit_code == kRejected) return kRejected;
        // Likewise a plugin's stop: its ErrorEvent carries the reason, and the
        // stop is the more specific outcome -- a budget reached is no model
        // error.
        if (exit_code == kGuarded) return kGuarded;
        if (saw_error) return kModelError;
        // A reported failure is the run's answer, in every output format: the
        // task could not be done, said so, and that is neither "no result" nor
        // success. The reason goes where errors go (jsonl carries it in band).
        if (failure) {
            if (!jsonl) std::fprintf(stderr, "failed: %s\n", failure->c_str());
            return kFailed;
        }
        return std::nullopt;
    }
};

}  // namespace

int RunHeadless(const HeadlessOptions& parsed_options) {
    // `-p -`: the prompt is stdin, read here (ParseArgs stays pure) and BEFORE
    // connecting, so an empty pipe fails as a usage error without spawning or
    // dialling a server.
    // `--prompt-file PATH` is the same read from a file.
    HeadlessOptions options = parsed_options;
    if (options.prompt_from_stdin || !options.prompt_file.empty()) {
        const bool from_file = !options.prompt_file.empty();
        const std::string source =
            from_file ? "--prompt-file " + options.prompt_file : std::string("-p -");
        std::FILE* in = stdin;
        if (from_file) {
            // fopen opens a directory on Linux and fails only on the read:
            // named here, it is not a puzzling "Is a directory" read error.
            std::error_code ec;
            if (std::filesystem::is_directory(options.prompt_file, ec)) {
                std::fprintf(stderr, "%s: is a directory\n", source.c_str());
                return kUsage;
            }
            in = std::fopen(options.prompt_file.c_str(), "rb");
            if (in == nullptr) {
                std::fprintf(stderr, "%s: %s\n", source.c_str(), std::strerror(errno));
                return kUsage;
            }
        }
        const auto read = ReadPrompt(in);
        if (from_file) std::fclose(in);
        if (read.error != 0) {
            std::fprintf(stderr, "%s: could not read the prompt: %s\n", source.c_str(),
                         std::strerror(read.error));
            return kUsage;
        }
        if (read.too_large) {
            std::fprintf(stderr, "%s: the prompt is larger than %zu MiB\n", source.c_str(),
                         kMaxHeadlessPromptBytes / common::kMiB);
            return kUsage;
        }
        // Same repair as an argv prompt (ParseArgs): the server rejects
        // invalid UTF-8 in a proto3 string outright.
        options.prompt = common::ScrubUtf8(read.text);
        if (options.prompt.find_first_not_of(" \t\r\n") == std::string::npos) {
            std::fprintf(stderr, "%s: %s\n", source.c_str(),
                         from_file ? "the file is empty" : "stdin was empty");
            return kUsage;
        }
    }

    // Already resolved by ParseArgs -- a bare path became a unix:// target
    // there, so what is printed on failure is what was actually dialled.
    const std::string target =
        options.server.empty() ? minimal::client::DefaultServerTarget() : options.server;

    const auto connected = ConnectOrReport(target, options.autospawn,
                                           options.allow_version_mismatch);
    if (!connected) return kUnavailable;
    SessionClient& client = *connected;

    minimal::client::SessionClient::CreateOptions create;
    if (!options.resume_session_id.empty()) {
        // Resume: the stored session keeps its project_root; the server
        // refuses one rather than silently ignoring a conflict.
        create.resume_session_id = options.resume_session_id;
    } else {
        create.project_root = minimal::client::CurrentProjectRootOrEmpty();
        // No name: the server names the session from its first turn
        // (agent::DefaultSessionName), which this prompt is.
    }
    // OUTSIDE the branch, like run_mode: a preset or model named on THIS
    // invocation replaces what the stored session last ran, durably -- the
    // way back into a session whose preset was deleted. Omitting them (the
    // normal resume) keeps what the row persisted -- no override here is not
    // "back to the preset default".
    create.agent_preset = options.agent_preset;
    create.model = options.model;
    // ALLOW_ONLY unless explicitly overridden. There is no human attached, so an
    // Ask-gated tool must auto-deny rather than block forever on a prompt nobody
    // can answer -- this mode exists for exactly this client.
    create.run_mode = options.bypass ? minimal::v1::PERMISSION_RUN_MODE_BYPASS
                                     : minimal::v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    create.signals = options.signals;
    create.max_steps = options.max_steps;
    create.plugin_options = options.plugin_options;

    // SESSIONLESS COMMAND FAST PATH. A command the server catalog marks
    // requires_session=false runs via RunSessionlessCommand with NO session
    // created at all -- the same dispatch path the TUI's sessionless tabs
    // use. A command-only run (`minimal /help`, `/sessions`) that created a
    // session first was the headless twin of the TUI's junk-row bug: the
    // command appends nothing to the transcript, so the run left a live
    // 0-message row behind. An unknown command or one that needs a session
    // falls through to the ordinary create-and-run path below, whose
    // refusals read exactly as they always did.
    //
    // Not on --resume: the session exists already (running the command in
    // it mints no row), and its own root scopes the command -- skipping it
    // here silently dropped the resume. The catalog is asked for THIS
    // project, as the TUI asks: a project command shadowing a global one of
    // the same name must be the one that runs.
    if (options.command && options.resume_session_id.empty()) {
        const auto listed = client.ListCommands(create.project_root);
        if (listed.status.ok()) {
            for (const auto& info : listed.response.commands()) {
                if (info.name() == options.command->name && !info.requires_session()) {
                    const auto result = client.RunSessionlessCommand(
                        options.command->name, options.command->positional,
                        options.command->raw);
                    // The output formats hold here as on the session path:
                    // jsonl is one JSON value per line (the command_result
                    // line, session_id empty -- there is none), and text and
                    // result modes keep stdout for the output, which a
                    // command's answer only is in text mode.
                    if (options.jsonl) {
                        minimal::v1::ServerEvent event;
                        *event.mutable_command_result() = result;
                        PrintJsonLine(minimal::client::ServerEventToJsonLine(event));
                    } else if (!result.message().empty()) {
                        const bool is_output = !options.result_only &&
                                               result.status() == minimal::v1::COMMAND_STATUS_OK;
                        std::FILE* sink = is_output ? stdout : stderr;
                        std::fputs(result.message().c_str(), sink);
                        if (result.message().back() != '\n') std::fputc('\n', sink);
                    }
                    // Cancelled too: a script asked for the command's effect
                    // and did not get it.
                    return result.status() == minimal::v1::COMMAND_STATUS_OK ? kOk
                                                                             : kModelError;
                }
            }
        }
    }

    const auto created = client.CreateSession(create);
    if (!created.status.ok()) {
        std::fprintf(stderr, "%s a session: %s\n",
                     options.resume_session_id.empty() ? "could not create" : "could not resume",
                     created.status.error_message().c_str());
        return kUnavailable;
    }

    // THE SESSION ID, out where its consumer can find it. Without this the
    // create-then-resume scripting loop (`minimal -p "task"` today, `minimal
    // --resume <id> -p "continue"` tomorrow) had no answer: the id only lived
    // in the database. jsonl puts it IN BAND as the stream's first line (a
    // hand-built object -- it comes from the CreateSession response, not a
    // ServerEvent, so the JSONL mapping never sees it); text mode keeps
    // stdout pure assistant output for piping and prints to stderr instead.
    if (options.jsonl) {
        nlohmann::json line;
        line["type"] = "session_created";
        line["session_id"] = created.session_id;
        PrintJsonLine(line);
    } else {
        std::fprintf(stderr, "[session %s]\n", created.session_id.c_str());
    }

    TurnOutcome outcome;
    TextOutput text_output(/*buffered=*/isatty(STDOUT_FILENO) == 0);
    // One attach stream per spawned child. Attaching is a PROTOCOL OBLIGATION:
    // a subagent no client attaches to is terminated by the server's
    // initial-attach guard. Each thread pumps the child's events until the
    // child's single turn completes, then closes the stream (which detaches;
    // the server's lifetime rules own the child from there).
    std::vector<std::thread> child_attaches;

    // DETACHED WORK KEEPS THE RUN OPEN. A turn that started background tasks
    // (bash `detach: true`, a review-lead's review-node launches) ends while
    // they run; their results wake the session for more turns on its own. So
    // a run that saw detached work start lasts until the server says the
    // session is idle (SessionIdleEvent: no turn, no live task or child, no
    // result waiting to wake it). The server decides, not this stream: it
    // sees every task and child end, including ends this stream never hears
    // about (a child stream that drops, a result that wakes nothing). A run
    // that started no detached work ends with its turn, as it always did.
    bool saw_detached = false;
    // Ctrl-C ended the run: the session's end that follows is ours, and the
    // outcome is a cancel, whatever the last turn reported.
    std::atomic<bool> interrupted{false};

    // Shared by the ordinary turn path (RunTurn, below) and a command whose
    // CommandResult carries submitted_turn (right below): both need to print
    // events and derive an exit code the same way, and a queued turn's own
    // output is otherwise indistinguishable from one this process started
    // directly.
    const auto on_turn_event = [&](const minimal::v1::ServerEvent& event) {
        PrintTurnEvent(event, options.jsonl, options.result_only, text_output);
        outcome.Observe(event);

        if (event.has_background_task() || event.has_subagent_started()) saw_detached = true;
        if (event.has_turn_completed() && !saw_detached) return false;  // nothing can wake it
        if (event.has_session_idle()) return false;
        if (event.has_resync_required() && !options.jsonl) {
            // Drop-oldest lost events on this stream. The run still ends on
            // the newest (SessionIdleEvent), but output may have gaps.
            std::fprintf(stderr, "warning: events were dropped (%s); output may be incomplete\n",
                         event.resync_required().reason().c_str());
        }

        // The server-side kill: stop reading and report the run as
        // unavailable. RunTurn's/Attach's read loop treats this event as
        // terminal exactly like turn_completed, so returning false here just
        // makes the stop explicit from the consumer side too.
        if (event.has_session_ended()) return false;

        // Attaching to a child session is a CLIENT PROTOCOL OBLIGATION, not
        // a TUI behaviour: an unattached subagent is killed by the server's
        // initial-attach guard. The attach runs on its own thread so the
        // parent's stream keeps pumping; jsonl merges the child's events by
        // session_id, text mode discards them.
        if (event.has_subagent_started()) {
            const std::string child_id = event.subagent_started().child_session_id();
            if (!options.jsonl) {
                std::fprintf(stderr, "\n[subagent %s started]\n", child_id.c_str());
            }
            child_attaches.emplace_back([&client, child_id, jsonl = options.jsonl] {
                client.Attach(child_id, [jsonl](const minimal::v1::ServerEvent& child_event) {
                    if (jsonl) {
                        PrintJsonLine(minimal::client::ServerEventToJsonLine(child_event));
                    }
                    // The child's one turn ends at turn_completed -- or the
                    // child is killed server-side (a cancelled blocking
                    // spawn), which now arrives as session_ended instead of
                    // silence. Nothing follows either signal, and staying
                    // attached would hold the session open. Closing the
                    // stream detaches.
                    return !(child_event.has_turn_completed() ||
                             child_event.has_session_ended());
                });
            });
        }
        return true;
    };

    // How the run ended, for the ordinary turn (RunTurn) and a prompt
    // command's submitted turn (RunCommand) alike: children joined, then the
    // exit code, a reported failure, and -- in result mode -- the result.
    // Wait out every child before reporting: their streams hold the server's
    // refcount, and jsonl consumers expect the children's events. Every exit
    // past this point joins: a joinable thread left in child_attaches is
    // std::terminate when the vector dies.
    const auto join_children = [&] {
        for (auto& thread : child_attaches) {
            if (thread.joinable()) thread.join();
        }
    };
    const auto finish = [&](const grpc::Status& status) -> int {
        join_children();

        if (!options.jsonl && !options.result_only) std::fputc('\n', stdout);

        if (!status.ok()) {
            std::fprintf(stderr, "stream ended with an error: %s\n",
                         status.error_message().c_str());
            return kUnavailable;
        }
        if (interrupted.load(std::memory_order_acquire)) return kCancelled;
        const auto verdict = outcome.Verdict(options.jsonl);
        if (options.result_only) {
            // The result is the whole output -- printed even when the run
            // then failed (a later wake turn's provider error): the result
            // was produced, and the exit code says what came after it.
            if (outcome.result) {
                const std::string line = *outcome.result + "\n";
                std::fwrite(line.data(), 1, line.size(), stdout);
                std::fflush(stdout);
            } else if (!verdict) {
                // Its absence is a failure of the run's contract even when
                // the turn itself ended cleanly (a preset without
                // tool_choice: required that answered in prose).
                std::fprintf(stderr, "the turn produced no structured result\n");
                return outcome.exit_code == kOk ? kNoResult : outcome.exit_code;
            }
        }
        if (verdict) return *verdict;
        return outcome.exit_code;
    };

    // Wire SIGINT/SIGTERM to a protocol-level cancel before the run starts:
    // the turn's, or a command's and the turn it submits. Before this point
    // (connection, CreateSession) the default disposition applies: dying
    // mid-setup is fine, there is no turn to abandon.
    const bool cancel_wired = pipe(g_cancel_pipe) == 0;
    if (!cancel_wired) g_cancel_pipe[0] = g_cancel_pipe[1] = -1;
    // Published by the run's thread through on_handle, then flagged
    // release-style: the watcher acquires the flag before reading the
    // shared_ptr. Polling the shared_ptr itself was a data race -- the
    // watcher thread read what the turn thread was writing, with only a
    // sleep as "synchronisation" (TSan).
    std::shared_ptr<minimal::client::SessionClient::TurnHandle> turn_handle;
    std::atomic<bool> turn_handle_ready{false};
    std::thread cancel_watcher;
    if (cancel_wired) {
        InstallCancelHandlers();
        cancel_watcher = std::thread([&turn_handle, &turn_handle_ready, &interrupted] {
            char byte = 0;
            ssize_t n;
            do {
                n = read(g_cancel_pipe[0], &byte, 1);
            } while (n == -1 && errno == EINTR);
            if (n != 1 || byte != 'c') return;
            // The run publishes the handle before its first event; allow a
            // short window for that rather than dropping a cancel that raced
            // the turn's start.
            for (std::chrono::milliseconds waited{0};
                 !turn_handle_ready.load(std::memory_order_acquire) && waited < kHeadlessCancelWait;
                 waited += kHeadlessCancelPoll) {
                std::this_thread::sleep_for(kHeadlessCancelPoll);
            }
            if (turn_handle_ready.load(std::memory_order_acquire)) {
                // Cancel the running turn, then end the session: detached
                // work it still runs dies with it (SIGTERM first), rather
                // than keeping this process waiting for results nobody
                // wants. Terminate, not a bare close: closing the stream only
                // detaches, and the session would run on unobserved.
                interrupted.store(true, std::memory_order_release);
                turn_handle->Cancel();
                turn_handle->Terminate();
            }
            // Cancelled, or no handle ever arrived (nothing to cancel). Either
            // way a second signal kills instead of deferring.
            RestoreDefaultHandlers();
        });
    }
    const auto publish_turn_handle =
        [&turn_handle, &turn_handle_ready](
            const std::shared_ptr<minimal::client::SessionClient::TurnHandle>& handle) {
            turn_handle = handle;
            turn_handle_ready.store(true, std::memory_order_release);
        };
    // Wakes the watcher (it exits without cancelling on 'q') and takes the
    // signal disposition back down: past the run there is no turn to
    // abandon, and a late signal should kill, not defer.
    const auto unwire = [&] {
        if (!cancel_wired) return;
        const char wake = 'q';
        const ssize_t ignored = write(g_cancel_pipe[1], &wake, 1);
        (void)ignored;
        cancel_watcher.join();
        RestoreDefaultHandlers();
        CloseCancelPipe();
    };

    if (options.command) {
        minimal::client::SessionClient::CommandOptions invocation;
        invocation.name = options.command->name;
        invocation.positional = options.command->positional;
        invocation.raw = options.command->raw;
        // No human is attached, so a confirmation cannot be answered -- the same
        // situation AllowOnly exists for on the permission side, and the same
        // answer: decline, and say so, rather than block on a prompt nobody can
        // see. --dangerously-bypass says "assume yes" here too, consistently.
        invocation.on_confirm = [&options](const minimal::v1::ConfirmationRequest& request) {
            if (!options.bypass) return std::string();
            return request.options_size() > 0 ? request.options(0) : std::string();
        };

        // One stream for the command AND the turn it may submit (RunCommand
        // follows it to its TurnCompletedEvent), so a prompt command's turn is
        // observed -- output, exit code, structured result -- exactly as if
        // `-p` had been given the composed prompt directly -- Ctrl-C
        // included: the handle cancels the submitted turn and ends the
        // session, whichever phase the command is in.
        bool submitted_turn = false;
        bool command_failed = false;
        const auto command_status = client.RunCommand(
            created.session_id, invocation, [&](const minimal::v1::ServerEvent& event) {
                if (!event.has_command_result()) return on_turn_event(event);
                const auto& result = event.command_result();
                submitted_turn = result.submitted_turn();
                // Cancelled counts: the run did not do what was asked.
                if (result.status() != minimal::v1::COMMAND_STATUS_OK) command_failed = true;
                if (options.jsonl) {
                    PrintJsonLine(minimal::client::ServerEventToJsonLine(event));
                } else if (!result.message().empty()) {
                    // A command that answers with text (/help) -- its message
                    // IS the output. A prompt command's "submitted ..." note,
                    // a failure, or anything in result mode is narrative:
                    // stdout stays the turn's output (or the result alone).
                    const bool is_output = !options.result_only && !submitted_turn &&
                                           result.status() == minimal::v1::COMMAND_STATUS_OK;
                    std::FILE* sink = is_output ? stdout : stderr;
                    std::fputs(result.message().c_str(), sink);
                    if (result.message().back() != '\n') std::fputc('\n', sink);
                }
                return true;
            },
            // A prompt command's turn is a turn like any: detached work it
            // starts keeps the run open until the session is idle (the
            // on_turn_event above ends at a turn that started none).
            publish_turn_handle, /*until_idle=*/true);
        unwire();
        if (submitted_turn) return finish(command_status);
        // No turn of its own, but the stream is the session's: a child it
        // saw start was attached, and a server-side kill ends the run as
        // unavailable here exactly as it does on the turn path.
        join_children();
        if (!command_status.ok()) {
            std::fprintf(stderr, "stream ended with an error: %s\n",
                         command_status.error_message().c_str());
            return kUnavailable;
        }
        if (interrupted.load(std::memory_order_acquire)) return kCancelled;
        if (outcome.session_ended) {
            std::fprintf(stderr, "the session was terminated by the server\n");
            return kUnavailable;
        }
        return command_failed || outcome.saw_error ? kModelError : kOk;
    }

    const auto status = client.RunTurn(created.session_id, options.prompt, on_turn_event,
                                       publish_turn_handle, /*until_idle=*/true);
    unwire();
    return finish(status);
}

// --- --list-sessions ---------------------------------------------------------
//
// The headless answer to "which session do I resume?": the picker's data,
// printed. Subagents stay excluded (they belong to their parent's group, like
// the picker's list); the server sorts newest-activity-first already.

int RunListSessions(const minimal::client::HeadlessOptions& options) {
    const std::string target =
        options.server.empty() ? minimal::client::DefaultServerTarget() : options.server;

    const auto connected = ConnectOrReport(target, options.autospawn,
                                           options.allow_version_mismatch);
    if (!connected) return kUnavailable;
    SessionClient& client = *connected;

    minimal::client::SessionClient::ListSessionsOptions opts;
    opts.include_all_dirs = options.all_dirs;
    if (!options.all_dirs) opts.project_root = minimal::client::CurrentProjectRootOrEmpty();
    auto listed = client.ListAllSessions(opts);
    if (!listed.status.ok()) {
        std::fprintf(stderr, "could not list sessions: %s\n",
                     listed.status.error_message().c_str());
        return kUnavailable;
    }
    const std::vector<minimal::v1::SessionSummary> sessions = std::move(listed.sessions);

    if (options.list_json) {
        // ONE array, not NDJSON: a listing is consumed whole
        // (`--list-sessions --output-format json | jq -r '.[0].session_id'`),
        // unlike a turn's jsonl stream which is parsed incrementally by design.
        nlohmann::json out = nlohmann::json::array();
        for (const auto& row : sessions) {
            nlohmann::json item;
            item["session_id"] = row.session_id();
            item["name"] = row.name();
            item["message_count"] = row.message_count();
            item["updated_at_unix_ms"] = row.updated_at_unix_ms();
            item["is_live"] = row.is_live();
            item["project_root"] = row.project_root();
            out.push_back(std::move(item));
        }
        std::fputs(out.dump(2).c_str(), stdout);
        std::fputc('\n', stdout);
        return kOk;
    }

    // Human table. ID first and whole (it is the --resume argument; a ULID is
    // 26 columns, so it gets exactly that), then the quick facts, then the
    // name -- which truncates, being the only column of unbounded width.
    const auto human_time = [](int64_t unix_ms) {
        if (unix_ms <= 0) return std::string("-");
        const std::time_t seconds = common::UnixMillisToTimeT(unix_ms);
        std::tm local{};
        localtime_r(&seconds, &local);
        char buffer[sizeof("YYYY-MM-DD HH:MM")];
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local);
        return std::string(buffer);
    };
    if (sessions.empty()) {
        const std::string root =
            options.all_dirs ? std::string() : minimal::client::CurrentProjectRootOrEmpty();
        if (root.empty()) {
            std::fprintf(stderr, "no stored sessions\n");
        } else {
            std::fprintf(stderr, "no stored sessions for %s\n", root.c_str());
        }
        return kOk;
    }
    for (const auto& row : sessions) {
        // A server-titler-generated name is untrusted display text: a raw
        // ESC or newline in it would either break this table's layout or
        // inject a terminal escape sequence. TruncateUtf8 (not substr) for
        // the same reason options.prompt-derived names already use it at
        // :256 -- a raw byte cut can split a codepoint.
        std::string name =
            row.name().empty() ? "(unnamed)" : minimal::client::StripControlChars(row.name());
        if (name.empty()) name = "(unnamed)";   // a name that was ONLY control chars
        if (name.size() > kSessionListNameColumnChars) {
            name = common::TruncateUtf8Bytes(name, kSessionListNameColumnChars - 1) + "…";
        }
        std::printf("%-26s  %6d  %s  %s  %s\n", row.session_id().c_str(),
                    row.message_count(), human_time(row.updated_at_unix_ms()).c_str(),
                    row.is_live() ? "live" : "    ", name.c_str());
    }
    return kOk;
}

}  // namespace minimal::client::app
