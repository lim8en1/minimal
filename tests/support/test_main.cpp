// Custom main for the test binaries: Catch2's main (Catch2WithMain) returns
// straight from run(), but a case that aborts mid-way (a failed REQUIRE skips
// the rest of the scope) never runs its own teardown. Spawned children -- the
// fake MCP servers, the real minimal-server in the E2E spawn test, background
// `sleep` tasks, python interpreters -- then outlive the binary while holding
// copies of its stdout/stderr. Under ctest those fds are the capture pipe, so
// ctest waits for EOF that never comes: the suite wedges after the failing
// test, and ctest's --timeout cannot help because the test process itself is
// already gone. Kill every descendant at process exit so the pipes close.

#include <catch2/catch_session.hpp>
#include <catch2/catch_test_case_info.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include "log_capture.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>

#include <cerrno>
#include <csignal>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <vector>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#else
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <string>
#endif

namespace {

// Kills one child the snapshot listed, and only while it is still our
// unreaped child: a detached thread may have reaped it since the snapshot, and
// a reaped pid can be someone else's by now. Its group goes too -- a SIGKILLed
// child cannot reap its own children, so grandchildren would survive and keep
// the pipe open -- when the child itself holds that group's id: as its leader
// (alive or a zombie), or as a live member. Never our own group.
//
// What remains is a window between this check and the kill against a thread
// that reaps the child in it: the test binary's own threads at exit, which
// the sidecar's lock would cover only for its own reaps.
void KillChild(pid_t pid, pid_t pgid) {
    siginfo_t info{};
    while (waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        if (errno != EINTR) return;  // ECHILD: reaped, not ours to signal
    }
    const bool alive = info.si_pid == 0;
    // A real group id, and never ours -- whichever way the child holds it: a
    // garbled scan's 0 would be killpg(0), this binary's own group.
    const bool group_is_its = pgid > 0 && pgid != getpgrp() && (pgid == pid || alive);
    if (group_is_its) {
        killpg(pgid, SIGKILL);
    } else if (alive) {
        kill(pid, SIGKILL);
    }
}

#if defined(__APPLE__)

void KillLingeringChildren() {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    std::vector<kinfo_proc> procs;
    size_t size = 0;
    // The process table can grow between the size query and the read
    // (ENOMEM): headroom first, then a few more tries.
    bool listed = false;
    for (int attempt = 0; attempt < 4 && !listed; ++attempt) {
        if (sysctl(mib, 4, nullptr, &size, nullptr, 0) != 0) return;
        procs.assign(size / sizeof(kinfo_proc) + size / sizeof(kinfo_proc) / 4 + 64, kinfo_proc{});
        size = procs.size() * sizeof(kinfo_proc);
        if (sysctl(mib, 4, procs.data(), &size, nullptr, 0) == 0) {
            listed = true;
        } else if (errno != ENOMEM) {
            return;
        }
    }
    if (!listed) return;
    const pid_t self = getpid();
    // The second call reports how much it filled; the rest is zeroed padding.
    procs.resize(size / sizeof(kinfo_proc));
    for (const auto& proc : procs) {
        if (proc.kp_eproc.e_ppid != self) continue;
        KillChild(proc.kp_proc.p_pid, proc.kp_eproc.e_pgid);
    }
}

#else  // Linux: /proc scan, same pgroup preference as above.

void KillLingeringChildren() {
    DIR* proc = opendir("/proc");
    if (!proc) return;
    const pid_t self = getpid();
    while (const dirent* entry = readdir(proc)) {
        char* end = nullptr;
        const long pid = strtol(entry->d_name, &end, 10);
        if (!end || *end != '\0' || pid <= 0) continue;

        // /proc/<pid>/stat: pid (comm) state ppid pgrp ... -- comm may contain
        // spaces, so parse the fields after the closing paren.
        //
        // stdio, not ifstream: this walk races the children it is about to
        // kill, and a process that exits between opendir and the read makes
        // libstdc++ THROW std::ios_base::failure out of filebuf::underflow
        // ("basic_filebuf::underflow error reading the file: No such
        // process"). Nothing here catches it, so it called std::terminate --
        // after a fully green run, main() aborting on the way out.
        char path[64];
        std::snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
        std::FILE* stat_file = std::fopen(path, "re");
        if (!stat_file) continue;
        char stat[512];
        const std::size_t filled = std::fread(stat, 1, sizeof(stat) - 1, stat_file);
        std::fclose(stat_file);
        stat[filled] = '\0';
        const char* paren = std::strrchr(stat, ')');
        if (paren == nullptr) continue;
        unsigned ppid = 0;
        unsigned pgrp = 0;
        if (std::sscanf(paren + 1, " %*c %u %u", &ppid, &pgrp) != 2) continue;

        if (static_cast<pid_t>(ppid) != self) continue;
        KillChild(static_cast<pid_t>(pid), static_cast<pid_t>(pgrp));
    }
    closedir(proc);
}

#endif

}  // namespace

namespace {

// Set when a test case ended with the capture hub gone from the default
// logger: the run fails, whatever its cases reported.
std::atomic<bool> g_logger_leaked{false};
// The default logger as the main installed it, hub and all: what a leak is
// repaired with.
std::shared_ptr<spdlog::logger> g_installed_logger;

// A test that replaces spdlog's default logger and does not put it back
// leaves every LATER LogCapture in the process throwing -- in some other
// test, in whatever order the run picked, and never under ctest's one case
// per process. Checked as each case ends instead, so the leak fails the run
// naming the case that leaked it; the installed logger is put back for the
// cases after (a swap a thread the case left logging could race -- the run
// has failed already).
class LoggerLeakListener final : public Catch::EventListenerBase {
public:
    using Catch::EventListenerBase::EventListenerBase;

    void testCaseEnded(const Catch::TestCaseStats& stats) override {
        const std::shared_ptr<spdlog::logger> logger = spdlog::default_logger();
        const auto& sinks = logger->sinks();
        if (std::find(sinks.begin(), sinks.end(), minimal::testing::LogCaptureHub()) !=
            sinks.end()) {
            return;
        }
        g_logger_leaked.store(true);
        std::fprintf(stderr,
                     "test case \"%s\" replaced spdlog's default logger without restoring it "
                     "(LogCapture needs the hub the test main installed)\n",
                     stats.testInfo->name.c_str());
        spdlog::set_default_logger(g_installed_logger);
    }
};

}  // namespace

CATCH_REGISTER_LISTENER(LoggerLeakListener)

int main(int argc, char* argv[]) {
    // The disposition both production binaries set first thing (minimal-server's
    // main, the client's app.cpp): a write into a pipe whose reader is gone --
    // an MCP stdio server that exited before reading its initialize request --
    // is an EPIPE the caller handles, not a signal that kills the process.
    // Without it, such a test died of SIGPIPE whenever the child won the race.
    std::signal(SIGPIPE, SIG_IGN);
    // Before any test (and any thread): LogCapture never swaps the default
    // logger, it hangs off this hub (log_capture.hpp).
    minimal::testing::InstallLogCaptureHub();
    g_installed_logger = spdlog::default_logger();
    int result = Catch::Session().run(argc, argv);
    KillLingeringChildren();
    if (result == 0 && g_logger_leaked.load()) result = 1;
    return result;
}
