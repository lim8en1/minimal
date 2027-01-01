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
#include <stdexcept>
#include <string_view>
#include <utility>

#include <sys/wait.h>
#include <unistd.h>

#include "minimal/agent/policy.hpp"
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

// --- template rendering --------------------------------------------------------

// Single pass, values inserted verbatim, never re-scanned. KNOWN-NAMES ONLY:
// a {token} that matches a fillable name (positional, declared argument,
// source name, output field) substitutes; ANYTHING else -- JSON examples, awk
// programs, shell parameter expansion in the prompt's own prose -- passes
// through verbatim. The strict predecessor threw on every unknown token,
// which made brace-bearing prose unusable: a body that merely SHOWED the
// model a JSON example could never run at all. Typo detection survives for
// what typos actually look like: an identifier-shaped unknown token warns
// once per render ({agr} names no argument -- almost certainly a mistyped
// {arg}), while prose shapes ({"type": ...}, {print $1}) stay quiet.
//
// An unknown token emits only its '{' and scanning resumes at the NEXT
// character, not past the '}': in `{"q": "{args}"}` the first '{' opens no
// known name, and skipping to the first '}' would swallow the real {args}
// placeholder inside it. Still single-pass over the template; substituted
// values are appended and never re-scanned.
//
// `{name|json}` inserts the value as a JSON VALUE rather than raw text: a JSON
// source, or one of its fields, as its own JSON; anything else as a JSON
// string literal (quoted, escaped). That is what lets a body BE a JSON
// document -- `{"text": {doc|json}}` -- whatever quotes or newlines the value
// holds. Still an insertion, never an evaluation.
constexpr std::string_view kJsonSuffix = "|json";

bool LooksLikePlaceholder(const std::string& token) {
    if (token.empty()) return false;
    if (!std::isalnum(static_cast<unsigned char>(token.front())) &&
        token.front() != '_') {
        return false;
    }
    return std::all_of(token.begin(), token.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.' ||
               c == ':' || c == '-';
    });
}

// Where the placeholder opened at `open` closes: the next brace, when it is a
// '}'. Another '{' first means this one is literal text -- a token holds no
// brace -- so the scan never runs past it, and a body of unmatched braces
// stays linear instead of rescanning to its end for each one.
std::size_t TokenClose(const std::string& text, std::size_t open) {
    const auto next = text.find_first_of("{}", open + 1);
    return next != std::string::npos && text[next] == '}' ? next : std::string::npos;
}

// Appends to the composed prompt, refusing past kMaxPromptBytes.
void AppendPrompt(std::string& out, std::string_view piece) {
    if (out.size() + piece.size() > kMaxPromptBytes) {
        throw std::runtime_error("the composed prompt would be larger than " +
                                 std::to_string(kMaxPromptBytes / common::kMiB) +
                                 " MiB; nothing was submitted");
    }
    out += piece;
}

// `json_values`: the JSON text of the values that ARE JSON (a JSON source and
// its fields), for {name|json}; everything else is encoded as a string.
std::string RenderTemplate(const std::string& body,
                           const std::map<std::string, std::string>& values,
                           const std::map<std::string, std::string>& json_values) {
    std::string out;
    out.reserve(body.size());
    std::set<std::string> warned;
    std::size_t i = 0;
    while (i < body.size()) {
        if (body[i] != '{') {
            // Up to the next brace in one piece.
            const auto next = std::min(body.find('{', i), body.size());
            AppendPrompt(out, std::string_view(body).substr(i, next - i));
            i = next;
            continue;
        }
        const auto close = TokenClose(body, i);
        if (close == std::string::npos) {
            AppendPrompt(out, "{");
            ++i;
            continue;
        }
        const std::string token = body.substr(i + 1, close - i - 1);
        if (token.size() > kJsonSuffix.size() && token.ends_with(kJsonSuffix)) {
            const std::string name = token.substr(0, token.size() - kJsonSuffix.size());
            if (const auto it = values.find(name); it != values.end()) {
                const auto as_json = json_values.find(name);
                // replace, not throw: generator output need not be UTF-8.
                AppendPrompt(out, as_json != json_values.end()
                                      ? as_json->second
                                      : nlohmann::json(it->second).dump(
                                            -1, ' ', false,
                                            nlohmann::json::error_handler_t::replace));
                i = close + 1;
                continue;
            }
            if (LooksLikePlaceholder(name) && warned.insert(token).second) {
                common::DefaultLogger().warn(
                    "command body: '{{{}}}' matches no argument or source name; left as "
                    "literal text",
                    token);
            }
            AppendPrompt(out, "{");
            ++i;
            continue;
        }
        const auto it = values.find(token);
        if (it == values.end()) {
            // Literal, not a mistake -- unless the token is shaped like a
            // placeholder name, in which case warn (once per render) and pass
            // it through anyway. A deliberate unknown must not kill the
            // command; a silent one must not vanish from the log.
            if (LooksLikePlaceholder(token) && warned.insert(token).second) {
                common::DefaultLogger().warn(
                    "command body: '{{{}}}' matches no argument or source name; left as "
                    "literal text",
                    token);
            }
            AppendPrompt(out, "{");
            ++i;
            continue;
        }
        AppendPrompt(out, it->second);
        i = close + 1;
    }
    return out;
}

// Where a placeholder sits in a `sh:` script, as far as quoting goes.
enum class ShellQuoting { kNone, kSingle, kDouble };

// Quotes `value` as one literal shell word, for display: every `'` as `'\''`.
std::string ShellQuote(const std::string& value) {
    std::string out = "'";
    for (const char c : value) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    return out + "'";
}

// The shell variable a `sh:` script reads value `n` from. The script's
// first line copies the positional parameters into these, so a `shift` or
// `set --` in the script cannot change what a placeholder yields.
std::string ShellVar(std::size_t n) { return "__minimal_arg" + std::to_string(n); }

// A reference to value `n`, written for the quoting context the placeholder
// sits in so the author's own quotes keep working: "${v}" bare, ${v} inside
// "..." or an unquoted heredoc body, and inside '...' a close, the
// double-quoted reference, a reopen.
std::string ShellVarRef(std::size_t n, ShellQuoting context) {
    const std::string ref = "${" + ShellVar(n) + "}";
    switch (context) {
        case ShellQuoting::kNone: return "\"" + ref + "\"";
        case ShellQuoting::kDouble: return ref;
        case ShellQuoting::kSingle: return "'\"" + ref + "\"'";
    }
    return ref;
}

// One line saying what a source runs, for its live row: the shell script
// itself for `sh:` (argv is {"/bin/sh", "-c", script, "sh", values...}) with
// the values it is handed, the argv joined for `run:`.
std::string DescribeArgv(const std::vector<std::string>& argv, bool shell) {
    if (shell && argv.size() >= 3) {
        std::string out = "sh -c \"" + argv[2] + "\"";
        for (std::size_t i = 4; i < argv.size(); ++i) out += " " + ShellQuote(argv[i]);
        return out;
    }
    std::string out;
    for (const auto& piece : argv) {
        if (!out.empty()) out += ' ';
        out += piece;
    }
    return out;
}

// Substitutes {name} into one `run:` argv entry. LENIENT by design: only
// KNOWN names substitute; anything else in braces (JSON payloads, awk
// programs, shell parameter expansion) passes through verbatim, with the
// same resume-at-the-next-character rule as RenderTemplate. Returns false
// when the entry names an unfilled optional -- the caller omits the whole
// entry, which is what "optional" means on a command line. The entry
// reaches execve() directly: no shell ever parses it, so the substituted
// text cannot be reinterpreted regardless of its content.
// `budget`: the bytes the whole argv may still take (kMaxPromptBytes in
// all): a repeated {token} must not multiply a source's output unbounded.
bool SubstituteEntry(const std::string& entry, const std::map<std::string, std::string>& values,
                     const std::set<std::string>& omittable, std::size_t budget,
                     std::string& out) {
    std::size_t i = 0;
    while (i < entry.size()) {
        if (entry[i] != '{') {
            out += entry[i++];
            continue;
        }
        const auto close = TokenClose(entry, i);
        if (close == std::string::npos) {
            out += entry[i++];
            continue;
        }
        const auto it = values.find(entry.substr(i + 1, close - i - 1));
        if (it == values.end()) {
            // Unknown token: literal, not a mistake. The BODY render is where a
            // typo must fail loudly; an argv entry is more likely shell/JSON
            // syntax than a mistyped parameter name.
            out += entry[i++];
            continue;
        }
        if (omittable.count(it->first) != 0 && it->second.empty()) {
            return false;  // unfilled optional: the whole entry is omitted
        }
        if (out.size() + it->second.size() > budget) {
            throw std::runtime_error("a source's command line would be larger than " +
                                     std::to_string(kMaxPromptBytes / common::kMiB) +
                                     " MiB; nothing was run");
        }
        out += it->second;
        i = close + 1;
    }
    return true;
}

// A `sh:` script with its placeholders resolved: the text to run and the
// values it reads (value n is "$n" to sh).
struct ScriptSubstitution {
    std::string script;
    std::vector<std::string> values;
    bool omitted = false;  // names an unfilled optional: a script cannot drop a piece
    std::string error;     // a placeholder no reference can serve
};

// Separates words and operators: what may precede `#` for it to start a
// comment, and what ends a heredoc delimiter word.
bool IsShellBreak(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' || c == '|' || c == '(' ||
           c == ')' || c == '<' || c == '>';
}

// Resolves a `sh:` script's placeholders. /bin/sh parses the script, so a
// value written into it could supply shell syntax wherever the author placed
// the placeholder -- true of a source's own STDOUT as much as a user-typed
// argument, which is why the caller also restricts which values a script may
// see (only user-supplied arguments, never another source's output -- see
// the `use_shell` branch in Execute()). So no value enters the script: a
// placeholder becomes a reference to a shell variable (ShellVarRef) the
// script's first line fills from the positional parameters sh is handed,
// and an expanded variable is never re-parsed. Quoting the value into the
// text was escaping for contexts the scan could not see: in a heredoc body
// or after `#` sh parses no quotes, and a newline in the value ran as script.
//
// The scan follows what decides a reference's form: '...', "..." and
// backslash escapes; comments (left alone -- nothing there runs); heredocs
// (`<<WORD`/`<<-WORD`: an unquoted body expands a bare ${v}, a quoted one
// expands nothing, so a placeholder there is an error); and `$(...)`/`...`
// command substitutions, each a fresh quoting context (a quote inside one
// belongs to it, even within "..."), and `$((...))`, whose expression sh
// reads as if double-quoted (and where `<<` is a shift). Unknown {tokens}
// pass through verbatim, as in an argv entry. For a `sh:` script that ALSO
// covers a {sourcename}/{output:...} reference: those keys are deliberately
// absent from the restricted map Execute() passes in.
ScriptSubstitution SubstituteScript(const std::string& script,
                                    const std::map<std::string, std::string>& values,
                                    const std::set<std::string>& omittable) {
    ScriptSubstitution result;
    std::string& out = result.script;
    std::map<std::string, std::size_t> number_of;  // token -> its value number
    // The value number of a known placeholder at `at`, and where it ends.
    const auto placeholder = [&](std::size_t at, std::size_t& close) -> std::optional<std::size_t> {
        if (script[at] != '{') return std::nullopt;
        close = TokenClose(script, at);
        if (close == std::string::npos) return std::nullopt;
        const auto it = values.find(script.substr(at + 1, close - at - 1));
        if (it == values.end()) return std::nullopt;
        if (omittable.count(it->first) != 0 && it->second.empty()) result.omitted = true;
        const auto [number, added] = number_of.emplace(it->first, result.values.size() + 1);
        if (added) result.values.push_back(it->second);
        return number->second;
    };

    struct Heredoc {
        std::string delimiter;
        bool quoted = false;
        bool strip_tabs = false;
    };
    std::vector<Heredoc> pending;
    // One quoting context per open substitution, the script's own (or an
    // unquoted heredoc body's) first.
    enum class Nest { kTop, kParen, kBacktick, kArith };
    struct Context {
        Nest nest = Nest::kTop;
        ShellQuoting quoting = ShellQuoting::kNone;
        int parens = 0;      // unquoted '(' open inside it
        bool body = false;   // a heredoc body: read as if double-quoted, no quotes parsed
    };
    // One step of the scan at `at` in `stack`'s innermost context: an
    // escape, a substitution opened or closed, a quote, a placeholder (one
    // that closes before `limit`), or one byte. Returns where the next
    // step starts.
    const auto step = [&](std::vector<Context>& stack, std::size_t at,
                          std::size_t limit) -> std::size_t {
        Context& context = stack.back();
        ShellQuoting& quoting = context.quoting;
        const bool arith = context.nest == Nest::kArith;
        const char c = script[at];
        if (c == '\\' && quoting != ShellQuoting::kSingle && at + 1 < limit) {
            out.append(script, at, 2);
            return at + 2;
        }
        if (quoting != ShellQuoting::kSingle) {
            std::size_t opened = 0;
            Nest nest = Nest::kParen;
            if (script.compare(at, 3, "$((") == 0) {
                opened = 3;
                nest = Nest::kArith;
            } else if (script.compare(at, 2, "$(") == 0) {
                opened = 2;
            } else if (c == '`' && context.nest != Nest::kBacktick) {
                opened = 1;
                nest = Nest::kBacktick;
            }
            if (opened != 0) {
                out.append(script, at, opened);
                stack.push_back({nest, ShellQuoting::kNone, 0, false});
                return at + opened;
            }
            // What closes the innermost substitution; a quote left open
            // inside it does not survive it.
            std::size_t closed = 0;
            if (c == '`' && context.nest == Nest::kBacktick) {
                closed = 1;
            } else if (quoting == ShellQuoting::kNone && c == '(' && context.nest != Nest::kTop) {
                ++context.parens;
            } else if (quoting == ShellQuoting::kNone && c == ')' && context.parens > 0) {
                --context.parens;
            } else if (quoting == ShellQuoting::kNone && c == ')' && context.nest == Nest::kParen) {
                closed = 1;
            } else if (arith && script.compare(at, 2, "))") == 0) {
                closed = 2;
            }
            if (closed != 0) {
                out.append(script, at, closed);
                stack.pop_back();
                return at + closed;
            }
        }
        std::size_t close = 0;
        const bool quotes = !arith && !context.body;
        if (c == '\'' && quoting != ShellQuoting::kDouble && quotes) {
            quoting = quoting == ShellQuoting::kSingle ? ShellQuoting::kNone : ShellQuoting::kSingle;
        } else if (c == '"' && quoting != ShellQuoting::kSingle && quotes) {
            quoting = quoting == ShellQuoting::kDouble ? ShellQuoting::kNone : ShellQuoting::kDouble;
        } else if (const auto n = placeholder(at, close); n && close < limit) {
            // An arithmetic expression is read as if double-quoted.
            out += ShellVarRef(*n, arith ? ShellQuoting::kDouble : quoting);
            return close + 1;
        }
        out += c;
        return at + 1;
    };
    std::vector<Context> contexts(1);
    std::size_t i = 0;
    while (i < script.size() && !result.omitted && result.error.empty()) {
        const char c = script[i];
        std::size_t close = 0;
        const Context& context = contexts.back();
        if (context.quoting == ShellQuoting::kNone && context.nest != Nest::kArith) {
            if (c == '#' && (i == 0 || IsShellBreak(script[i - 1]))) {
                const std::size_t end = std::min(script.find('\n', i), script.size());
                out.append(script, i, end - i);
                i = end;
                continue;
            }
            if (script.compare(i, 2, "<<") == 0 && script.compare(i, 3, "<<<") != 0) {
                Heredoc doc;
                out += "<<";
                i += 2;
                if (i < script.size() && script[i] == '-') {
                    doc.strip_tabs = true;
                    out += script[i++];
                }
                while (i < script.size() && (script[i] == ' ' || script[i] == '\t')) {
                    out += script[i++];
                }
                while (i < script.size() && !IsShellBreak(script[i])) {
                    const char w = script[i];
                    if (w == '\'' || w == '"') {
                        // A quoted part: its text joins the delimiter, and
                        // the body is not expanded.
                        doc.quoted = true;
                        const std::size_t end = std::min(script.find(w, i + 1), script.size());
                        doc.delimiter.append(script, i + 1, end - i - 1);
                        const std::size_t stop = std::min(end + 1, script.size());
                        out.append(script, i, stop - i);
                        i = stop;
                        continue;
                    }
                    if (w == '\\') {
                        doc.quoted = true;
                        out += script[i++];
                        if (i < script.size()) {
                            doc.delimiter += script[i];
                            out += script[i++];
                        }
                        continue;
                    }
                    doc.delimiter += w;
                    out += script[i++];
                }
                pending.push_back(std::move(doc));
                continue;
            }
            if (c == '\n' && !pending.empty()) {
                out += script[i++];
                // The bodies follow, one after another, each up to a line
                // that is exactly its delimiter. An unquoted one expands
                // substitutions too, each a context of its own.
                for (const Heredoc& doc : pending) {
                    std::vector<Context> body(1, Context{Nest::kTop, ShellQuoting::kDouble, 0,
                                                         /*body=*/true});
                    bool ended = false;
                    while (i < script.size() && !ended) {
                        const std::size_t nl = script.find('\n', i);
                        const std::size_t end = nl == std::string::npos ? script.size() : nl;
                        std::string_view line(script.data() + i, end - i);
                        std::string_view bare = line;
                        if (doc.strip_tabs) {
                            while (!bare.empty() && bare.front() == '\t') bare.remove_prefix(1);
                        }
                        ended = bare == doc.delimiter;
                        for (std::size_t at = i; at < end;) {
                            if (ended) {
                                out += script[at++];
                            } else if (!doc.quoted) {
                                // Inside a substitution a `#` starts a comment
                                // as at the top: its quotes and parens are
                                // nothing (the body's own text is no shell).
                                const Context& inner = body.back();
                                if (script[at] == '#' && !inner.body &&
                                    inner.quoting == ShellQuoting::kNone &&
                                    inner.nest != Nest::kArith && IsShellBreak(script[at - 1])) {
                                    out.append(script, at, end - at);
                                    at = end;
                                } else {
                                    at = step(body, at, end);
                                }
                            } else if (placeholder(at, close) && close < end) {
                                result.error = "a placeholder in a quoted heredoc body "
                                               "('<<\'" + doc.delimiter +
                                               "\'') is never expanded; leave the delimiter "
                                               "unquoted";
                                return result;
                            } else {
                                out += script[at++];
                            }
                        }
                        if (nl != std::string::npos) out += '\n';
                        i = nl == std::string::npos ? script.size() : nl + 1;
                    }
                }
                pending.clear();
                continue;
            }
        }
        i = step(contexts, i, script.size());
    }
    if (!result.values.empty()) {
        std::string header;
        for (std::size_t n = 1; n <= result.values.size(); ++n) {
            header += (n == 1 ? "" : " ") + ShellVar(n) + "=\"${" + std::to_string(n) + "}\"";
        }
        out = header + "\n" + out;
    }
    return result;
}

std::string JsonValueToText(const nlohmann::json& value) {
    if (value.is_string()) return value.get<std::string>();
    return value.dump();
}

}  // namespace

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
        // Unfilled optional names for THIS invocation (command objects are
        // shared across sessions; per-invocation state stays local).
        std::set<std::string> unfilled;
        // args[x] -> positional x+1; optional fills after the required ones;
        // {args} and {1}.. come along for free.
        std::map<std::string, std::string> values;
        std::string joined;
        for (std::size_t i = 0; i < args.positional.size(); ++i) {
            if (i > 0) joined += " ";
            joined += args.positional[i];
            values[std::to_string(i + 1)] = args.positional[i];
        }
        values["args"] = joined;
        // A position the invocation did not supply renders EMPTY: `{2}` left
        // in the prompt as a literal was neither the argument nor nothing.
        // Every all-digit name is a position (the reserved-name check), so
        // every one the file writes is bound.
        // One pass: each `}` closes the nearest `{` before it, as a token
        // does. `{N|json}` is position N too.
        const auto bind_positions = [&values](const std::string& text) {
            std::size_t open = std::string::npos;
            for (auto at = text.find_first_of("{}"); at != std::string::npos;
                 at = text.find_first_of("{}", at + 1)) {
                if (text[at] == '{') {
                    open = at;
                    continue;
                }
                if (open == std::string::npos) continue;
                std::string_view token(text.data() + open + 1, at - open - 1);
                open = std::string::npos;
                if (token.ends_with(kJsonSuffix)) token.remove_suffix(kJsonSuffix.size());
                if (!token.empty() && std::all_of(token.begin(), token.end(), [](char c) {
                        return c >= '0' && c <= '9';
                    })) {
                    values.emplace(std::string(token), "");
                }
            }
        };
        bind_positions(spec.body);
        for (const auto& source : spec.sources) {
            bind_positions(source.script);
            for (const auto& entry : source.argv) bind_positions(entry);
        }

        for (std::size_t i = 0; i < spec.args.size(); ++i) {
            if (i >= args.positional.size()) {
                return CommandResult::Error("missing argument <" + spec.args[i] + ">: usage " +
                                            version->usage);
            }
            values[spec.args[i]] = args.positional[i];
        }
        for (std::size_t i = 0; i < spec.optional.size(); ++i) {
            const std::size_t at = spec.args.size() + i;
            // An unfilled optional binds as EMPTY for the template (rendering
            // nothing) and is recorded unfilled for the argv rule below (its
            // entry is omitted, not emptied).
            if (at < args.positional.size()) {
                values[spec.optional[i]] = args.positional[at];
            } else {
                values[spec.optional[i]] = "";
                unfilled.insert(spec.optional[i]);
            }
        }

        // A `sh:` script may substitute ONLY these -- user-supplied arguments,
        // frozen before any source has run. `values` keeps growing as sources
        // execute (each adds its own name and, for JSON output, its fields),
        // and none of THAT may reach a shell string unquoted-or-not: it is
        // generator output, and generator output can be network data, git log
        // text, anything the file's author does not control (see B8/the
        // use_shell branch below). A `run:` argv entry is unaffected -- it
        // still sees the full, growing `values` map, since it reaches
        // execve() directly and no shell ever reinterprets it.
        const std::map<std::string, std::string> arg_values = values;
        // The JSON text of the values that ARE JSON (a JSON source, its
        // fields), for {name|json}; filled as sources run.
        std::map<std::string, std::string> json_values;

        // --- evaluate sources, in declaration order ------------------------------
        try {
            // An UNTRUSTED command (project-local: see MdCommandSpec::trusted)
            // must never fork a process silently. Disclose every declared
            // source's literal program/script (as authored -- {placeholder}
            // tokens included, not yet substituted; that is a more honest
            // disclosure than the resolved form, since it shows exactly what
            // code path the file's author chose) and block on the operator's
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
                    detail += "  " + source.name + ": ";
                    if (source.use_shell) {
                        detail += "sh -c \"" + source.script + "\"\n";
                    } else {
                        for (std::size_t i = 0; i < source.argv.size(); ++i) {
                            if (i > 0) detail += " ";
                            detail += source.argv[i];
                        }
                        detail += "\n";
                    }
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

            for (const auto& source : spec.sources) {
                if (cancelled()) {
                    return CommandResult::Cancelled("/" + spec.name +
                                                    " was cancelled; nothing was submitted");
                }
                std::vector<std::string> argv;
                if (source.use_shell) {
                    // arg_values (not values): see the comment above the source
                    // loop -- only user-supplied arguments may reach a `sh:`
                    // script, and even those only as the arguments sh is
                    // handed, never as script text.
                    ScriptSubstitution substituted =
                        SubstituteScript(source.script, arg_values, unfilled);
                    // A shell string cannot omit pieces; an unfilled optional in
                    // a script is an error rather than a silent gap.
                    if (substituted.omitted) {
                        return CommandResult::Error(
                            "source '" + source.name +
                            "': an optional argument it references was not provided");
                    }
                    if (!substituted.error.empty()) {
                        return CommandResult::Error("source '" + source.name + "': " +
                                                    substituted.error);
                    }
                    // `sh -c script name values...`: name is $0, the values $1...
                    argv = {"/bin/sh", "-c", std::move(substituted.script), "sh"};
                    for (auto& value : substituted.values) argv.push_back(std::move(value));
                } else {
                    std::size_t argv_bytes = 0;
                    for (const auto& entry : source.argv) {
                        std::string piece;
                        // An entry naming an unfilled optional is OMITTED --
                        // that is what "optional" means on a command line. A
                        // {token} naming nothing known passes through as
                        // literal text (SubstituteEntry's lenient rule).
                        if (SubstituteEntry(entry, values, unfilled,
                                            argv_bytes < kMaxPromptBytes
                                                ? kMaxPromptBytes - argv_bytes
                                                : 0,
                                            piece)) {
                            argv_bytes += piece.size();
                            argv.push_back(std::move(piece));
                        }
                    }
                    if (argv.empty()) {
                        return CommandResult::Error("source '" + source.name +
                                                    "': every argv entry was omitted");
                    }
                }

                const std::size_t cap_bytes =
                    source.cap_tokens * static_cast<std::size_t>(agent::kEstimatedBytesPerToken);
                // Shown live while it runs (a source can take minutes): the
                // row names the command and source, and what actually runs --
                // the argv after substitution, or the substituted script.
                commands::RunReporter& runs = context.runs();
                runs.Started(source.name, "/" + spec.name + " " + source.name,
                             DescribeArgv(argv, source.use_shell));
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
                        const std::string key = "output:" + source.name + "." + field;
                        values[key] = JsonValueToText(parsed.at(field));
                        json_values[key] = parsed.at(field).dump(
                            -1, ' ', false, nlohmann::json::error_handler_t::replace);
                    }
                    json_values[source.name] =
                        parsed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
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
            if (spec.body.empty()) {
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
                prompt = RenderTemplate(spec.body, values, json_values);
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
