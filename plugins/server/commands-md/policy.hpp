#pragma once

// commands-md policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>
#include <cstdint>
#include "minimal/common/units.hpp"

namespace minimal::commands_md {

// A source with no `timeout:`. Far past any generator doing its job (git log,
// a diff, a script), short enough that a hung one is reported the same
// sitting. Cancel ends a run sooner either way.
inline constexpr int kDefaultTimeoutSeconds = 600;

// A source with no `output_cap: {max:}`, in estimated tokens. Room for a large
// diff or log, while an accidental dump (a whole build log) stops at the
// confirm/fail prompt before it is spent.
inline constexpr std::size_t kDefaultCapTokens = 50000;

// The composed prompt, and a source's rendered command line: past a million
// tokens' worth no model can take it, and a value repeated in a template
// could otherwise multiply a capped source's output into gigabytes.
inline constexpr std::size_t kMaxPromptBytes = 4 * common::kMiB;
// The largest `output_cap: {max:}` a source may declare, in estimated tokens:
// a source's whole output must fit in a prompt.
inline constexpr std::size_t kMaxCapTokens = 1000000;

// stderr is only ever an error narrative, kept head+tail: a few dozen lines
// carry a chatty generator's final lines, where the failure usually is.
inline constexpr std::int64_t kStderrCapBytes = 4000;

// The bytes-per-token ratio a source's `output_cap` (in tokens) is sized in:
// a convenience heuristic for a cap the author writes in tokens, not a count
// of what any model sees (that is the session's token counter's).
inline constexpr std::size_t kBytesPerToken = 4;

}  // namespace minimal::commands_md
