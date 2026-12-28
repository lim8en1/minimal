#pragma once

// config advisor policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". Apart from policy.hpp because permission_advisor.hpp, an SDK
// header, defaults to it.

#include <chrono>

namespace minimal::config {

// The permission advisor's budget: long enough for a real policy decision,
// short enough that a wedged external decider turns into a human prompt
// within a minute.
inline constexpr std::chrono::milliseconds kDefaultAdvisorTimeout = std::chrono::seconds(30);

}  // namespace minimal::config
