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
// One tool's live output kept per row (head and tail); the persisted result
// is the record.
inline constexpr int kDefaultToolOutputBufferBytes = 64 * static_cast<int>(common::kKiB);
// Below this, the head + marker + tail split of a tool's output has no room;
// a ui.json value under it is raised to it.
inline constexpr int kMinToolOutputBufferBytes = 4 * static_cast<int>(common::kKiB);
// Live text of the streaming turn: far past what a human reads mid-turn; the
// turn-end refresh re-fetches the persisted text.
inline constexpr std::size_t kLiveTextCapBytes = 2 * common::kMiB;
// Live segments of the streaming turn (newest kept; the status bar says so).
inline constexpr std::size_t kMaxLiveSegments = 100;

}  // namespace minimal::client
