#include "commands_md.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <sys/wait.h>
#include <unistd.h>

#include "minimal/commands/command_context.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/confirmation_broker.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/sidecar/drain.hpp"
#include "minimal/sidecar/process.hpp"

// POSIX declares it in <unistd.h> only under feature-test macros that C++ mode
// does not guarantee; declare it ourselves. Same precedent as
// tools-bash/bash_session_state.cpp.
extern char** environ;

namespace minimal::commands_md {

namespace {

// --- environment allowlist ------------------------------------------------------
//
// A generator runs with a FILTERED environment, never the server's own: the
// server process's env carries every credential it holds (provider API keys
// read through "env:" references, operator exports), and a command file naming a
// generator that reads $ANTHROPIC_API_KEY must not be handed it silently.
// Mirrors tools-bash's allowlist (bash_session_state.cpp) -- not shared code
// (this plugin's own consumer-first rule: promote to a shared header only
// when a second real consumer appears), same intersection of "what a
// generator legitimately needs" ($PATH, $HOME, ...) and "nothing it has no
// business reading".
constexpr const char* kEnvAllowlist[] = {
    "PATH", "HOME", "USER", "LOGNAME", "SHELL", "TERM", "TERM_PROGRAM", "LANG", "TMPDIR",
};
constexpr const char* kEnvAllowlistPrefixes[] = {"LC_"};

// The allowlisted slice of the server's environment -- the child's FULL
// environment (sidecar::LaunchSpec::env is not a delta).
std::map<std::string, std::string> BuildAllowlistedEnv() {
    std::map<std::string, std::string> env;
    if (environ == nullptr) return env;
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const char* equals = std::strchr(*entry, '=');
        if (equals == nullptr || equals == *entry) continue;  // malformed / empty key
        std::string key(*entry, equals - *entry);
        const bool allowed =
            std::any_of(std::begin(kEnvAllowlist), std::end(kEnvAllowlist),
                        [&](const char* name) { return key == name; }) ||
            std::any_of(std::begin(kEnvAllowlistPrefixes), std::end(kEnvAllowlistPrefixes),
                        [&](const char* prefix) { return key.rfind(prefix, 0) == 0; });
        if (allowed) env.emplace(std::move(key), equals + 1);
    }
    return env;
}

// --- process runner -----------------------------------------------------------
//
// Over the shared sidecar launcher (src/server/sidecar), not a private
// fork/exec: it owns the async-signal-safety rules, setsid + group kill, the
// rlimit backstops, the process-exit pgid sweep, stdin=/dev/null, and the
// bounded reap. What stays here is this plugin's own policy: stdout is the
// value, stderr the error narrative, and the output cap KILLS the generator
// and keeps the capped bytes (the confirm flow submits exactly those -- a
// second, uncapped run would repeat the generator's side effects).

struct RunOutcome {
    bool ok = false;
    std::string output;       // stdout (exactly cap-bounded when exceeded_cap)
    std::string error;        // reason when !ok, stderr included
    bool exceeded_cap = false;
    bool cancelled = false;   // `cancelled` fired: the user cancelled, or the session ended
};

// `live`: where what the generator prints is ALSO shown while it runs (the
// command's RunReporter, bound to this source's run id) -- stdout up to the
// cap, stderr up to kStderrCapBytes, so the live copy is bounded by the same
// limits as the kept one.
RunOutcome RunProcess(const std::vector<std::string>& argv, const std::filesystem::path& cwd,
                      int timeout_seconds, std::size_t cap_bytes,
                      const std::function<bool()>& cancelled,
                      const std::function<void(std::string_view)>& live) {
    RunOutcome outcome;

    sidecar::LaunchSpec spec;
    spec.argv = argv;
    spec.cwd = cwd;
    spec.env = BuildAllowlistedEnv();
    spec.pipes = {
        sidecar::PipePlan{sidecar::PipePlan::ChildEnd::kWrite, {{STDOUT_FILENO, false}}},
        sidecar::PipePlan{sidecar::PipePlan::ChildEnd::kWrite, {{STDERR_FILENO, false}}},
    };
    spec.cpu_seconds = sidecar::CpuBackstopSeconds(std::chrono::seconds(timeout_seconds));

    auto launched = sidecar::Launch(spec);
    if (!launched.ok) {
        outcome.error = "could not execute: " + launched.spawn_error;
        return outcome;
    }
    if (!launched.warnings.empty()) common::DefaultLogger().warn("{}", launched.warnings);

    // stdout accumulates HERE, through the kCapped sink's live tap, so the cap
    // can stop the run: the tap latches the overrun and StopCheck -- polled at
    // the top of every drain slice -- ends the drain, which kills the group.
    // The sink's own buffer is unused, hence its 1-byte cap.
    std::string out_buf;
    bool exceeded_cap = false;
    std::vector<sidecar::PipeSink> sinks(2);
    sinks[0].mode = sidecar::PipeSink::Mode::kCapped;
    sinks[0].cap = 1;
    sinks[0].emit = [&](std::string_view chunk) {
        if (exceeded_cap) return;
        const std::size_t room = cap_bytes - out_buf.size();
        out_buf.append(chunk.substr(0, room));
        if (live) live(chunk.substr(0, room));
        // Zero is a real cap (`output_cap: {max: 0}` = no output tolerated),
        // never "unset": cap_bytes is always concrete.
        if (chunk.size() > room) exceeded_cap = true;
    };
    sinks[1].mode = sidecar::PipeSink::Mode::kCapped;
    sinks[1].cap = kStderrCapBytes;
    std::size_t live_err = 0;
    sinks[1].emit = [&](std::string_view chunk) {
        const auto room = static_cast<std::size_t>(kStderrCapBytes) - live_err;
        if (room == 0 || !live) return;
        live(chunk.substr(0, room));
        live_err += std::min(room, chunk.size());
    };

    // `timeout: 0` is "no deadline", which is DrainOptions' own 0.
    sidecar::DrainOptions options;
    options.timeout_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds(timeout_seconds))
            .count();

    // Polled every drain slice (DrainOptions::slice_ms): a cancel kills the
    // generator's group within one slice instead of leaving the session worker
    // parked until the source's timeout.
    const auto drained = sidecar::DrainAndReap(
        std::move(launched), std::move(sinks), options,
        [&exceeded_cap, &cancelled] { return exceeded_cap || (cancelled && cancelled()); });
    const std::string& err_text = drained.sinks[1].text;
    const auto with_stderr = [&err_text](std::string message) {
        if (!err_text.empty()) message += "; stderr: " + err_text;
        return message;
    };

    if (exceeded_cap) {
        outcome.exceeded_cap = true;
        outcome.output = std::move(out_buf);
        return outcome;
    }
    if (drained.cancelled) {
        outcome.cancelled = true;
        outcome.error = "cancelled";
        return outcome;
    }
    if (drained.timed_out) {
        outcome.error = with_stderr("timed out after " + std::to_string(timeout_seconds) + "s");
        return outcome;
    }
    // An I/O failure mid-drain or a lost reap: the buffered stdout may be
    // partial and the exit status is unknown -- never ship it as a success.
    if (drained.io_error) {
        outcome.error = "reading generator output failed: " + drained.io_error_message;
        return outcome;
    }
    if (drained.reap_error) {
        outcome.error = "generator exit status could not be determined";
        return outcome;
    }
    const int status = drained.wait_status;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        // 127 included: from the launcher it means chdir/exec failed, from
        // `sh -c` an inner command was not found -- either way stderr says
        // which, so it is reported rather than guessed at.
        outcome.error = with_stderr(
            "exit status " + (WIFEXITED(status) ? std::to_string(WEXITSTATUS(status))
                                                : "signal " + std::to_string(WTERMSIG(status))));
        return outcome;
    }

    outcome.ok = true;
    outcome.output = std::move(out_buf);
    return outcome;
}

// --- source argv ----------------------------------------------------------------

// One line saying what a source runs, for its live row: the argv as
// rendered, joined.
std::string DescribeArgv(const std::vector<std::string>& argv) {
    std::string out;
    for (const auto& piece : argv) {
        if (!out.empty()) out += ' ';
        out += piece;
    }
    return out;
}

// A value as JSON text. replace, not throw: generator output need not be
// UTF-8.
std::string JsonText(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// What a template renders against (docs/CONFIGURATION.md § commands/): the
// arguments and the first `ran` sources' output -- every source for the
// body, those before it for a source's `run:` entries. Strings, so each
// renders as the text itself; `output` holds a JSON source's parsed value,
// and `json` each value's JSON text -- a template has no function that
// writes a string as JSON, and a body that is a JSON document needs one.
nlohmann::json TemplateData(const MdCommandSpec& spec, const std::vector<std::string>& positional,
                            const std::map<std::string, std::string>& values,
                            const nlohmann::json& outputs, std::size_t ran) {
    const auto sources = std::span(spec.sources).first(ran);
    nlohmann::json data = nlohmann::json::object();
    nlohmann::json& json = data["json"] = nlohmann::json::object();
    const auto bind = [&](const std::string& name) {
        const std::string& value = values.at(name);
        data[name] = value;
        json[name] = JsonText(value);
    };
    bind("args");
    data["positional"] = positional;
    json["positional"] = nlohmann::json::array();
    for (const auto& value : positional) json["positional"].push_back(JsonText(value));
    for (const auto& name : spec.args) bind(name);
    for (const auto& name : spec.optional) bind(name);
    for (const auto& source : sources) bind(source.name);
    data["output"] = outputs;
    json["output"] = nlohmann::json::object();
    for (const auto& source : sources) {
        if (source.output != SourceOutput::kJson) continue;
        const nlohmann::json& parsed = outputs.at(source.name);
        // A JSON source as its parsed value, as `output.<name>` renders it.
        json[source.name] = JsonText(parsed);
        nlohmann::json& fields = json["output"][source.name] = nlohmann::json::object();
        for (const auto& field : source.fields) fields[field] = JsonText(parsed.at(field));
    }
    return data;
}

}  // namespace

std::string TemplateErrorText(const std::filesystem::path& file, const TextPosition& at,
                              const common::TemplateError& error) {
    std::string message = error.what();
    const auto place = [&file](std::size_t line, std::size_t column) {
        return file.string() + ":" + std::to_string(line) + ":" + std::to_string(column) + ": ";
    };
    if (error.line() == 0) {
        // A body has no start worth naming beyond its file's; an entry does.
        return at.column == 1 && at.verbatim ? file.string() + ": " + message
                                             : place(at.line, at.column) + message;
    }
    // what() leads with the template's own "line:col: ".
    const std::string own =
        std::to_string(error.line()) + ":" + std::to_string(error.column()) + ": ";
    if (message.starts_with(own)) message.erase(0, own.size());
    if (!at.verbatim) {
        return place(at.line, at.column) + message + " (at " + own.substr(0, own.size() - 2) +
               " in the entry)";
    }
    return place(at.line + error.line() - 1,
                 error.line() == 1 ? at.column + error.column() - 1 : error.column()) +
           message;
}

// --- the command ---------------------------------------------------------------

namespace {

class MdCommand : public commands::PromptShorthandCommand {
    using CommandResult = commands::CommandResult;
public:
    explicit MdCommand(MdCommandSpec spec)
        : name_(spec.name),
          file_(spec.source_file),
          trusted_(spec.trusted),
          stamp_(StampOf(file_)),
          current_(MakeVersion(std::move(spec))) {}

    std::string_view Name() const override { return name_; }
    // Views into the current version, which stays alive once replaced (see
    // retired_): served to concurrent callers (ListCommands RPC, /help pool,
    // session workers), who copy them at once.
    std::string_view Summary() const override { return Current()->spec.summary; }
    std::string_view Usage() const override { return Current()->usage; }

    // Re-reads the file when its stamp moved since the last read, or while
    // it is broken. A broken edit keeps the last good version for the
    // listing and is reported until it is fixed; Execute refuses to run it.
    CommandRefresh Refresh() const {
        // Stat under the lock: two refreshes racing must not record an older
        // stamp after a newer one.
        std::lock_guard<std::mutex> lock(mu_);
        const FileStamp now = StampOf(file_);
        CommandRefresh out;
        // A broken file is parsed again on every refresh, whatever its stamp:
        // a fix within one mtime tick at the same size would otherwise go
        // unseen.
        if (!(now == stamp_) || !error_.empty()) {
            stamp_ = now;
            gone_ = !now.exists;
            error_.clear();
            if (!gone_) {
                try {
                    MdCommandSpec spec = ParseCommandFile(file_, trusted_);
                    retired_.push_back(std::move(current_));
                    current_ = MakeVersion(std::move(spec));
                    out.reread = true;
                } catch (const std::exception& e) {
                    error_ = e.what();
                }
            }
        }
        out.gone = gone_;
        out.error = error_;
        return out;
    }

    // Submits a turn by definition: never read-only, never a view.
    CommandResult Execute(commands::CommandContext& context,
                          const commands::CommandArgs& args) override {
        // The file as it is now: an edit runs at once, without a restart; a
        // broken or removed one runs nothing, and says why.
        const CommandRefresh state = Refresh();
        if (state.gone) {
            return CommandResult::Error("/" + name_ +
                                        ": its command file was removed; nothing was run");
        }
        if (!state.error.empty()) {
            return CommandResult::Error("/" + name_ + ": its command file has an error (" +
                                        state.error + "); nothing was run");
        }
        const std::shared_ptr<const Version> version = Current();
        const MdCommandSpec& spec = version->spec;
        // --- bind ---------------------------------------------------------------
        // What the templates read (TemplateData): args[x] is positional x+1,
        // the optional ones fill after the required; each source adds its
        // stdout as it runs (command objects are shared across sessions, so
        // per-invocation state stays local).
        std::map<std::string, std::string> values;
        std::string joined;
        for (std::size_t i = 0; i < args.positional.size(); ++i) {
            if (i > 0) joined += " ";
            joined += args.positional[i];
        }
        values["args"] = joined;
        for (std::size_t i = 0; i < spec.args.size(); ++i) {
            if (i >= args.positional.size()) {
                return CommandResult::Error("missing argument <" + spec.args[i] + ">: usage " +
                                            version->usage);
            }
            values[spec.args[i]] = args.positional[i];
        }
        for (std::size_t i = 0; i < spec.optional.size(); ++i) {
            const std::size_t at = spec.args.size() + i;
            // An unfilled optional is EMPTY: it renders nothing, and an argv
            // entry of nothing else is left out.
            values[spec.optional[i]] = at < args.positional.size() ? args.positional[at] : "";
        }
        // Each JSON source's parsed output, for `output.<name>`; filled as
        // sources run.
        nlohmann::json outputs = nlohmann::json::object();

        // --- evaluate sources, in declaration order ------------------------------
        try {
            // An UNTRUSTED command (project-local: see MdCommandSpec::trusted)
            // must never fork a process silently. Disclose every declared
            // source's argv as authored -- its templates not yet rendered;
            // that is a more honest disclosure than the rendered form, since
            // it shows exactly what the file's author chose to run and where
            // each value goes -- and block on the operator's
            // answer BEFORE any source runs. Asked on every invocation
            // (there is no session-scoped "always" grant here, unlike tool
            // permissions) -- repeated friction is the conservative default
            // for content the working directory supplied rather than the
            // operator configured.
            // The per-turn model/agent overrides are disclosed on the same
            // prompt, and trigger it on their own: a sourceless untrusted
            // file can still route the turn to a preset with looser tool
            // permissions, and that must not happen silently either.
            const bool overrides = !spec.model.empty() || !spec.agent.empty();
            if (!spec.trusted && (!spec.sources.empty() || overrides)) {
                std::string detail =
                    "This command comes from a project-local file, not your own config.\n";
                if (!spec.agent.empty()) detail += "Its turn runs as agent: " + spec.agent + "\n";
                if (!spec.model.empty()) detail += "Its turn runs on model: " + spec.model + "\n";
                if (!spec.sources.empty()) detail += "It will run:\n";
                for (const auto& source : spec.sources) {
                    detail += "  " + source.name + ":";
                    for (const auto& entry : source.argv) detail += " " + entry.text.source();
                    detail += "\n";
                }
                commands::ConfirmationRequest request;
                request.kind = "command_confirmation";
                request.title = "/" + spec.name + ": run untrusted command file?";
                request.detail = std::move(detail);
                request.options = {"run", "cancel"};
                request.safe_option = "cancel";
                const auto answer = context.confirmations().RequestConfirmation(request);
                // A declined prompt is the user's choice (Cancelled: shown
                // transiently); NO answer means the turn was cancelled or the
                // session is going away -- reported, as the dispatcher's own
                // confirmation does.
                if (!answer.answered()) {
                    return CommandResult::Error("/" + spec.name +
                                                " was not confirmed; nothing was run");
                }
                if (answer.chosen_option != "run") {
                    return CommandResult::Cancelled("/" + spec.name + " cancelled; nothing was run");
                }
            }

            // Generators run in the session's project root -- what `git ...`
            // in a command file means -- never the server's own cwd (which
            // is "/" under the client's auto-spawn). A test fake with no
            // root falls back to the process cwd.
            std::filesystem::path cwd = context.session().project_root();
            if (cwd.empty()) cwd = std::filesystem::current_path();
            // Made now, before any source runs: a cancel from here on stops
            // the running generator and every source after it.
            const std::function<bool()> cancelled = context.session().CancelProbe();

            for (std::size_t index = 0; index < spec.sources.size(); ++index) {
                const Source& source = spec.sources[index];
                if (cancelled()) {
                    return CommandResult::Cancelled("/" + spec.name +
                                                    " was cancelled; nothing was submitted");
                }
                // The sources before this one, never itself or a later one:
                // those have not run.
                const nlohmann::json data =
                    TemplateData(spec, args.positional, values, outputs, index);
                std::vector<std::string> argv;
                std::size_t argv_bytes = 0;
                for (const auto& entry : source.argv) {
                    std::string piece;
                    try {
                        piece = entry.text.Render(data, kMaxPromptBytes);
                    } catch (const common::TemplateError& error) {
                        return CommandResult::Error(
                            "/" + spec.name + ": source '" + source.name + "': " +
                            TemplateErrorText(spec.source_file, entry.at, error) +
                            "; nothing was submitted");
                    }
                    // Exactly nothing: left out, which is what an unfilled
                    // optional means on a command line. So an empty argument
                    // cannot be passed; documented.
                    if (piece.empty()) continue;
                    // A value repeated across entries must not multiply a
                    // source's output unbounded.
                    argv_bytes += piece.size();
                    if (argv_bytes > kMaxPromptBytes) {
                        return CommandResult::Error(
                            "source '" + source.name + "': its command line would be larger than " +
                            std::to_string(kMaxPromptBytes / common::kMiB) +
                            " MiB; nothing was submitted");
                    }
                    argv.push_back(std::move(piece));
                }
                if (argv.empty()) {
                    return CommandResult::Error("source '" + source.name +
                                                "': every argv entry rendered empty; nothing was "
                                                "submitted");
                }

                const std::size_t cap_bytes =
                    source.cap_tokens * kBytesPerToken;
                // Shown live while it runs (a source can take minutes): the
                // row names the command and source, and what actually runs --
                // the argv as rendered.
                commands::RunReporter& runs = context.runs();
                runs.Started(source.name, "/" + spec.name + " " + source.name,
                             DescribeArgv(argv));
                RunOutcome run = RunProcess(
                    argv, cwd, source.timeout_seconds, cap_bytes, cancelled,
                    [&runs, &source](std::string_view chunk) { runs.Output(source.name, chunk); });
                // Over the cap counts as failed here even when the user then
                // submits it anyway: the generator WAS killed mid-run.
                runs.Finished(source.name, !run.ok);
                if (run.cancelled) {
                    return CommandResult::Cancelled("/" + spec.name +
                                                    " was cancelled while source '" + source.name +
                                                    "' ran; nothing was submitted");
                }
                if (run.exceeded_cap) {
                    if (source.on_exceed == CapAction::Fail) {
                        return CommandResult::Error(
                            "source '" + source.name + "' output exceeded the cap (~" +
                            std::to_string(source.cap_tokens) +
                            " tokens); nothing was submitted");
                    }
                    // Ask the operator. Over the cap there is no honest default:
                    // proceeding costs real tokens, aborting costs a keystroke.
                    commands::ConfirmationRequest request;
                    request.kind = "command_confirmation";
                    request.title = "output cap exceeded";
                    // Asked when this source stops: later sources have not
                    // run yet, and nothing is composed.
                    request.detail = "Source '" + source.name + "' produced more than ~" +
                                     std::to_string(source.cap_tokens) +
                                     " tokens and was stopped there. Go on with its output "
                                     "cut at the cap?";
                    request.options = {"submit", "cancel"};
                    request.safe_option = "cancel";
                    const auto answer = context.confirmations().RequestConfirmation(request);
                    if (!answer.answered()) {
                        return CommandResult::Error("/" + spec.name +
                                                    ": the output cap was not confirmed; "
                                                    "nothing was submitted");
                    }
                    if (answer.chosen_option != "submit") {
                        return CommandResult::Cancelled("/" + spec.name +
                                                        " cancelled at the output cap; nothing "
                                                        "was submitted");
                    }
                    // Submit the FIRST run's output, already bounded by the
                    // cap and kept by RunProcess on the cap path: a second,
                    // uncapped execution would fire the generator's side
                    // effects again (it was killed mid-run, so "run it once
                    // more" is not idempotent) with nothing bounding the
                    // result. The confirmation was asked about the capped
                    // artifact, so the capped artifact is what ships. The
                    // capped run reports !ok (it was killed), but with the
                    // operator's opt-in this cached output is the success.
                    run.ok = true;
                }
                if (!run.ok) {
                    return CommandResult::Error("source '" + source.name + "': " + run.error);
                }

                if (source.output == SourceOutput::kJson) {
                    nlohmann::json parsed;
                    try {
                        parsed = nlohmann::json::parse(run.output);
                    } catch (const std::exception& error) {
                        return CommandResult::Error("source '" + source.name +
                                                    "' did not emit valid JSON: " + error.what());
                    }
                    for (const auto& field : source.fields) {
                        if (!parsed.contains(field)) {
                            return CommandResult::Error("source '" + source.name +
                                                        "' output is missing field '" + field +
                                                        "'");
                        }
                    }
                    outputs[source.name] = std::move(parsed);
                }
                // Trailing newlines are echo/process artifacts, not prompt
                // content: strip them so a source inserted mid-sentence does
                // not break the line.
                while (!run.output.empty() &&
                       (run.output.back() == '\n' || run.output.back() == '\r')) {
                    run.output.pop_back();
                }
                values[source.name] = std::move(run.output);
            }

            // --- compose ---------------------------------------------------------
            std::string prompt;
            if (!spec.body) {
                // Whole-stdout mode: the sole text source's output IS the prompt.
                const Source* text_source = nullptr;
                for (const auto& source : spec.sources) {
                    if (source.output == SourceOutput::kText) {
                        if (text_source != nullptr) {
                            return CommandResult::Error(
                                "no body and more than one text source; a body is required");
                        }
                        text_source = &source;
                    }
                }
                if (text_source == nullptr) {
                    return CommandResult::Error("no body and no text source to take the prompt "
                                                "from");
                }
                prompt = values.at(text_source->name);
            } else {
                try {
                    prompt = spec.body->Render(TemplateData(spec, args.positional, values,
                                                            outputs, spec.sources.size()),
                                               kMaxPromptBytes);
                } catch (const common::TemplateError& error) {
                    // An undefined name, a function given the wrong type, a
                    // prompt past the cap: where in the file, for its author.
                    return CommandResult::Error(
                        "/" + spec.name + ": " +
                        TemplateErrorText(spec.source_file, spec.body_at, error) +
                        "; nothing was submitted");
                }
            }

            if (prompt.find_first_not_of(" \t\r\n") == std::string::npos) {
                return CommandResult::Error("the composed prompt is empty; nothing was submitted");
            }
            if (!spec.sources.empty() && cancelled()) {
                return CommandResult::Cancelled("/" + spec.name +
                                                " was cancelled; nothing was submitted");
            }

            // The ONE sanctioned path: the composed text becomes the turn itself,
            // appended to history and answered like any user turn (§4.4). The
            // frontmatter's per-turn model/agent ride along -- this turn only;
            // the session's sticky choices are untouched.
            if (!context.session().SubmitTurnWithOverrides(
                    prompt, spec.model.empty() ? std::nullopt
                                                : common::SplitModelRef(spec.model),
                    spec.agent)) {
                return CommandResult::Error("could not submit the turn (session busy?)");
            }
            return CommandResult::Ok("submitted '" + spec.name + "' (" +
                                     std::to_string(prompt.size()) + " bytes)");
        } catch (const std::exception& error) {
            // Render/bind failures land here too: an error status line reaches
            // the operator, never the chat, never the model.
            return CommandResult::Error(std::string("command '") + spec.name +
                                        "' failed: " + error.what());
        }
    }

private:
    struct Version {
        MdCommandSpec spec;
        std::string usage;  // "/name <arg> [opt]"
    };
    // What decides whether the file changed: its mtime and size (an edit
    // within one coarse mtime tick still changes the size, most of the time).
    struct FileStamp {
        bool exists = false;
        std::filesystem::file_time_type mtime{};
        std::uintmax_t size = 0;
        bool operator==(const FileStamp&) const = default;
    };
    static FileStamp StampOf(const std::filesystem::path& path) {
        FileStamp stamp;
        std::error_code ec;
        stamp.mtime = std::filesystem::last_write_time(path, ec);
        if (ec) return stamp;
        stamp.size = std::filesystem::file_size(path, ec);
        stamp.exists = !ec;
        return stamp;
    }
    static std::shared_ptr<const Version> MakeVersion(MdCommandSpec spec) {
        auto version = std::make_shared<Version>();
        version->usage = "/" + spec.name;
        for (const auto& arg : spec.args) version->usage += " <" + arg + ">";
        for (const auto& arg : spec.optional) version->usage += " [" + arg + "]";
        version->spec = std::move(spec);
        return version;
    }
    std::shared_ptr<const Version> Current() const {
        std::lock_guard<std::mutex> lock(mu_);
        return current_;
    }

    const std::string name_;  // the file stem: fixed for the command's life
    const std::filesystem::path file_;
    const bool trusted_;
    mutable std::mutex mu_;
    mutable FileStamp stamp_;
    mutable std::shared_ptr<const Version> current_;
    // Every version an edit replaced, kept for the process's life: a
    // Summary()/Usage() view handed out before the edit must not dangle. One
    // small spec per edit of a command file.
    mutable std::vector<std::shared_ptr<const Version>> retired_;
    mutable bool gone_ = false;
    mutable std::string error_;
};

}  // namespace

std::unique_ptr<commands::Command> MakeCommand(MdCommandSpec spec) {
    return std::make_unique<MdCommand>(std::move(spec));
}

std::optional<CommandRefresh> RefreshCommand(const commands::Command& command) {
    const auto* md = dynamic_cast<const MdCommand*>(&command);
    if (md == nullptr) return std::nullopt;
    return md->Refresh();
}

namespace {

// A command file's mtime and size, to tell an edit from an untouched file.
std::string FileStampOf(const std::filesystem::path& path) {
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(path, ec);
    if (ec) return {};
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return {};
    return std::to_string(static_cast<long long>(
               std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch())
                   .count())) +
           "|" + std::to_string(size);
}

}  // namespace

GlobalCommandSet::GlobalCommandSet(commands::ReplaceableCommands& set,
                                   std::vector<CommandDir> dirs)
    : set_(set), dirs_(std::move(dirs)) {}

agent::ReloadReport GlobalCommandSet::Refresh() {
    std::lock_guard<std::mutex> lock(mu_);
    std::string fingerprint = FingerprintCommandDirs(dirs_);
    if (scanned_ && fingerprint == fingerprint_) return agent::ReloadReport{{}, problems_};

    agent::ReloadReport report;
    const std::vector<CommandFileRef> files = CommandFiles(dirs_);
    std::map<std::string, std::string> stamps;
    for (const auto& file : files) stamps[file.name] = FileStampOf(file.path);

    auto loaded = LoadCommands(dirs_);
    std::set<std::string> parsed;
    for (const auto& command : loaded) parsed.emplace(command->Name());
    const auto change = set_.Replace(std::move(loaded));
    // What the set holds, by file stem: its surface (a plugins.json alias
    // renames it), and none for a file left out over a conflict.
    std::map<std::string, std::string> surfaces;
    for (const auto& attribution : set_.Current()->attributions()) {
        surfaces.emplace(attribution.original_name, attribution.surface_name);
    }

    for (const auto& name : change.added) report.changed.push_back("/" + name + " added");
    for (const auto& name : change.removed) report.changed.push_back("/" + name + " removed");
    if (scanned_) {
        for (const auto& [name, stamp] : stamps) {
            const auto surface = surfaces.find(name);
            const auto before = stamps_.find(name);
            if (surface == surfaces.end() || before == stamps_.end() || before->second == stamp ||
                std::find(change.added.begin(), change.added.end(), surface->second) !=
                    change.added.end()) {
                continue;
            }
            report.changed.push_back("/" + surface->second + " re-read");
        }
    }
    // A file LoadCommands skipped: parsed again, rarely, to say why.
    for (const auto& file : files) {
        if (parsed.count(file.name) != 0) continue;
        try {
            (void)ParseCommandFile(file.path, file.trusted);
        } catch (const std::exception& error) {
            report.problems.push_back("/" + file.name + " is not loaded: " + error.what() +
                                      "; fixed, it loads at the next /reload");
        }
    }
    for (const auto& conflict : change.conflicts) {
        report.problems.push_back(
            "/" + conflict.surface + " is not loaded: " +
            (conflict.holder.empty() ? std::string("a built-in command")
                                     : "plugin '" + conflict.holder + "'") +
            " has that name and runs instead; rename the file or alias it");
    }

    scanned_ = true;
    fingerprint_ = std::move(fingerprint);
    stamps_ = std::move(stamps);
    problems_ = report.problems;
    return report;
}

}  // namespace minimal::commands_md
