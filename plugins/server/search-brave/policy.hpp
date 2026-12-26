#pragma once

// search-brave policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::search_brave {

// The longest value copied from a response into an error message (an error
// code, a request id). The API's codes and ids are short tokens; anything
// longer is not one, and the response is never echoed (search_backend.hpp).
inline constexpr std::size_t kMaxTokenBytes = 64;

// The longest X-RateLimit-Reset read: three numbers of seconds (per-second,
// monthly, organization) and their separators fit many times over; a longer
// header is not the documented one and is ignored.
inline constexpr std::size_t kMaxRateLimitHeaderBytes = 128;

}  // namespace minimal::search_brave
