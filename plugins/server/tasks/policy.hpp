#pragma once

// tasks policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

namespace minimal::tasks {

// Finished tasks kept per session, newest first: enough to see what just
// happened -- the operator's question -- without the index growing with
// every command a long session backgrounds. Running tasks are never pruned
// (their producers cap them).
inline constexpr std::size_t kMaxFinishedPerSession = 20;

// Pushes for a burst of task events (several commands backgrounded in one
// round) coalesce over this window: one update, still faster than the eye.
inline constexpr std::chrono::milliseconds kPushDebounce{50};

}  // namespace minimal::tasks
