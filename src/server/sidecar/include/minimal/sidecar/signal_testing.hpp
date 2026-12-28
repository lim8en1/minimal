#pragma once

// Test seams for the module's signal delivery (process.cpp). Not part of the
// plugin SDK: tests include it to check WHEN a signal is sent, which no return
// value can show -- a kill of a reaped pid succeeds quietly or fails with
// ESRCH, and the harm lands on whatever process holds the number next.

#include <sys/types.h>

#include <functional>

namespace minimal::sidecar::testing {

struct SentSignal {
    pid_t target = 0;
    bool group = false;  // killpg(target) rather than kill(target)
    int sig = 0;
};

// Called with every signal the module delivers (not its signal-0 membership
// probes), just before the kill/killpg, under the lock that serializes the
// module's signals and reaps: an observer that checks waitid(..., WNOWAIT)
// sees the target exactly as the kill will. It must not call back into the
// module. An empty function removes it.
void SetSignalObserverForTesting(std::function<void(const SentSignal&)> observer);

// Runs the process-exit sweep now, over whatever the tracked set holds.
void SweepProcessGroupsForTesting();

// Whether a live (non-zombie) process is in group `pgid`: a listing, not a
// signal, so a test may ask it of a group whose leader is already reaped.
bool GroupHasLiveMemberForTesting(pid_t pgid);

}  // namespace minimal::sidecar::testing
