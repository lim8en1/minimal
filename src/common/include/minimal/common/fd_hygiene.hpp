#pragma once

#include <cstddef>

namespace minimal::common {

// Marks every open file descriptor above stdio close-on-exec, so a child
// spawned later (bash commands, MCP stdio servers, hook actions) inherits only
// the descriptors its spawner explicitly dups -- the server's gRPC, SQLite and
// log descriptors stop leaking into everything the harness runs.
//
// Call once at serve-stage start, after every long-lived descriptor is open and
// before the RPC server listens. Best-effort: a platform without a self-fd
// listing returns 0 and the pre-sweep inheritance behavior stands (the known
// gap this closes).
//
// Returns the number of descriptors newly marked.
std::size_t MarkInheritedFdsCloseOnExec();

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
