#pragma once

// config hook policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". Apart from policy.hpp because hooks_config.hpp and
// hook_dispatcher.hpp, SDK headers, default to it.

#include <chrono>

namespace minimal::config {

// A hook action's budget when hooks.json names none: room for a script that
// shells out to a linter or a quick API call; a hung hook is reported in
// seconds rather than stalling the turn.
inline constexpr std::chrono::milliseconds kDefaultHookTimeout = std::chrono::seconds(10);

}  // namespace minimal::config
