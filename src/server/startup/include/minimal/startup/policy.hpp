#pragma once

// startup policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>

namespace minimal::startup {

// How long the server may take from start to listening before it exits
// (startup_deadline.hpp). A cold start takes seconds; a spawning client gives
// up at 25 s (client policy kServerStartupTimeout). This is well past both: it
// only ends a process that is stuck, so a slow manual start is never killed.
inline constexpr std::chrono::seconds kStartupDeadline{60};

// At exit, how long the server waits quietly for a background model list
// refresh still running before it logs what it is waiting for. The wait
// itself is not cut short -- the refresh uses objects that die at exit --
// but is short: every fetch the refresh makes is a pending task, cancelled
// before the wait, and stops within the HTTP client's abort poll (~1 s).
// Reaching this means something other than a fetch is slow.
inline constexpr std::chrono::seconds kWarmupExitWait{15};

}  // namespace minimal::startup
