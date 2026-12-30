#pragma once

// Client policy: the command-line paths (headless runs, `minimal -l`, `minimal
// status-bar`). Every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". The client's policy is one file per topic, so a new constant
// recompiles only the code that reads its topic.

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::client {

// --- headless prompt input ------------------------------------------------------

// The largest prompt `minimal run -` (stdin) or `--prompt-file` reads: past any model's
// context window (2M tokens at ~4 bytes each), far below the wire's
// kMaxWireMessageBytes. It stops a wrong file -- a log, a device -- before it
// is read into memory and sent.
inline constexpr std::size_t kMaxHeadlessPromptBytes = 8 * common::kMiB;

// --- `minimal status-bar` ---------------------------------------------------------

// The width a sample render is measured against when stdout is not a
// terminal: a common terminal width, wide enough to show every segment of
// the bundled layout.
inline constexpr int kStatusBarSampleWidth = 120;
// The widest --width a sample render takes: far past any terminal, and small
// enough that a typo's huge number is refused rather than allocated.
inline constexpr int kStatusBarMaxWidth = 1000;

// --- `minimal -l` ---------------------------------------------------------------------

// `minimal -l`'s name column.
inline constexpr std::size_t kSessionListNameColumnChars = 48;

// --- headless cancel ---------------------------------------------------------------

// Headless: how long a Ctrl-C waits for the turn handle to exist (it races
// the turn's start), and the poll inside that wait.
inline constexpr std::chrono::milliseconds kHeadlessCancelWait = std::chrono::seconds(5);
inline constexpr std::chrono::milliseconds kHeadlessCancelPoll{5};
// Headless: how long a Ctrl-C lets the cancelled turn report its end
// (TurnCompletedEvent, the jsonl stream's last word on it) before the
// session is terminated. A cancel the server honours lands in a round trip.
inline constexpr std::chrono::milliseconds kHeadlessCancelSettleWait = std::chrono::seconds(5);

}  // namespace minimal::client
