#pragma once

// auto-naming policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::auto_naming {

// Titling jobs queued while the model answers: one per new session, so a
// few dozen pending means titling has stalled, not that work is waiting.
inline constexpr std::size_t kJobQueueSize = 64;

// The titling call: a title is a handful of words, so a few dozen output
// tokens; the first messages it reads are cut to this many characters --
// enough to see what the session is about.
inline constexpr int kDefaultMaxTokens = 64;
inline constexpr int kDefaultInputCharBudget = 2000;

// How many groups the worker remembers having tried to title before it
// forgets them all. Forgetting costs at most one more try for a group whose
// title failed; remembering is a few dozen bytes per group, so this bounds a
// long-lived server's set well above any burst of runs.
inline constexpr std::size_t kGroupMemory = 4096;

}  // namespace minimal::auto_naming
