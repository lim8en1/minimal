#pragma once

// repetition-guard policy: every value here is a judgment call, not a fact or
// a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::repetition_guard {

// Defaults for plugins.d/repetition-guard.json. A tail trips the guard when
// one block repeats at least this many times AND the repetition covers at
// least this many bytes. Eight cycles is past any list or refrain an answer
// writes; the byte floor keeps a short rule ("========") or a tiny refrain
// from tripping it.
inline constexpr std::size_t kDefaultMinRepeats = 8;
inline constexpr std::size_t kDefaultMinBytes = 2 * common::kKiB;
// The longest repeated block looked for by default: a cycle of several
// paragraphs. A longer one is rare, and max_tokens still bounds it.
inline constexpr std::size_t kDefaultMaxPeriodBytes = 1 * common::kKiB;

// Bounds on the configured values. Two repeats is the least that is a
// repetition at all; past the period ceiling a check (which walks every
// candidate period) stops being cheap on the per-delta path. The repeat and
// byte ceilings bound the detector's buffer: it keeps up to twice
// max(min_bytes, max_period_bytes * min_repeats) per channel -- 1 MiB at
// the ceilings, far past any loop worth catching late.
inline constexpr std::size_t kMinRepeatsFloor = 2;
inline constexpr std::size_t kMinRepeatsCeiling = 32;
inline constexpr std::size_t kMinBytesCeiling = 64 * common::kKiB;
inline constexpr std::size_t kMaxPeriodCeiling = 16 * common::kKiB;

// The tail is re-examined after this many new bytes, not per delta: a check
// walks every candidate period, and a few hundred bytes of loop more or less
// cost nothing.
inline constexpr std::size_t kCheckStrideBytes = 256;

}  // namespace minimal::repetition_guard
