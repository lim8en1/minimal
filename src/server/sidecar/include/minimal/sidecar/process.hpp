#pragma once

// Sidecar process machinery: the one implementation of the dangerous parts
// (fork + execve, never posix_spawn -- setrlimit is not async-signal-safe, so
// the rlimits must run in the child before exec), shared by every plugin that
// spawns processes. Before this module, tools-bash and tools-python each
// carried a near-identical copy (python's was literally "modeled on" bash's);
// both now delegate here. Living in the SHARED server core matters beyond
// deduplication: the process-global pgid set and its atexit sweep are globals,
// and one copy means ONE sweep that knows about every child in the process,
// not two independent sets that each kill only half the orphans.
//
// The launcher is shaped around pipes, because that is all a child process
// ever negotiates: the caller describes which pipe ends land on which child
// fds, and the parent keeps the opposite ends. Every caller's shape -- bash's
// merged stdout+stderr plus an fd-9 state channel, the python interpreter's
// protocol stdin/stdout plus a diagnostics pipe, a one-shot captured run --
// is a PipePlan list over the same fork/exec/rlimit skeleton.
//
// See ARCHITECTURE.md "Core tools" for the security rationale (no allowlist;
// the permission gate is the boundary).

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/resource.h>
#include <sys/types.h>
#include "minimal/common/units.hpp"
#include "minimal/sidecar/policy.hpp"

namespace minimal::sidecar {

// RAII fd owned by whichever runner drains the launched process.
class ScopedFd {
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) : fd_(fd) {}
    ~ScopedFd();
    ScopedFd(ScopedFd&& other) noexcept;
    ScopedFd& operator=(ScopedFd&& other) noexcept;
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    int get() const { return fd_; }
    // Yields ownership: returns the fd and stops tracking it.
    int release() { return std::exchange(fd_, -1); }
    void reset();

private:
    int fd_ = -1;
};

// One pipe between parent and child. The child receives `child_end`, dup2'd
// onto every fd in `dups` (a merged stdout+stderr is two dups of one write
// end). `clear_cloexec` applies to the child's copy AFTER the dup2: dup2 is a
// no-op when source and target are the same fd, so a passthrough fd > 2 (the
// bash state channel on fd 9, the python protocol stdout on fd 3) needs the
// explicit clear or exec closes it. The parent automatically keeps the
// opposite end.
struct PipePlan {
    enum class ChildEnd { kRead, kWrite };
    struct Dup {
        int child_fd = -1;
        bool clear_cloexec = false;
    };
    ChildEnd child_end = ChildEnd::kWrite;
    std::vector<Dup> dups;
};

// LaunchSpec::cpu_seconds backing up a wall-clock `deadline`: the deadline
// plus kCpuBackstopGrace, rounded down to whole seconds; 0 (no limit) when
// there is no deadline to back up.
inline std::int64_t CpuBackstopSeconds(std::chrono::milliseconds deadline) {
    if (deadline <= std::chrono::milliseconds::zero()) return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(deadline + kCpuBackstopGrace).count();
}

struct LaunchSpec {
    // argv[0] is resolved against the PROCESS's PATH when it contains no '/'
    // (execve does no PATH resolution); resolution failure is a spawn error,
    // reported in the parent, before any fork.
    std::vector<std::string> argv;
    std::filesystem::path cwd;
    // The child's FULL environment (not a delta): envp is built solely from
    // this map, sorted for deterministic order.
    std::map<std::string, std::string> env;
    // Parent ends come back in this order: parent_fds[i] is the end of
    // pipes[i] the child did NOT receive.
    std::vector<PipePlan> pipes;
    // When no Dup targets fd 0, the child's stdin is /dev/null -- without
    // this, a child inherits the server's stdin and any command that reads
    // fd 0 blocks until the deadline.
    std::int64_t cpu_seconds = 0;  // 0 = unlimited; clamped to the host's hard cap by Launch()
                                   // (CpuBackstopSeconds sizes it from a deadline)
    std::int64_t file_size_bytes = kFileSizeBackstopBytes;  // RLIMIT_FSIZE backstop, 0 = unlimited; clamped likewise
    // A process shared by every session (an MCP stdio server): it is told the
    // server (MINIMAL_SERVER) but no session or group, whichever session's
    // thread happens to start it -- see launch_context.hpp.
    bool shared = false;
};

// The parent-side handles of a launched process. All fds are O_CLOEXEC and
// belong to THIS process only. The child setsid()s, so pgid == pid and
// KillProcessGroup reaches the whole tree; the pid is tracked in the
// process-global pgid set (atexit sweep) from launch until ForgetPgid.
struct Launched {
    bool ok = false;
    std::string spawn_error;
    pid_t pid = -1;
    std::vector<ScopedFd> parent_fds;
    // Non-empty when a backstop was clamped to the host's hard cap (see
    // ClampRlimit): one line per clamp, naming the limit, what was requested,
    // and what the child will actually run under. Callers log it; the spawn
    // still succeeds -- a degraded backstop beats a dead child.
    std::string warnings;
};

Launched Launch(const LaunchSpec& spec);

// The largest value setrlimit(resource) can actually set in a child of THIS
// process: `requested` clamped to `hard_cap` (an RLIM_INFINITY hard cap never
// clamps). The launcher calls this with the limit's inherited rlim_max so a
// request above it degrades to the cap instead of dying at the child's
// setrlimit check (EPERM: a hard limit cannot be raised). Appends a
// human-readable line to `*warnings` when it clamps; `warnings` may be null.
rlim_t ClampRlimit(rlim_t requested, rlim_t hard_cap, std::string* warnings);

// Every signal below goes out only while `pid` is still this process's
// unreaped child (alive, or a zombie): from the reap on, the pid -- and the
// pgid it led -- may name an unrelated process. For anything else they send
// nothing.

// SIGKILL the process group, plus the pid itself to cover the fork-to-setsid
// window (between them the child's pgid is still ours and killpg finds no
// such group). Does NOT reap; the caller waitpids.
void KillProcessGroup(pid_t pid);

// Asks the process group to stop: SIGTERM to the group (the pid alone in the
// fork-to-setsid window), then waits up to kTerminateGrace for the whole group
// to be gone. The leader is reaped only then -- until no member is left alive
// it stays unreaped (a zombie once it exits), so the group's id cannot be
// reused before the caller kills what is left. `*status` receives the
// leader's wait status when it was reaped.
//   reaped      -- the leader was reaped, and no member was left alive;
//   group_left  -- the leader exited but a member outlived the grace; the
//                  leader is NOT reaped: the caller SIGKILLs the group and
//                  reaps it (ReapAfterKill), as when neither flag is set;
//   reap_error  -- waitid/waitpid failed (ECHILD in practice: reaped
//                  elsewhere): nothing is ours to reap or signal, and the
//                  status is meaningless.
// `wait_slice`, when given, replaces the plain sleep between probes and must
// return within about kReapPollInterval: DrainAndReap reads the pipes there,
// so a child writing on its way out is not blocked on a full pipe until the
// grace ends, and what it wrote is kept.
struct StopResult {
    bool reaped = false;
    bool group_left = false;
    bool reap_error = false;
};
StopResult RequestStop(pid_t pid, int* status, const std::function<void()>& wait_slice = {});

// SIGKILL the process group, then bounded-reap: WNOHANG polling for up to
// 5 s (a D-state child never becomes reapable, and a blocking waitpid would
// park a session worker forever). Returns false when the child was not
// reaped within the budget -- the caller decides whether that is worth
// logging; the child is a zombie at worst, never a hang. ECHILD counts as
// reaped: the child is gone (reaped elsewhere), no residue, not a failure.
bool ReapAfterKill(pid_t pid);

// The process-global pgid set + atexit sweep. THE SWEEP IS A BACKSTOP FOR
// PROCESS EXIT, not a teardown mechanism: only process exit orphans setsid'd
// children (detached watchers die with the process; their children would be
// reparented and run to completion). Pids are tracked at launch and leave the
// set when the module reaps them; the sweep still kills only those that are
// unreaped children at that moment, so a pid reaped some other way (a raw
// waitpid) is skipped, not signalled after reuse.
void TrackPgid(pid_t pid);
void ForgetPgid(pid_t pid);

// The whole end-of-life for a child that is still ours: RequestStop (SIGTERM,
// a grace), SIGKILL what is left, bounded reap, and unregister its pgid -- the
// steps every owner used to spell out by hand (and which, split, leave a stale
// pgid that pid reuse turns into a wrong-target kill at process exit). True
// when the child was reaped (or was already gone); false when it outlived the
// post-kill budget (a D-state child).
// The pgid is forgotten either way. Call only while the pid is still ours --
// never after an external waitpid reaped it, when the number may be recycled.
bool TerminateGroup(pid_t pid);

// RAII owner of one launched child. Destruction terminates the group unless the
// child was already reaped or released, so no early return or exception between
// Launch and the owner's own teardown can orphan a process group.
//
// Safe to share between threads: the pid is claimed by an atomic exchange, so
// however many threads reach Terminate()/TerminateAfter()/MarkReaped() for one
// child, at most one of them stops it, and Signal() racing a stop never
// reaches a pid the module reaped. A pid the OWNER reaps with its own waitpid
// (then MarkReaped) is outside that lock: no Signal() may run concurrently
// with that waitpid.
class Child {
public:
    Child() = default;
    explicit Child(pid_t pid) : pid_(pid) {}
    ~Child() { Terminate(); }
    Child(Child&& other) noexcept : pid_(other.pid_.exchange(-1)) {}
    Child& operator=(Child&& other) noexcept {
        if (this != &other) {
            Terminate();
            pid_.store(other.pid_.exchange(-1));
        }
        return *this;
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    pid_t pid() const { return pid_.load(); }
    bool valid() const { return pid_.load() > 0; }

    // Idempotent: terminates and forgets once, later calls do nothing (so a
    // recycled pid is never signalled twice). Returns TerminateGroup's result;
    // true when there was nothing to do.
    bool Terminate() {
        const pid_t pid = pid_.exchange(-1);
        return pid > 0 ? TerminateGroup(pid) : true;
    }

    // The owner reaped the child itself (a waitpid it already did): stop
    // tracking without signalling, and unregister the pgid.
    void MarkReaped() {
        const pid_t pid = pid_.exchange(-1);
        if (pid > 0) ForgetPgid(pid);
    }

    // Sends `sig` to the child's process group (or, when the group does not exist
    // yet -- the fork-to-setsid window -- to the pid itself) -- but only while
    // the child is running: an exited child is left unreaped for the owner's
    // stop (which reaps it once its group is empty, or kills what is left),
    // and one reaped elsewhere is released. False when nothing was delivered.
    bool Signal(int sig);

    // Waits up to `grace` for the child and its group to exit on their own
    // (after a Signal), then SIGKILLs whatever is left -- the caller's signal
    // and this grace were the ask, so no second SIGTERM and grace (Terminate's)
    // follow. Never signals a pid that is no longer our child. True when the
    // child is gone (exited within the grace, or reaped), or when another
    // owner claimed it meanwhile (that owner finishes the stop).
    bool TerminateAfter(std::chrono::milliseconds grace);

private:
    std::atomic<pid_t> pid_{-1};
};

// This process's own environment as a LaunchSpec::env map -- for a child that
// should inherit everything (operator-configured commands such as hook
// actions), not an allowlisted subset.
std::map<std::string, std::string> CurrentEnvironment();

// Resolves a program name against the PROCESS's PATH (absolute paths and
// anything containing '/' pass through). Empty on failure.
std::string ResolveOnPath(const std::string& name);
// The same search over an explicit colon-separated PATH -- for a child whose
// own environment names a different PATH than this process's.
std::string ResolveOnPath(const std::string& name, std::string_view path);

}  // namespace minimal::sidecar
