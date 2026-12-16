#pragma once

// memory-view policy: every value here is a judgment call, not a fact or a
// derivation. See ARCHITECTURE.md "Policy constants".

#include <cstddef>

namespace minimal::memory_view {

// Type and scope columns in a list row: as wide as the longest value
// ("skill", "project"), so names line up.
inline constexpr std::size_t kTypeColumnWidth = 5;
inline constexpr std::size_t kScopeColumnWidth = 7;
// Lines one PageUp/PageDown moves in the entry view: most of a short
// terminal, so a page never skips text unseen.
inline constexpr int kPageLines = 10;

}  // namespace minimal::memory_view
