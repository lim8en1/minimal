#pragma once

// search-searxng policy: every value here is a judgment call, not a fact or
// a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::search_searxng {

// Engines SearXNG reports as unresponsive, named in the degraded note. A
// handful tells the model the backend is degraded and why; an instance with
// dozens of engines all timing out should not turn the note into the result.
inline constexpr std::size_t kDegradedMaxEngines = 5;
// Each engine name and reason is backend-supplied text of no stated length; a
// SearXNG reason is a short phrase ("timeout", "CAPTCHA"), so anything longer
// is cut rather than carried whole into every result.
inline constexpr std::size_t kDegradedMaxFieldBytes = 80;

}  // namespace minimal::search_searxng
