#pragma once

// llm wire JSON policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". Apart from policy.hpp because json_depth.hpp, which every
// provider and search backend includes, defaults to it.

#include <cstddef>

namespace minimal::llm {

// JSON nesting accepted from a model or backend before parsing (the parser
// recurses). Real payloads are single-digit deep; this is far above them and
// far below a stack overflow.
inline constexpr std::size_t kMaxJsonDepth = 512;

}  // namespace minimal::llm
