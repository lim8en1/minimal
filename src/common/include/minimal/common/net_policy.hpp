#pragma once

// common/ network policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". Apart from policy.hpp because SDK headers default a member to it
// (http_client, provider_config).

#include <chrono>

namespace minimal::common {

// TCP connect budget for any HTTP request that does not set its own: a
// reachable host connects in well under a second; an unreachable one is
// reported in seconds.
inline constexpr std::chrono::milliseconds kDefaultConnectTimeout = std::chrono::seconds(5);

}  // namespace minimal::common
