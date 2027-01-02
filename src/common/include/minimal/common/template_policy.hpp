#pragma once

// common/ template policy: every value here is a judgment call, not a fact or
// a derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". Apart from policy.hpp because an SDK header defaults a bound to
// it (template.hpp's Template::Render).

#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::common {

// What one render may produce by default: far past any prompt or summary a
// template writes, small enough that a loop over a large value fails loudly
// instead of growing a string without bound. A consumer with a tighter
// budget passes its own.
inline constexpr std::size_t kMaxTemplateOutputBytes = kMiB;

}  // namespace minimal::common
