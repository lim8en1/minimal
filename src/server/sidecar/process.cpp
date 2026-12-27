#include "minimal/sidecar/process.hpp"

#include "minimal/sidecar/launch_context.hpp"

#include "minimal/common/env.hpp"
#include "minimal/common/fd_hygiene.hpp"
#include "minimal/sidecar/policy.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>

extern char** environ;

namespace minimal::sidecar {

namespace {
// Held from pipe creation through fork: where pipe2(O_CLOEXEC) is unavailable
// the create-then-fcntl window would otherwise let a concurrent Launch fork a
// child that inherits another session's pipe ends (its drain then never sees
// EOF until that unrelated child exits).
std::mutex& SpawnMutex() {
    static std::mutex mutex;
    return mutex;
}

bool MakeCloexecPipe(int pair[2]) {
#ifdef __linux__
    return pipe2(pair, O_CLOEXEC) == 0;
#else
    if (pipe(pair) != 0) return false;
    fcntl(pair[0], F_SETFD, fcntl(pair[0], F_GETFD) | FD_CLOEXEC);
    fcntl(pair[1], F_SETFD, fcntl(pair[1], F_GETFD) | FD_CLOEXEC);
    return true;
#endif
}
}  // namespace

// --- ClampRlimit ---------------------------------------------------------------------

rlim_t ClampRlimit(rlim_t requested, rlim_t hard_cap, std::string* warnings) {
    // An unlimited hard cap (the normal host) can absorb any request, and a
    // request at or under it needs no adjustment: setrlimit will succeed.
    if (hard_cap == RLIM_INFINITY || requested <= hard_cap) return requested;

    // The host caps this resource below the request (container, sandbox,
    // systemd unit). Raising is EPERM -- degrade to the tightest enforceable
    // bound instead of letting the child die at its own setrlimit check.
    if (warnings != nullptr) {
        if (requested == RLIM_INFINITY) {
            *warnings += "rlimit: requested unlimited, host hard cap is " +
                         std::to_string(hard_cap) + "; child runs under the cap\n";
        } else {
            *warnings += "rlimit: requested " + std::to_string(requested) +
                         ", host hard cap is " + std::to_string(hard_cap) +
                         "; child runs under the cap\n";
        }
    }
    return hard_cap;
}

// --- ScopedFd ------------------------------------------------------------------------

ScopedFd::~ScopedFd() { reset(); }

ScopedFd::ScopedFd(ScopedFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

ScopedFd& ScopedFd::operator=(ScopedFd&& other) noexcept {
    reset();
    fd_ = std::exchange(other.fd_, -1);
    return *this;
}

void ScopedFd::reset() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

// --- The pgid set and the atexit sweep -------------------------------------------------

namespace {

std::mutex g_pgids_mu;
std::set<pid_t>& Pgids() {
    // Leaked deliberately: SweepProcessGroups is registered with atexit at
    // first TrackPgid (during main), so it runs BEFORE the function-local
    // static's destructor is reached -- destruction order is reverse
    // registration. A translation-unit static (or function-local static) set
    // would already be destroyed when the sweep runs: UB -- an exit hang, a
    // crash, or killpg/kill firing at recycled pids. A set that is never
    // freed keeps the sweep sound to the last instruction of the process.
    static std::set<pid_t>* const pgids = new std::set<pid_t>;
    return *pgids;
}

void SweepProcessGroups() {
    std::lock_guard<std::mutex> lock(g_pgids_mu);
    for (const pid_t pid : Pgids()) {
        // killpg first (whole tree, valid once setsid ran -- always by now);
        // kill(pid) covers the fork-to-setsid window for anything pathological
        // enough to still be in it.
        killpg(pid, SIGKILL);
        kill(pid, SIGKILL);
    }
    // No reaping: at exit, children become init's problem.
}

}  // namespace

void TrackPgid(pid_t pid) {
    // Registered on first use, after the first fork exists to clean up after.
    static const bool registered = [] {
        std::atexit(SweepProcessGroups);
        return true;
    }();
    (void)registered;
    std::lock_guard<std::mutex> lock(g_pgids_mu);
    Pgids().insert(pid);
}

void ForgetPgid(pid_t pid) {
    std::lock_guard<std::mutex> lock(g_pgids_mu);
    Pgids().erase(pid);
}

void KillProcessGroup(pid_t pid) {
    // killpg reaches the whole tree once setsid() has run. kill() covers the
    // window before it: between fork() and setsid() the child's pgid is still
    // ours, so killpg(pid, ...) finds no such group, fails ESRCH, and would
    // leave a blocking waitpid below waiting for a process nothing killed.
    killpg(pid, SIGKILL);
    kill(pid, SIGKILL);
}

bool ReapAfterKill(pid_t pid) {
    KillProcessGroup(pid);
    int status = 0;
    // Bounded, not blocking: SIGKILL's "the process will die" does not hold
    // for a D-state child, and a blocking waitpid there would park the
    // caller (a session worker, at shutdown) forever. The same ceiling as
    // DrainAndReap's; an unreaped child is a zombie at worst, never a hang.
    const auto deadline = std::chrono::steady_clock::now() + kPostKillReapCeiling;
    while (std::chrono::steady_clock::now() < deadline) {
        const pid_t rc = waitpid(pid, &status, WNOHANG);
        if (rc == pid) return true;
        if (rc < 0 && errno == EINTR) continue;
        // ECHILD: the child is gone already (reaped elsewhere) -- there is
        // nothing left to wait for, which is success, not failure. Any other
        // waitpid error is reported.
        if (rc < 0) return errno == ECHILD;
        poll(nullptr, 0, static_cast<int>(kReapPollInterval.count()));
    }
    return false;
}

StopResult RequestStop(pid_t pid, int* status, const std::function<void()>& wait_slice) {
    if (killpg(pid, SIGTERM) != 0) kill(pid, SIGTERM);
    StopResult result;
    const auto deadline = std::chrono::steady_clock::now() + kTerminateGrace;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!result.reaped) {
            const pid_t rc = waitpid(pid, status, WNOHANG);
            if (rc == pid) {
                result.reaped = true;
            } else if (rc < 0 && errno != EINTR) {
                result.reap_error = true;
                return result;
            }
        }
        // Done once the leader is reaped and no member of its group remains;
        // the group id cannot be reused while a member is alive.
        if (result.reaped && killpg(pid, 0) != 0) return result;
        if (wait_slice) {
            wait_slice();
        } else {
            poll(nullptr, 0, static_cast<int>(kReapPollInterval.count()));
        }
    }
    // The last probe found a member alive (or the leader unreaped, which
    // holds the id on its own).
    result.group_left = result.reaped;
    return result;
}

bool TerminateGroup(pid_t pid) {
    // Ask first, then force: what is left after the grace is killed.
    int status = 0;
    const StopResult stop = RequestStop(pid, &status);
    if (stop.reap_error) {
        ForgetPgid(pid);
        return true;  // ECHILD: gone already
    }
    if (stop.reaped) {
        // The leader exited; a member that outlived the grace is killed.
        if (stop.group_left) killpg(pid, SIGKILL);
        ForgetPgid(pid);
        return true;
    }
    const bool killed = ReapAfterKill(pid);
    ForgetPgid(pid);
    return killed;
}

bool Child::Signal(int sig) {
    const pid_t pid = pid_.load();
    if (pid <= 0) return false;
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) != 0) {
        // Exited (reaped just now) or no longer our child: release it so a
        // recycled pid is never signalled, and unregister the pgid.
        pid_t expected = pid;
        if (pid_.compare_exchange_strong(expected, -1)) ForgetPgid(pid);
        return false;
    }
    // The pid only as a fallback, for the fork-to-setsid window where the group
    // does not exist yet. Not both: a child that handles the first copy before
    // the second lands sees TWO signals -- a python interpreter reports the
    // spare one as a second, idle interrupt.
    if (killpg(pid, sig) != 0) kill(pid, sig);
    return true;
}

bool Child::TerminateAfter(std::chrono::milliseconds grace) {
    const auto deadline = std::chrono::steady_clock::now() + grace;
    while (true) {
        const pid_t pid = pid_.load();
        if (pid <= 0) return true;
        int status = 0;
        const pid_t result = waitpid(pid, &status, WNOHANG);
        if (result != 0) {  // gone: reaped here or elsewhere
            pid_t expected = pid;
            if (pid_.compare_exchange_strong(expected, -1)) ForgetPgid(pid);
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
        poll(nullptr, 0, static_cast<int>(kReapPollInterval.count()));
    }
    const pid_t pid = pid_.exchange(-1);
    if (pid <= 0) return true;
    const bool killed = ReapAfterKill(pid);
    ForgetPgid(pid);
    return killed;
}

std::string ResolveOnPath(const std::string& name) {
    const auto path_env = common::LookupEnv("PATH");
    return ResolveOnPath(name, path_env ? std::string_view(*path_env) : std::string_view());
}

std::string ResolveOnPath(const std::string& name, std::string_view path) {
    if (name.empty()) return {};
    if (name.find('/') != std::string::npos) return name;  // caller-resolved
    if (path.empty()) return {};
    std::error_code ec;
    for (std::size_t start = 0; start <= path.size();) {
        const auto end = path.find(':', start);
        const auto dir =
            path.substr(start, end == std::string_view::npos ? std::string_view::npos
                                                             : end - start);
        if (!dir.empty()) {
            const auto candidate = std::filesystem::path(dir) / name;
            if (std::filesystem::is_regular_file(candidate, ec)) return candidate.string();
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return {};
}

// --- Launch ------------------------------------------------------------------------------

std::map<std::string, std::string> CurrentEnvironment() {
    std::map<std::string, std::string> env;
    if (environ == nullptr) return env;
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const char* equals = std::strchr(*entry, '=');
        if (equals == nullptr || equals == *entry) continue;  // malformed / empty key
        env.emplace(std::string(*entry, static_cast<std::size_t>(equals - *entry)),
                    std::string(equals + 1));
    }
    return env;
}

Launched Launch(const LaunchSpec& spec) {
    Launched proc;

    // All pipe fds O_CLOEXEC so nothing leaks into grandchildren: a daemonising
    // process holding a read end open would otherwise keep the parent reading
    // until the deadline even after the direct child exited. The child re-points
    // exactly the fds the plan names.
    struct PipeFds {
        ScopedFd parent;
        ScopedFd child;
    };
    std::vector<PipeFds> fds(spec.pipes.size());
    std::unique_lock<std::mutex> spawn_lock(SpawnMutex());
    for (std::size_t i = 0; i < spec.pipes.size(); ++i) {
        int pair[2];
        if (!MakeCloexecPipe(pair)) {
            proc.spawn_error = std::string("pipe: ") + std::strerror(errno);
            return proc;
        }
        if (spec.pipes[i].child_end == PipePlan::ChildEnd::kRead) {
            fds[i].child = ScopedFd(pair[0]);
            fds[i].parent = ScopedFd(pair[1]);
        } else {
            fds[i].child = ScopedFd(pair[1]);
            fds[i].parent = ScopedFd(pair[0]);
        }
    }

    // /dev/null stdin when no plan covers fd 0. Opened in the parent so a
    // failure is reportable rather than a silent mystery in the child.
    ScopedFd devnull;
    const bool stdin_covered = [&] {
        for (const auto& plan : spec.pipes) {
            for (const auto& dup : plan.dups) {
                if (dup.child_fd == STDIN_FILENO) return true;
            }
        }
        return false;
    }();
    if (!stdin_covered) {
        devnull = ScopedFd(::open("/dev/null", O_RDONLY | O_CLOEXEC));
        if (devnull.get() < 0) {
            proc.spawn_error = std::string("open /dev/null: ") + std::strerror(errno);
            return proc;
        }
    }

    // Built in the parent BEFORE fork so the child only dereferences, never
    // allocates, after it. The sorted env map gives deterministic envp order.
    // The session identity variables (launch_context.hpp) are core's, set
    // here for every child whatever its caller built: one place, so no
    // spawner can forget them and none can forward a stale inherited copy.
    std::map<std::string, std::string> env = spec.env;
    ApplyLaunchContext(env, spec.shared);
    std::vector<std::string> env_strings;
    env_strings.reserve(env.size());
    for (const auto& [key, value] : env) env_strings.push_back(key + "=" + value);
    std::vector<char*> envp;
    envp.reserve(env_strings.size() + 1);
    for (auto& s : env_strings) envp.push_back(s.data());
    envp.push_back(nullptr);

    std::vector<std::string> arg_copy = spec.argv;
    if (arg_copy.empty()) {
        proc.spawn_error = "empty argv";
        return proc;
    }
    const std::string exec_path = ResolveOnPath(arg_copy[0]);
    if (exec_path.empty()) {
        proc.spawn_error = "'" + arg_copy[0] + "' not found on PATH";
        return proc;
    }
    std::vector<char*> argvp;
    argvp.reserve(arg_copy.size() + 1);
    for (auto& s : arg_copy) argvp.push_back(s.data());
    argvp.push_back(nullptr);

    const std::string cwd_string = spec.cwd.string();
    // Backstops are computed in the parent, clamped to the inherited hard
    // caps: a request above a hard cap is EPERM in the child (a hard limit
    // cannot be raised), which since its setrlimit is checked would kill the
    // child before exec. Clamping keeps the spawn alive -- the child runs
    // under the host's own ceiling, the tightest enforceable backstop.
    rlim_t cpu = spec.cpu_seconds > 0 ? static_cast<rlim_t>(spec.cpu_seconds) : RLIM_INFINITY;
    rlim_t fsize =
        spec.file_size_bytes > 0 ? static_cast<rlim_t>(spec.file_size_bytes) : RLIM_INFINITY;
    {
        rlimit inherited{};
        if (getrlimit(RLIMIT_CPU, &inherited) == 0) {
            cpu = ClampRlimit(cpu, inherited.rlim_max, &proc.warnings);
        }
        if (getrlimit(RLIMIT_FSIZE, &inherited) == 0) {
            fsize = ClampRlimit(fsize, inherited.rlim_max, &proc.warnings);
        }
        // A failed getrlimit leaves the request untouched: the child's
        // checked setrlimit remains the last line of defense.
    }

    // Every signal blocked across fork: until the child resets them, its
    // handlers are the host's (Catch2's fatal-signal reporter, under test), and
    // a Child::Signal landing in that pre-exec window would run host code in
    // the child -- a fake failure report printed into the shared stdout. The
    // child resets dispositions first and only then unblocks, so a signal sent
    // early stays pending and takes its default action.
    sigset_t all_signals;
    sigset_t parent_mask;
    sigfillset(&all_signals);
    common::PrepareForFork();   // see there: a child SIGKILLed inside fork() on macOS
    pthread_sigmask(SIG_SETMASK, &all_signals, &parent_mask);
    const pid_t pid = fork();
    if (pid != 0) {
        pthread_sigmask(SIG_SETMASK, &parent_mask, nullptr);
        spawn_lock.unlock();
    }
    if (pid < 0) {
        proc.spawn_error = std::string("fork: ") + std::strerror(errno);
        return proc;
    }

    if (pid == 0) {
        // Child. Plain C only from here: no C++ runtime, no exceptions, every
        // failure is _exit.
        setsid();  // Own session + process group (pgid == pid): killpg reaches
                   // the whole tree, since group membership is inherited by fork.

        // The host's caught signals back to default before anything unblocks
        // (exec would reset them anyway; this closes the window before it).
        // Ignored dispositions are left alone -- they survive exec by design.
        for (int sig = 1; sig < NSIG; ++sig) {
            struct sigaction current {};
            if (sigaction(sig, nullptr, &current) != 0) continue;
            const bool caught = (current.sa_flags & SA_SIGINFO) != 0 ||
                                (current.sa_handler != SIG_DFL && current.sa_handler != SIG_IGN);
            if (caught) signal(sig, SIG_DFL);
        }

        // The host ignores SIGPIPE (a dead gRPC peer must not kill it). An
        // ignored disposition survives exec and cannot be trapped back by sh,
        // so restore the default: `cmd | head` must die quietly, not print
        // EPIPE noise into model-visible output.
        signal(SIGPIPE, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);

        // Length comes from the literal's type: strlen is avoided along with
        // strerror, since this is a post-fork child of a multithreaded process
        // and only async-signal-safe calls are sound here.
        auto child_die = []<std::size_t N>(const char (&message)[N]) -> int {
            (void)!write(STDERR_FILENO, message, N - 1);
            (void)!write(STDERR_FILENO, "\n", 1);
            return 127;  // NOLINT(readability-magic-numbers): sh's "could not execute" status
        };

        // RLIMIT_CPU is a backstop for CPU-bound runaways; the wall-clock
        // deadline normally fires first. The grace keeps the two from racing on
        // a command that legitimately spends its budget. Launch() already
        // clamped both requests to the inherited hard caps, so these checks
        // are not expected to fire -- they stay as defense in depth: an
        // unchecked setrlimit failure would leave the child with no
        // CPU/file-size backstop at all, silently defeating the point.
        rlimit cpu_limit{};
        cpu_limit.rlim_cur = cpu_limit.rlim_max = cpu;
        if (setrlimit(RLIMIT_CPU, &cpu_limit) != 0) _exit(child_die("setrlimit(RLIMIT_CPU) failed"));

        rlimit fsize_limit{};
        fsize_limit.rlim_cur = fsize_limit.rlim_max = fsize;
        if (setrlimit(RLIMIT_FSIZE, &fsize_limit) != 0) {
            _exit(child_die("setrlimit(RLIMIT_FSIZE) failed"));
        }

        for (std::size_t i = 0; i < spec.pipes.size(); ++i) {
            // fds[i].child is exactly the end the plan named; dup2 clears
            // FD_CLOEXEC on the copy, which is what 0/1/2 want. A passthrough
            // fd > 2 needs the explicit clear below or exec closes it.
            const int source = fds[i].child.get();
            for (const auto& dup : spec.pipes[i].dups) {
                if (dup2(source, dup.child_fd) < 0) _exit(child_die("dup2 failed"));
                if (dup.clear_cloexec) fcntl(dup.child_fd, F_SETFD, 0);
            }
        }
        if (!stdin_covered) dup2(devnull.get(), STDIN_FILENO);

        if (chdir(cwd_string.c_str()) != 0) _exit(child_die("chdir to session cwd failed"));

        execve(exec_path.c_str(), argvp.data(), envp.data());

        // execve returns only on failure.
        if (errno == ENOENT) _exit(child_die("program not found"));
        if (errno == EACCES) _exit(child_die("program not executable"));
        _exit(child_die("failed to exec program"));
    }

    // Parent. The ScopedFd resets and release() calls cannot throw, but
    // TrackPgid can (a std::set insert, plus the first-use atexit
    // registration) -- and a throw past this point abandons a forked, live
    // child with its pgid registered in the sweep set. Contained: kill the
    // group and reap before propagating, so no caller ever inherits a
    // Launched that is half-built or a child nobody owns.
    try {
        for (auto& f : fds) f.child.reset();  // the child's ends are the child's now

        proc.ok = true;
        proc.pid = pid;
        proc.parent_fds.reserve(fds.size());
        for (auto& f : fds) proc.parent_fds.push_back(ScopedFd(f.parent.release()));
        TrackPgid(pid);
    } catch (...) {
        // Syscalls, not the RAII helpers: nothing here may throw from inside
        // a catch that is already cleaning up after a throw.
        // Nothing here may throw from inside a catch that is already cleaning
        // up after a throw: TerminateGroup is syscalls and a set erase.
        TerminateGroup(pid);
        throw;
    }
    return proc;
}

}  // namespace minimal::sidecar
