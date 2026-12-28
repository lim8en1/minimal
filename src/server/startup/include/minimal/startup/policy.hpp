#pragma once

// startup policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

namespace minimal::startup {

// A pattern-rule list longer than this draws a sanity warning: resolve cost
// grows with the list, and a list this long is almost always a mis-paste.
inline constexpr std::size_t kPatternRuleCountWarning = 200;

// settings.json max_concurrent_subagents above this draws a warning, never a
// refusal: past it the task has outgrown the harness (ARCHITECTURE.md,
// "Subagents"), but that is the operator's call.
inline constexpr int kSubagentLimitWarning = 8;

// How long the server may take from start to listening before it exits
// (startup_deadline.hpp). A cold start takes seconds; a spawning client gives
// up at 25 s (client policy kServerStartupTimeout). This is well past both: it
// only ends a process that is stuck, so a slow manual start is never killed.
inline constexpr std::chrono::seconds kStartupDeadline{60};

// At exit, how long the server waits for the model warm-up still running
// (after plugin shutdown has abandoned a plugin's download in it) before
// leaving it behind: a listing fetch finishes within its own transport
// timeout (10 s), and only a catalog ignoring that is left past this.
inline constexpr std::chrono::seconds kWarmupExitWait{15};

}  // namespace minimal::startup
