#pragma once

// node policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::node {

// A running task's command as a refused submit_result names it: enough to
// tell the tasks apart on one line.
inline constexpr std::size_t kRunningLabelChars = 80;

}  // namespace minimal::node
