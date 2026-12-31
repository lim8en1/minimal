#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "minimal/common/logger.hpp"
#include "minimal/common/logging_setup.hpp"

namespace fs = std::filesystem;

namespace {

// ConfigureLogging installs a new default logger. Every test that calls it
// puts the run's own back on the way out, a failed REQUIRE included: other
// tests' LogCaptures hang off the default logger the test main installed
// (log_capture.hpp).
struct RestoreDefaultLogger {
    std::shared_ptr<spdlog::logger> previous = spdlog::default_logger();
    ~RestoreDefaultLogger() { spdlog::set_default_logger(previous); }
};

}  // namespace

TEST_CASE("ConfigureLogging's swap is visible through DefaultLogger", "[logging][invariant]") {
    // The logging.path contract: after ConfigureLogging installs the file sink,
    // lines logged through DefaultLogger() reach the file. The earlier
    // DefaultLogger() pinned spdlog's default logger ON FIRST USE -- and first
    // use happens during plugin-config parsing, before ConfigureLogging runs --
    // so the file sink was wired into a logger nobody logged to anymore, and
    // logging.path was silently inert while the console kept working.
    //
    // This test reproduces that order: log through DefaultLogger() FIRST
    // (pinning, in the old code), then ConfigureLogging, then log again. The
    // second line must land in the file.
    fs::path log = fs::temp_directory_path() /
                   ("minimal-logger-test-" + std::to_string(::getpid()) + ".log");
    std::error_code ec;
    fs::remove(log, ec);

    minimal::common::DefaultLogger().info("before the swap");  // first use, pre-configure
    std::optional<RestoreDefaultLogger> restore{std::in_place};

    const std::string problem = minimal::common::ConfigureLogging(
        {.level = "info", .path = log.string(), .max_size_mb = 5, .max_files = 1});
    REQUIRE(problem.empty());
    minimal::common::DefaultLogger().warn("after the swap");  // warn flushes the file sink

    // Back to the logger the run started with (it holds no file), so
    // other tests are not affected by this default.
    restore.reset();

    std::ifstream in(log);
    REQUIRE(in.is_open());
    std::string contents((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(contents.find("after the swap") != std::string::npos);
    // The pre-swap line is console-only by design: ConfigureLogging has not run
    // yet, so there was no file for it to go to.
    CHECK(contents.find("before the swap") == std::string::npos);
    fs::remove(log, ec);
}

TEST_CASE("an info line reaches the log file while the logger still runs",
          "[logging][regression]") {
    // The file sink is stdio-buffered. Flushed only at warn, a server's info
    // lines (a schedule firing) reached the file at exit, while the console
    // showed them live. Read back with the logger still installed
    // and nothing flushing it by hand -- the line must already be there.
    std::string name = "minimal-logger-info-";
    name += std::to_string(::getpid());
    name += ".log";
    const fs::path log = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove(log, ec);
    const RestoreDefaultLogger restore;

    REQUIRE(minimal::common::ConfigureLogging(
                {.level = "info", .path = log.string(), .max_size_mb = 5, .max_files = 1,
                 .console = false})
                .empty());
    minimal::common::DefaultLogger().info("info-flush-probe");

    std::ifstream in(log);
    REQUIRE(in.is_open());
    const std::string contents((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    CHECK(contents.find("info-flush-probe") != std::string::npos);
    REQUIRE(minimal::common::ConfigureLogging({}).empty());  // releases the file
    fs::remove(log, ec);
}

namespace {

// What `write` sends to file descriptor `fd` while it runs. The restore is
// a scope guard: an assertion failing inside `write` throws, and unwinding
// past a plain restore left stdout/stderr pointing at a pipe nobody reads --
// every later test then blocked once its 64 KiB filled.
std::string CaptureFd(int fd, const std::function<void()>& write) {
    std::fflush(nullptr);
    int pipe_fds[2];
    REQUIRE(::pipe(pipe_fds) == 0);
    struct Close {
        int fd;
        ~Close() { ::close(fd); }
    };
    // Declared first, so closed last: the restore below flushes into the
    // write end, which must still have a reader (no SIGPIPE).
    const Close read_end{pipe_fds[0]};
    const int saved = ::dup(fd);
    if (saved < 0) {
        ::close(pipe_fds[1]);
        FAIL("dup failed");
    }
    {
        struct Restore {
            int fd, saved, write_end;
            ~Restore() {
                std::fflush(nullptr);
                ::dup2(saved, fd);
                ::close(saved);
                ::close(write_end);
            }
        } restore{fd, saved, pipe_fds[1]};
        ::dup2(pipe_fds[1], fd);
        write();
    }
    std::string out;
    char buffer[4096];
    for (ssize_t n; (n = ::read(pipe_fds[0], buffer, sizeof(buffer))) > 0;) out.append(buffer, n);
    return out;
}

}  // namespace

TEST_CASE("console_stderr keeps log lines off stdout", "[logging]") {
    // `minimal status-bar` prints its result on stdout: a warning logged
    // there landed inside the block meant for pasting.
    const RestoreDefaultLogger restore;
    std::string out;
    const std::string err = CaptureFd(STDERR_FILENO, [&out] {
        out = CaptureFd(STDOUT_FILENO, [] {
            REQUIRE(minimal::common::ConfigureLogging({.console_stderr = true}).empty());
            minimal::common::DefaultLogger().warn("console-stderr-probe");
            spdlog::default_logger()->flush();
        });
    });
    CHECK(out.find("console-stderr-probe") == std::string::npos);
    CHECK(err.find("console-stderr-probe") != std::string::npos);
    REQUIRE(minimal::common::ConfigureLogging({}).empty());   // back to the default
}

TEST_CASE("without stderr_fallback an unopenable log writes nowhere, and says so",
          "[logging][regression]") {
    // The TUI's alternate screen is the terminal: a fallback stderr sink
    // painted log lines into it. The problem is returned for the caller to
    // say before it takes the screen.
    const RestoreDefaultLogger restore;
    // A log path under a regular file: no directory can be made there.
    const fs::path blocker = fs::temp_directory_path() /
                             ("minimal-logger-blocker-" + std::to_string(::getpid()));
    { std::ofstream(blocker) << "x"; }
    std::string problem;
    std::string out;
    const std::string err = CaptureFd(STDERR_FILENO, [&] {
        out = CaptureFd(STDOUT_FILENO, [&] {
            problem = minimal::common::ConfigureLogging(
                {.path = (blocker / "client.log").string(),
                 .console = false,
                 .stderr_fallback = false});
            minimal::common::DefaultLogger().warn("tui-fallback-probe");
            spdlog::default_logger()->flush();
        });
    });
    CHECK(problem.find("cannot open logging.path") != std::string::npos);
    CHECK(out.find("tui-fallback-probe") == std::string::npos);
    CHECK(err.find("tui-fallback-probe") == std::string::npos);
    std::error_code ec;
    fs::remove(blocker, ec);
}

TEST_CASE("without stderr_fallback and with no file configured, the discard is reported",
          "[logging][regression]") {
    // The null sink must never be silent: the caller is told every line is
    // dropped, whichever way it came to that.
    const RestoreDefaultLogger restore;
    const std::string problem =
        minimal::common::ConfigureLogging({.console = false, .stderr_fallback = false});
    CHECK(problem.find("no log sink configured") != std::string::npos);
}

TEST_CASE("a huge max_size_mb is clamped, not wrapped to zero", "[logging][regression]") {
    // 2^44 MiB is 2^64 bytes: the multiply wrapped to 0 and spdlog refused
    // the sink, reported as "cannot open logging.path".
    const RestoreDefaultLogger restore;
    fs::path log = fs::temp_directory_path() /
                   ("minimal-logger-size-" + std::to_string(::getpid()) + ".log");
    std::error_code ec;
    fs::remove(log, ec);
    const std::string problem = minimal::common::ConfigureLogging(
        {.path = log.string(), .max_size_mb = std::int64_t{1} << 44, .max_files = 1});
    REQUIRE(minimal::common::ConfigureLogging({}).empty());  // back to the default
    CHECK(problem.empty());
    fs::remove(log, ec);
}

TEST_CASE("a huge max_files is clamped, not refused by spdlog", "[logging][regression]") {
    // spdlog throws past its own MaxFiles (200000), reported as "cannot open
    // logging.path", and the file sink was lost.
    const RestoreDefaultLogger restore;
    fs::path log = fs::temp_directory_path() /
                   ("minimal-logger-files-" + std::to_string(::getpid()) + ".log");
    std::error_code ec;
    fs::remove(log, ec);
    const std::string problem = minimal::common::ConfigureLogging(
        {.path = log.string(), .max_size_mb = 1, .max_files = 1'000'000});
    REQUIRE(minimal::common::ConfigureLogging({}).empty());  // back to the default
    CHECK(problem.empty());
    fs::remove(log, ec);
}
