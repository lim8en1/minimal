#pragma once

// tokens-estimate policy: every value here is a judgment call, not a fact or
// a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstdint>

namespace minimal::tokens_estimate {

// plugins.d/tokens-estimate.json "bytes_per_token" default: English prose and
// code tokenize at about 4 bytes a token on the common BPE vocabularies.
// Dense output (paths, hex, JSON) runs lower and CJK text lower still, which
// is why the figure is an estimate and the backend's report corrects it.
inline constexpr std::int64_t kDefaultBytesPerToken = 4;
// Its bounds: below 1 is not a ratio; past 16 no tokenizer in use packs
// text, and the estimate would read an overflowing context as nearly empty.
inline constexpr std::int64_t kMinBytesPerToken = 1;
inline constexpr std::int64_t kMaxBytesPerToken = 16;

// A number (or binary) in a tool input or schema, sized without printing it:
// a fixed guess is within the noise of the ratio itself.
inline constexpr std::int64_t kJsonNumberBytes = 8;

}  // namespace minimal::tokens_estimate
