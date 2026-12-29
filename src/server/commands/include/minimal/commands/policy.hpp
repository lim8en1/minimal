#pragma once

// commands policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::commands {

// Project roots whose /-command registries ProjectCommandSource keeps. A
// server serves a handful of projects at a time; any root a client names is
// cached, so without a bound a client naming many grew the cache for the
// process's life. Past it the least recently used root is rebuilt when next
// asked for, which costs one plugin-hook pass.
inline constexpr std::size_t kMaxCachedProjectRoots = 64;

}  // namespace minimal::commands
