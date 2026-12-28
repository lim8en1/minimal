#pragma once

// chat-view policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::client::chat_view {

// Live thinking text kept on screen while it streams: settled lines, and the
// trailing partial line's bytes ever re-wrapped. Presentation only; the
// transcript is authoritative.
inline constexpr std::size_t kMaxLiveThinkingLines = 300;
inline constexpr std::size_t kMaxLiveThinkingTailBytes = 64 * common::kKiB;
// Mouse wheel: events closer than the gate are dropped (about one step per
// two frames at a ~60 Hz repaint), and each accepted tick moves a few lines --
// small enough to read, large enough that a trackpad flick travels.
inline constexpr std::chrono::milliseconds kWheelGate{30};
inline constexpr int kWheelLinesPerTick = 3;
// Keyboard scroll step before the first layout pass has measured the viewport.
inline constexpr int kFallbackViewportLines = 20;
// Two left presses on the same line within this are a double-click (copy
// the row): the common desktop default, generous enough for a trackpad tap.
inline constexpr std::chrono::milliseconds kDoubleClickWindow{400};
// A focused, expanded live tool row shows the tail of its output: enough to
// see what it is doing now; the tools panel (ctrl+t) holds the rest.
inline constexpr std::size_t kLiveToolOutputLines = 12;

// A member named nothing yet is shown in the breadcrumb by the start of its
// id: enough to tell two apart in one unit.
inline constexpr std::size_t kBreadcrumbIdChars = 8;
// Each crumb above the shown member is cut here, and the shown member's
// title at the larger width: a launch's title is its task. The way there
// gives way first on a narrow pane; the shown member keeps its place.
inline constexpr std::size_t kBreadcrumbCrumbColumns = 24;
inline constexpr std::size_t kBreadcrumbShownColumns = 48;

// --- copy (clipboard.cpp) ---

// A clipboard command (pbcopy, wl-copy, xclip) is given this long to take the
// text and exit before it is killed and the terminal (OSC 52) asked instead:
// they finish in milliseconds, and the copy runs on the UI thread.
inline constexpr std::chrono::milliseconds kClipboardCommandTimeout{1500};
// How often the wait for that command's exit checks on it.
inline constexpr std::chrono::milliseconds kClipboardCommandPoll{5};
// Most terminals drop an OSC 52 sequence past a size limit of their own
// (xterm 100k, iTerm2 and kitty more), silently. A larger SEQUENCE (the
// base64'd text, not the text) is not sent: the copy reports the size instead
// of a success nothing confirmed.
inline constexpr std::size_t kOsc52MaxBytes = 100 * common::kKiB;

}  // namespace minimal::client::chat_view
