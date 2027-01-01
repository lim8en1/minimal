#pragma once

// checklist-view policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>

namespace minimal::checklist_view {

// A session the panel has had nothing for this long reads as unavailable
// rather than "fetching": a working server answers its first fetch in well
// under a second, and a disabled checklist plugin never does.
inline constexpr std::chrono::milliseconds kUnavailableAfter{5000};

// {todo}'s place in the status bar: the left side's end, after what is
// happening and what it costs (cost-view sits at left 30-40) -- progress
// through the plan reads with the activity.
inline constexpr int kTodoOrder = 50;

// A page key scrolls the panel this many rows: about a side column's
// height, less a row to keep the reader's place.
inline constexpr int kPanelPageRows = 10;

}  // namespace minimal::checklist_view
