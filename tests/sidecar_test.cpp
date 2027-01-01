// The sidecar core: the generic process launcher (pipe plans, passthrough
// fds), the drain-and-reap runner (sinks, timeout, cancellation), the
// background-task registry (accounting, injection, containment), and the
// lifetime watcher. The process tests fork real children, exactly like the
// tools-bash tests.

#include <catch2/catch_test_macros.hpp>

#include "minimal/common/utf8.hpp"

#include <poll.h>
#include <signal.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "minimal/sidecar/capped_buffer.hpp"
#include "minimal/sidecar/drain.hpp"
#include "minimal/sidecar/launch_context.hpp"
#include "minimal/sidecar/policy.hpp"
#include "minimal/sidecar/process.hpp"
#include "minimal/sidecar/signal_testing.hpp"
#include "minimal/sidecar/task_registry.hpp"
#include "minimal/common/logger.hpp"
#include <spdlog/sinks/base_sink.h>
#include "minimal/testing/temp_dir.hpp"

using namespace std::chrono_literals;
using namespace minimal;
using namespace minimal::sidecar;
using tools::BackgroundTaskEvent;

namespace {

// Polls a predicate with a deadline -- the standard shape for waiting on a
// detached watcher's observable effects without sleeping a fixed time.
template <typename Pred>
bool WaitFor(Pred&& pred, std::chrono::milliseconds timeout = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

LaunchSpec SimpleSpec(const std::string& script) {
    LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", script};
    spec.cwd = std::filesystem::temp_directory_path();
    spec.pipes = {PipePlan{PipePlan::ChildEnd::kWrite,
                           {{STDOUT_FILENO, false}, {STDERR_FILENO, false}}}};
    return spec;
}

DrainOutcome RunToCompletion(const std::string& script, std::int64_t timeout_ms = 10000,
                             const StopCheck& stop = {}) {
    auto launched = Launch(SimpleSpec(script));
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    DrainOptions options;
    options.timeout_ms = timeout_ms;
    return DrainAndReap(std::move(launched), std::move(sinks), options, stop);
}

}  // namespace

TEST_CASE("Launch runs a child and the drain captures merged output", "[sidecar][process]") {
    const auto outcome = RunToCompletion("echo hello; echo oops >&2; exit 0");
    CHECK_FALSE(outcome.timed_out);
    CHECK_FALSE(outcome.cancelled);
    CHECK_FALSE(outcome.reap_error);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(WEXITSTATUS(outcome.wait_status) == 0);
    CHECK(outcome.sinks[0].text == "hello\noops\n");
}

TEST_CASE("a throwing sink still leaves the child killed and reaped",
          "[sidecar][process][regression]") {
    // The emit callback threw out of DrainAndReap with the child running
    // and its pgid tracked, against the "always reaps" contract.
    auto launched = Launch(SimpleSpec("echo first; exec sleep 30"));
    REQUIRE(launched.ok);
    const pid_t pid = launched.pid;
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 4096;
    sinks[0].emit = [](std::string_view) { throw std::runtime_error("sink broke"); };
    DrainOptions options;
    options.timeout_ms = 10000;
    CHECK_THROWS_AS(DrainAndReap(std::move(launched), std::move(sinks), options, {}),
                    std::runtime_error);
    // Reaped already: no child of ours by that pid is left to wait for.
    int status = 0;
    CHECK(::waitpid(pid, &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
}

namespace {

// stdin from a kSource pipe, stdout+stderr merged into one capped sink.
DrainOutcome RunWithStdin(const std::string& script, std::string payload,
                          std::int64_t timeout_ms = 10000) {
    LaunchSpec spec = SimpleSpec(script);
    spec.pipes.push_back(PipePlan{PipePlan::ChildEnd::kRead, {{STDIN_FILENO, false}}});
    auto launched = Launch(spec);
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(2);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 4 * 1024 * 1024;
    sinks[1].mode = PipeSink::Mode::kSource;
    sinks[1].payload = std::move(payload);
    DrainOptions options;
    options.timeout_ms = timeout_ms;
    return DrainAndReap(std::move(launched), std::move(sinks), options, {});
}

}  // namespace

TEST_CASE("A source pipe delivers its payload to the child's stdin, then EOF",
          "[sidecar][process]") {
    // Larger than any pipe buffer, so the write is interleaved with draining
    // the child's echo of it -- a blocking write-then-read would deadlock.
    const std::string payload(1024 * 1024, 'x');
    const auto outcome = RunWithStdin("cat", payload);
    CHECK_FALSE(outcome.timed_out);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(outcome.sinks[0].text.size() == payload.size());
}

TEST_CASE("An empty source payload is EOF at once, not a wait for the deadline",
          "[sidecar][process]") {
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = RunWithStdin("cat; echo done", "", 5000);
    CHECK_FALSE(outcome.timed_out);
    CHECK(outcome.sinks[0].text == "done\n");
    CHECK(std::chrono::steady_clock::now() - started < 3s);
}

TEST_CASE("A child that never reads its stdin does not stall or crash the drain",
          "[sidecar][process]") {
    const std::string payload(1024 * 1024, 'y');
    const auto outcome = RunWithStdin("echo ignored", payload, 5000);
    CHECK_FALSE(outcome.timed_out);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(outcome.sinks[0].text == "ignored\n");
}

TEST_CASE("timeout_ms 0 means no deadline", "[sidecar][process]") {
    const auto outcome = RunToCompletion("sleep 0.2; echo late", /*timeout_ms=*/0);
    CHECK_FALSE(outcome.timed_out);
    CHECK(outcome.sinks[0].text == "late\n");
}

TEST_CASE("An oversized argv is reported as too long, not a generic exec failure",
          "[sidecar][process]") {
    // execve's E2BIG had no message of its own, so a command line past the
    // kernel's limit read as "failed to exec program". 4 MiB in one argument
    // is past it everywhere: Linux caps one string at 128 KiB, macOS the
    // whole block at 1 MiB.
    LaunchSpec spec = SimpleSpec("true");
    spec.argv.push_back(std::string(std::size_t{4} << 20, 'x'));
    auto launched = Launch(spec);
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    REQUIRE(WIFEXITED(outcome.wait_status));
    CHECK(WEXITSTATUS(outcome.wait_status) == 127);
    CHECK(outcome.sinks[0].text.find("too long") != std::string::npos);
}

TEST_CASE("A passthrough child fd (CLOEXEC cleared) survives exec", "[sidecar][process]") {
    // fd 3 is the pattern the python interpreter rides on: a pipe end that
    // must survive exec, kept distinct from the real stdout/stderr. Without
    // the explicit clear, exec closes it and the write fails silently.
    LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", "echo proto >&3; echo diag"};
    spec.cwd = std::filesystem::temp_directory_path();
    spec.pipes = {
        PipePlan{PipePlan::ChildEnd::kWrite, {{STDOUT_FILENO, false}, {STDERR_FILENO, false}}},
        PipePlan{PipePlan::ChildEnd::kWrite, {{3, true}}},
    };

    auto launched = Launch(spec);
    REQUIRE(launched.ok);
    REQUIRE(launched.parent_fds.size() == 2);

    std::vector<PipeSink> sinks(2);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 4096;
    sinks[1].mode = PipeSink::Mode::kCapped;
    sinks[1].cap = 4096;
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome =
        DrainAndReap(std::move(launched), std::move(sinks), options, {});
    REQUIRE_FALSE(outcome.reap_error);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(WEXITSTATUS(outcome.wait_status) == 0);
    CHECK(outcome.sinks[0].text == "diag\n");
    CHECK(outcome.sinks[1].text == "proto\n");
}

TEST_CASE("DrainAndReap drains more than 16 pipe plans", "[sidecar][process][regression]") {
    // The bug: DrainAndReap's poll used fixed-size pollfd[16]/index_by_slot[16]
    // arrays, and the fill loop silently capped at 16 -- any pipe beyond it
    // was never polled or drained. This module is shared by every plugin
    // that spawns processes, so a future (or third-party) plugin planning
    // more than 16 pipes would have its extra pipes' children block forever
    // writing into a full, undrained pipe.
    //
    // 17 pipes here (one past the old cap): the first 16 sit idle (nothing
    // written to them until the very end, so under the old code they always
    // win the fixed 16 poll slots and never report EOF), while the LAST pipe
    // writes 256 KiB up front -- comfortably more than any platform's kernel
    // pipe buffer -- before the child does anything else. Under the old cap
    // that last pipe is never polled, the write blocks forever, and the
    // child never reaches its final `echo done`; this test's timeout would
    // fire. With the fix, the excess pipe drains like any other and the
    // child completes quickly.
    constexpr int kPipeCount = 17;
    constexpr int kExcessIndex = kPipeCount - 1;
    LaunchSpec spec;
    spec.pipes.reserve(kPipeCount);
    for (int i = 0; i < kPipeCount; ++i) {
        // High fd numbers, well above anything Launch's own pipe() calls for
        // this same spec would allocate (up to 2*kPipeCount low-numbered
        // fds) -- a collision between an allocated pipe fd and another
        // pipe's dup2 TARGET would corrupt an unrelated pipe before this
        // test ever reaches DrainAndReap.
        const int fd = 100 + i;
        spec.pipes.push_back(PipePlan{PipePlan::ChildEnd::kWrite, {{fd, true}}});
    }
    const int excess_fd = 100 + kExcessIndex;
    const std::string script = "dd if=/dev/zero bs=1024 count=256 >&" +
                               std::to_string(excess_fd) + " 2>/dev/null; echo done >&100";
    // bash, not /bin/sh: Debian/Ubuntu's sh is dash, which only accepts
    // single-digit fds in redirections ("Bad fd number" for >&100).
    spec.argv = {"/bin/bash", "-c", script};
    spec.cwd = std::filesystem::temp_directory_path();

    auto launched = Launch(spec);
    REQUIRE(launched.ok);
    REQUIRE(launched.parent_fds.size() == static_cast<std::size_t>(kPipeCount));

    std::vector<PipeSink> sinks(kPipeCount);
    for (auto& sink : sinks) {
        sink.mode = PipeSink::Mode::kCapped;
        sink.cap = 1 << 20;  // 1 MiB, comfortably above the 256 KiB written
    }
    DrainOptions options;
    options.timeout_ms = 5000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    CHECK_FALSE(outcome.timed_out);
    REQUIRE_FALSE(outcome.reap_error);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(WEXITSTATUS(outcome.wait_status) == 0);
    CHECK(outcome.sinks[static_cast<std::size_t>(kExcessIndex)].text.size() == 256 * 1024);
    CHECK(outcome.sinks[0].text == "done\n");
}

TEST_CASE("A child whose argv[0] needs PATH resolution is resolved in the parent",
          "[sidecar][process]") {
    LaunchSpec spec;
    spec.argv = {"sh", "-c", "echo via-path"};
    spec.cwd = std::filesystem::temp_directory_path();
    spec.pipes = {PipePlan{PipePlan::ChildEnd::kWrite,
                           {{STDOUT_FILENO, false}, {STDERR_FILENO, false}}}};
    auto launched = Launch(spec);
    REQUIRE(launched.ok);

    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 4096;
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    CHECK(outcome.sinks[0].text == "via-path\n");
}

TEST_CASE("ResolveOnPath returns an absolute, executable match",
          "[sidecar][process][regression]") {
    // A relative entry came back relative (Launch execs it after chdir to the
    // session's cwd), and a non-executable file stopped the search.
    const minimal::testing::TempDir tmp;
    const auto plain = tmp.path() / "plain";
    const auto runnable = tmp.path() / "runnable";
    std::filesystem::create_directories(plain);
    std::filesystem::create_directories(runnable);
    std::ofstream(plain / "tool") << "#!/bin/sh\n";
    std::ofstream(runnable / "tool") << "#!/bin/sh\n";
    std::filesystem::permissions(runnable / "tool", std::filesystem::perms::owner_all);
    CHECK(ResolveOnPath("tool", plain.string() + ":" + runnable.string()) ==
          (runnable / "tool").string());

    const auto previous = std::filesystem::current_path();
    std::filesystem::current_path(tmp.path());
    const std::string resolved = ResolveOnPath("tool", "runnable");
    std::filesystem::current_path(previous);
    CHECK(std::filesystem::path(resolved).is_absolute());
    CHECK(std::filesystem::equivalent(resolved, runnable / "tool"));
}

TEST_CASE("Launch wires a pipe whose end is already the fd it is dup'd onto",
          "[sidecar][process][regression]") {
    // With fd 0 closed (a daemonised server), the stdin pipe's read end IS
    // fd 0: dup2(0, 0) is a no-op that left FD_CLOEXEC set, so exec closed
    // the child's stdin.
    const int saved_stdin = ::dup(STDIN_FILENO);
    REQUIRE(saved_stdin >= 0);
    ::close(STDIN_FILENO);
    LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", "cat"};
    spec.cwd = std::filesystem::temp_directory_path();
    spec.pipes = {PipePlan{PipePlan::ChildEnd::kRead, {{STDIN_FILENO, false}}},
                  PipePlan{PipePlan::ChildEnd::kWrite,
                           {{STDOUT_FILENO, false}, {STDERR_FILENO, false}}}};
    auto launched = Launch(spec);
    ::dup2(saved_stdin, STDIN_FILENO);
    ::close(saved_stdin);
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(2);
    sinks[0].mode = PipeSink::Mode::kSource;
    sinks[0].payload = "piped\n";
    sinks[1].mode = PipeSink::Mode::kCapped;
    sinks[1].cap = 4096;
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    CHECK(outcome.sinks[1].text == "piped\n");
}

TEST_CASE("Launch refuses a program that is not on PATH, before forking",
          "[sidecar][process]") {
    LaunchSpec spec;
    spec.argv = {"definitely-not-a-program-xyz", "-c", "true"};
    spec.cwd = std::filesystem::temp_directory_path();
    auto launched = Launch(spec);
    CHECK_FALSE(launched.ok);
    CHECK(launched.spawn_error.find("definitely-not-a-program-xyz") != std::string::npos);
}

TEST_CASE("DrainAndReap asks the group to stop at the deadline and reports the timeout",
          "[sidecar][drain]") {
    // SIGTERM first: a program that handles it (a headless `minimal run`
    // cancels its turn on the server) gets to wind down. `sleep` dies of it.
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = RunToCompletion("sleep 60", 200);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    CHECK(outcome.timed_out);
    // Bounded: the stop + reap must not wait out the child's 60s sleep. The
    // margin is wide on purpose -- a loaded runner stretches the reap, and
    // only "waited for the sleep" is the failure.
    CHECK(elapsed < 30000);
    CHECK(WIFSIGNALED(outcome.wait_status));
    CHECK(WTERMSIG(outcome.wait_status) == SIGTERM);
}

TEST_CASE("DrainAndReap kills a group that ignores the stop request after the grace",
          "[sidecar][drain]") {
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = RunToCompletion("trap '' TERM; sleep 60", 200);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    CHECK(outcome.timed_out);
    CHECK(elapsed >= kTerminateGrace.count());
    // Killed after the grace, not after the child's 60s sleep; wide, because
    // a loaded runner (18s observed) stretches the kill and reap.
    CHECK(elapsed < kTerminateGrace.count() + 30000);
    CHECK(WIFSIGNALED(outcome.wait_status));
    CHECK(WTERMSIG(outcome.wait_status) == SIGKILL);
}

TEST_CASE("DrainAndReap keeps reading while a stopped child winds down", "[sidecar][drain]") {
    // A child that answers SIGTERM by writing more than a pipe holds: with
    // nobody reading, it blocked until the grace ended and was killed, and
    // what it wrote was lost.
    //
    // The stop fires once the child says its trap is in place, not at a
    // fixed 200ms deadline: on a loaded runner the shell had not reached the
    // `trap` yet, died of the SIGTERM's default action, and wrote nothing.
    // The stop check and the deadline end the drain loop into the same
    // terminate-and-keep-reading path; the deadline is only a hang guard.
    const minimal::testing::TempDir tmp;
    const auto ready = tmp.path() / "trapped";
    // Timed from the stop, not the launch: the claim is that the wind-down
    // did not wait out the grace, and the shell's own start is no part of it.
    std::optional<std::chrono::steady_clock::time_point> stopped;
    const auto outcome = RunToCompletion(
        "trap 'head -c 300000 /dev/zero; exit 0' TERM; : > '" + ready.string() +
            "'; sleep 60 & wait",
        30000, [&ready, &stopped] {
            std::error_code ec;  // the non-throwing overload: a throw here would
                                 // unwind DrainAndReap with the group unreaped
            if (!stopped && std::filesystem::exists(ready, ec)) {
                stopped = std::chrono::steady_clock::now();
            }
            return stopped.has_value();
        });
    REQUIRE(stopped.has_value());
    const auto elapsed = std::chrono::steady_clock::now() - *stopped;
    CHECK(outcome.cancelled);
    CHECK(elapsed < kTerminateGrace);
    CHECK(outcome.sinks[0].total >= 300000);
    CHECK(WIFEXITED(outcome.wait_status));
}

TEST_CASE("DrainAndReap keeps what a stopped child wrote before it exited", "[sidecar][drain]") {
    // The stop lands after the child wrote its last output and exited, with
    // that output still in the pipe. The stop phase reaped the child and
    // returned at once, nothing read the pipe again, and the tail was lost --
    // under load the "keeps reading while a stopped child winds down" case
    // lost its last pipeful this way. More than one read chunk, less than a
    // pipe buffer, so the child never blocks and the loss is all or nothing.
    constexpr std::size_t kTail = kPipeReadChunkBytes + 3000;
    auto launched = Launch(SimpleSpec("exec head -c " + std::to_string(kTail) + " /dev/zero"));
    REQUIRE(launched.ok);
    const pid_t pid = launched.pid;
    // The first stop check returns only once the child has exited -- peeked
    // (WNOWAIT), so it stays unreaped for the drain -- before the drain loop
    // has polled the pipe even once.
    const auto exited = [pid] {
        siginfo_t info{};
        return waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
               info.si_pid == pid;
    };
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options,
                                      [&] { return WaitFor(exited); });
    CHECK(outcome.cancelled);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(outcome.sinks[0].total == kTail);
}

TEST_CASE("DrainAndReap honors the stop check (cancellation)", "[sidecar][drain]") {
    std::atomic<bool> stop_now{false};
    // Flip the stop flag shortly after the child starts.
    std::thread flipper([&] {
        std::this_thread::sleep_for(100ms);
        stop_now.store(true);
    });
    const auto outcome = RunToCompletion("sleep 60", 60000, [&] { return stop_now.load(); });
    flipper.join();
    CHECK(outcome.cancelled);
    CHECK(WIFSIGNALED(outcome.wait_status));
}

TEST_CASE("The bounded sink latches overflow and discards wholesale",
          "[sidecar][drain]") {
    LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", "yes overflow-marker | head -c 300000"};
    spec.cwd = std::filesystem::temp_directory_path();
    spec.pipes = {PipePlan{PipePlan::ChildEnd::kWrite,
                           {{STDOUT_FILENO, false}, {STDERR_FILENO, false}}}};
    auto launched = Launch(spec);
    REQUIRE(launched.ok);

    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kBounded;
    sinks[0].cap = 1000;
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    CHECK_FALSE(outcome.timed_out);
    CHECK(outcome.sinks[0].overflow);
    // All-or-nothing: no truncated prefix is ever adopted.
    CHECK(outcome.sinks[0].text.empty());
    CHECK(outcome.sinks[0].dropped > 0);
}

TEST_CASE("A discarded sink still drains (the child must not block on a full pipe)",
          "[sidecar][drain]") {
    auto launched = Launch(SimpleSpec("yes discarded | head -c 2000000"));
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kDiscard;
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    CHECK_FALSE(outcome.timed_out);
    CHECK_FALSE(outcome.reap_error);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(outcome.sinks[0].text.empty());
}

TEST_CASE("idle_after_reap_ms = 0 preserves the blocking-to-deadline semantics",
          "[sidecar][drain]") {
    // The default is today's behavior, pinned here: a grandchild holding the
    // output pipe blocks the drain to the deadline, group killed, timed_out.
    // This is what callers that pass nothing (tools-python) keep getting.
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = RunToCompletion("sleep 60 &", 500);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    CHECK(outcome.timed_out);
    CHECK_FALSE(outcome.detached_grandchild);
    CHECK(elapsed < 5000);  // the deadline, not the grandchild's 60 s
}

TEST_CASE("idle_after_reap_ms returns at reap+idle when a grandchild holds the pipe",
          "[sidecar][drain]") {
    // The shell exits immediately; `sleep 60 &` keeps the pipe. The idle rule
    // ends the run with the SHELL's real status and the flag set.
    auto launched = Launch(SimpleSpec("sleep 60 &"));
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    DrainOptions options;
    options.timeout_ms = 60000;
    options.idle_after_reap_ms = 500;
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    CHECK(outcome.detached_grandchild);
    CHECK_FALSE(outcome.timed_out);
    CHECK_FALSE(outcome.cancelled);
    CHECK(elapsed < 10000);  // reap + idle, not the 60 s deadline or the child
    // The reaped status is the SHELL's: exited 0 (not signal-killed, not -1).
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(WEXITSTATUS(outcome.wait_status) == 0);
}

TEST_CASE("data on an exempt pipe does not reset the idle countdown",
          "[sidecar][drain][regression]") {
    // Review: every read set the "got data" flag, so a grandchild streaming
    // only to an exempt pipe (bash's fd-9 channel) while holding the watched
    // one quiet postponed idle_after_reap_ms until the deadline.
    LaunchSpec spec = SimpleSpec("(while :; do echo x >&3; sleep 0.05; done) &");
    spec.pipes.push_back(PipePlan{PipePlan::ChildEnd::kWrite, {{3, true}}});
    auto launched = Launch(spec);
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(2);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    sinks[1].mode = PipeSink::Mode::kCapped;
    sinks[1].cap = 64 * 1024;
    sinks[1].detect_detached_grandchild = false;
    DrainOptions options;
    options.timeout_ms = 30000;
    options.idle_after_reap_ms = 300;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    CHECK(outcome.detached_grandchild);
    CHECK_FALSE(outcome.timed_out);
    CHECK_FALSE(outcome.io_error);
}

TEST_CASE("data inside the idle window resets the countdown",
          "[sidecar][drain]") {
    // A streaming grandchild is still working: 1 s gaps against a 2 s window
    // never trip the idle rule, and the run ends when the shell (having
    // waited) exits -- normal completion, no flag.
    auto launched = Launch(SimpleSpec(
        "(for i in 1 2 3; do echo tick-$i; sleep 1; done); wait"));
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    DrainOptions options;
    options.timeout_ms = 30000;
    options.idle_after_reap_ms = 2000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    CHECK_FALSE(outcome.detached_grandchild);
    CHECK_FALSE(outcome.timed_out);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(outcome.sinks[0].text.find("tick-1") != std::string::npos);
    CHECK(outcome.sinks[0].text.find("tick-3") != std::string::npos);
}

TEST_CASE("The capped emit tap sees live chunks", "[sidecar][drain]") {
    auto launched = Launch(SimpleSpec("echo one; echo two"));
    REQUIRE(launched.ok);
    std::mutex mu;
    std::string live;
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 4096;
    sinks[0].emit = [&](std::string_view chunk) {
        std::lock_guard<std::mutex> lock(mu);
        live.append(chunk);
    };
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    std::lock_guard<std::mutex> lock(mu);
    CHECK(live.find("one") != std::string::npos);
    CHECK(live.find("two") != std::string::npos);
    CHECK(outcome.sinks[0].text == "one\ntwo\n");
}

TEST_CASE("CappedBuffer keeps the head and the tail with an omission marker",
          "[sidecar][capped_buffer]") {
    CappedBuffer buffer(100);
    for (int i = 0; i < 100; ++i) buffer.Append("0123456789");  // 1000 bytes total
    const auto rendered = buffer.Render();
    // Head is 1/4, tail 3/4 of the cap.
    CHECK(rendered.starts_with("0123456789"));
    CHECK(rendered.ends_with("0123456789"));
    CHECK(rendered.find("bytes omitted") != std::string::npos);
}

TEST_CASE("CappedBuffer never renders a character torn at either cut",
          "[sidecar][capped_buffer]") {
    // Regression (rbr m58): head and tail were cut at byte offsets, so
    // multi-byte output rendered a broken sequence at both ends.
    CappedBuffer buffer(100);                                   // head 25, tail 75
    for (int i = 0; i < 1000; ++i) buffer.Append("\xC3\xA9");  // "é", 2000 bytes
    const auto rendered = buffer.Render();
    CHECK(minimal::common::ScrubUtf8(rendered) == rendered);
    CHECK(rendered.starts_with("\xC3\xA9"));
    CHECK(rendered.ends_with("\xC3\xA9"));
    // The trimmed lead byte and continuation byte count as omitted.
    CHECK(rendered.find("[1902 bytes omitted]") != std::string::npos);
}

namespace {

// A WatchHandles bundle whose sinks capture events and injections -- the
// lifetime-safe seams the registry's watchers write through. The captures
// live in a block the handles share, never in the captor: a watcher is a
// detached thread holding its own copy of the handles, and one still running
// when a test ends (a failed check) must not write into a destroyed captor.
struct CapturingHandles {
    struct Captured {
        std::mutex mu;
        std::vector<std::pair<std::string, BackgroundTaskEvent::State>> events;
        std::vector<std::pair<std::string, bool>> injected;  // (text, is_error)
        // How many results were staged when each terminal event went out.
        std::vector<std::size_t> staged_at_end;
    };
    TaskRegistry::WatchHandles handles;
    std::shared_ptr<Captured> captured = std::make_shared<Captured>();

    CapturingHandles() {
        handles.logger = nullptr;
        handles.schedule_injection = [captured = captured](llm::Message message) {
            std::lock_guard<std::mutex> lock(captured->mu);
            // The result rides a task-result notification (never a second
            // tool_result for the already-answered spawn call).
            for (const auto& block : message.content) {
                if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                    captured->injected.emplace_back(
                        text->text,
                        text->text.find("status=\"error\"") != std::string::npos);
                }
            }
            return true;
        };
        handles.emit_task_event = [captured = captured](const BackgroundTaskEvent& event) {
            std::lock_guard<std::mutex> lock(captured->mu);
            captured->events.emplace_back(event.task_id, event.state);
            if (event.state != BackgroundTaskEvent::State::kStarted) {
                captured->staged_at_end.push_back(captured->injected.size());
            }
        };
    }

    std::vector<std::pair<std::string, BackgroundTaskEvent::State>> Events() const {
        std::lock_guard<std::mutex> lock(captured->mu);
        return captured->events;
    }

    std::vector<std::pair<std::string, bool>> Injected() const {
        std::lock_guard<std::mutex> lock(captured->mu);
        return captured->injected;
    }

    std::vector<std::size_t> StagedAtEnd() const {
        std::lock_guard<std::mutex> lock(captured->mu);
        return captured->staged_at_end;
    }
};

}  // namespace

TEST_CASE("TaskRegistry runs a body, reports STARTED then the final event, and injects",
          "[sidecar][task_registry]") {
    TaskRegistry registry;
    CapturingHandles captor;

    TaskRegistry::StartArgs args;
    args.session_id = "s1";
    args.label = "echo demo";
    args.id_prefix = "bg";
    args.body = [&](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted,
                             "[background task " + task.id + " completed]", false);
    };
    args.handles = captor.handles;

    const auto id = registry.Start(std::move(args), nullptr);
    REQUIRE(id);

    CHECK(WaitFor([&] {
        for (const auto& info : registry.List("s1")) {
            if (info.id == *id) {
                return info.state == BackgroundTaskEvent::State::kCompleted;
            }
        }
        return false;
    }));

    const auto events = captor.Events();
    REQUIRE(events.size() == 2);
    CHECK(events[0].second == BackgroundTaskEvent::State::kStarted);
    CHECK(events[1].second == BackgroundTaskEvent::State::kCompleted);
    CHECK(registry.CountRunning("s1") == 0);
    const auto injected = captor.Injected();
    REQUIRE(injected.size() == 1);
    CHECK(injected[0].first.find("completed") != std::string::npos);
    // The result was staged before the end went out (ToolContext::
    // schedule_injection): whoever sees the end finds it.
    CHECK(captor.StagedAtEnd() == std::vector<std::size_t>{1});
}

TEST_CASE("TaskRegistry enforces the per-session running limit", "[sidecar][task_registry]") {
    TaskRegistry registry;
    CapturingHandles captor;
    std::atomic<bool> release{false};

    auto start_blocking = [&](std::string* error) {
        TaskRegistry::StartArgs args;
        args.session_id = "s1";
        args.label = "sleep";
        args.id_prefix = "bg";
        args.max_running = 1;
        args.body = [&](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
            while (!release.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(5ms);
            }
            // A body that returns without Finish leaves its record kStarted:
            // Finish is the terminal write, always.
            TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted, "done",
                                 false);
        };
        args.handles = captor.handles;
        return registry.Start(std::move(args), error);
    };

    std::string error;
    const auto first = start_blocking(&error);
    REQUIRE(first);
    const auto second = start_blocking(&error);
    CHECK_FALSE(second);
    CHECK(error.find("limit") != std::string::npos);

    release.store(true);
    CHECK(WaitFor([&] { return registry.CountRunning("s1") == 0; }));
    // The refused start consumed no slot; a new one fits again.
    const auto third = start_blocking(&error);
    CHECK(third);
    release.store(true);
    CHECK(WaitFor([&] { return registry.CountRunning("s1") == 0; }));
    // Nor a watcher: the refusal gave back the count it took.
    CHECK(registry.WaitForWatchers(30s));
}

TEST_CASE(
    "TaskRegistry's refusal cleanup does not block other sessions' Start calls",
    "[sidecar][task_registry][regression]") {
    // The bug: Start() ran the refused task's cleanup() while still holding
    // start_mutex_, a process-wide mutex shared by every session's Start()
    // call -- contradicting the function's own documented invariant that the
    // lock covers only the cap check + registration. A slow cleanup (in
    // production, BoundedReapAfterKill can block up to ~5s) wedged every
    // OTHER session's Start behind it. Reproduced here with an artificially
    // slow cleanup instead of a real process kill/reap.
    TaskRegistry registry;
    CapturingHandles captor;

    TaskRegistry::StartArgs capped;
    capped.session_id = "full";
    capped.label = "occupies the only slot";
    capped.id_prefix = "bg";
    capped.max_running = 1;
    std::atomic<bool> release{false};
    capped.body = [&](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(5ms);
        }
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted, "done", false);
    };
    capped.handles = captor.handles;
    std::string error;
    REQUIRE(registry.Start(capped, &error));

    // The refused Start's cleanup blocks until the test lets it go, simulating
    // BoundedReapAfterKill -- if it runs under start_mutex_, the concurrent
    // Start below (a DIFFERENT session, so it never hits the cap) is stuck
    // behind it, and returns only after the cleanup's bounded wait ran out.
    // Ordering, not wall-clock time: no runner is too loaded for it.
    std::atomic<bool> cleanup_started{false};
    std::atomic<bool> cleanup_release{false};
    std::atomic<bool> cleanup_finished{false};
    TaskRegistry::StartArgs refused;
    refused.session_id = "full";
    refused.label = "over the cap";
    refused.id_prefix = "bg";
    refused.max_running = 1;
    refused.body = [](TaskRegistry::TaskState&, const TaskRegistry::WatchHandles&) {};
    refused.cleanup = [&] {
        cleanup_started.store(true, std::memory_order_release);
        WaitFor([&] { return cleanup_release.load(std::memory_order_acquire); }, 10s);
        cleanup_finished.store(true, std::memory_order_release);
    };
    refused.handles = captor.handles;

    std::thread refused_thread([&] {
        std::string refused_error;
        registry.Start(std::move(refused), &refused_error);
    });
    REQUIRE(WaitFor([&] { return cleanup_started.load(std::memory_order_acquire); }));

    // The refused cleanup is now blocked. A different session's Start must
    // return while it still is -- it must not be waiting behind start_mutex_.
    TaskRegistry::StartArgs other;
    other.session_id = "other";
    other.label = "unrelated session";
    other.id_prefix = "bg";
    other.body = [&](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted, "done", false);
    };
    other.handles = captor.handles;
    CHECK(registry.Start(std::move(other), &error));
    CHECK_FALSE(cleanup_finished.load(std::memory_order_acquire));

    cleanup_release.store(true, std::memory_order_release);
    release.store(true);
    refused_thread.join();
    CHECK(WaitFor([&] { return registry.CountRunning("full") == 0; }));
}

TEST_CASE("TaskRegistry contains a throwing body: cleanup runs, task fails, event fires",
          "[sidecar][task_registry]") {
    TaskRegistry registry;
    CapturingHandles captor;
    std::atomic<bool> cleaned{false};

    TaskRegistry::StartArgs args;
    args.session_id = "s1";
    args.label = "throwing";
    args.id_prefix = "bg";
    args.body = [&](TaskRegistry::TaskState&, const TaskRegistry::WatchHandles&) -> void {
        throw std::runtime_error("body exploded");
    };
    args.cleanup = [&] { cleaned.store(true); };
    args.handles = captor.handles;

    const auto id = registry.Start(std::move(args), nullptr);
    REQUIRE(id);

    CHECK(WaitFor([&] { return cleaned.load(); }));
    CHECK(WaitFor([&] {
        for (const auto& info : registry.List("s1")) {
            if (info.id == *id) {
                return info.state == BackgroundTaskEvent::State::kFailed;
            }
        }
        return false;
    }));
    const auto events = captor.Events();
    REQUIRE(events.size() == 2);
    CHECK(events[0].second == BackgroundTaskEvent::State::kStarted);
    CHECK(events[1].second == BackgroundTaskEvent::State::kFailed);
}

TEST_CASE("TaskRegistry: a finished task's elapsed time stops at its end",
          "[sidecar][task_registry][regression]") {
    // List computed now - started_at for finished tasks too, so a task that
    // ended long ago kept reporting a growing run time.
    TaskRegistry registry;
    CapturingHandles captor;
    TaskRegistry::StartArgs args;
    args.session_id = "s1";
    args.label = "work";
    args.body = [&](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted, "done", false);
    };
    args.handles = captor.handles;
    REQUIRE(registry.Start(std::move(args), nullptr));
    REQUIRE(WaitFor([&] {
        const auto listed = registry.List("s1");
        return !listed.empty() && listed.front().state != BackgroundTaskEvent::State::kStarted;
    }));
    const auto first = registry.List("s1").front().elapsed_ms;
    std::this_thread::sleep_for(20ms);
    CHECK(registry.List("s1").front().elapsed_ms == first);
}

TEST_CASE("TaskRegistry: an injection that throws still reports the end, once",
          "[sidecar][task_registry][regression]") {
    // The throw reached the containment wrapper, which emitted kFailed after
    // the body's kCompleted and overwrote the outcome. Staged first now, the
    // end must still go out after a throw, or the task reads running forever.
    TaskRegistry registry;
    CapturingHandles captor;
    captor.handles.schedule_injection = [](llm::Message) -> bool {
        throw std::runtime_error("injection exploded");
    };
    TaskRegistry::StartArgs args;
    args.session_id = "s1";
    args.label = "work";
    args.body = [&](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted, "done", false);
    };
    args.handles = captor.handles;
    const auto id = registry.Start(std::move(args), nullptr);
    REQUIRE(id);
    CHECK(WaitFor([&] {
        const auto listed = registry.List("s1");
        return !listed.empty() && listed.front().state != BackgroundTaskEvent::State::kStarted;
    }));
    CHECK(registry.List("s1").front().state == BackgroundTaskEvent::State::kCompleted);
    const auto events = captor.Events();
    REQUIRE(events.size() == 2);
    CHECK(events[1].second == BackgroundTaskEvent::State::kCompleted);
}

TEST_CASE("TaskRegistry: a logger that throws inside the containment does not escape it",
          "[sidecar][task_registry][regression]") {
    // spdlog rethrows a non-std exception out of a sink; unguarded, that left
    // the containment catch on the detached thread: std::terminate.
    struct ThrowingSink : spdlog::sinks::base_sink<std::mutex> {
        void sink_it_(const spdlog::details::log_msg&) override { throw 42; }
        void flush_() override {}
    };
    // Restored on every exit, a failed REQUIRE included: later tests log too.
    struct RestoreLogger {
        std::shared_ptr<spdlog::logger> previous = spdlog::default_logger();
        ~RestoreLogger() { spdlog::set_default_logger(previous); }
    } restore;
    spdlog::set_default_logger(
        std::make_shared<spdlog::logger>("throwing", std::make_shared<ThrowingSink>()));
    TaskRegistry registry;
    CapturingHandles captor;
    captor.handles.logger = &common::DefaultLogger();
    TaskRegistry::StartArgs args;
    args.session_id = "s1";
    args.label = "throwing";
    args.body = [](TaskRegistry::TaskState&, const TaskRegistry::WatchHandles&) -> void {
        throw std::runtime_error("body exploded");
    };
    args.handles = captor.handles;
    const auto id = registry.Start(std::move(args), nullptr);
    REQUIRE(id);
    // Terminal is stored after the log line: the sink is done with by then.
    const bool failed = WaitFor([&] {
        const auto listed = registry.List("s1");
        return !listed.empty() && listed.front().state == BackgroundTaskEvent::State::kFailed;
    });
    CHECK(failed);
}

TEST_CASE("EraseSession drops the records; watchers keep running safely",
          "[sidecar][task_registry]") {
    TaskRegistry registry;
    CapturingHandles captor;
    std::atomic<bool> body_done{false};

    TaskRegistry::StartArgs args;
    args.session_id = "session-a";
    args.label = "work";
    args.id_prefix = "bg";
    args.body = [&](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted, "done", false);
        body_done.store(true);
    };
    args.handles = captor.handles;
    REQUIRE(registry.Start(std::move(args), nullptr));

    CHECK(WaitFor([&] { return body_done.load(); }));
    registry.EraseSession("session-a");
    CHECK(registry.List("session-a").empty());
    CHECK(registry.List("session-b").empty());
}

TEST_CASE("TaskRegistry does not go before its watchers",
          "[sidecar][task_registry][regression]") {
    // A watcher was detached and forgotten: one still stopping its task when
    // the process exited logged through spdlog's destroyed registry, and the
    // exit crashed after every test had passed. The owner's last word -- the
    // destructor, as the plugin's shutdown -- now waits for it to end.
    struct Shared {
        std::atomic<bool> entered{false}, release{false}, ended{false}, destroyed{false};
    };
    const auto shared = std::make_shared<Shared>();
    auto token = std::make_shared<int>(0);
    const std::weak_ptr<int> token_alive = token;
    auto registry = std::make_unique<TaskRegistry>();
    CapturingHandles captor;
    TaskRegistry::StartArgs args;
    args.session_id = "s1";
    args.label = "winding down";
    args.body = [shared, token = std::move(token)](TaskRegistry::TaskState& task,
                                                   const TaskRegistry::WatchHandles& h) {
        shared->entered.store(true);
        while (!shared->release.load()) std::this_thread::sleep_for(1ms);
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kKilled, "", false);
        shared->ended.store(true);
    };
    args.handles = captor.handles;
    REQUIRE(registry->Start(std::move(args), nullptr));
    REQUIRE(WaitFor([&] { return shared->entered.load(); }));

    std::thread destroyer([&] {
        registry.reset();
        shared->destroyed.store(true);
    });
    // A destructor that does not wait is done by now; this one cannot be
    // while the body is held.
    (void)WaitFor([&] { return shared->destroyed.load(); }, 200ms);
    CHECK_FALSE(shared->destroyed.load());
    shared->release.store(true);
    destroyer.join();
    CHECK(shared->ended.load());
    // The body's captures were released before the wait ended, not by the
    // thread's teardown after it.
    CHECK(token_alive.expired());
}

TEST_CASE("TaskRegistry counts a watcher from the moment its Start begins",
          "[sidecar][task_registry][regression]") {
    // Counted only once the thread was about to start, a Start still in its
    // STARTED emission read as no watcher at all: a wait beside it returned
    // at once, and the watcher came after.
    TaskRegistry registry;
    CapturingHandles captor;
    const auto gate = std::make_shared<std::atomic<int>>(0);  // 1 = in STARTED, 2 = released
    captor.handles.emit_task_event = [gate](const BackgroundTaskEvent& event) {
        if (event.state != BackgroundTaskEvent::State::kStarted) return;
        gate->store(1);
        while (gate->load() != 2) std::this_thread::sleep_for(1ms);
    };
    TaskRegistry::StartArgs args;
    args.session_id = "s1";
    args.label = "announced";
    args.body = [](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted, "done", false);
    };
    args.handles = captor.handles;
    std::thread starter([&] { (void)registry.Start(std::move(args), nullptr); });
    REQUIRE(WaitFor([&] { return gate->load() == 1; }));
    CHECK_FALSE(registry.WaitForWatchers(0ms));
    gate->store(2);
    starter.join();
    CHECK(registry.WaitForWatchers(30s));
}

TEST_CASE("TaskRegistry::WaitForWatchers says whether a watcher is left past its bound",
          "[sidecar][task_registry]") {
    TaskRegistry registry;
    CapturingHandles captor;
    const auto release = std::make_shared<std::atomic<bool>>(false);
    TaskRegistry::StartArgs args;
    args.session_id = "s1";
    args.label = "held";
    args.body = [release](TaskRegistry::TaskState& task, const TaskRegistry::WatchHandles& h) {
        while (!release->load()) std::this_thread::sleep_for(1ms);
        TaskRegistry::Finish(task, h, BackgroundTaskEvent::State::kCompleted, "done", false);
    };
    args.handles = captor.handles;
    REQUIRE(registry.Start(std::move(args), nullptr));
    CHECK_FALSE(registry.WaitForWatchers(10ms));
    release->store(true);
    CHECK(registry.WaitForWatchers(30s));
    // None running: nothing to wait for.
    CHECK(registry.WaitForWatchers(0ms));
}

TEST_CASE("ClampRlimit degrades an over-cap request to the hard cap, and leaves the rest alone",
          "[sidecar][process][rlimit]") {
    std::string warnings;

    // An unlimited hard cap absorbs anything; no clamping, no note.
    CHECK(ClampRlimit(60, RLIM_INFINITY, &warnings) == 60);
    CHECK(ClampRlimit(RLIM_INFINITY, RLIM_INFINITY, &warnings) == RLIM_INFINITY);
    CHECK(warnings.empty());

    // At or under the cap: the request survives verbatim.
    CHECK(ClampRlimit(60, 125, &warnings) == 60);
    CHECK(ClampRlimit(125, 125, &warnings) == 125);
    CHECK(warnings.empty());

    // Over the cap: degrade to the cap (the tightest enforceable bound) and
    // say so -- a silently degraded backstop would look like the real one.
    CHECK(ClampRlimit(200, 125, &warnings) == 125);
    CHECK(warnings.find("200") != std::string::npos);
    CHECK(warnings.find("125") != std::string::npos);
    warnings.clear();

    // "Unlimited" against a capped host: the cap, also with a note.
    CHECK(ClampRlimit(RLIM_INFINITY, 125, &warnings) == 125);
    CHECK(warnings.find("unlimited") != std::string::npos);
    CHECK(warnings.find("125") != std::string::npos);

    // A null warnings sink is legal.
    CHECK(ClampRlimit(RLIM_INFINITY, 125, nullptr) == 125);
}

TEST_CASE("Launch survives backstop requests above the host's hard caps",
          "[sidecar][process][regression]") {
    // The regression: the child's checked setrlimit made any request above
    // the inherited hard cap fatal (_exit(127) before exec), so on a host
    // that caps RLIMIT_CPU every spawn died. Launch() now clamps both
    // backstops to the inherited hard caps -- the child runs under the
    // host's own ceiling instead of not running at all. On an uncapped host
    // this test exercises the no-clamp path; on a capped one, the clamp.
    LaunchSpec spec = SimpleSpec("echo clamped-or-not; exit 0");
    spec.cpu_seconds = 1'000'000;               // above any plausible hard cap
    spec.file_size_bytes = 1LL << 40;           // 1 TiB, likewise
    auto launched = Launch(spec);
    REQUIRE(launched.ok);

    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 4096;
    DrainOptions options;
    options.timeout_ms = 10000;
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    REQUIRE_FALSE(outcome.reap_error);
    CHECK(WIFEXITED(outcome.wait_status));
    CHECK(WEXITSTATUS(outcome.wait_status) == 0);
    CHECK(outcome.sinks[0].text == "clamped-or-not\n");

    // The warnings field only speaks when a clamp actually happened: empty
    // on an uncapped host, one line per clamped limit on a capped one.
    if (launched.warnings.empty()) return;
    CHECK(launched.warnings.find("rlimit:") != std::string::npos);
}

TEST_CASE("ReapAfterKill reports an already-reaped child as reaped, not lost",
          "[sidecar][process][regression]") {
    // The regression: waitpid's ECHILD ("no such child" -- reaped elsewhere)
    // was folded into the not-reaped outcome, so HardKill logged a bogus
    // "child not reaped within the post-kill budget" for a child that was
    // long gone. ECHILD is the SUCCESS shape here: no residue, nothing to
    // wait for.
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) _exit(0);  // exits immediately; the parent reaps below
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);  // reaped elsewhere, on purpose

    CHECK(ReapAfterKill(pid));  // its kill half sends nothing to a reaped pid
}
// --- No signal once the child is reaped --------------------------------------------------
//
// A reaped pid is free for the kernel to hand out again, and a reaped leader's
// pgid is too once the last member is gone: a kill or killpg sent after the
// reap can land on an unrelated process. Every signal the module sends must go
// out while its target is still this process's unreaped child (alive, or a
// zombie holding the id), which is what these record.

namespace {

// Reads `fd` until `marker` has been seen (or EOF / the deadline).
bool ReadUntil(int fd, const std::string& marker, std::chrono::milliseconds timeout = 10s) {
    std::string seen;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (seen.find(marker) == std::string::npos && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{fd, POLLIN, 0};
        if (poll(&pfd, 1, 50) <= 0) continue;
        char chunk[256];
        const ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n <= 0) break;
        seen.append(chunk, static_cast<std::size_t>(n));
    }
    return seen.find(marker) != std::string::npos;
}

// The group is gone, asked without signalling an id that may be reused by now.
bool GroupGone(pid_t pgid) { return !sidecar::testing::GroupHasLiveMemberForTesting(pgid); }

class SignalLog {
public:
    explicit SignalLog(pid_t pid) : pid_(pid) {
        sidecar::testing::SetSignalObserverForTesting(
            [this](const sidecar::testing::SentSignal& sent) {
                if (sent.target != pid_) return;
                siginfo_t info{};
                const bool ours = waitid(P_PID, static_cast<id_t>(pid_), &info,
                                         WEXITED | WNOHANG | WNOWAIT) == 0;
                std::lock_guard<std::mutex> lock(mu_);
                (ours ? anchored_ : after_reap_).push_back(sent);
            });
    }
    ~SignalLog() { sidecar::testing::SetSignalObserverForTesting({}); }
    SignalLog(const SignalLog&) = delete;
    SignalLog& operator=(const SignalLog&) = delete;

    std::size_t anchored() const {
        std::lock_guard<std::mutex> lock(mu_);
        return anchored_.size();
    }
    std::size_t after_reap() const {
        std::lock_guard<std::mutex> lock(mu_);
        return after_reap_.size();
    }
    bool sent_group_kill() const {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& sent : anchored_) {
            if (sent.group && sent.sig == SIGKILL) return true;
        }
        return false;
    }

private:
    pid_t pid_;
    mutable std::mutex mu_;
    std::vector<sidecar::testing::SentSignal> anchored_;
    std::vector<sidecar::testing::SentSignal> after_reap_;
};

// The leader exits on SIGTERM; the member it started ignores it. Once "ready"
// is out, stopping this group always ends with an exited leader and a live
// member to kill.
constexpr const char* kLeaderExitsMemberStays =
    "trap '' TERM; sleep 30 & trap - TERM; echo ready; wait";

}  // namespace

TEST_CASE("Child terminates its group on destruction", "[sidecar][process][child]") {
    Launched launched = Launch(SimpleSpec("sleep 30"));
    REQUIRE(launched.ok);
    TrackPgid(launched.pid);
    const pid_t pid = launched.pid;
    {
        Child child(pid);
        REQUIRE(child.valid());
    }  // dtor: SIGKILL the group, reap, forget
    // Reaped by the destructor: the pid is no longer our child.
    int status = 0;
    CHECK(waitpid(pid, &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
}

TEST_CASE("Child::Terminate is idempotent and MarkReaped never signals", "[sidecar][process][child]") {
    Launched launched = Launch(SimpleSpec("exit 0"));
    REQUIRE(launched.ok);
    TrackPgid(launched.pid);
    Child child(launched.pid);

    int status = 0;
    REQUIRE(waitpid(launched.pid, &status, 0) == launched.pid);  // the owner reaped it itself
    child.MarkReaped();                                          // no kill of a possibly recycled pid
    CHECK_FALSE(child.valid());
    CHECK(child.Terminate());                                    // nothing left to do
    CHECK(child.Terminate());
}

TEST_CASE("TerminateGroup reports an already-reaped child as done", "[sidecar][process][child]") {
    Launched launched = Launch(SimpleSpec("exit 0"));
    REQUIRE(launched.ok);
    TrackPgid(launched.pid);
    int status = 0;
    REQUIRE(waitpid(launched.pid, &status, 0) == launched.pid);
    CHECK(TerminateGroup(launched.pid));  // ECHILD counts as success
}

TEST_CASE("Child::Terminate from two threads kills and reaps once", "[sidecar][process][child]") {
    Launched launched = Launch(SimpleSpec("sleep 30"));
    REQUIRE(launched.ok);
    TrackPgid(launched.pid);
    const pid_t pid = launched.pid;
    Child child(pid);
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) threads.emplace_back([&] { child.Terminate(); });
    for (auto& thread : threads) thread.join();
    CHECK_FALSE(child.valid());
    int status = 0;
    CHECK(waitpid(pid, &status, WNOHANG) == -1);  // reaped exactly by the winner
    CHECK(errno == ECHILD);
}

TEST_CASE("Child::Signal reaches a live child and releases an exited one", "[sidecar][process][child]") {
    SECTION("live child gets the signal") {
        Launched launched = Launch(SimpleSpec("sleep 30"));
        REQUIRE(launched.ok);
        TrackPgid(launched.pid);
        Child child(launched.pid);
        CHECK(child.Signal(SIGTERM));
        int status = 0;
        pid_t reaped = 0;
        for (int i = 0; i < 100 && reaped == 0; ++i) {
            reaped = waitpid(launched.pid, &status, WNOHANG);
            if (reaped == 0) usleep(20000);
        }
        CHECK(reaped == launched.pid);
        CHECK(WIFSIGNALED(status));
        child.MarkReaped();
    }
    SECTION("an exited child is never signalled, and stays owned until its stop") {
        Launched launched = Launch(SimpleSpec("exit 0"));
        REQUIRE(launched.ok);
        TrackPgid(launched.pid);
        const pid_t pid = launched.pid;
        Child child(pid);
        // Exited, not reaped: the zombie keeps the id for the owner's stop.
        REQUIRE(WaitFor([pid] {
            siginfo_t info{};
            return waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
                   info.si_pid == pid;
        }));
        SignalLog log(pid);
        CHECK_FALSE(child.Signal(SIGTERM));
        CHECK(child.valid());
        CHECK(child.Terminate());  // the group is empty: reaped without a kill
        CHECK_FALSE(child.valid());
        CHECK(log.after_reap() == 0);
        CHECK_FALSE(log.sent_group_kill());
    }
}

TEST_CASE("Child::TerminateAfter waits for a graceful exit, then escalates", "[sidecar][process][child]") {
    SECTION("exits within the grace: no kill needed") {
        Launched launched = Launch(SimpleSpec("sleep 0.2"));
        REQUIRE(launched.ok);
        TrackPgid(launched.pid);
        Child child(launched.pid);
        const auto started = std::chrono::steady_clock::now();
        CHECK(child.TerminateAfter(std::chrono::seconds(5)));
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
        CHECK_FALSE(child.valid());
    }
    SECTION("ignores the grace: SIGKILLed after it") {
        Launched launched = Launch(SimpleSpec("trap '' TERM; sleep 30"));
        REQUIRE(launched.ok);
        TrackPgid(launched.pid);
        const pid_t pid = launched.pid;
        Child child(pid);
        child.Signal(SIGTERM);
        CHECK(child.TerminateAfter(std::chrono::milliseconds(300)));
        int status = 0;
        CHECK(waitpid(pid, &status, WNOHANG) == -1);
        CHECK(errno == ECHILD);
    }
}

TEST_CASE("No kill path signals a child that was already reaped", "[sidecar][process][signal]") {
    Launched launched = Launch(SimpleSpec("exit 0"));
    REQUIRE(launched.ok);
    const pid_t pid = launched.pid;
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);  // reaped behind the module's back
    SignalLog log(pid);

    sidecar::testing::SweepProcessGroupsForTesting();  // still in the tracked set
    KillProcessGroup(pid);
    int stop_status = 0;
    CHECK(RequestStop(pid, &stop_status).reap_error);
    CHECK(ReapAfterKill(pid));
    {
        Child child(pid);
        CHECK_FALSE(child.Signal(SIGINT));
    }
    {
        Child child(pid);
        CHECK(child.TerminateAfter(std::chrono::milliseconds(0)));
    }
    CHECK(TerminateGroup(pid));

    CHECK(log.after_reap() == 0);
    CHECK(log.anchored() == 0);
}

TEST_CASE("A member that outlives its leader is killed while the leader still holds the id",
          "[sidecar][process][signal]") {
    Launched launched = Launch(SimpleSpec(kLeaderExitsMemberStays));
    REQUIRE(launched.ok);
    const pid_t pid = launched.pid;
    SignalLog log(pid);
    REQUIRE(ReadUntil(launched.parent_fds[0].get(), "ready"));

    CHECK(TerminateGroup(pid));

    CHECK(log.after_reap() == 0);
    CHECK(log.sent_group_kill());
    CHECK(WaitFor([pid] { return GroupGone(pid); }));
}

TEST_CASE("A stopped drain kills a surviving member before it reaps the leader",
          "[sidecar][process][signal]") {
    auto launched = Launch(SimpleSpec(kLeaderExitsMemberStays));
    REQUIRE(launched.ok);
    const pid_t pid = launched.pid;
    SignalLog log(pid);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    sinks[0].detect_detached_grandchild = false;
    std::atomic<bool> ready{false};
    sinks[0].emit = [&ready](std::string_view chunk) {
        if (chunk.find("ready") != std::string_view::npos) ready.store(true);
    };
    DrainOptions options;
    options.timeout_ms = 30000;

    // Stopped once the trap is set: the same stop a deadline triggers.
    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options,
                                      [&ready] { return ready.load(); });

    CHECK(outcome.cancelled);
    CHECK_FALSE(outcome.reap_error);
    CHECK(log.after_reap() == 0);
    CHECK(log.sent_group_kill());
    CHECK(WaitFor([pid] { return GroupGone(pid); }));
}

#if defined(__linux__)
TEST_CASE("A group member whose name holds a newline is still seen as live",
          "[sidecar][process][signal][regression]") {
    // Review: /proc/<pid>/stat holds comm verbatim, so a newline in it ended
    // a line read before comm's ')': the member was unparsable, so invisible,
    // and its zombie leader could be reaped while it still ran.
    int ready[2];
    REQUIRE(pipe(ready) == 0);
    const pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        setpgid(0, 0);
        prctl(PR_SET_NAME, "odd\n) Z 1 1");
        const char byte = 'r';
        (void)!write(ready[1], &byte, 1);
        pause();
        _exit(0);
    }
    setpgid(pid, pid);  // both sides, so the group exists whichever runs first
    close(ready[1]);
    char byte = 0;
    const bool started = read(ready[0], &byte, 1) == 1;
    close(ready[0]);
    const bool live = sidecar::testing::GroupHasLiveMemberForTesting(pid);
    kill(pid, SIGKILL);  // our unreaped child: the pid cannot be anyone else's
    waitpid(pid, nullptr, 0);
    REQUIRE(started);
    CHECK(live);
}
#endif

TEST_CASE("A detached grandchild is stopped without signalling the reaped shell",
          "[sidecar][process][signal]") {
    auto launched = Launch(SimpleSpec("sleep 30 &"));
    REQUIRE(launched.ok);
    const pid_t pid = launched.pid;
    SignalLog log(pid);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    DrainOptions options;
    options.timeout_ms = 10000;
    options.idle_after_reap_ms = 200;

    const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), options, {});

    CHECK(outcome.detached_grandchild);
    CHECK_FALSE(outcome.reap_error);
    CHECK(log.after_reap() == 0);
    CHECK(WaitFor([pid] { return GroupGone(pid); }));
}

TEST_CASE("A handoff stops the drain without killing, and a second drain finishes the child",
          "[sidecar][process][handoff]") {
    // alt+b's mechanism: the first drain returns the live process with what
    // it read so far; a later drain on the SAME Launched (here, as bash's
    // watcher does) collects the rest and the real exit status.
    auto launched = Launch(SimpleSpec("echo before; sleep 0.3; echo after; exit 7"));
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 64 * 1024;
    std::string seen;
    sinks[0].emit = [&seen](std::string_view chunk) { seen.append(chunk); };
    DrainOptions options;
    options.timeout_ms = 10000;
    options.handoff = [&seen] { return seen.find("before") != std::string::npos; };
    auto first = DrainAndReap(std::move(launched), std::move(sinks), options, {});
    REQUIRE(first.handed_off);
    CHECK_FALSE(first.cancelled);
    CHECK_FALSE(first.timed_out);
    CHECK(first.sinks[0].text == "before\n");
    REQUIRE(first.proc.pid > 0);
    // Still ours and still running: the handoff neither reaped nor killed it.
    CHECK(kill(first.proc.pid, 0) == 0);

    std::vector<PipeSink> rest(1);
    rest[0].mode = PipeSink::Mode::kCapped;
    rest[0].cap = 64 * 1024;
    DrainOptions rest_options;
    rest_options.timeout_ms = 10000;
    const auto second = DrainAndReap(std::move(first.proc), std::move(rest), rest_options, {});
    CHECK_FALSE(second.handed_off);
    CHECK_FALSE(second.timed_out);
    CHECK(second.sinks[0].text == "after\n");
    REQUIRE(WIFEXITED(second.wait_status));
    CHECK(WEXITSTATUS(second.wait_status) == 7);
}

TEST_CASE("A cancel in the same slice as a handoff wins", "[sidecar][process][handoff]") {
    auto launched = Launch(SimpleSpec("sleep 30"));
    REQUIRE(launched.ok);
    std::vector<PipeSink> sinks(1);
    sinks[0].mode = PipeSink::Mode::kCapped;
    sinks[0].cap = 1024;
    DrainOptions options;
    options.timeout_ms = 10000;
    options.handoff = [] { return true; };
    const auto outcome =
        DrainAndReap(std::move(launched), std::move(sinks), options, [] { return true; });
    CHECK(outcome.cancelled);
    CHECK_FALSE(outcome.handed_off);
}

namespace {
// The process-global identity, reset however the test ends.
struct ScopedServerIdentity {
    explicit ScopedServerIdentity(std::string path) { SetServerIdentity(std::move(path)); }
    ~ScopedServerIdentity() { SetServerIdentity(""); }
};
}  // namespace

TEST_CASE("Launch tells every child its server, session and group -- and drops stale copies",
          "[sidecar][process][launch_context]") {
    const ScopedServerIdentity identity("/tmp/minimal-test.sock");
    const char* script =
        "echo \"server=${MINIMAL_SERVER-unset} session=${MINIMAL_SESSION_ID-unset} "
        "group=${MINIMAL_GROUP_ID-unset}\"";

    SECTION("outside a session: the server only, inherited values removed") {
        LaunchSpec spec = SimpleSpec(script);
        spec.env = {{"PATH", "/usr/bin:/bin"},
                    {"MINIMAL_SESSION_ID", "01STALE"},
                    {"MINIMAL_GROUP_ID", "01STALEGROUP"}};
        auto launched = Launch(spec);
        REQUIRE(launched.ok);
        std::vector<PipeSink> sinks(1);
        sinks[0].mode = PipeSink::Mode::kCapped;
        sinks[0].cap = 4096;
        const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), {}, {});
        CHECK(outcome.sinks[0].text ==
              "server=/tmp/minimal-test.sock session=unset group=unset\n");
    }
    SECTION("inside a session scope, on any thread that carries it") {
        const ScopedLaunchContext scope({"01SESSION", "01GROUP"});
        CHECK(RunToCompletion(script).sinks[0].text ==
              "server=/tmp/minimal-test.sock session=01SESSION group=01GROUP\n");
        // A pool thread re-establishes the context it was handed.
        std::string seen;
        std::thread([&seen, launch = CurrentLaunchContext(), script] {
            const ScopedLaunchContext inner(launch);
            seen = RunToCompletion(script).sinks[0].text;
        }).join();
        CHECK(seen == "server=/tmp/minimal-test.sock session=01SESSION group=01GROUP\n");
        {
            const ScopedLaunchContext ungrouped({"01OTHER", ""});
            CHECK(RunToCompletion(script).sinks[0].text ==
                  "server=/tmp/minimal-test.sock session=01OTHER group=unset\n");
        }
        CHECK(CurrentLaunchContext().session_id == "01SESSION");
    }
    SECTION("a shared process (an MCP server) is never one session's, whatever thread starts it") {
        const ScopedLaunchContext scope({"01SESSION", "01GROUP"});
        LaunchSpec spec = SimpleSpec(script);
        spec.shared = true;
        auto launched = Launch(spec);
        REQUIRE(launched.ok);
        std::vector<PipeSink> sinks(1);
        sinks[0].mode = PipeSink::Mode::kCapped;
        sinks[0].cap = 4096;
        const auto outcome = DrainAndReap(std::move(launched), std::move(sinks), {}, {});
        CHECK(outcome.sinks[0].text ==
              "server=/tmp/minimal-test.sock session=unset group=unset\n");
    }
}
