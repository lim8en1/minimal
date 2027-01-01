#include "bash_process.hpp"

#include <chrono>
#include <csignal>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

#include "minimal/common/env.hpp"
#include "minimal/sidecar/memory_scope.hpp"

namespace minimal::tools_bash {

// --- The state trailer -------------------------------------------------------------

std::optional<std::string> FindEnvProgram(std::string_view dirs) {
    while (true) {
        const auto colon = dirs.find(':');
        const std::string dir(dirs.substr(0, colon));
        // A relative entry would resolve against the session's cwd at run
        // time, not here: absolute entries only. Single-quoted into the
        // trailer: a quote in the path cannot be.
        if (!dir.empty() && dir.front() == '/' && dir.find('\'') == std::string::npos) {
            const std::string candidate = dir + "/env";
            // A regular file (X_OK alone passes a directory named env), and
            // executable for the EFFECTIVE uid, the one execve checks --
            // access(2) tests the real uid. Same check as ResolveOnPath.
            std::error_code ec;
            const bool regular = std::filesystem::is_regular_file(candidate, ec);
            if (regular && !ec &&
                ::faccessat(AT_FDCWD, candidate.c_str(), X_OK, AT_EACCESS) == 0) {
                return candidate;
            }
        }
        if (colon == std::string_view::npos) break;
        dirs.remove_prefix(colon + 1);
    }
    return std::nullopt;
}

const std::string& EnvProgram() {
    // /usr/bin first, whatever the server's PATH says: where nearly every
    // host keeps env.
    static const std::string path =
        FindEnvProgram("/usr/bin:" + common::LookupEnv("PATH").value_or(""))
            .value_or("/usr/bin/env");
    return path;
}

std::string WrapCommand(const std::string& command) {
    // A command ending in a backslash is a line continuation: backslash-newline
    // glues the next physical line onto it, so the plain separator below made
    // `ls \` run `ls __minimal_rc=$?` -- the marker became an argument of the
    // user's command, and the state the trailer exists to report was lost. An
    // EXTRA newline first is correct for both parities: an odd trailing
    // backslash count consumes the first newline as continuation and the second
    // ends the (now empty) logical line; an even count is a literal backslash,
    // the first newline ends the command, and the second is a no-op empty line.
    // The absolute path, not a PATH lookup: the command itself may replace
    // PATH (`export PATH=$HOME/bin`), which otherwise fails to resolve `env`
    // (appending a spurious "env: command not found" to the model-visible
    // output and silently dropping the whole state update -- ParseStatePayload
    // sees no env entries and discards the payload wholesale). `command -p
    // env` was tried first and rejected: POSIX leaves it unspecified whether
    // `-p`'s guaranteed PATH is also substituted into the child's OWN
    // environment, and on this shell it is -- `env -0`'s report of PATH
    // itself came back as the fixed default, not the session's real one,
    // which is exactly the state this trailer exists to capture correctly.
    // The path itself is resolved once (EnvProgram): hardcoding /usr/bin/env
    // dropped every cd/export on a host that keeps env elsewhere.
    // The command sits in a `{ ...\n}` group the trailer cannot reach into.
    // Appended bare, a command cut off mid-list (`true &&`, `cd sub &&`,
    // `false ||`) -- a syntax error on its own -- took the trailer's first
    // line as its missing operand: `cd sub && __minimal_rc=$?` ran the cd and
    // reported success. Now the closing brace lands where the operand was
    // expected, the shell refuses the whole group before running any of it
    // and exits 2, as the command alone would have. The group runs in the
    // current shell, so cd/export still reach the trailer. Reaching the
    // trailer means the assignment ran, so the exit status is always the
    // command's own, never an inherited `__minimal_rc`.
    // The `:;` keeps the group non-empty: an empty or comment-only command
    // (`# note`) is a no-op, not the syntax error `{ \n}` is. On the
    // command's first line, so the shell's line numbers stay the command's.
    // env's stderr is dropped: on a host with no env at all (EnvProgram) its
    // "not found" would end every result; the log says the state was lost.
    const bool trailing_backslash = !command.empty() && command.back() == '\\';
    return "{ :; " + command + (trailing_backslash ? "\n\n" : "\n") +
           "}\n__minimal_rc=$?\n{ pwd -P; printf '\\0'; '" + EnvProgram() +
           "' -0 2>/dev/null; } >&" + std::to_string(kStateFd) + "\nexit \"$__minimal_rc\"\n";
}

std::string ComposeResult(const std::string& output, const std::string& footer,
                           const std::string& grandchild_note) {
    if (grandchild_note.empty()) {
        return output.empty() ? footer : output + "\n" + footer;
    }
    const std::string tail =
        footer.empty() ? grandchild_note : footer + "\n" + grandchild_note;
    return output.empty() ? tail : output + "\n" + tail;
}

ShellState ParseStatePayload(const std::string& payload) {
    ShellState state;
    const auto nul = payload.find('\0');
    if (nul == std::string::npos || nul == 0) return state;

    // `pwd` terminates its line, so the cwd arrives with a trailing newline that
    // would make every subsequent chdir() fail. Exactly one: a directory's
    // own name may end in a newline.
    std::string cwd = payload.substr(0, nul);
    if (!cwd.empty() && cwd.back() == '\n') cwd.pop_back();
    if (cwd.empty() || cwd.front() != '/') return state;  // must be an absolute path
    // A directory, or every later call would fail to start in it (a command
    // writing its own payload to the state fd names anything it likes).
    std::error_code ec;
    if (!std::filesystem::is_directory(cwd, ec) || ec) return state;
    state.cwd = cwd;

    std::size_t pos = nul + 1;
    while (pos < payload.size()) {
        const auto end = payload.find('\0', pos);
        const auto entry = payload.substr(pos, end == std::string::npos ? std::string::npos
                                                                         : end - pos);
        const auto eq = entry.find('=');
        if (eq != std::string::npos && eq != 0) {
            state.env.emplace(entry.substr(0, eq), entry.substr(eq + 1));
        }
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    if (state.env.empty()) return state;  // a shell always reports something
    state.ok = true;
    return state;
}

// --- Launch ------------------------------------------------------------------------

minimal::sidecar::LaunchSpec BuildLaunchSpec(const std::string& wrapped, const SessionShellState& state,
                                             const BashSettings& settings, std::int64_t timeout_ms,
                                             common::Logger& logger) {
    // The launch shape, expressed over the sidecar core's generic launcher:
    // pipe 0 is merged stdout+stderr (one write end dup2'd onto both, so the
    // streams interleave in order), pipe 1 is the fd-9 state channel -- a
    // passthrough fd, so its CLOEXEC must be cleared explicitly or exec
    // closes it and every cd/export is silently lost.
    minimal::sidecar::LaunchSpec spec;
    spec.argv = {settings.shell, "-c", wrapped};
    spec.cwd = state.cwd;
    spec.env = state.env;
    spec.pipes = {
        minimal::sidecar::PipePlan{
            minimal::sidecar::PipePlan::ChildEnd::kWrite,
            {{STDOUT_FILENO, false}, {STDERR_FILENO, false}}},
        minimal::sidecar::PipePlan{
            minimal::sidecar::PipePlan::ChildEnd::kWrite, {{kStateFd, true}}},
    };
    spec.cpu_seconds = minimal::sidecar::CpuBackstopSeconds(std::chrono::milliseconds(timeout_ms));
    spec.file_size_bytes = settings.max_file_size_bytes;
    minimal::sidecar::ApplyMemoryScope(spec, settings.memory_max_percent, logger);
    return spec;
}

minimal::sidecar::Launched LaunchProcess(const std::string& wrapped, const SessionShellState& state,
                                         const BashSettings& settings, std::int64_t timeout_ms,
                                         common::Logger& logger) {
    return minimal::sidecar::Launch(BuildLaunchSpec(wrapped, state, settings, timeout_ms, logger));
}

std::string SignalFooter(int sig, const BashSettings& settings, common::Logger& logger) {
    std::string footer = "[terminated by signal " + std::to_string(sig);
    // The probe ran at launch; this only reads its cached outcome.
    if (sig == SIGKILL && settings.memory_max_percent > 0 &&
        minimal::sidecar::ProbeMemoryScope(logger) != nullptr) {
        footer += " -- possibly the memory ceiling (" +
                  std::to_string(settings.memory_max_percent) + "% of RAM)";
    }
    return footer + "]";
}

std::string FormatDuration(std::int64_t ms) {
    const std::chrono::milliseconds duration(ms);
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration);
    return seconds == duration ? std::to_string(seconds.count()) + " s"
                               : std::to_string(ms) + " ms";
}

std::string FormatSpan(std::int64_t ms) {
    const auto seconds = std::chrono::round<std::chrono::seconds>(std::chrono::milliseconds(ms));
    return seconds.count() > 0 ? std::to_string(seconds.count()) + " s" : "under 1 s";
}

}  // namespace minimal::tools_bash
