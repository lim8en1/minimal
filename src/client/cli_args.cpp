#include "minimal/client/cli_args.hpp"

#include <cctype>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <optional>
#include <system_error>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/env.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/model_ref.hpp"

namespace minimal::client {
namespace {

// Flag-shaped: starts with '-' and is not the conventional bare "-" (stdin).
// This is the test that stops `-p --server ...` from taking "--server" as a
// prompt. It costs the ability to write a dash-leading value positionally, which
// is what the --flag=value form is for.
bool LooksLikeFlag(std::string_view token) { return token.size() > 1 && token.front() == '-'; }

// The spelling a value hint names: only "--" tokens split on '=', so "-p=x"
// would be an unexpected argument -- the hint must name the long form.
std::string_view LongFlagName(std::string_view flag) { return flag == "-p" ? "--print" : flag; }

std::string ExpandTilde(std::string_view path) {
    if (path.empty() || path.front() != '~') return std::string(path);
    if (path.size() > 1 && path[1] != '/') return std::string(path);  // ~user is not handled
    // LookupEnv, not raw getenv: an empty HOME is unset, not a resolved value.
    const auto home = common::LookupEnv("HOME");
    if (!home) return std::string(path);
    return *home + std::string(path.substr(1));
}

}  // namespace

std::string ResolveServerTarget(std::string_view value) {
    if (value.empty()) return DefaultServerTarget();
    // Already a target: unix://, dns:///, ipv4:, unix-abstract:, ...
    if (value.find("://") != std::string_view::npos) return std::string(value);
    if (value.find(':') != std::string_view::npos && value.front() != '/' &&
        value.front() != '.' && value.front() != '~') {
        return std::string(value);  // host:port
    }

    const std::string expanded = ExpandTilde(value);
    const bool path_shaped = expanded.front() == '/' || expanded.rfind("./", 0) == 0 ||
                             expanded.rfind("../", 0) == 0 ||
                             (expanded.size() >= 5 && expanded.compare(expanded.size() - 5, 5,
                                                                       ".sock") == 0);
    if (!path_shaped) {
        // A bare word ("myserver") is NOT connectable: handed to gRPC as-is
        // it resolves as DNS and can never reach a local socket. Fail here
        // with the shape that works, rather than after a mysterious timeout.
        throw std::runtime_error(
            "'" + std::string(value) +
            "' is not a usable --server target: use a socket path (absolute, ./x, "
            "../x or *.sock), a unix://path target, or host:port");
    }

    // Relative paths are resolved here rather than handed to gRPC, which would
    // interpret them against its own notion of the cwd rather than the user's.
    std::error_code ec;
    auto absolute = std::filesystem::absolute(expanded, ec);
    return std::string(common::kUnixSocketScheme) +
           (ec ? expanded : absolute.lexically_normal().string());
}

bool AddPluginOption(std::string_view text, std::map<std::string, std::string>& options,
                     std::string& error, bool unset) {
    const auto dot = text.find('.');
    const auto equals = text.find('=');
    const bool malformed =
        unset ? dot == std::string_view::npos || dot == 0 || dot + 1 == text.size() ||
                    equals != std::string_view::npos
              : dot == std::string_view::npos || equals == std::string_view::npos || dot == 0 ||
                    equals <= dot + 1;
    if (malformed) {
        error = std::string("wants ") + (unset ? "PLUGIN.KEY" : "PLUGIN.KEY=VALUE") + ", got '" +
                std::string(text) + "'";
        return false;
    }
    // Scrubbed like -p's prompt: the request's map is proto3 strings, and a
    // JSON dump of invalid UTF-8 throws.
    const std::string plugin = common::ScrubUtf8(text.substr(0, dot));
    const std::string key = common::ScrubUtf8(
        unset ? text.substr(dot + 1) : text.substr(dot + 1, equals - dot - 1));
    nlohmann::json option;  // null: unset
    if (!unset) {
        const std::string raw = common::ScrubUtf8(text.substr(equals + 1));
        // JSON when it parses (5, true, "x", [..]), else the text itself:
        // `max_usd=5` is a number, `label=nightly` a string.
        option = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
        if (option.is_discarded()) option = raw;
    }
    auto& slot = options[plugin];
    nlohmann::json object = slot.empty() ? nlohmann::json::object() : nlohmann::json::parse(slot);
    object[key] = std::move(option);
    slot = object.dump();
    return true;
}

std::string ResolveGroupRefPath(std::string_view value) {
    const auto at = value.find('@');
    if (at == std::string_view::npos) return std::string(value);
    const std::string expanded = ExpandTilde(value.substr(at + 1));
    std::error_code ec;
    auto path = std::filesystem::absolute(expanded, ec);
    if (ec) return std::string(value);
    const auto resolved = std::filesystem::weakly_canonical(path, ec);
    std::string out = (ec ? path.lexically_normal() : resolved).string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return std::string(value.substr(0, at)) + "@" + out;
}

std::optional<std::int64_t> ParseDurationSeconds(std::string_view text) {
    // NOLINTBEGIN(readability-magic-numbers) -- the calendar's units.
    constexpr std::int64_t kMinute = 60;
    constexpr std::int64_t kHour = 60 * kMinute;
    constexpr std::int64_t kDay = 24 * kHour;
    constexpr std::int64_t kWeek = 7 * kDay;
    // NOLINTEND(readability-magic-numbers)
    if (text.size() < 2) return std::nullopt;
    std::int64_t unit = 0;
    switch (text.back()) {
        case 'm': unit = kMinute; break;
        case 'h': unit = kHour; break;
        case 'd': unit = kDay; break;
        case 'w': unit = kWeek; break;
        default: return std::nullopt;
    }
    const std::string_view digits = text.substr(0, text.size() - 1);
    std::int64_t count = 0;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), count);
    if (ec != std::errc() || end != digits.data() + digits.size() || count < 0 ||
        count > std::numeric_limits<std::int64_t>::max() / unit) {
        return std::nullopt;
    }
    return count * unit;
}

std::string DefaultServerTarget() {
    return std::string(common::kUnixSocketScheme) + common::DefaultSocketPath().string();
}

std::string UsageText() {
    return "usage: minimal [options] [-p PROMPT]\n"
           "       minimal sessions [...]    stored sessions: list, show, retention, prune,\n"
           "                                 delete (minimal sessions --help)\n"
           "       minimal group [...]       run groups: create, rename, add, finish, show,\n"
           "                                 retention, delete (minimal group --help)\n"
           "       minimal plugin [...]      plugin configuration, and calls into a plugin\n"
           "                                 (minimal plugin --help)\n"
           "       minimal status-bar [...]  the status bar's layout, a sample, and a\n"
           "                                 ui.json block to edit (minimal status-bar --help)\n"
           "\n"
           "  -p, --print PROMPT        run one turn headlessly and exit; '-p -' reads the\n"
           "                              prompt from stdin\n"
           "      --prompt-file PATH    as -p, with the file's content as the prompt,\n"
           "                              verbatim (not with -p; PATH is relative to\n"
           "                              where minimal started, as --server is)\n"
           "      --resume SESSION_ID   open a stored session: attach to it in the TUI\n"
           "                              (or run one headless turn with -p); it keeps its\n"
           "                              stored preset and project_root\n"

           "      --workdir DIR         run as if started in DIR: the session's project\n"
           "                              root (for a caller that cannot cd first);\n"
           "                              other relative paths stay relative to here\n"
           "      --server TARGET       socket path or gRPC target\n"
           "                              (default: unix://<data dir>/server.sock;\n"
           "                               a bare path pairs with minimal-server --listen)\n"
           "      --agent PRESET        agent preset (default: settings.json); with --resume\n"
           "                              it replaces the stored one (requires -p)\n"
           "      --model P/M           provider/model (default: settings.json\n"
           "                              default_model, or this project's last pick)\n"
           "      --output-format FMT   text (default), jsonl, or result (only the turn's\n"
           "                              structured result, e.g. a node preset's\n"
           "                              submit_result; exit 6 when there is none)\n"
           "      --max-steps N         at most N tool rounds per turn (replaces the\n"
           "                              preset's steps; the last round answers with\n"
           "                              tools off, and the run exits 2)\n"
           "      --plugin-option PLUGIN.KEY=VALUE\n"
           "                            a per-run option for a plugin's request gates,\n"
           "                              e.g. a spend cap (repeatable; VALUE is JSON\n"
           "                              when it parses, else text; outranks the same\n"
           "                              key from the run's group)\n"
           "      --retention CLASS     the retention class the new session is kept under\n"
           "                              (keep, or one settings.json defines)\n"
           "      --parent ID           link the run to the session that launched it; by\n"
           "                              default MINIMAL_SESSION_ID, which minimal sets\n"
           "                              for every process a session starts (not with\n"
           "                              --resume: a resumed session keeps its link)\n"
           "      --no-parent           no launch link, whatever the environment says\n"
           "                              (with --resume, or without -p, there is none\n"
           "                              to drop: allowed, and changes nothing)\n"
           "      --group REF           join a run group: new:NAME[@DIR] creates one,\n"
           "                              NAME, NAME@DIR or its id joins one (default:\n"
           "                              MINIMAL_GROUP_ID); with --resume, the session's\n"
           "                              own group (one in no group joins it)\n"
           "      --signals LIST        comma-separated signal subscriptions for this\n"
           "                              session: 'channel/signal', 'channel' (extended\n"
           "                              channels), or 'sessions' (agent-to-agent)\n"
           "      --dangerously-bypass  auto-approve permission prompts; configured\n"
           "                              denies still apply\n"
           "      --no-autospawn      never start a server; fail if none is reachable\n"
           "      --allow-version-mismatch\n"
           "                              connect to a server of a different build\n"
           "                              instead of refusing\n"
           "      --version\n"
           "  -h, --help\n"
           "\n"
           "A typical scripting loop captures the session id a headless run prints:\n"
           "  id=$(minimal -p \"task\" --output-format jsonl | head -1 | jq -r .session_id)\n"
           "  minimal --resume \"$id\"        # open it (and its live subagents) in the TUI\n"
           "\n"
           "SIGINT/SIGTERM during a -p turn cancels it through the protocol: the\n"
           "process exits 4 once the server reports the turn cancelled.\n"
           "\n"
           "Exit codes: 0 ok, 2 output truncated, 3 model error, 4 cancelled,\n"
           "5 paused, 6 no structured result (--output-format result), 7 failed,\n"
           "8 stopped by a plugin (a budget, a looping response), 64 usage,\n"
           "65 prompt rejected (hook or turn gate, e.g. a node input contract),\n"
           "69 server unavailable, 70 internal error.\n"
           "\n"
           "Values that start with '-' must use the --flag=value form, e.g.\n"
           "  minimal --print=--version-is-not-a-flag-here\n";
}

ParsedArgs ParseArgs(int argc, const char* const* argv) {
    ParsedArgs parsed;
    bool headless = false;
    bool prompt_set = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];

        // Split --flag=value once, so every value-taking flag below gets the
        // same treatment and the inline form is not a special case per flag.
        std::string_view name = arg;
        std::string_view inline_value;
        bool has_inline = false;
        if (arg.rfind("--", 0) == 0) {
            if (const auto eq = arg.find('='); eq != std::string_view::npos) {
                name = arg.substr(0, eq);
                inline_value = arg.substr(eq + 1);
                has_inline = true;
            }
        }

        // Returns the flag's value, or leaves `parsed` in the error state and
        // returns nullopt. Rejecting a flag-shaped value is the whole point:
        // consuming it is how `-p --server X "prompt"` sent "--server" to the
        // model and dropped the other two arguments without a word.
        auto take_value = [&](std::string_view flag) -> std::optional<std::string_view> {
            if (has_inline) return inline_value;
            if (i + 1 >= argc) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = std::string(flag) + " needs a value";
                return std::nullopt;
            }
            const std::string_view value = argv[i + 1];
            if (LooksLikeFlag(value)) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = std::string(flag) + " needs a value, but the next argument is "
                                                   "another flag: " +
                               std::string(value) + "\n" + "if that really is the value, write it "
                                                           "as " +
                               std::string(LongFlagName(flag)) + "=" + std::string(value);
                return std::nullopt;
            }
            ++i;
            return value;
        };

        if (name == "--version") {
            parsed.action = ParsedArgs::Action::Version;
            return parsed;
        }
        if (name == "--help" || name == "-h") {
            parsed.action = ParsedArgs::Action::Usage;
            return parsed;
        }

        if (name == "-p" || name == "--print") {
            const auto value = take_value(name);
            if (!value) return parsed;
            headless = true;
            prompt_set = true;
            // The last -p wins, as for every other flag.
            parsed.headless.prompt_from_stdin = !has_inline && *value == "-";
            if (parsed.headless.prompt_from_stdin) {
                parsed.headless.prompt.clear();
                parsed.headless.command.reset();
                continue;
            }
            // Sanitized once, used everywhere below: a raw argv prompt is
            // whatever bytes the OS handed over, and
            // CreateSessionRequest.name/RunTurn's prompt field are proto3
            // strings the SERVER rejects outright on invalid UTF-8 (a pasted
            // Latin-1 title) -- a confusing INTERNAL error deep in the turn,
            // not a client-side message pointing at the prompt. Repaired the
            // same way invalid UTF-8 is already handled server-side
            // (BuildRequestBody's replace-on-dump), just earlier.
            const std::string sanitized = common::ScrubUtf8(*value);
            parsed.headless.prompt = sanitized;
            // Last -p wins whole: an earlier `-p /cmd` left its command
            // behind, and headless ran it instead of this prompt.
            parsed.headless.command.reset();
            // A prompt beginning with '/' IS a command -- that is how a user
            // types one, and the alternative was a second flag saying the same
            // thing. `--print=/some/path` stays a prompt, because the '=' form
            // is how you say "this really is text".
            if (!has_inline && sanitized.size() > 1 && sanitized.front() == '/') {
                parsed.headless.command = SplitCommand(sanitized);
            }
        } else if (name == "--prompt-file") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--prompt-file needs a path";
                return parsed;
            }
            // Refused, not last-wins: a launch rule that allows one brief
            // file (review-lead's) must not be outvoted by a second
            // --prompt-file appended after it.
            if (!parsed.headless.prompt_file.empty()) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--prompt-file given twice: a run has one prompt";
                return parsed;
            }
            headless = true;
            // Resolved here, before --workdir moves the process: like
            // --server, a relative path stays relative to where minimal was
            // started.
            const std::string expanded = ExpandTilde(*value);
            std::error_code ec;
            const auto absolute = std::filesystem::absolute(expanded, ec);
            parsed.headless.prompt_file = ec ? expanded : absolute.lexically_normal().string();
        } else if (name == "--server") {
            const auto value = take_value(name);
            if (!value) return parsed;
            try {
                parsed.headless.server = ResolveServerTarget(*value);
            } catch (const std::exception& error) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = error.what();
                return parsed;
            }
        } else if (name == "--resume") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--resume needs a session id";
                return parsed;
            }
            parsed.headless.resume_session_id = *value;
        } else if (name == "--parent") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--parent needs a session id";
                return parsed;
            }
            parsed.headless.parent_session_id = common::ScrubUtf8(*value);
        } else if (name == "--group") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--group needs a group: new:NAME, NAME, NAME@DIR or its id";
                return parsed;
            }
            if (value->back() == '@') {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--group '" + std::string(*value) + "' names no directory after '@'";
                return parsed;
            }
            // Resolved here, before --workdir moves the process, like
            // --prompt-file: a relative DIR is relative to where minimal
            // started. Scrubbed like -p: it is a proto3 string.
            parsed.headless.group = ResolveGroupRefPath(common::ScrubUtf8(*value));
        } else if (name == "--retention") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--retention needs a class name";
                return parsed;
            }
            parsed.headless.retention_class = common::ScrubUtf8(*value);
        } else if (name == "--workdir") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--workdir needs a directory";
                return parsed;
            }
            parsed.workdir = ExpandTilde(*value);
        } else if (name == "--agent") {
            const auto value = take_value(name);
            if (!value) return parsed;
            parsed.headless.agent_preset = *value;
        } else if (name == "--model") {
            const auto value = take_value(name);
            if (!value) return parsed;
            // Checked here rather than server-side only: the shape is decidable
            // locally, and failing before a connection is attempted keeps a typo
            // from looking like an unreachable server.
            if (!common::SplitModelRef(*value)) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--model '" + std::string(*value) +
                               "' must be <provider>/<model>, e.g. local/qwen4";
                return parsed;
            }
            parsed.headless.model = *value;
        } else if (name == "--output-format") {
            const auto value = take_value(name);
            if (!value) return parsed;
            // The last --output-format wins, as for every other flag: each
            // format is its own bool, so an earlier one must not survive.
            parsed.headless.jsonl = false;
            parsed.headless.result_only = false;
            if (*value == "jsonl") {
                parsed.headless.jsonl = true;
            } else if (*value == "result") {
                parsed.headless.result_only = true;
            } else if (*value != "text") {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "unknown --output-format '" + std::string(*value) +
                               "' (want text, jsonl or result)";
                return parsed;
            }
        } else if (name == "--max-steps") {
            const auto value = take_value(name);
            if (!value) return parsed;
            int steps = 0;
            const auto* end = value->data() + value->size();
            const auto [ptr, ec] = std::from_chars(value->data(), end, steps);
            if (ec != std::errc() || ptr != end || steps < 1) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--max-steps needs a positive whole number, got '" +
                               std::string(*value) + "'";
                return parsed;
            }
            parsed.headless.max_steps = steps;
        } else if (name == "--plugin-option") {
            const auto value = take_value(name);
            if (!value) return parsed;
            std::string error;
            if (!AddPluginOption(*value, parsed.headless.plugin_options, error)) {
                parsed.action = ParsedArgs::Action::Error;
                parsed.error = "--plugin-option " + error;
                return parsed;
            }
        } else if (name == "--signals") {
            const auto value = take_value(name);
            if (!value) return parsed;
            // Comma-separated, whitespace-trimmed; an empty item (trailing
            // comma, "a,,b") is refused rather than skipped -- same rule the
            // server applies, applied early so the typo fails before a
            // connection.
            std::string_view rest = *value;
            // Process every comma-separated segment, INCLUDING the empty one
            // a trailing comma leaves behind: "a," refuses, not skips.
            for (;;) {
                const auto comma = rest.find(',');
                const auto item = rest.substr(0, comma == std::string_view::npos
                                                    ? rest.size() : comma);
                std::size_t begin = 0, end = item.size();
                while (begin < end && std::isspace(static_cast<unsigned char>(item[begin]))) ++begin;
                while (end > begin && std::isspace(static_cast<unsigned char>(item[end - 1]))) --end;
                if (begin == end) {
                    parsed.action = ParsedArgs::Action::Error;
                    parsed.error = "--signals has an empty selector: '" + std::string(*value) + "'";
                    return parsed;
                }
                parsed.headless.signals.emplace_back(item.substr(begin, end - begin));
                if (comma == std::string_view::npos) break;
                rest = rest.substr(comma + 1);
            }
        } else if (name == "--dangerously-bypass" || name == "--no-autospawn" ||
                   name == "--allow-version-mismatch" || name == "--no-parent") {
            // Boolean flags honor the inline form too: `--dangerously-bypass=false`
            // used to DISCARD the inline value and enable the bypass anyway --
            // the one direction where silence is dangerous.
            bool flag_value = true;
            if (has_inline) {
                if (inline_value == "true") {
                    flag_value = true;
                } else if (inline_value == "false") {
                    flag_value = false;
                } else {
                    parsed.action = ParsedArgs::Action::Error;
                    parsed.error = std::string(name) + "= expects true or false, got '" +
                                   std::string(inline_value) + "'";
                    return parsed;
                }
            }
            if (name == "--dangerously-bypass") {
                parsed.headless.bypass = flag_value;
            } else if (name == "--allow-version-mismatch") {
                parsed.headless.allow_version_mismatch = flag_value;
            } else if (name == "--no-parent") {
                parsed.headless.no_parent = flag_value;
            } else {
                parsed.headless.autospawn = !flag_value;
            }
        } else {
            // NOT IGNORED. Dropping unrecognised arguments is what let the -p bug
            // above stay quiet: the swallowed target and the real prompt both
            // landed here and vanished.
            parsed.action = ParsedArgs::Action::Error;
            parsed.error = "unexpected argument: " + std::string(arg);
            if (!LooksLikeFlag(arg)) {
                parsed.error += "\nvalues belong to a flag -- did you mean --server=" +
                                std::string(arg) + " or -p " + std::string(arg) + "?";
            }
            return parsed;
        }
    }

    // A resumed session keeps its stored project root: a --workdir beside
    // --resume would be ignored without a word.
    if (!parsed.workdir.empty() && !parsed.headless.resume_session_id.empty()) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = "--workdir cannot be combined with --resume: a resumed session keeps "
                       "its stored project root";
        return parsed;
    }
    if (headless && prompt_set && !parsed.headless.prompt_from_stdin &&
        parsed.headless.prompt.empty()) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = "-p needs a non-empty prompt";
        return parsed;
    }
    // Two prompts, one turn: neither wins silently.
    if (prompt_set && !parsed.headless.prompt_file.empty()) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = "--prompt-file cannot be combined with -p: a run has one prompt";
        return parsed;
    }
    // The launch link and the class are fixed when a session is created: a
    // resume keeps both, and asking for another would be ignored without a
    // word. A flag with nothing to do is not refused, though: --no-parent on
    // a resume (or in the TUI, which reads no launch link from the
    // environment) asks for what already holds.
    if (!parsed.headless.parent_session_id.empty() && parsed.headless.no_parent) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = "--parent and --no-parent contradict each other";
        return parsed;
    }
    if (!parsed.headless.resume_session_id.empty()) {
        if (!parsed.headless.parent_session_id.empty()) {
            parsed.action = ParsedArgs::Action::Error;
            parsed.error = "--parent cannot be combined with --resume: a resumed session keeps "
                           "the launch link it was created with";
            return parsed;
        }
        if (!parsed.headless.retention_class.empty()) {
            parsed.action = ParsedArgs::Action::Error;
            parsed.error = "--retention cannot be combined with --resume: a resumed session "
                           "keeps its class (change it with `minimal sessions retention`)";
            return parsed;
        }
        if (parsed.headless.group.rfind("new:", 0) == 0) {
            parsed.action = ParsedArgs::Action::Error;
            parsed.error = "--group new:... cannot be combined with --resume: a resumed session "
                           "can only name the group it is in";
            return parsed;
        }
    }
    if (!headless && (!parsed.headless.parent_session_id.empty() ||
                      !parsed.headless.group.empty() ||
                      !parsed.headless.retention_class.empty())) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = "--parent/--group/--retention need -p: they shape a headless run";
        return parsed;
    }
    if (!headless && !parsed.headless.resume_session_id.empty()) {
        // LEGAL now: the TUI opens the stored session -- attaching when it is
        // live, reviving it from the transcript when it is not. --agent/--model
        // stay headless-only: a LIVE session the TUI attaches to has no resume
        // request to carry them, and switching in the opened tab does the
        // same job either way.
        if (!parsed.headless.agent_preset.empty() || !parsed.headless.model.empty()) {
            parsed.action = ParsedArgs::Action::Error;
            parsed.error = "--agent/--model with --resume need -p; in the TUI, switch the "
                           "agent or model once the session is open";
            return parsed;
        }
    }
    if (!headless && !parsed.headless.plugin_options.empty()) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = "--plugin-option needs -p: it shapes a headless run";
        return parsed;
    }
    if (!headless && parsed.headless.max_steps > 0) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = "--max-steps needs -p: it bounds a headless run's turns";
        return parsed;
    }
    if (!headless && !parsed.headless.signals.empty()) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = "--signals needs -p: a headless turn is the only client that declares "
                       "subscriptions today";
        return parsed;
    }
    // --resume + --agent is legal headless: the named preset replaces the
    // stored one, durably (the way back into a session whose preset was
    // deleted), exactly as --model replaces the stored model.
    parsed.action = headless ? ParsedArgs::Action::Headless : ParsedArgs::Action::Tui;
    return parsed;
}

std::optional<SubcommandLine> FindSubcommand(int argc, const char* const* argv) {
    // The common flags ahead of the name, as typed: the subcommand reads
    // them exactly as it reads the same flags after it.
    std::vector<std::string> common;
    int at = 1;
    while (at < argc) {
        const std::string_view arg = argv[at];
        if (arg == "--no-autospawn" || arg.starts_with("--no-autospawn=") ||
            arg.starts_with("--server=")) {
            common.emplace_back(arg);
            ++at;
        } else if (arg == "--server" && at + 1 < argc && !LooksLikeFlag(argv[at + 1])) {
            common.emplace_back(arg);
            common.emplace_back(argv[at + 1]);
            at += 2;
        } else {
            break;
        }
    }
    if (at >= argc) return std::nullopt;
    const std::string_view name = argv[at];
    const bool dials = name == "sessions" || name == "group" || name == "watch";
    // plugin and status-bar take no common flags: a flag ahead of them
    // leaves the line to ParseArgs, which names it.
    const bool other = name == "plugin" || name == "status-bar";
    if (!dials && !(other && common.empty())) return std::nullopt;
    SubcommandLine line{std::string(name), {argv + at + 1, argv + argc}};
    // Behind the command word, so the subcommand still finds that first;
    // with none, nothing to run, and the flags change nothing.
    if (!line.args.empty()) {
        line.args.insert(line.args.begin() + 1, common.begin(), common.end());
    }
    return line;
}

}  // namespace minimal::client
