#pragma once

// config context-section policy: every value here is a judgment call, not a
// fact or a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants". Apart from policy.hpp because
// context_contributor_settings.hpp, which every preset reaches, defaults to it.

#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::config {

// One plugin context section's body: a few pages of instructions. A
// contributor that needs more declares its own cap.
inline constexpr std::int64_t kDefaultContextSectionMaxBytes = 16 * common::kKiB;

}  // namespace minimal::config
