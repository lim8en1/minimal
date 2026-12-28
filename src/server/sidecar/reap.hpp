#pragma once

// Module-private: the one way this module reaps a launched child (process.cpp
// has the rule it keeps).

#include <sys/types.h>

namespace minimal::sidecar {

// waitpid(pid, status, WNOHANG), serialized with every signal the module sends,
// so a signal is never sent between a reap and the check that would have seen
// it. A reaped (or ECHILD) pid leaves the tracked set in the same step. Same
// return and errno as waitpid; pid <= 0 is ECHILD, never "any child".
pid_t ReapIfExited(pid_t pid, int* status);

}  // namespace minimal::sidecar
