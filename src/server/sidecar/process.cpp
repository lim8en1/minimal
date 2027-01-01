#include "minimal/sidecar/process.hpp"

#include "minimal/sidecar/launch_context.hpp"

#include "minimal/common/env.hpp"
#include "minimal/common/fd_hygiene.hpp"
#include "minimal/sidecar/policy.hpp"
#include "minimal/sidecar/signal_testing.hpp"
#include "reap.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <set>
#include <vector>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <dirent.h>
#endif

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

// --- Signals and reaps: one lock, one rule ----------------------------------------------
//
// A pid stays ours -- the kernel cannot hand the number to another process --
// from fork until the reap, zombie time included; a group whose leader we have
// not reaped cannot be re-formed under the same id either. So every signal
// this module sends goes out only while waitid(WNOWAIT) still finds the target
// as our child, and with g_child_mu held from that check through the kill. Every
// reap this module does takes the same lock, so no reap can fall between the
// check and the kill. (A reap outside the module -- a raw waitpid -- is caught
// by the check itself; it can only race it, not be missed by it.)

namespace {

std::mutex g_child_mu;  // the check-then-kill and every reap; guards the two below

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

std::function<void(const testing::SentSignal&)>& Observer() {
    // Leaked for the same reason as the set: the sweep may consult it at exit.
    static auto* const observer = new std::function<void(const testing::SentSignal&)>;
    return *observer;
}

// Alive, or exited and not yet reaped: either way the id is still ours.
bool StillOurChild(pid_t pid) {
    siginfo_t info{};
    while (waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        if (errno != EINTR) return false;  // ECHILD: reaped already, or never ours
    }
    return true;
}

int Send(pid_t target, bool group, int sig) {
    if (Observer()) Observer()(testing::SentSignal{target, group, sig});
    return group ? killpg(target, sig) : kill(target, sig);
}

enum class Reach {
    // The group, and the pid only if the group does not exist yet (the
    // fork-to-setsid window). Not both: a child that handles the first copy
    // before the second lands sees TWO signals -- a python interpreter
    // reports the spare one as a second, idle interrupt.
    kGroupElsePid,
    // The group and the pid: for SIGKILL, where a second copy costs nothing
    // and a child still in the fork-to-setsid window must not be missed.
    kGroupAndPid,
};

// g_child_mu held, and `pid` checked to be our unreaped child. True when
// either call delivered.
bool DeliverLocked(pid_t pid, int sig, Reach reach) {
    const bool group_ok = Send(pid, true, sig) == 0;
    if (reach == Reach::kGroupElsePid && group_ok) return true;
    const bool pid_ok = Send(pid, false, sig) == 0;
    return group_ok || pid_ok;
}

// False when nothing was delivered -- above all when the pid is not (or no
// longer) our unreaped child. pid <= 0 is never a child: kill(0)/killpg(0)
// would reach our own process group and kill(-1) every process we may signal.
bool SignalOwned(pid_t pid, int sig, Reach reach) {
    std::lock_guard<std::mutex> lock(g_child_mu);
    if (pid <= 0 || !StillOurChild(pid)) return false;
    return DeliverLocked(pid, sig, reach);
}

// Signals `pid` only while it is running: an exited child (a zombie) is left
// for its owner's stop, which reaps it only once its group is empty.
enum class SignalIfRunningResult { kSent, kNotSent, kExited, kGone };
SignalIfRunningResult SignalIfRunning(pid_t pid, int sig) {
    if (pid <= 0) return SignalIfRunningResult::kGone;
    std::lock_guard<std::mutex> lock(g_child_mu);
    siginfo_t info{};
    while (waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        if (errno != EINTR) return SignalIfRunningResult::kGone;
    }
    if (info.si_pid == pid) return SignalIfRunningResult::kExited;
    return DeliverLocked(pid, sig, Reach::kGroupElsePid) ? SignalIfRunningResult::kSent
                                                         : SignalIfRunningResult::kNotSent;
}

// Whether any process in group `pgid` is alive, zombies excluded: asked while
// the group's leader is an unreaped zombie, the one state in which a group's
// id is held without a live process holding it. killpg(pgid, 0) cannot ask
// this portably -- Linux counts the zombie leader as a member it can signal.
bool GroupHasLiveMember(pid_t pgid) {
#if defined(__APPLE__)
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, pgid};
    std::size_t size = 0;
    if (sysctl(mib, std::size(mib), nullptr, &size, nullptr, 0) == 0) {
        // The size query leaves headroom for a group that grows meanwhile.
        std::vector<kinfo_proc> procs(size / sizeof(kinfo_proc) + 1, kinfo_proc{});
        size = procs.size() * sizeof(kinfo_proc);
        if (sysctl(mib, std::size(mib), procs.data(), &size, nullptr, 0) == 0) {
            procs.resize(size / sizeof(kinfo_proc));
            for (const auto& proc : procs) {
                if (proc.kp_eproc.e_pgid == pgid && proc.kp_proc.p_stat != SZOMB) return true;
            }
            return false;
        }
    }
    // Unlistable: macOS's killpg skips zombies (EPERM when only they are left).
    // A signal-0 probe, so not one of the module's signals.
    return killpg(pgid, 0) == 0;
#elif defined(__linux__)
    DIR* proc = opendir("/proc");
    // No /proc: assume a member is left. The caller then waits out the grace
    // and kills the group -- slower, but never a survivor, and the zombie
    // leader keeps the kill on this group.
    if (proc == nullptr) return true;
    bool live = false;
    while (const dirent* entry = readdir(proc)) {
        char* end = nullptr;
        const long pid = std::strtol(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0' || pid <= 0) continue;
        // stdio, not ifstream: the process can exit between readdir and the read.
        std::FILE* file = std::fopen(("/proc/" + std::string(entry->d_name) + "/stat").c_str(), "re");
        if (file == nullptr) {
            // Gone between readdir and the open: skip it. Anything else
            // (EMFILE, EACCES) says nothing about it, so it may be a live
            // member -- answered as a missing /proc is.
            if (errno != ENOENT && errno != ESRCH) {
                live = true;
                break;
            }
            continue;
        }
        // The whole record, not a line: comm is written verbatim and may hold
        // a newline, which would end a getline() inside it -- before the ')'
        // -- and make a live member unparsable, so invisible. NUL is the
        // delimiter only because no byte of the record can be one, so
        // getdelim reads to EOF.
        char* line = nullptr;
        std::size_t capacity = 0;
        const bool read = getdelim(&line, &capacity, '\0', file) > 0;
        std::fclose(file);
        // "pid (comm) state ppid pgrp ...": comm may hold spaces, parens and
        // newlines, so the fields are read after the LAST ')'.
        const char* paren = read ? std::strrchr(line, ')') : nullptr;
        char state = 0;
        int ppid = 0;
        int pgrp = 0;
        const bool parsed = paren != nullptr && std::sscanf(paren + 1, " %c %d %d", &state, &ppid, &pgrp) == 3;
        std::free(line);
        if (parsed && pgrp == pgid && state != 'Z' && state != 'X') {
            live = true;
            break;
        }
    }
    closedir(proc);
    return live;
#else
    return true;  // no way to tell a zombie leader from a live member: as without /proc
#endif
}

void SweepProcessGroups() {
    std::lock_guard<std::mutex> lock(g_child_mu);
    // Only groups whose leader is still ours: a pid in the set whose reap went
    // around the module may belong to someone else by now, here or in any other
    // process on the machine.
    for (const pid_t pid : Pgids()) {
        if (pid > 0 && StillOurChild(pid)) {
            Send(pid, true, SIGKILL);
            Send(pid, false, SIGKILL);
        }
    }
    // No reaping: at exit, children become init's problem.
}

}  // namespace

pid_t ReapIfExited(pid_t pid, int* status) {
    if (pid <= 0) {  // waitpid(0) and waitpid(-1) would reap someone else's child
        errno = ECHILD;
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_child_mu);
    const pid_t rc = waitpid(pid, status, WNOHANG);
    const int saved = errno;
    if (rc == pid || (rc < 0 && saved == ECHILD)) Pgids().erase(pid);
    errno = saved;
    return rc;
}

namespace testing {
void SetSignalObserverForTesting(std::function<void(const SentSignal&)> observer) {
    std::lock_guard<std::mutex> lock(g_child_mu);
    Observer() = std::move(observer);
}

void SweepProcessGroupsForTesting() { SweepProcessGroups(); }

bool GroupHasLiveMemberForTesting(pid_t pgid) { return GroupHasLiveMember(pgid); }
}  // namespace testing

void TrackPgid(pid_t pid) {
    // Registered on first use, after the first fork exists to clean up after.
    static const bool registered = [] {
        std::atexit(SweepProcessGroups);
        return true;
    }();
    (void)registered;
    std::lock_guard<std::mutex> lock(g_child_mu);
    Pgids().insert(pid);
}

void ForgetPgid(pid_t pid) {
    std::lock_guard<std::mutex> lock(g_child_mu);
    Pgids().erase(pid);
}

void KillProcessGroup(pid_t pid) {
    // killpg reaches the whole tree once setsid() has run. kill() covers the
    // window before it: between fork() and setsid() the child's pgid is still
    // ours, so killpg(pid, ...) finds no such group, fails ESRCH, and would
    // leave a blocking waitpid below waiting for a process nothing killed.
    SignalOwned(pid, SIGKILL, Reach::kGroupAndPid);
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
        const pid_t rc = ReapIfExited(pid, &status);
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

namespace {

// One stop in progress, polled: the leader is peeked, not reaped, so an exited
// leader stays a zombie -- its id still ours, as a pid and as the group's id --
// and is reaped only once no member of its group is left alive. A member that
// outlives the stop is the caller's to kill, through that anchor.
enum class StopProgress { kRunning, kMembersLeft, kReaped, kGone };

class StopWatch {
public:
    explicit StopWatch(pid_t pid) : pid_(pid) {}

    // `final_probe`: the caller's last poll before it gives up, so the
    // member probe runs whatever its interval says -- a member that died
    // since the last probe must not read as one left.
    StopProgress Poll(int* status, bool final_probe = false) {
        if (!leader_exited_) {
            siginfo_t info{};
            while (waitid(P_PID, static_cast<id_t>(pid_), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
                if (errno != EINTR) return StopProgress::kGone;  // ECHILD: reaped elsewhere
            }
            leader_exited_ = info.si_pid == pid_;
            if (!leader_exited_) return StopProgress::kRunning;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!final_probe && now < next_probe_) return StopProgress::kMembersLeft;
        next_probe_ = now + kGroupMemberProbeInterval;
        if (GroupHasLiveMember(pid_)) return StopProgress::kMembersLeft;
        pid_t rc = 0;
        do {
            rc = ReapIfExited(pid_, status);
        } while (rc < 0 && errno == EINTR);
        return rc == pid_ ? StopProgress::kReaped : StopProgress::kGone;
    }

    bool leader_exited() const { return leader_exited_; }

private:
    pid_t pid_;
    bool leader_exited_ = false;
    std::chrono::steady_clock::time_point next_probe_{};
};

}  // namespace

StopResult RequestStop(pid_t pid, int* status, const std::function<void()>& wait_slice) {
    StopResult result;
    SignalOwned(pid, SIGTERM, Reach::kGroupElsePid);
    StopWatch watch(pid);
    const auto deadline = std::chrono::steady_clock::now() + kTerminateGrace;
    while (true) {
        const bool last = std::chrono::steady_clock::now() >= deadline;
        switch (watch.Poll(status, last)) {
            case StopProgress::kReaped:
                result.reaped = true;
                return result;
            case StopProgress::kGone:
                result.reap_error = true;
                return result;
            case StopProgress::kRunning:
            case StopProgress::kMembersLeft:
                break;
        }
        if (last) break;
        if (wait_slice) {
            wait_slice();
        } else {
            poll(nullptr, 0, static_cast<int>(kReapPollInterval.count()));
        }
    }
    result.group_left = watch.leader_exited();
    return result;
}

bool TerminateGroup(pid_t pid) {
    // Ask first, then force: what is left after the grace is killed.
    int status = 0;
    const StopResult stop = RequestStop(pid, &status);
    if (stop.reaped || stop.reap_error) {  // done, or gone already (ECHILD)
        ForgetPgid(pid);
        return true;
    }
    // The leader is unreaped -- alive, or a zombie whose group outlived the
    // grace -- so the id still names this group for the kill.
    const bool killed = ReapAfterKill(pid);
    ForgetPgid(pid);
    return killed;
}

bool Child::Signal(int sig) {
    const pid_t pid = pid_.load();
    switch (SignalIfRunning(pid, sig)) {
        case SignalIfRunningResult::kSent:
            return true;
        case SignalIfRunningResult::kGone: {
            // Reaped elsewhere (or never ours): nothing left to own.
            pid_t expected = pid;
            if (pid > 0 && pid_.compare_exchange_strong(expected, -1)) ForgetPgid(pid);
            return false;
        }
        case SignalIfRunningResult::kExited:  // left unreaped for the owner's stop
        case SignalIfRunningResult::kNotSent:
            return false;
    }
    return false;
}

bool Child::TerminateAfter(std::chrono::milliseconds grace) {
    const pid_t pid = pid_.load();
    if (pid <= 0) return true;
    const auto deadline = std::chrono::steady_clock::now() + grace;
    StopWatch watch(pid);
    int status = 0;
    while (true) {
        if (pid_.load() != pid) return true;  // another owner claimed it
        const bool last = std::chrono::steady_clock::now() >= deadline;
        const StopProgress progress = watch.Poll(&status, last);
        if (progress == StopProgress::kReaped || progress == StopProgress::kGone) {
            pid_t expected = pid;
            if (pid_.compare_exchange_strong(expected, -1)) ForgetPgid(pid);
            return true;
        }
        if (last) break;
        poll(nullptr, 0, static_cast<int>(kReapPollInterval.count()));
    }
    const pid_t claimed = pid_.exchange(-1);
    if (claimed <= 0) return true;
    // Unreaped: alive past the grace, or a zombie anchoring a group with a
    // member left.
    const bool killed = ReapAfterKill(claimed);
    ForgetPgid(claimed);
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
            // Absolute: Launch execs it after chdir to the session's cwd, where
            // a relative entry names another file than the one checked here.
            // Executable: a plain file would stop the search, then fail exec,
            // while a later entry has the program -- what execvp skips too.
            const auto candidate = std::filesystem::absolute(std::filesystem::path(dir) / name, ec);
            if (!ec && std::filesystem::is_regular_file(candidate, ec) &&
                ::faccessat(AT_FDCWD, candidate.c_str(), X_OK, AT_EACCESS) == 0) {
                return candidate.string();
            }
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

    // Every dup2 target is below `fd_floor`, and every source is moved to or
    // above it first (in the child): a pipe end the parent was handed as a
    // low fd -- fd 0-2 closed in a daemonised server -- would otherwise be a
    // target an earlier dup2 overwrites, or its own target, where dup2 is a
    // no-op that leaves FD_CLOEXEC set and exec closes it.
    int fd_floor = STDERR_FILENO + 1;
    for (const auto& plan : spec.pipes) {
        for (const auto& dup : plan.dups) fd_floor = std::max(fd_floor, dup.child_fd + 1);
    }
    std::vector<int> moved(spec.pipes.size(), -1);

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
    //
    // fork, not posix_spawn, for the setrlimit backstops (clamped above, set
    // in the child below): no spawn attribute sets a limit, and macOS has no
    // prlimit to set one from outside. The cost is ASan-only: under AddressSanitizer on macOS a
    // libSystem fork handler's allocation can find ASan's stack-depot lock
    // held by another thread and abort, so a sanitizer test run sometimes
    // sees a child SIGKILLed before it ran a line. Builds without ASan do not.
    sigset_t all_signals;
    sigset_t parent_mask;
    sigfillset(&all_signals);
    common::PrepareForFork();   // see there: a child SIGKILLed inside fork() on macOS
    pthread_sigmask(SIG_SETMASK, &all_signals, &parent_mask);
    const pid_t pid = fork();
    const int fork_errno = errno;  // before the calls below, which may change it
    if (pid != 0) {
        pthread_sigmask(SIG_SETMASK, &parent_mask, nullptr);
        spawn_lock.unlock();
    }
    if (pid < 0) {
        proc.spawn_error = std::string("fork: ") + std::strerror(fork_errno);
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

        // Sources above every target first (fd_floor): the copies are
        // O_CLOEXEC, so they close at exec and only the dup2 targets stay.
        for (std::size_t i = 0; i < spec.pipes.size(); ++i) {
            moved[i] = fcntl(fds[i].child.get(), F_DUPFD_CLOEXEC, fd_floor);
            if (moved[i] < 0) _exit(child_die("fcntl(F_DUPFD_CLOEXEC) failed"));
        }
        int devnull_moved = -1;
        if (!stdin_covered) {
            devnull_moved = fcntl(devnull.get(), F_DUPFD_CLOEXEC, fd_floor);
            if (devnull_moved < 0) _exit(child_die("fcntl(F_DUPFD_CLOEXEC) failed"));
        }
        for (std::size_t i = 0; i < spec.pipes.size(); ++i) {
            // moved[i] is the end the plan named, never one of the targets;
            // dup2 clears FD_CLOEXEC on the copy, which is what 0/1/2 want. A
            // passthrough fd > 2 needs the explicit clear below or exec closes it.
            for (const auto& dup : spec.pipes[i].dups) {
                if (dup2(moved[i], dup.child_fd) < 0) _exit(child_die("dup2 failed"));
                if (dup.clear_cloexec) fcntl(dup.child_fd, F_SETFD, 0);
            }
        }
        if (devnull_moved >= 0) dup2(devnull_moved, STDIN_FILENO);

        if (chdir(cwd_string.c_str()) != 0) _exit(child_die("chdir to session cwd failed"));

        execve(exec_path.c_str(), argvp.data(), envp.data());

        // execve returns only on failure.
        if (errno == ENOENT) _exit(child_die("program not found"));
        if (errno == EACCES) _exit(child_die("program not executable"));
        if (errno == E2BIG) _exit(child_die("argument list and environment too long"));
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
        // Nothing here may throw from inside a catch that is already cleaning
        // up after a throw: ReapAfterKill is syscalls and a set erase (no
        // grace -- RequestStop's group listing allocates -- for a child that
        // has not run a line of the caller's command yet).
        ReapAfterKill(pid);
        ForgetPgid(pid);
        throw;
    }
    return proc;
}

}  // namespace minimal::sidecar
