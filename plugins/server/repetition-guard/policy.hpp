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

// Defaults for the tool-round side: a turn trips when the same calls return
// the same results this many rounds in a row. In a history of ~22k assistant
// messages, legitimate work never repeated an identical round (calls AND
// results) more than 3 times in a row, while one looping model made the same
// call 3,162 times in a row. Ten leaves a wide margin for polling that sees
// no change for a while. A round whose every result is an error trips
// sooner: four identical failures in a row is three retries that learned
// nothing, and every run of three or more in that history was a loop.
inline constexpr std::size_t kDefaultMinRepeatedRounds = 10;
inline constexpr std::size_t kDefaultMinRepeatedFailedRounds = 4;

// Bounds on the configured values. Two repeats (cycles, or rounds) is the
// least that is a repetition at all; past the period ceiling a check (which
// walks every candidate period) stops being cheap on the per-delta path. The
// repeat and byte ceilings bound the detector's buffer: it keeps up to twice
// max(min_bytes, max_period_bytes * min_repeats) per channel -- 1 MiB at the
// ceilings, far past any loop worth catching late. The round thresholds keep
// no buffer and need no ceiling.
inline constexpr std::size_t kMinRepeatsFloor = 2;
inline constexpr std::size_t kMinRepeatsCeiling = 32;
inline constexpr std::size_t kMinBytesCeiling = 64 * common::kKiB;
// The least byte span that may trip it: with min_bytes at 1 and two repeats,
// any tail ending in a doubled letter ("ll", "  ") cut ordinary prose. A
// line of 64 repeated bytes is already past any rule or refrain.
inline constexpr std::size_t kMinBytesFloor = 64;
inline constexpr std::size_t kMaxPeriodCeiling = 16 * common::kKiB;

// The tail is re-examined after this many new bytes, not per delta: a check
// walks every candidate period, and a few hundred bytes of loop more or less
// cost nothing.
inline constexpr std::size_t kCheckStrideBytes = 256;

}  // namespace minimal::repetition_guard
