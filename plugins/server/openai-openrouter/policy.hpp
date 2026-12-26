#pragma once

// openai-openrouter policy: every value here is a judgment call, not a fact
// or a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::openai_openrouter {

// The upstream cause OpenRouter attaches to its own error (error.metadata.raw)
// is quoted into the error message up to this many bytes. It is the part that
// names what actually failed ("model overloaded", a provider's quota), and its
// first few hundred bytes always say it; past that it is an upstream's whole
// response body riding into a one-line notice next to a message already
// capped at common::kMaxQuotedErrorBytes.
inline constexpr std::size_t kMaxUpstreamErrorBytes = 1000;

}  // namespace minimal::openai_openrouter
