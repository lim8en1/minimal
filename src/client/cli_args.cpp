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
// This is the test that stops `--agent --server ...` from taking "--server"
// as a preset. It costs the ability to write a dash-leading value
// positionally, which is what the --flag=value form (and, for run's prompt,
// `--`) is for.
bool LooksLikeFlag(std::string_view token) { return token.size() > 1 && token.front() == '-'; }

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
    // A host:port has no '/': one makes it a path, as below.
    if (value.find(':') != std::string_view::npos && value.find('/') == std::string_view::npos &&
        value.front() != '.' && value.front() != '~') {
        return std::string(value);  // host:port
    }

    const std::string expanded = ExpandTilde(value);
    // Any '/' makes it a path, as it does for --listen: run/x is a socket.
    const bool path_shaped = expanded.find('/') != std::string::npos ||
                             (expanded.size() >= 5 && expanded.compare(expanded.size() - 5, 5,
                                                                       ".sock") == 0);
    if (!path_shaped) {
        // A bare word ("myserver") is NOT connectable: handed to gRPC as-is
        // it resolves as DNS and can never reach a local socket. Fail here
        // with the shape that works, rather than after a mysterious timeout.
        throw std::runtime_error(
            "'" + std::string(value) +
            "' is not a usable --server target: use a socket path (one with a '/', "
            "or *.sock), a unix://path target, or host:port");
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
    // Scrubbed like run's prompt: the request's map is proto3 strings, and a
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

namespace {

// The flags the TUI and `minimal run` share, described once for both helps.
constexpr std::string_view kServerHelp =
    "      --server TARGET       socket path or gRPC target\n"
    "                              (default: unix://<data dir>/server.sock;\n"
    "                               a bare path pairs with minimal-server --listen)\n"
    "      --no-autospawn        never start a server; fail if none is reachable\n"
    "      --allow-version-mismatch\n"
    "                            connect to a server of a different build\n"
    "                              instead of refusing\n";
constexpr std::string_view kSessionFlagsHelp =
    "      --workdir DIR         run as if started in DIR: the session's project\n"
    "                              root (for a caller that cannot cd first);\n"
    "                              other relative paths stay relative to where\n"
    "                              minimal started\n"
    "                              (not with --resume)\n"
    "      --agent PRESET        agent preset (default: settings.json)\n"
    "      --model P/M           provider/model (default: settings.json\n"
    "                              default_model, or this project's last pick)\n";
constexpr std::string_view kHelpHelp = "  -h, --help\n";
constexpr std::string_view kDashValueHelp =
    "Values that start with '-' must use the --flag=value form, e.g.\n"
    "  --workdir=-scratch\n";

}  // namespace

std::string UsageText() {
    std::string text =
        "usage: minimal [--resume SESSION_ID] [flags]\n"
        "                                 the TUI\n"
        "       minimal run [flags] PROMPT|-\n"
        "                                 run one prompt headlessly and exit\n"
        "                                 (minimal run --help)\n"
        "       minimal watch SESSION_ID  follow a running session, read-only\n"
        "                                 (minimal watch --help)\n"
        "       minimal sessions [...]    stored sessions: list, show, retention, prune,\n"
        "                                 delete (minimal sessions --help)\n"
        "       minimal group [...]       run groups: create, rename, title, options,\n"
        "                                 add, finish, show, retention, delete\n"
        "                                 (minimal group --help)\n"
        "       minimal plugin [...]      plugin configuration, and calls into a plugin\n"
        "                                 (minimal plugin --help)\n"
        "       minimal status-bar [...]  the status bar's layout, a sample, and a\n"
        "                                 ui.json block to edit (minimal status-bar --help)\n"
        "\n"
        "The TUI:\n"
        "      --resume SESSION_ID   open a stored session: attach to it when it is\n"
        "                              live, revive it from its transcript when not;\n"
        "                              it keeps its stored preset and project root\n"
        "                              (switch the agent or model once it is open)\n"
        "\n"
        "Common to the TUI and minimal run, before the mode word or after it\n"
        "(--server and --no-autospawn go with sessions, group and watch too,\n"
        "--allow-version-mismatch with watch):\n";
    text += kServerHelp;
    text += kSessionFlagsHelp;
    text += "      --version\n";
    text += kHelpHelp;
    text += "\n";
    text += kDashValueHelp;
    return text;
}

std::string RunUsageText() {
    std::string text =
        "usage: minimal run [flags] PROMPT    a PROMPT starting with '/' runs a command\n"
        "       minimal run [flags] -         the prompt from stdin\n"
        "       minimal run [flags] --prompt-file PATH\n"
        "       minimal run [flags] -- TEXT   TEXT is the prompt verbatim, even when it\n"
        "                                       starts with '-' or '/'\n"
        "\n"
        "Runs the prompt headlessly until the session is idle (turns woken by\n"
        "detached work included), prints the last turn's output and exits. Flags\n"
        "go before the prompt or after it; one prompt per run.\n"
        "\n"
        "      --prompt-file PATH    the file's content is the prompt, verbatim (not\n"
        "                              with a PROMPT, and once; PATH is relative to\n"
        "                              where minimal started, as --server is)\n"
        "      --resume SESSION_ID   continue a stored session instead of starting\n"
        "                              one; it keeps its stored project root, and\n"
        "                              the preset and model it last ran unless\n"
        "                              --agent/--model replace them (durably); a\n"
        "                              session another client has open takes the\n"
        "                              turn there, queued behind what runs\n"
        "      --output-format FMT   text (default), jsonl, or result (only the turn's\n"
        "                              structured result, e.g. a node preset's\n"
        "                              submit_result; exit 6 when there is none)\n"
        "      --max-steps N         at most N tool rounds per turn (replaces the\n"
        "                              preset's steps); the last round asks for the\n"
        "                              answer with the tools unchanged, then at most\n"
        "                              one more request forces it; a run that ends\n"
        "                              at the limit exits 2\n"
        "      --plugin-option PLUGIN.KEY=VALUE\n"
        "                            a per-run option for a plugin's request gates,\n"
        "                              e.g. a spend cap (repeatable; VALUE is JSON\n"
        "                              when it parses, else text; outranks the same\n"
        "                              key from the run's group)\n"
        "      --retention CLASS     the retention class the new session is kept under\n"
        "                              (keep, or one settings.json defines; not with\n"
        "                              --resume: a resumed session keeps its class)\n"
        "      --parent ID           link the run to the session that launched it; by\n"
        "                              default MINIMAL_SESSION_ID, which minimal sets\n"
        "                              for every process a session starts (not with\n"
        "                              --resume: a resumed session keeps its link)\n"
        "      --no-parent           no launch link, whatever the environment says\n"
        "                              (with --resume there is none to drop: allowed,\n"
        "                              and changes nothing)\n"
        "      --group REF           join a run group: new:NAME[@DIR] creates one,\n"
        "                              NAME, NAME@DIR or its id joins one (default:\n"
        "                              MINIMAL_GROUP_ID); with --resume, the session's\n"
        "                              own group (one in no group joins it)\n"
        "      --signals LIST        comma-separated signal subscriptions for this\n"
        "                              session: 'channel/signal', 'channel' (extended\n"
        "                              channels), or 'sessions' (agent-to-agent)\n"
        "      --dangerously-bypass  auto-approve permission prompts and confirm a\n"
        "                              /command; configured denies still apply\n";
    text += kServerHelp;
    text += kSessionFlagsHelp;
    text += "      --version\n";
    text += kHelpHelp;
    text +=
        "\n"
        "A typical scripting loop captures the session id a run prints:\n"
        "  id=$(minimal run \"task\" --output-format jsonl | jq -rs '.[0].session_id')\n"
        "  minimal run --resume \"$id\" \"next step\"   # continue it\n"
        "  minimal --resume \"$id\"        # open it (and its live subagents) in the TUI\n"
        "\n"
        "SIGINT/SIGTERM during a run cancels it through the protocol: the process\n"
        "exits 4 once the server reports the turn cancelled.\n"
        "\n"
        "Exit codes: 0 ok, 2 output truncated or the step limit reached,\n"
        "3 an error the server reported (the model or provider, a refusal, or a\n"
        "/command that failed or does not exist), 4 cancelled (an interrupt,\n"
        "or a /command declined: no one can confirm it), 5 paused, 6 no\n"
        "structured result (--output-format result), 7 failed,\n"
        "8 stopped by a plugin (a budget, a looping response), 64 usage,\n"
        "65 prompt rejected (hook or turn gate, e.g. a node input contract),\n"
        "69 server unavailable or the session refused, 70 internal error,\n"
        "74 the output was lost (stdout refused a write; outranks the rest).\n"
        "\n";
    text += kDashValueHelp;
    return text;
}

std::string WatchUsageText() {
    std::string text =
        "usage: minimal watch SESSION_ID [--output-format text|jsonl] [--server TARGET]\n"
        "                     [--no-autospawn] [--allow-version-mismatch]\n"
        "\n"
        "Follows a running session read-only, as it runs. Watching takes no\n"
        "part -- it sends nothing, answers no prompt, and never keeps another\n"
        "client from resuming the session (it follows the resumed session\n"
        "instead). Ends when the session does, or on Ctrl-C, which leaves the\n"
        "session running.\n"
        "\n"
        "      --output-format FMT   text (default): what the assistant says, and\n"
        "                              each prompt after '> ' (on stderr: errors, a\n"
        "                              mid-turn join, each run started under it);\n"
        "                              jsonl: every event, one JSON object per line\n"
        "                              (minimal run's lines)\n";
    text += kServerHelp;
    text += kHelpHelp;
    text +=
        "\n"
        "--server, --no-autospawn and --allow-version-mismatch go before `watch`\n"
        "or after it.\n"
        "\n"
        "Exit codes: 0 the session ended, or Ctrl-C left it; 64 usage; 69 server\n"
        "unavailable, or the session is not running there; 74 the output was lost\n"
        "(stdout refused a write).\n";
    return text;
}

namespace {

// The flags whose next token is their value: what the mode word's search
// below skips, so `--agent run` names a preset, not the mode.
bool TakesValue(std::string_view flag) {
    for (const std::string_view valued :
         {"--prompt-file", "--server", "--resume", "--parent", "--group", "--retention",
          "--workdir", "--agent", "--model", "--output-format", "--max-steps",
          "--plugin-option", "--signals"}) {
        if (flag == valued) return true;
    }
    return false;
}

// Whether the line names `minimal run`: its first positional is `run`. Known
// before the flags are read, so an error -- or --help -- ahead of the word is
// still run's, with run's usage after it.
bool NamesRun(int argc, const char* const* argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--") return false;
        if (!LooksLikeFlag(arg)) return arg == "run";
        if (TakesValue(arg) && i + 1 < argc && !LooksLikeFlag(argv[i + 1])) ++i;
    }
    return false;
}

}  // namespace

ParsedArgs ParseArgs(int argc, const char* const* argv) {
    ParsedArgs parsed;
    parsed.run = NamesRun(argc, argv);
    bool mode_word_read = false;
    // Run's prompt is the positional after the `run` word. After `--`, every
    // token is a positional, and the prompt is text whatever it starts with.
    bool prompt_set = false;
    bool after_dashes = false;
    // The first run-only flag on the line, as typed: on the TUI's line it is
    // refused by name, so a flag never does nothing without a word.
    std::string run_only;
    const auto fail = [&parsed](std::string message) {
        parsed.action = ParsedArgs::Action::Error;
        parsed.error = std::move(message);
        return parsed;
    };

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];

        // A positional: the mode word, or run's prompt. After `--` every
        // token is one.
        if (after_dashes || !LooksLikeFlag(arg)) {
            if (parsed.run && !mode_word_read) {   // NamesRun found it: `run`
                mode_word_read = true;
                continue;
            }
            if (!parsed.run) {
                // A subcommand word behind a flag FindSubcommand does not
                // take there: say where it goes, not "run it as a prompt".
                if (arg == "sessions" || arg == "group" || arg == "watch") {
                    return fail("unexpected argument: " + std::string(arg) + "\nminimal " +
                                std::string(arg) + " goes first on the line, its flags after it");
                }
                // These take no common flags at all: moving them after the
                // word is refused as well.
                if (arg == "plugin" || arg == "status-bar") {
                    return fail("unexpected argument: " + std::string(arg) + "\nminimal " +
                                std::string(arg) + " goes first on the line");
                }
                // NOT IGNORED. Dropping unrecognised arguments is what let the
                // swallowed-prompt bug above stay quiet.
                return fail("unexpected argument: " + std::string(arg) +
                            "\na value goes with its flag (--flag=value); a prompt with "
                            "the run mode: minimal run '" + std::string(arg) + "'");
            }
            if (prompt_set) {
                return fail("unexpected argument: " + std::string(arg) +
                            "\nminimal run takes one prompt: quote it as one argument "
                            "(minimal run \"fix the parser\")");
            }
            prompt_set = true;
            const bool literal = after_dashes;
            parsed.headless.prompt_from_stdin = !literal && arg == "-";
            if (parsed.headless.prompt_from_stdin) continue;
            // Sanitized once, used everywhere below: a raw argv prompt is
            // whatever bytes the OS handed over, and
            // CreateSessionRequest.name/RunTurn's prompt field are proto3
            // strings the SERVER rejects outright on invalid UTF-8 (a pasted
            // Latin-1 title) -- a confusing INTERNAL error deep in the turn,
            // not a client-side message pointing at the prompt. Repaired the
            // same way invalid UTF-8 is already handled server-side
            // (BuildRequestBody's replace-on-dump), just earlier.
            const std::string sanitized = common::ScrubUtf8(arg);
            parsed.headless.prompt = sanitized;
            // A prompt beginning with '/' IS a command -- that is how a user
            // types one, and the alternative was a second flag saying the same
            // thing. After `--` it stays a prompt: that is how you say "this
            // really is text".
            if (!literal && sanitized.size() > 1 && sanitized.front() == '/') {
                parsed.headless.command = SplitCommand(sanitized);
            }
            continue;
        }
        if (mode_word_read && arg == "--") {
            after_dashes = true;
            continue;
        }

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
        // consuming it is how a prompt flag given before `--server X "prompt"`
        // sent "--server" to the model and dropped the other two arguments
        // without a word.
        auto take_value = [&](std::string_view flag) -> std::optional<std::string_view> {
            if (has_inline) return inline_value;
            if (i + 1 >= argc) {
                fail(std::string(flag) + " needs a value");
                return std::nullopt;
            }
            const std::string_view value = argv[i + 1];
            if (LooksLikeFlag(value)) {
                fail(std::string(flag) + " needs a value, but the next argument is another flag: " +
                     std::string(value) + "\nif that really is the value, write it as " +
                     std::string(flag) + "=" + std::string(value));
                return std::nullopt;
            }
            ++i;
            return value;
        };
        // The flags that shape one headless run and nothing else.
        const auto run_flag = [&run_only, name] {
            if (run_only.empty()) run_only = name;
        };

        // A value on a flag that takes none is a typo, not a request: exit
        // non-zero rather than print and succeed.
        if ((name == "--version" || name == "--help") && has_inline) {
            return fail(std::string(name) + " takes no value");
        }
        if (name == "--version") {
            parsed.action = ParsedArgs::Action::Version;
            return parsed;
        }
        if (name == "--help" || name == "-h") {
            // On a line naming `run`, run's help (parsed.run); otherwise the
            // overview, which names each mode's.
            parsed.action = ParsedArgs::Action::Usage;
            return parsed;
        }

        if (name == "--prompt-file") {
            run_flag();
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) return fail("--prompt-file needs a path");
            // Refused, not last-wins: a launch rule that allows one brief
            // file (review-lead's) must not be outvoted by a second
            // --prompt-file appended after it.
            if (!parsed.headless.prompt_file.empty()) {
                return fail("--prompt-file given twice: a run has one prompt");
            }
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
            // ResolveServerTarget reads "" as the default socket; on the
            // command line an empty value is a mistake, not that request.
            if (value->empty()) return fail("--server needs a target");
            try {
                parsed.headless.server = ResolveServerTarget(*value);
            } catch (const std::exception& error) {
                return fail(error.what());
            }
        } else if (name == "--resume") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) return fail("--resume needs a session id");
            parsed.headless.resume_session_id = common::ScrubUtf8(*value);
        } else if (name == "--parent") {
            run_flag();
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) return fail("--parent needs a session id");
            parsed.headless.parent_session_id = common::ScrubUtf8(*value);
        } else if (name == "--group") {
            run_flag();
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) {
                return fail("--group needs a group: new:NAME, NAME, NAME@DIR or its id");
            }
            if (value->back() == '@') {
                return fail("--group '" + std::string(*value) + "' names no directory after '@'");
            }
            // Resolved here, before --workdir moves the process, like
            // --prompt-file: a relative DIR is relative to where minimal
            // started. Scrubbed like the prompt: it is a proto3 string.
            parsed.headless.group = ResolveGroupRefPath(common::ScrubUtf8(*value));
        } else if (name == "--retention") {
            run_flag();
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) return fail("--retention needs a class name");
            parsed.headless.retention_class = common::ScrubUtf8(*value);
        } else if (name == "--workdir") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) return fail("--workdir needs a directory");
            parsed.workdir = ExpandTilde(*value);
        } else if (name == "--agent") {
            const auto value = take_value(name);
            if (!value) return parsed;
            if (value->empty()) return fail("--agent needs a preset name");
            parsed.headless.agent_preset = common::ScrubUtf8(*value);
        } else if (name == "--model") {
            const auto value = take_value(name);
            if (!value) return parsed;
            // Checked here rather than server-side only: the shape is decidable
            // locally, and failing before a connection is attempted keeps a typo
            // from looking like an unreachable server.
            if (!common::SplitModelRef(*value)) {
                return fail("--model '" + std::string(*value) +
                            "' must be <provider>/<model>, e.g. local/qwen4");
            }
            parsed.headless.model = common::ScrubUtf8(*value);
        } else if (name == "--output-format") {
            run_flag();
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
                return fail("unknown --output-format '" + std::string(*value) +
                            "' (want text, jsonl or result)");
            }
        } else if (name == "--max-steps") {
            run_flag();
            const auto value = take_value(name);
            if (!value) return parsed;
            int steps = 0;
            const auto* end = value->data() + value->size();
            const auto [ptr, ec] = std::from_chars(value->data(), end, steps);
            if (ec != std::errc() || ptr != end || steps < 1) {
                return fail("--max-steps needs a positive whole number, got '" +
                            std::string(*value) + "'");
            }
            parsed.headless.max_steps = steps;
        } else if (name == "--plugin-option") {
            run_flag();
            const auto value = take_value(name);
            if (!value) return parsed;
            std::string error;
            if (!AddPluginOption(*value, parsed.headless.plugin_options, error)) {
                return fail("--plugin-option " + error);
            }
        } else if (name == "--signals") {
            run_flag();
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
                    return fail("--signals has an empty selector: '" + std::string(*value) + "'");
                }
                parsed.headless.signals.push_back(
                    common::ScrubUtf8(item.substr(begin, end - begin)));
                if (comma == std::string_view::npos) break;
                rest = rest.substr(comma + 1);
            }
        } else if (name == "--dangerously-bypass" || name == "--no-autospawn" ||
                   name == "--allow-version-mismatch" || name == "--no-parent") {
            if (name == "--dangerously-bypass" || name == "--no-parent") run_flag();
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
                    return fail(std::string(name) + "= expects true or false, got '" +
                                std::string(inline_value) + "'");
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
            // NOT IGNORED, like a stray value above.
            std::string error = "unexpected argument: " + std::string(arg);
            // -p and -p=x anywhere; -px only before a mode word (after
            // `run`, it is likelier a prompt that starts with "-p").
            if (name == "-p" || name == "--print" || name.rfind("-p=", 0) == 0 ||
                (!mode_word_read && name.rfind("-p", 0) == 0)) {
                // 1.1's prompt flag: what a script written for it meets
                // first, and `run -- '-p'` would only mislead it.
                error += "\n-p was replaced by `minimal run PROMPT`";
            } else if (mode_word_read && !prompt_set) {
                error += "\na prompt that starts with '-' goes after --: minimal run -- '" +
                         std::string(arg) + "'";
            }
            return fail(std::move(error));
        }
    }

    // A run-only flag on the TUI's line would shape nothing: named, with
    // the mode it belongs to.
    if (!parsed.run && !run_only.empty()) {
        return fail(run_only + " belongs to `minimal run` (minimal run --help)");
    }
    // A resumed session keeps its stored project root: a --workdir beside
    // --resume would be ignored without a word.
    if (!parsed.workdir.empty() && !parsed.headless.resume_session_id.empty()) {
        return fail("--workdir cannot be combined with --resume: a resumed session keeps "
                    "its stored project root");
    }
    if (!parsed.run) {
        // The TUI opens the stored session -- attaching when it is live,
        // reviving it from the transcript when it is not. --agent/--model
        // stay run's there: a LIVE session the TUI attaches to has no resume
        // request to carry them, and switching in the opened tab does the
        // same job either way.
        if (!parsed.headless.resume_session_id.empty() &&
            (!parsed.headless.agent_preset.empty() || !parsed.headless.model.empty())) {
            return fail("--agent/--model with --resume belong to `minimal run`; in the TUI, "
                        "switch the agent or model once the session is open");
        }
        parsed.action = ParsedArgs::Action::Tui;
        return parsed;
    }

    // Two prompts, one turn: neither wins silently.
    if (prompt_set && !parsed.headless.prompt_file.empty()) {
        return fail("--prompt-file cannot be combined with a prompt: a run has one prompt");
    }
    if (!prompt_set && parsed.headless.prompt_file.empty()) {
        return fail("minimal run needs a prompt: minimal run PROMPT, minimal run - (stdin) or "
                    "--prompt-file PATH");
    }
    if (prompt_set && !parsed.headless.prompt_from_stdin && parsed.headless.prompt.empty()) {
        return fail("minimal run needs a non-empty prompt");
    }
    // The launch link and the class are fixed when a session is created: a
    // resume keeps both, and asking for another would be ignored without a
    // word. A flag with nothing to do is not refused, though: --no-parent on
    // a resume asks for what already holds.
    if (!parsed.headless.parent_session_id.empty() && parsed.headless.no_parent) {
        return fail("--parent and --no-parent contradict each other");
    }
    if (!parsed.headless.resume_session_id.empty()) {
        if (!parsed.headless.parent_session_id.empty()) {
            return fail("--parent cannot be combined with --resume: a resumed session keeps "
                        "the launch link it was created with");
        }
        if (!parsed.headless.retention_class.empty()) {
            return fail("--retention cannot be combined with --resume: a resumed session "
                        "keeps its class (change it with `minimal sessions retention`)");
        }
        if (parsed.headless.group.rfind("new:", 0) == 0) {
            return fail("--group new:... cannot be combined with --resume: a resumed session "
                        "can only name the group it is in");
        }
    }
    // --resume + --agent is legal here: the named preset replaces the stored
    // one, durably (the way back into a session whose preset was deleted),
    // exactly as --model replaces the stored model.
    parsed.action = ParsedArgs::Action::Headless;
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
            arg == "--allow-version-mismatch" || arg.starts_with("--allow-version-mismatch=") ||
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
    // with none, nothing to run, and the flags change nothing. watch has no
    // command word -- its session id may come after its own flags -- so
    // there they go first, where they split no flag from its value.
    if (!line.args.empty()) {
        const auto at = line.args.begin() + (line.name == "watch" ? 0 : 1);
        line.args.insert(at, common.begin(), common.end());
    }
    return line;
}

}  // namespace minimal::client
