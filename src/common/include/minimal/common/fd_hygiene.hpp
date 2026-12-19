#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace minimal::common {

// Marks every open file descriptor above stdio close-on-exec, so a child
// spawned later (bash commands, MCP stdio servers, hook actions) inherits only
// the descriptors its spawner explicitly dups -- the server's gRPC, SQLite and
// log descriptors stop leaking into everything the harness runs.
//
// Call once at serve-stage start, after every long-lived descriptor is open --
// including the RPC server's listen socket, so AFTER it listens: sweeping
// before let gRPC's socket escape. Best-effort: a platform without a self-fd
// listing returns 0 and the pre-sweep inheritance behavior stands (the known
// gap this closes).
//
// Returns the number of descriptors newly marked.
std::size_t MarkInheritedFdsCloseOnExec();

// Raises the soft RLIMIT_NOFILE to kOpenFileLimitTarget (policy.hpp), or the
// hard limit if lower -- and on macOS no higher than kern.maxfilesperproc,
// the most setrlimit accepts there. One server process
// holds every session's descriptors (bash tasks' pipes, provider sockets,
// client streams), and the soft limit it inherits is often macOS's 256: a
// review fan-out of 19 background launches exhausted it, and the next turn
// failed opening secrets.json with EMFILE. Children inherit the raised limit.
// Returns {before, after} when it raised the limit; nullopt when it was
// already there or the platform refused.
struct OpenFileLimit {
    std::uint64_t before = 0;
    std::uint64_t after = 0;
};
std::optional<OpenFileLimit> RaiseOpenFileLimit();

// Call before every fork() of a process that may have other threads running.
// macOS: libSystem's fork child handler initializes libnotify's globals
// through a run-once gate. If another thread is inside that gate's FIRST run
// when fork() happens (localtime/tzset -- one log line's timestamp -- is
// enough to start it), the child inherits a gate stuck "in progress" and
// aborts in its fork handler, before any of the caller's code runs; with
// signals blocked across the fork, the kernel force-kills it with SIGKILL.
// Initializing libnotify once, here, before the first fork leaves no first
// run to race. Idempotent and cheap; a no-op elsewhere.
void PrepareForFork();

}  // namespace minimal::common
