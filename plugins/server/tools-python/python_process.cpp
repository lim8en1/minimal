#include "python_process.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <string>
#include <utility>

#include "minimal/sidecar/drain.hpp"
#include "minimal/sidecar/memory_scope.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/clock.hpp"

namespace minimal::tools_python {

LaunchedInterpreter LaunchInterpreter(const std::vector<std::string>& argv,
                                      const std::filesystem::path& cwd,
                                      const std::map<std::string, std::string>& env,
                                      std::int64_t cpu_seconds, std::int64_t file_size_bytes,
                                      int memory_max_percent, common::Logger& logger) {
    // The launch shape, over the sidecar core's generic launcher. Five pipes:
    // the protocol stdin (parent keeps the write end), the diagnostics pipe
    // (the child's REAL stdout+stderr -- executed code writing to fd 1/2 lands
    // there instead of corrupting the protocol stream), the protocol stdout on
    // fd 3 -- a passthrough fd, so its CLOEXEC must be cleared explicitly or
    // exec closes it -- the live stdout stream on fd 4 (same passthrough
    // shape), and the user stdin read end on fd 5 (likewise). Protocol stdin
    // covers fd 0, so the launcher's /dev/null fallback does not apply.
    minimal::sidecar::LaunchSpec spec;
    spec.argv = argv;
    spec.cwd = cwd;
    spec.env = env;
    spec.pipes = {
        minimal::sidecar::PipePlan{minimal::sidecar::PipePlan::ChildEnd::kRead,
                                   {{STDIN_FILENO, false}}},
        minimal::sidecar::PipePlan{minimal::sidecar::PipePlan::ChildEnd::kWrite,
                                   {{STDOUT_FILENO, false}, {STDERR_FILENO, false}}},
        minimal::sidecar::PipePlan{minimal::sidecar::PipePlan::ChildEnd::kWrite,
                                   {{kProtoStdoutFd, true}}},
        minimal::sidecar::PipePlan{minimal::sidecar::PipePlan::ChildEnd::kWrite,
                                   {{kStreamFd, true}}},
        minimal::sidecar::PipePlan{minimal::sidecar::PipePlan::ChildEnd::kRead,
                                   {{kUserStdinFd, true}}},
    };
    spec.cpu_seconds = cpu_seconds;
    spec.file_size_bytes = file_size_bytes;
    // The interpreter is long-lived and holds whatever the code loads (a
    // `data = f.read()` of a 4 GiB file stays resident until `del`): the
    // ceiling keeps that from taking the server's cgroup down with it.
    const bool memory_scoped =
        minimal::sidecar::ApplyMemoryScope(spec, memory_max_percent, logger);

    const std::size_t pipe_count = spec.pipes.size();
    auto launched = minimal::sidecar::Launch(spec);
    LaunchedInterpreter proc;
    proc.ok = launched.ok;
    proc.spawn_error = std::move(launched.spawn_error);
    proc.pid = launched.pid;
    proc.warnings = std::move(launched.warnings);
    proc.memory_scoped = memory_scoped;
    if (launched.ok && launched.parent_fds.size() == pipe_count) {
        proc.in_fd = launched.parent_fds[0].release();
        proc.diag_fd = launched.parent_fds[1].release();
        proc.out_fd = launched.parent_fds[2].release();
        proc.stream_fd = launched.parent_fds[3].release();
        proc.user_in_fd = launched.parent_fds[4].release();
    }
    return proc;
}

CapturedRun RunCaptured(const std::vector<std::string>& argv, const std::filesystem::path& cwd,
                        const std::map<std::string, std::string>& env,
                        std::int64_t timeout_seconds, std::size_t max_output_bytes) {
    CapturedRun run;

    minimal::sidecar::LaunchSpec spec;
    spec.argv = argv;
    spec.cwd = cwd;
    spec.env = env;
    // Merged stdout+stderr; stdin is /dev/null (no pipe covers fd 0).
    spec.pipes = {minimal::sidecar::PipePlan{
        minimal::sidecar::PipePlan::ChildEnd::kWrite,
        {{STDOUT_FILENO, false}, {STDERR_FILENO, false}}}};
    spec.cpu_seconds = minimal::sidecar::CpuBackstopSeconds(std::chrono::seconds(timeout_seconds));
    // No file-size backstop: an installer writes wheels and caches as large
    // as the packages are (a CUDA build of torch is past 2 GiB), and the
    // install timeout already bounds the run. max_file_size_bytes is for
    // the files executed code writes.
    spec.file_size_bytes = 0;

    auto launched = minimal::sidecar::Launch(spec);
    if (!launched.ok) {
        run.error = launched.spawn_error;
        return run;
    }

    std::vector<minimal::sidecar::PipeSink> sinks(1);
    sinks[0].mode = minimal::sidecar::PipeSink::Mode::kCapped;
    sinks[0].cap = static_cast<std::int64_t>(max_output_bytes);

    minimal::sidecar::DrainOptions options;
    options.timeout_ms = common::SecondsToMillis(timeout_seconds);

    const auto outcome = minimal::sidecar::DrainAndReap(
        std::move(launched), std::move(sinks), options, {});

    run.output = outcome.sinks[0].text;
    if (outcome.timed_out) {
        run.exit_status = -1;
        run.error = "timed out after " + std::to_string(timeout_seconds) +
                    "s; process group killed";
        return run;
    }
    if (outcome.io_error) {
        // The output is cut short, so the run proves nothing: a venv or
        // install that "succeeded" with its log lost is not reported ok.
        run.exit_status = -1;
        run.error = "reading its output failed: " + outcome.io_error_message;
        return run;
    }
    if (outcome.reap_error) {
        // The pid was reaped out from under us; the status is meaningless.
        // Said in `error`: callers report a failure by its error, and an
        // empty one left them with no reason at all.
        run.exit_status = -1;
        run.error = "its exit status was lost (the process was reaped elsewhere)";
        return run;
    }
    run.ok = true;
    run.exit_status =
        WIFEXITED(outcome.wait_status) ? WEXITSTATUS(outcome.wait_status) : -1;
    // Callers report a failure by its error: a signal death with none left
    // "installing X failed (pip): " with nothing after the colon.
    if (WIFSIGNALED(outcome.wait_status)) {
        run.error = "killed by signal " + std::to_string(WTERMSIG(outcome.wait_status));
    }
    return run;
}

}  // namespace minimal::tools_python
