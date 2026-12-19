#pragma once

// tasks-view policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>

namespace minimal::tasks_view {

// {tasks}' place in the status bar: right after {todo} (left 50) -- work the
// session has going reads with its plan.
inline constexpr int kTasksOrder = 55;

// A session the panel has had nothing for this long reads as unavailable
// rather than "fetching": a working server answers its first fetch in well
// under a second, and a disabled tasks plugin never does.
inline constexpr std::chrono::milliseconds kUnavailableAfter{5000};

// How often the panel redraws while it shows a running task: its elapsed
// time is counted in seconds, so a second is the coarsest that still ticks.
inline constexpr std::chrono::milliseconds kElapsedRedraw{1000};

// The focused surface's columns: state + elapsed fits "timed out 59m59s"
// with a gap; the tool column fits "python_exec". A longer tool name is cut
// -- the label beside it is what identifies the task.
inline constexpr int kStatusColumnWidth = 18;
inline constexpr int kToolColumnWidth = 12;

}  // namespace minimal::tasks_view
