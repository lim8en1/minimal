#pragma once

// Client policy: a session's state (scrollback paging, memory bounds). Every
// value here is a judgment call, not a fact or a derivation, and states why it
// is what it is. See ARCHITECTURE.md "Policy constants". The client's policy is
// one file per topic, so a new constant recompiles only the code that reads its
// topic.

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::client {

// --- paging -----------------------------------------------------------------------

// Messages per scrollback page, and the pages one refresh job may walk before
// yielding: a bounded job cannot wedge the worker behind a huge delta.
inline constexpr std::int32_t kScrollbackPageSize = 100;
inline constexpr int kMaxScrollbackPagesPerRefresh = 50;
// Failed-refresh backoff (from the second consecutive failure): doubling from
// the base to the ceiling, so a slow server is retried soon and a dead one
// is not hammered.
inline constexpr std::chrono::milliseconds kScrollbackRetryBase{250};
inline constexpr std::chrono::milliseconds kScrollbackRetryMax = std::chrono::seconds(5);
// Consecutive refresh failures before the tab shows a visible error notice.
inline constexpr int kScrollbackFailureNoticeAfter = 3;

// --- memory bounds (ui.json defaults) ----------------------------------------------

// Messages kept in a tab's scrollback window; older ones reload on scroll.
inline constexpr int kDefaultScrollbackWindowMaxMessages = 2000;
// Bytes of messages (their wire size) the window keeps beside that cap, the
// same way: a window's rows cost ~50x their size once drawn, and 2000 rows of
// tool results (up to 256 KiB each by default) put no bound on it worth the
// name -- hundreds of MB of rows, tens of GB drawn. A 200-message working
// session runs ~1.5 MB, so 4 MiB keeps a long one whole and the focused
// tab's drawing to a few hundred MB at worst. Not ui.json: the count is the
// knob, this is the backstop behind it.
inline constexpr std::size_t kScrollbackWindowMaxBytes = 4 * common::kMiB;
// One tool's live output kept per row (head and tail); the persisted result
// is the record.
inline constexpr int kDefaultToolOutputBufferBytes = 64 * static_cast<int>(common::kKiB);
// Below this, the head + marker + tail split of a tool's output has no room;
// a ui.json value under it is raised to it.
inline constexpr int kMinToolOutputBufferBytes = 4 * static_cast<int>(common::kKiB);
// Live text of the streaming turn, per segment and per flat accumulation (so
// a turn holds up to kMaxLiveSegments times this): far past what a human
// reads mid-turn; the turn-end refresh re-fetches the persisted text.
inline constexpr std::size_t kLiveTextCapBytes = 2 * common::kMiB;
// Live segments of the streaming turn (newest kept; the status bar says so).
inline constexpr std::size_t kMaxLiveSegments = 100;

}  // namespace minimal::client
