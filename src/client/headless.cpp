// The non-interactive client: `minimal run` (a prompt, run until the session
// is idle; text, JSONL or the structured result on stdout) and `minimal
// watch` (a running session, followed read-only).

#include "client_entry.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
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
#include "minimal/common/env.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/logging_setup.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/client/cli_policy.hpp"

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
    std::string line = value.dump();
    line.push_back('\n');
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

// What a truncating stop reason means, for the line text and result modes
// print with exit 2; "" for any other.
std::string TruncationOf(minimal::v1::StopReason stop_reason) {
    switch (stop_reason) {
        case minimal::v1::STOP_REASON_MAX_TOKENS:
            return "the reply was cut off at the output token limit";
        case minimal::v1::STOP_REASON_STOP_SEQUENCE:
            return "the reply ended at a stop sequence";
        default:
            return {};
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
    const int saved_errno = errno;   // the interrupted thread may be reading it
    const char byte = 'c';
    const ssize_t ignored = write(g_cancel_pipe[1], &byte, 1);
    (void)ignored;
    errno = saved_errno;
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
        // Before the append, which may allocate and set errno itself.
        const int read_errno = errno;
        read.text.append(chunk.data(), got);
        if (read.text.size() > kMaxHeadlessPromptBytes) {
            read.too_large = true;
            return read;
        }
        if (got < chunk.size()) {
            if (std::ferror(in)) read.error = read_errno != 0 ? read_errno : EIO;
            break;
        }
    }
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
        Write(text);
    }
    // The response completed, or the turn ended with it (a cancel keeps what
    // the model had said).
    void Commit() {
        if (pending_.empty()) return;
        Write(pending_);
        pending_.clear();
    }
    // A retry supersedes it, or the turn failed with it unfinished.
    void Discard() { pending_.clear(); }
    // A turn starts: one that follows another's words starts on a line of
    // its own (a run's wake turns used to run on into its first's,
    // "DONE1DONE1").
    void Separate() {
        if (wrote_ && last_ != '\n') Write("\n");
    }
    // The run is over: its output ends with a newline -- none when it
    // printed nothing, so a failed run's stdout stays empty.
    void End() { Separate(); }

private:
    void Write(const std::string& text) {
        if (text.empty()) return;
        // fwrite, not fputs: a model's U+0000 must not cut the rest off.
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fflush(stdout);
        last_ = text.back();
        wrote_ = true;
    }

    bool buffered_;
    std::string pending_;
    bool wrote_ = false;  // anything written yet (a model's last byte may be U+0000)
    char last_ = '\0';    // the last character written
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
        // The stable half, on its own line: a script matches this, never the
        // prose above.
        if (!event.error().plugin().empty()) {
            std::fprintf(stderr, "[stopped %s]\n",
                         minimal::client::QualifiedStopCode(event.error().plugin(),
                                                            event.error().code())
                             .c_str());
        }
    } else if (event.has_notice()) {
        // A retry or a fallback model supersedes what the failed attempt
        // streamed.
        if (event.notice().has_retry() || event.notice().has_fallback()) text.Discard();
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
    // The run's turn never ran: on a session another client has open, that
    // client withdrew it from the queue (TurnCanceledEvent, removed).
    bool withdrawn = false;
    // The run's structured outcome: the latest turn that reported one wins,
    // and a turn that reports neither leaves it standing (a wake turn that
    // only acknowledges a task's output). A result after a failure is a run
    // that recovered, and a failure after a result one that did not.
    // The structured result (nullopt = none stands).
    std::optional<std::string> result;
    // The reason the model reported the task failed (nullopt = none stands).
    std::optional<std::string> failure;
    // Why the turn stopped short, when the exit code says it did (2): the
    // turn ceiling, or the reply cut off. Text and result modes have no
    // other place to say it.
    std::string truncation;

    void Observe(const minimal::v1::ServerEvent& event) {
        // A turn's errors arrive after its TurnStartedEvent: a new turn
        // starts with a clean slate.
        if (event.has_turn_started()) saw_error = false;
        if (event.has_stream_event() && event.stream_event().has_message_delta()) {
            exit_code = ExitCodeFor(event.stream_event().message_delta().stop_reason());
            truncation = TruncationOf(event.stream_event().message_delta().stop_reason());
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
            truncation = TruncationOf(completed.stop_reason());
            // Hitting the turn ceiling is not success: the work stopped
            // short of an answer, which is the same shape as truncation --
            // unless the last round ended for a more specific reason (a
            // plugin's stop, a refusal), which then stands.
            if (completed.hit_max_turns() && exit_code == kOk) {
                exit_code = kTruncated;
                truncation = "the turn reached its step limit (the preset's steps, or "
                             "--max-steps) before it finished";
            }
            if (!completed.result_json().empty()) {
                result = completed.result_json();
                failure.reset();
            }
            if (!completed.result_failure().empty()) {
                failure = completed.result_failure();
                result.reset();
            }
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
        if (withdrawn) {
            std::fprintf(stderr, "the turn was withdrawn before it ran (cancelled by another "
                                 "client of the session)\n");
            return kCancelled;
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

// The launch link and run group of a new headless session. Explicit flags
// win: --parent / --no-parent for the link, --group for the group. Otherwise
// the environment a session's process was started with (MINIMAL_SESSION_ID,
// MINIMAL_GROUP_ID, set by the server for every child): used only when
// MINIMAL_SERVER names the server this run talks to and the session (group)
// still exists there -- anything else is dropped with a notice, never an
// error, so a stale variable cannot break a run. --no-parent ignores both
// variables. A resume keeps its link and membership, so the environment is
// not read for one.
void ApplyLaunchLinks(SessionClient& client, const std::string& target,
                      const HeadlessOptions& options, SessionClient::CreateOptions& create) {
    create.group = options.group;
    if (!options.resume_session_id.empty()) return;
    create.launched_by_session_id = options.parent_session_id;
    if (options.no_parent) return;
    const bool want_parent = options.parent_session_id.empty();
    const bool want_group = options.group.empty();
    const auto env_session = common::LookupEnv("MINIMAL_SESSION_ID");
    const auto env_group = common::LookupEnv("MINIMAL_GROUP_ID");
    if ((!want_parent || !env_session) && (!want_group || !env_group)) return;
    const auto env_server = common::LookupEnv("MINIMAL_SERVER");
    std::string env_target;
    if (env_server) {
        try {
            env_target = minimal::client::ResolveServerTarget(*env_server);
        } catch (const std::exception&) {
        }
    }
    // Both sides in one form: a socket path reached two ways (a "." or a
    // doubled slash) is still the same server.
    const auto normal = [](const std::string& value) {
        constexpr std::string_view kScheme = "unix://";
        if (value.rfind(kScheme, 0) != 0) return value;
        return std::string(kScheme) +
               std::filesystem::path(value.substr(kScheme.size())).lexically_normal().string();
    };
    if (env_target.empty() || normal(env_target) != normal(target)) {
        // Named for what was set: a run may inherit only the group.
        const bool session_link = want_parent && env_session;
        const bool group_link = want_group && env_group;
        const char* what = session_link && group_link ? "session and group"
                           : session_link             ? "session"
                                                      : "group";
        if (env_server) {
            std::fprintf(stderr,
                         "minimal: not linking this run to the %s that started it: that one "
                         "ran on another server (%s)\n",
                         what, env_server->c_str());
        } else {
            std::fprintf(stderr,
                         "minimal: not linking this run to the %s that started it: "
                         "MINIMAL_SERVER, the server it ran on, is not set\n",
                         what);
        }
        return;
    }
    if (want_parent && env_session) {
        const auto row = client.GetSession(*env_session);
        if (row.status.ok()) {
            create.launched_by_session_id = *env_session;
        } else {
            std::fprintf(stderr,
                         "minimal: not linking this run to session %s (MINIMAL_SESSION_ID): %s\n",
                         env_session->c_str(), row.status.error_message().c_str());
        }
    }
    if (want_group && env_group) {
        const auto group =
            client.GetGroup(*env_group, minimal::client::CurrentProjectRootOrEmpty());
        if (group.status.ok() && group.response.deleted_at_unix_ms() == 0) {
            create.group = *env_group;
        } else {
            std::fprintf(stderr, "minimal: not joining group %s (MINIMAL_GROUP_ID): %s\n",
                         env_group->c_str(),
                         group.status.ok() ? "it was deleted"
                                           : group.status.error_message().c_str());
        }
    }
}

// Why a run cannot continue a session another client has open, or nullopt
// when it can. What applies to a live session is applied (--agent, --model,
// --group: RunHeadless); what only a session's start can take is refused,
// never dropped.
std::optional<std::string> LiveSessionRefusal(const HeadlessOptions& options) {
    if (options.command) {
        return std::string("a /command runs only in a session of the run's own; run it in the "
                           "client that has the session open");
    }
    if (options.bypass) {
        return std::string("its permission mode is that client's: --dangerously-bypass cannot "
                           "apply (switch the mode there)");
    }
    if (!options.signals.empty()) {
        return std::string("--signals applies only when a session starts or resumes");
    }
    if (options.max_steps > 0) {
        return std::string("--max-steps applies only when a session starts or resumes");
    }
    if (!options.plugin_options.empty()) {
        return std::string("--plugin-option applies only when a session starts or resumes");
    }
    return std::nullopt;
}

}  // namespace

int RunHeadless(const HeadlessOptions& parsed_options) {
    // `minimal run -`: the prompt is stdin, read here (ParseArgs stays pure) and BEFORE
    // connecting, so an empty pipe fails as a usage error without spawning or
    // dialling a server.
    // `--prompt-file PATH` is the same read from a file.
    HeadlessOptions options = parsed_options;
    if (options.prompt_from_stdin || !options.prompt_file.empty()) {
        const bool from_file = !options.prompt_file.empty();
        const std::string source =
            from_file ? "--prompt-file " + options.prompt_file : std::string("minimal run -");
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
    create.origin = minimal::v1::SESSION_ORIGIN_HEADLESS;
    create.retention_class = options.retention_class;
    ApplyLaunchLinks(client, target, options, create);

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
                    // Refused, never dropped (LiveSessionRefusal's rule): a
                    // flag only a session's start takes has none to go to.
                    const char* start_only = !options.group.empty()             ? "--group"
                                             : !options.signals.empty()         ? "--signals"
                                             : options.max_steps > 0            ? "--max-steps"
                                             : !options.plugin_options.empty()  ? "--plugin-option"
                                             : !options.retention_class.empty() ? "--retention"
                                             : !options.parent_session_id.empty() ? "--parent"
                                                                                  : nullptr;
                    if (start_only != nullptr) {
                        std::fprintf(stderr, "minimal: /%s runs without a session: %s has none "
                                     "to apply to\n", info.name().c_str(), start_only);
                        return kUsage;
                    }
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
                        std::fwrite(result.message().data(), 1, result.message().size(), sink);
                        if (result.message().back() != '\n') std::fputc('\n', sink);
                    }
                    // Not OK is never 0: a script asked for the command's
                    // effect and did not get it. A decline is cancelled (4),
                    // as an interrupt is, not a failure (3).
                    switch (result.status()) {
                        case minimal::v1::COMMAND_STATUS_OK: return kOk;
                        case minimal::v1::COMMAND_STATUS_CANCELLED: return kCancelled;
                        default: return kModelError;
                    }
                }
            }
        }
    }

    auto created = client.CreateSession(create);
    const auto open_elsewhere = [&] {
        return !created.status.ok() &&
               created.status.error_code() == grpc::StatusCode::ALREADY_EXISTS &&
               !options.resume_session_id.empty();
    };
    std::optional<minimal::client::SessionClient::GetSessionResult> row;
    if (open_elsewhere()) {
        row = client.GetSession(options.resume_session_id);
        // Let go between the refusal and the lookup (the other client ended
        // it, or a finished run was collected): a resume now just works.
        if (row->status.ok() && !row->summary.is_live()) {
            created = client.CreateSession(create);
            if (open_elsewhere()) row = client.GetSession(options.resume_session_id);
        }
    }
    // ANOTHER CLIENT HAS IT OPEN. A resume refuses a session that is open and
    // attached or busy (ALREADY_EXISTS: two live instances on one transcript
    // would interleave appends) -- a TUI watching this run, another `minimal
    // run` continuing it. Failing there left a tool's `minimal run --resume
    // ID` unable to continue a session someone was merely watching. So the
    // run attaches to the live session instead and submits its turn there,
    // queued behind whatever runs, and reports that turn alone (RunLiveTurn). Everything
    // the refusal could have been about besides liveness (the preset, model,
    // group) was checked before it.
    const bool live = open_elsewhere();
    std::string session_id = created.session_id;
    minimal::v1::SessionSummary summary = created.summary;
    if (live) {
        if (!row->status.ok()) {
            std::fprintf(stderr, "could not resume a session: %s\n",
                         row->status.error_message().c_str());
            return kUnavailable;
        }
        if (const auto refusal = LiveSessionRefusal(options)) {
            std::fprintf(stderr, "could not resume session %s: another client has it open, and %s\n",
                         options.resume_session_id.c_str(), refusal->c_str());
            return kUsage;
        }
        session_id = options.resume_session_id;
        summary = row->summary;
        // --group on a resume joins a session in no group (the resume already
        // refused any other group): durably, as `minimal group add` would. The
        // running instance keeps the plugin options it started with.
        if (!options.group.empty() && summary.group_id().empty()) {
            minimal::v1::UpdateGroupRequest join;
            join.mutable_group()->set_ref(options.group);
            join.mutable_group()->set_project_root(summary.project_root());
            join.add_add_session_ids(session_id);
            const auto joined = client.UpdateGroup(join);
            if (!joined.status.ok()) {
                std::fprintf(stderr, "could not join the group: %s\n",
                             joined.status.error_message().c_str());
                return joined.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT
                           ? kUsage
                           : kUnavailable;
            }
            summary.set_group_id(joined.response.group_id());
            summary.set_group_name(joined.response.name());
        }
    } else if (!created.status.ok()) {
        std::fprintf(stderr, "%s a session: %s\n",
                     options.resume_session_id.empty() ? "could not create" : "could not resume",
                     created.status.error_message().c_str());
        // A request the server calls malformed -- an unknown class, group or
        // --parent, a resume naming another group -- is the caller's to fix.
        return created.status.error_code() == grpc::StatusCode::INVALID_ARGUMENT ? kUsage
                                                                                  : kUnavailable;
    }

    // THE SESSION ID, out where its consumer can find it. Without this the
    // create-then-resume scripting loop (`minimal run "task"` today, `minimal
    // run --resume <id> "continue"` tomorrow) had no answer: the id only lived
    // in the database. jsonl puts it IN BAND as the stream's first line (a
    // hand-built object -- it comes from the CreateSession response, not a
    // ServerEvent, so the JSONL mapping never sees it); text mode keeps
    // stdout pure assistant output for piping and prints to stderr instead.
    if (options.jsonl) {
        nlohmann::json line;
        line["type"] = "session_created";
        line["session_id"] = session_id;
        // The run group, by id and public name: what a later call passes as
        // --group (a `new:` group's name may carry a collision suffix).
        line["group_id"] = summary.group_id();
        line["group_name"] = summary.group_name();
        // Continued in the live session another client has open, not a
        // fresh instance of it.
        if (live) line["attached"] = true;
        PrintJsonLine(line);
    } else {
        std::fprintf(stderr, live ? "[session %s, attached]\n" : "[session %s]\n",
                     session_id.c_str());
        if (!summary.group_id().empty()) {
            std::fprintf(stderr, "[group %s %s]\n", summary.group_id().c_str(),
                         summary.group_name().c_str());
        }
    }

    // A run that made a session and fails with nothing in it -- its prompt
    // refused by the input gate, an unknown /command -- removes it: else
    // every such run left a 0-message "(unnamed)" row in `sessions list` and
    // the picker, with nothing to resume. Judged by the store when the run
    // ends (every return below; the stream is closed by then, so the session
    // is detached and the delete closes it): any message, or a run it
    // launched, keeps it. Not a run that succeeded (a session command that
    // set the new session up appends nothing, and is what was asked), nor a
    // resumed or attached session -- it was there before this run.
    struct DiscardIfEmpty {
        SessionClient& client;
        const std::string& session_id;
        bool armed;
        int exit_code = kOk;
        ~DiscardIfEmpty() {
            if (!armed || exit_code == kOk) return;
            const auto row = client.GetSession(session_id);
            if (!row.status.ok() || row.summary.message_count() != 0 ||
                row.summary.child_count() != 0) {
                return;
            }
            const auto status = client.DeleteSession(session_id);
            if (status.ok()) {
                std::fprintf(stderr, "[session %s removed: nothing ran in it]\n",
                             session_id.c_str());
            } else {
                std::fprintf(stderr, "[session %s is empty; removing it failed: %s]\n",
                             session_id.c_str(), status.error_message().c_str());
            }
        }
    } discard_if_empty{client, session_id, !live && options.resume_session_id.empty()};
    const auto ended = [&discard_if_empty](int exit_code) {
        discard_if_empty.exit_code = exit_code;
        return exit_code;
    };

    TurnOutcome outcome;
    TextOutput text_output(/*buffered=*/isatty(STDOUT_FILENO) == 0);
    // One attach stream per owned run's task. Attaching is a PROTOCOL
    // OBLIGATION: an owned run no client attaches to is terminated by the
    // server's initial-attach guard. Each thread pumps the run's events until
    // its task's turn completes, then closes the stream (which detaches; the
    // server's lifetime rules own the run from there). Every owned run below
    // this session -- a child's children included, at any depth -- is
    // announced on THIS stream (the server tells every session above a run in
    // its unit), so this one loop attaches them all.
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
    // A turn of the run's has not reported its end yet: the one it submits,
    // from the submit on -- whether or not its TurnStartedEvent has been
    // read -- and each wake turn from its start. A Ctrl-C lets it report
    // that end before terminating the session: a turn may have finished
    // server-side, its result with it, while its events are still on the
    // way, and terminating at once lost them. A command that submits no
    // turn clears it with its result.
    std::atomic<bool> turn_owed{true};
    // The run is over: nothing more will arrive for a cancel to wait on.
    std::atomic<bool> run_over{false};
    // Makes the watcher's "not over yet, so interrupted" one step against
    // unwire's run_over: checked and stored apart, a signal racing the run's
    // end latched `interrupted` after run_over was published and turned a
    // finished run into a cancelled one (exit 4).
    std::mutex run_end_mutex;

    // Shared by the ordinary turn path (RunTurn, below) and a command whose
    // CommandResult carries submitted_turn (right below): both need to print
    // events and derive an exit code the same way, and a queued turn's own
    // output is otherwise indistinguishable from one this process started
    // directly.
    // A switch of the live path (--agent/--model on a session another client
    // has open) the session refused: its turn was never sent.
    bool switch_refused = false;
    const auto on_turn_event = [&](const minimal::v1::ServerEvent& event) {
        if (event.has_command_result()) {
            // Only the live path's switches reach here (RunLiveTurn hands on
            // the run's own results alone).
            if (event.command_result().status() != minimal::v1::COMMAND_STATUS_OK) {
                if (options.jsonl) PrintJsonLine(minimal::client::ServerEventToJsonLine(event));
                switch_refused = true;
                std::fprintf(stderr, "could not switch the session: %s\n",
                             event.command_result().message().c_str());
                return false;
            }
            if (options.jsonl) PrintJsonLine(minimal::client::ServerEventToJsonLine(event));
            return true;
        }
        if (event.has_turn_canceled()) {
            // The run's queued turn, withdrawn by another client before it
            // ran (its CancelQueuedTurn, or a cancel that flushed the queue).
            if (options.jsonl) PrintJsonLine(minimal::client::ServerEventToJsonLine(event));
            if (event.turn_canceled().removed()) outcome.withdrawn = true;
            return !event.turn_canceled().removed();
        }
        if (event.has_turn_started() && !options.jsonl && !options.result_only) {
            text_output.Separate();
        }
        PrintTurnEvent(event, options.jsonl, options.result_only, text_output);
        outcome.Observe(event);
        if (event.has_turn_started()) turn_owed.store(true, std::memory_order_release);
        if (event.has_turn_completed() || event.has_session_ended()) {
            turn_owed.store(false, std::memory_order_release);
        }

        if (event.has_background_task() ||
            (event.has_session_launched() && event.session_launched().owned())) {
            saw_detached = true;
        }
        // Nothing can wake it -- unless a Ctrl-C is ending the session: the
        // stream stays open for that Terminate, and the SessionEndedEvent
        // it brings ends the read.
        if (event.has_turn_completed() && !saw_detached &&
            !interrupted.load(std::memory_order_acquire)) {
            return false;
        }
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

        // Attaching to an owned run is a CLIENT PROTOCOL OBLIGATION, not a
        // TUI behaviour: an unattached one is killed by the server's
        // initial-attach guard. The attach runs on its own thread so the
        // parent's stream keeps pumping; jsonl merges the run's events by
        // session_id, text mode discards them. A run that is not owned (a
        // `minimal run` a tool started) has a client of its own.
        if (event.has_session_launched() && event.session_launched().owned()) {
            const std::string child_id = event.session_launched().session_id();
            if (!options.jsonl) {
                std::fprintf(stderr, "\n[subagent %s started]\n", child_id.c_str());
            }
            child_attaches.emplace_back([&client, &interrupted, child_id, jsonl = options.jsonl] {
                // Per attach: the callback runs on this thread alone.
                bool child_detached = false;
                const auto status = client.Attach(child_id, [jsonl, &child_detached](const minimal::v1::ServerEvent& child_event) {
                    // A run in its unit is announced on this session's
                    // stream as well, which prints it and attaches it: once,
                    // there. A run outside any unit (a `minimal run` the
                    // child's process started) reaches the child alone.
                    const bool unit_launch =
                        (child_event.has_session_launched() &&
                         !child_event.session_launched().root_session_id().empty()) ||
                        (child_event.has_session_launch_ended() &&
                         !child_event.session_launch_ended().root_session_id().empty());
                    if (jsonl && !unit_launch) {
                        PrintJsonLine(minimal::client::ServerEventToJsonLine(child_event));
                    }
                    // The child's one turn ends at turn_completed -- or the
                    // child is killed server-side (a cancelled blocking
                    // spawn), which now arrives as session_ended instead of
                    // silence. Nothing follows either signal, and staying
                    // attached would hold the session open. Closing the
                    // stream detaches. A turn that left work running (a
                    // background task, a run of its own) has a wake turn
                    // still to come: the read then ends at its settle, as
                    // the root's does.
                    if (child_event.has_background_task() ||
                        (child_event.has_session_launched() &&
                         child_event.session_launched().owned())) {
                        child_detached = true;
                    }
                    if (child_event.has_session_ended() || child_event.has_session_idle()) {
                        return false;
                    }
                    return !(child_event.has_turn_completed() && !child_detached);
                });
                // Said, not dropped: an attach that failed loses the child's
                // events (jsonl) and, unattended, the child itself (the
                // server's initial-attach guard ends it). Not after a Ctrl-C:
                // the terminate ends the child too, and its attach with it.
                if (!status.ok() && status.error_code() != grpc::StatusCode::CANCELLED &&
                    !interrupted.load(std::memory_order_acquire)) {
                    std::fprintf(stderr, "warning: could not follow subagent %s: %s\n",
                                 child_id.c_str(), status.error_message().c_str());
                }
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
    const auto finish_run = [&](const grpc::Status& status) -> int {
        join_children();

        if (!options.jsonl && !options.result_only) text_output.End();

        // In result mode the result is the whole output -- printed even when
        // the run then failed (a later wake turn's provider error, a broken
        // stream, an interrupt): the result was produced, and the exit code
        // says what came after it.
        if (options.result_only && outcome.result) {
            const std::string line = *outcome.result + "\n";
            std::fwrite(line.data(), 1, line.size(), stdout);
            std::fflush(stdout);
        }
        // The interrupt first, as RunWatch has it: a stream that broke after
        // Ctrl-C is still the user's cancel (4).
        if (interrupted.load(std::memory_order_acquire)) return kCancelled;
        if (!status.ok()) {
            std::fprintf(stderr, "stream ended with an error: %s\n",
                         status.error_message().c_str());
            return kUnavailable;
        }
        if (switch_refused) return kUnavailable;
        const auto verdict = outcome.Verdict(options.jsonl);
        // Exit 2 with nothing said read as a clean run that exited oddly.
        const auto stopped_short = [&] {
            if (outcome.exit_code == kTruncated && !options.jsonl &&
                !outcome.truncation.empty()) {
                std::fprintf(stderr, "stopped short: %s\n", outcome.truncation.c_str());
            }
            return outcome.exit_code;
        };
        if (options.result_only && !outcome.result && !verdict) {
            // Its absence is a failure of the run's contract even when the
            // turn itself ended cleanly (a preset without tool_choice:
            // required that answered in prose).
            std::fprintf(stderr, "the turn produced no structured result\n");
            return outcome.exit_code == kOk ? kNoResult : stopped_short();
        }
        if (verdict) return *verdict;
        return stopped_short();
    };

    const auto finish = [&](const grpc::Status& status) { return ended(finish_run(status)); };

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
        cancel_watcher = std::thread([&turn_handle, &turn_handle_ready, &interrupted,
                                      &turn_owed, &run_over, &run_end_mutex, live] {
            char byte = 0;
            ssize_t n;
            do {
                n = read(g_cancel_pipe[0], &byte, 1);
            } while (n == -1 && errno == EINTR);
            if (n != 1 || byte != 'c') return;
            // A second signal kills instead of deferring -- from now, not
            // after the waits below: nothing reads the pipe again, so a
            // second Ctrl-C inside them was swallowed.
            RestoreDefaultHandlers();
            // The run publishes the handle before its first event; allow a
            // short window for that rather than dropping a cancel that raced
            // the turn's start.
            for (std::chrono::milliseconds waited{0};
                 !turn_handle_ready.load(std::memory_order_acquire) &&
                 !run_over.load(std::memory_order_acquire) && waited < kHeadlessCancelWait;
                 waited += kHeadlessCancelPoll) {
                std::this_thread::sleep_for(kHeadlessCancelPoll);
            }
            if (!turn_handle_ready.load(std::memory_order_acquire)) return;   // nothing to cancel
            // The run's outcome is decided already: a signal now is past the
            // run, not an interrupt of it, and must not turn a finished run
            // into a cancelled one or end its session.
            {
                std::lock_guard<std::mutex> lock(run_end_mutex);
                if (run_over.load(std::memory_order_acquire)) return;
                interrupted.store(true, std::memory_order_release);
            }
            // Cancel the running turn, then end the session: detached work
            // it still runs dies with it (SIGTERM first), rather than keeping
            // this process waiting for results nobody wants. Terminate, not a
            // bare close: closing the stream only detaches, and the session
            // would run on unobserved.
            turn_handle->Cancel();
            // Terminate half-closes the stream, and events past that are not
            // delivered: terminating at once cost the cancelled turn its
            // TurnCompletedEvent, the jsonl stream's record of how it ended
            // and result mode's result. Owed from the submit, not from a
            // TurnStartedEvent read: the signal may land before that read.
            //
            // On a session another client has open the run withdraws or
            // cancels its own turn (RunLiveTurn), queued or running, and ends
            // with it: waited for whole, then a detach -- the session is not
            // the run's to end.
            for (std::chrono::milliseconds waited{0};
                 (live || turn_owed.load(std::memory_order_acquire)) &&
                 !run_over.load(std::memory_order_acquire) && waited < kHeadlessCancelSettleWait;
                 waited += kHeadlessCancelPoll) {
                std::this_thread::sleep_for(kHeadlessCancelPoll);
            }
            turn_handle->Terminate();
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
        {
            std::lock_guard<std::mutex> lock(run_end_mutex);
            run_over.store(true, std::memory_order_release);
        }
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
        // see. The decline is the asker's safe option, what Escape answers in
        // the TUI, so the command reports it as the user backing out
        // (cancelled, exit 4); with none, nothing is answered.
        // --dangerously-bypass says "assume yes" here too, consistently.
        invocation.on_confirm = [&options](const minimal::v1::ConfirmationRequest& request) {
            if (!options.bypass) return request.safe_option();
            return request.options_size() > 0 ? request.options(0) : std::string();
        };

        // One stream for the command AND the turn it may submit (RunCommand
        // follows it to its TurnCompletedEvent), so a prompt command's turn is
        // observed -- output, exit code, structured result -- exactly as if
        // the run had been given the composed prompt directly -- Ctrl-C
        // included: the handle cancels the submitted turn and ends the
        // session, whichever phase the command is in.
        bool submitted_turn = false;
        bool command_failed = false;
        bool command_cancelled = false;
        const auto command_status = client.RunCommand(
            session_id, invocation, [&](const minimal::v1::ServerEvent& event) {
                if (!event.has_command_result()) return on_turn_event(event);
                const auto& result = event.command_result();
                submitted_turn = result.submitted_turn();
                if (!submitted_turn) turn_owed.store(false, std::memory_order_release);
                // Not OK is never 0: the run did not do what was asked. A
                // decline is cancelled, as an interrupt is.
                if (result.status() == minimal::v1::COMMAND_STATUS_CANCELLED) {
                    command_cancelled = true;
                } else if (result.status() != minimal::v1::COMMAND_STATUS_OK) {
                    command_failed = true;
                }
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
                    std::fwrite(result.message().data(), 1, result.message().size(), sink);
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
        // Interrupted first, as finish_run does: the watcher's Cancel or
        // Terminate can end the stream non-OK, and that is the Ctrl-C's doing.
        if (interrupted.load(std::memory_order_acquire)) return ended(kCancelled);
        if (!command_status.ok()) {
            std::fprintf(stderr, "stream ended with an error: %s\n",
                         command_status.error_message().c_str());
            return ended(kUnavailable);
        }
        if (outcome.session_ended) {
            std::fprintf(stderr, "the session was terminated by the server\n");
            return ended(kUnavailable);
        }
        if (command_failed || outcome.saw_error) return ended(kModelError);
        return ended(command_cancelled ? kCancelled : kOk);
    }

    if (live) {
        // The turn on the live session: the same events, outcome and exit
        // rules as a turn of its own (on_turn_event), for the run's turn
        // alone. Ctrl-C withdraws or cancels that turn and DETACHES -- the
        // session is the other client's to end.
        minimal::client::SessionClient::LiveTurnOptions turn;
        turn.text = options.prompt;
        // --agent / --model replace the session's durably, as on any resume:
        // switched before the turn, at the turn boundary (which waits out a
        // running turn). One the session already runs is no switch, and no
        // wait.
        if (options.agent_preset != summary.agent_preset()) turn.agent_preset = options.agent_preset;
        if (options.model != summary.model()) turn.model = options.model;
        const auto status =
            client.RunLiveTurn(session_id, turn, on_turn_event, publish_turn_handle);
        unwire();
        return finish(status);
    }
    const auto status = client.RunTurn(session_id, options.prompt, on_turn_event,
                                       publish_turn_handle, /*until_idle=*/true);
    unwire();
    return finish(status);
}

}  // namespace minimal::client::app

namespace minimal::client::app {

namespace {

int WatchUsage(const std::string& error) {
    if (!error.empty()) std::fprintf(stderr, "%s\n\n", error.c_str());
    std::fputs(minimal::client::WatchUsageText().c_str(), stderr);
    return kUsage;
}

}  // namespace

int RunWatch(const std::vector<std::string>& args) {
    // The main command line's rules: a value is never flag-shaped
    // (--flag=value when it is), and anything unrecognised is an error.
    std::string session_id;
    std::string target = minimal::client::DefaultServerTarget();
    bool autospawn = true;
    bool allow_version_mismatch = false;
    bool jsonl = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--help" || arg == "-h") {
            std::fputs(minimal::client::WatchUsageText().c_str(), stdout);
            return kOk;
        }
        std::string name = arg;
        std::optional<std::string> value;
        if (const auto eq = arg.find('='); arg.rfind("--", 0) == 0 && eq != std::string::npos) {
            name = arg.substr(0, eq);
            value = arg.substr(eq + 1);
        }
        const auto take_value = [&]() -> std::optional<std::string> {
            if (value) return value->empty() ? std::nullopt : value;
            if (i + 1 < args.size() && !(args[i + 1].size() > 1 && args[i + 1][0] == '-')) {
                return args[++i];
            }
            return std::nullopt;
        };
        if (name == "--no-autospawn") {   // as sessions and group take it: =true or =false
            if (value && *value != "true" && *value != "false") {
                return WatchUsage("--no-autospawn= expects true or false, got '" + *value + "'");
            }
            autospawn = value && *value == "false";
        } else if (name == "--allow-version-mismatch") {   // as the TUI and run take it
            if (value && *value != "true" && *value != "false") {
                return WatchUsage("--allow-version-mismatch= expects true or false, got '" +
                                  *value + "'");
            }
            allow_version_mismatch = !value || *value == "true";
        } else if (name == "--server") {
            const auto server = take_value();
            if (!server) return WatchUsage("--server needs a value");
            // ResolveServerTarget reads "" as the default socket.
            if (server->empty()) return WatchUsage("--server needs a target");
            try {
                target = minimal::client::ResolveServerTarget(*server);
            } catch (const std::exception& error) {
                return WatchUsage(std::string("--server: ") + error.what());
            }
        } else if (name == "--output-format") {
            const auto format = take_value();
            if (!format || (*format != "text" && *format != "jsonl")) {
                return WatchUsage("--output-format takes text or jsonl");
            }
            jsonl = *format == "jsonl";
        } else if (arg.size() > 1 && arg[0] == '-') {
            return WatchUsage("unexpected argument: " + arg);
        } else if (session_id.empty()) {
            session_id = arg;
        } else {
            return WatchUsage("watch takes one session id");
        }
    }
    if (session_id.empty()) return WatchUsage("watch takes one session id");

    const auto connected = ConnectOrReport(target, autospawn, allow_version_mismatch);
    if (!connected) return kUnavailable;
    SessionClient& client = *connected;

    // Ctrl-C leaves (EndSession{DETACH}): the session is whoever drives it's.
    // The cancel pipe's watcher, as for a turn: the handler only writes.
    std::shared_ptr<minimal::client::SessionClient::TurnHandle> handle;
    std::atomic<bool> handle_ready{false};
    std::atomic<bool> interrupted{false};
    const bool wired = pipe(g_cancel_pipe) == 0;
    if (!wired) g_cancel_pipe[0] = g_cancel_pipe[1] = -1;
    std::thread leaver;
    if (wired) {
        InstallCancelHandlers();
        leaver = std::thread([&handle, &handle_ready, &interrupted] {
            char byte = 0;
            ssize_t n;
            do {
                n = read(g_cancel_pipe[0], &byte, 1);
            } while (n == -1 && errno == EINTR);
            if (n != 1 || byte != 'c') return;
            RestoreDefaultHandlers();   // a second signal kills
            // Before the handle: the publication sees the flag and leaves.
            // Sequentially consistent, with the publication's pair below:
            // one side always sees the other's store (both may Terminate,
            // which is idempotent).
            interrupted.store(true);
            if (handle_ready.load()) handle->Terminate();
        });
    }

    TextOutput text_output(/*buffered=*/isatty(STDOUT_FILENO) == 0);
    bool ended = false;
    const auto status = client.Observe(
        session_id,
        [&](const minimal::v1::ServerEvent& event) {
            if (!jsonl && event.has_turn_queued() && !event.turn_queued().steered()) {
                // Text shows the conversation: the prompt a turn answers.
                text_output.Commit();
                std::fprintf(stdout, "\n> %s\n", event.turn_queued().text().c_str());
                std::fflush(stdout);
            }
            if (!jsonl && event.has_resync_required()) {
                const auto& resync = event.resync_required();
                const bool followed = resync.reason() == "resumed";
                if (!followed && resync.reason() != "late_attach") {
                    std::fprintf(stderr, "warning: events were dropped (%s); output may be "
                                         "incomplete\n",
                                 resync.reason().c_str());
                } else {
                    // Followed onto a resumed instance that had already
                    // finished turns: the stream joins it only once it is
                    // open, and a turn quicker than that said its words to
                    // nobody here. Not on a first join: what ran before the
                    // watch is the session's history, and saying so on every
                    // join of a session with any would be noise.
                    const std::uint64_t missed = resync.turns_completed();
                    if (followed && missed > 0) {
                        std::fprintf(stderr,
                                     "[%llu turn%s ran before the watch joined: see the "
                                     "transcript]\n",
                                     static_cast<unsigned long long>(missed),
                                     missed == 1 ? "" : "s");
                    }
                    if (resync.turn_in_flight()) {
                        // Its prompt and first words went by before the
                        // watch: without a word, the text would read as the
                        // whole turn. A "resumed" one too, for the same
                        // reason as above. Each notice is its own gap, so
                        // each is said.
                        std::fputs("[joined mid-turn: its earlier output is in the transcript]\n",
                                   stderr);
                    }
                }
            }
            if (!jsonl && event.has_session_launched()) {
                // A run under the watched one is a session of its own: its
                // words are not in this stream, its id is what to watch.
                const auto& launched = event.session_launched();
                std::fprintf(stderr, "\n[%s %s started]\n",
                             launched.owned() ? "subagent" : "run",
                             launched.session_id().c_str());
            }
            PrintTurnEvent(event, jsonl, /*result_only=*/false, text_output);
            if (!jsonl && event.has_turn_completed()) {
                // Flushed: on a pipe, a reader by lines would otherwise get
                // the turn's last line only with the next turn's output.
                std::fputc('\n', stdout);
                std::fflush(stdout);
            }
            if (event.has_session_ended()) ended = true;
            return true;
        },
        [&handle, &handle_ready, &interrupted](
            const std::shared_ptr<minimal::client::SessionClient::TurnHandle>& published) {
            handle = published;
            handle_ready.store(true);
            // A Ctrl-C before the stream existed: leave as soon as it does
            // (latched by the handle until then).
            if (interrupted.load()) published->Terminate();
        });
    if (wired) {
        const char wake = 'q';
        const ssize_t ignored = write(g_cancel_pipe[1], &wake, 1);
        (void)ignored;
        leaver.join();
        RestoreDefaultHandlers();
        CloseCancelPipe();
    }
    text_output.Commit();
    if (!status.ok() && !interrupted.load(std::memory_order_acquire)) {
        if (status.error_code() == grpc::StatusCode::NOT_FOUND) {
            std::fprintf(stderr, "session %s is not running here (minimal sessions show %s)\n",
                         session_id.c_str(), session_id.c_str());
        } else {
            std::fprintf(stderr, "stream ended with an error: %s\n",
                         status.error_message().c_str());
        }
        return kUnavailable;
    }
    if (ended && !jsonl) std::fprintf(stderr, "[session %s ended]\n", session_id.c_str());
    return kOk;
}

}  // namespace minimal::client::app
