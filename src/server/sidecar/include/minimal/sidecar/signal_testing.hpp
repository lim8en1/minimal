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

// Called with every kill/killpg the module makes, just before it is made, under
// the lock that serializes the module's signals and reaps: an observer that
// checks waitid(..., WNOWAIT) sees the target exactly as the kill will. It must
// not call back into the module. An empty function removes it.
void SetSignalObserverForTesting(std::function<void(const SentSignal&)> observer);

// Runs the process-exit sweep now, over whatever the tracked set holds.
void SweepProcessGroupsForTesting();

}  // namespace minimal::sidecar::testing
