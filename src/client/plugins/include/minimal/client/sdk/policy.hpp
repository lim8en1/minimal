#pragma once

// SDK policy: the judgment calls the plugin-facing contracts themselves make
// -- defaults an interface states, and limits core and plugins must agree
// on. Every value states why it is what it is (ARCHITECTURE.md "Policy
// constants"). A plugin's own calls live in the plugin's own policy.hpp;
// core's in the minimal/client/*_policy.hpp topic files.

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace minimal::client {

// Tab stops, in columns, wherever a tab is drawn (ExpandTabs, WrappedLine):
// one width everywhere, so a block reads the same in each.
inline constexpr std::size_t kTabStopColumns = 4;

// Where a status segment ranks when the bar overflows (lowest gives way
// first) unless it declares its own priority.
inline constexpr int kPluginStatusSegmentPriority = 30;

// Sessions per ListSessions page (pickers, `-l`, subagent scans).
inline constexpr std::int32_t kSessionListPageSize = 200;

// A tool call's input preview on its row (core summarizes, renderers draw).
inline constexpr std::size_t kToolInputSummaryBytes = 120;

// Picker columns: a session/preset name.
inline constexpr std::size_t kNameColumnCap = 40;

// The id characters that tell apart run groups listed under the same label
// (group_rows.hpp): as many as the server appends to a clashing group name,
// so the tag and that suffix read alike.
inline constexpr std::size_t kGroupIdTagChars = 4;

// Transient notices: cleared after this many ticks of UI activity, and never
// before they have been visible this long (a streaming background tab is
// activity too). The SDK's chat model applies them, so they are a contract.
inline constexpr int kNoticeTicksDefault = 20;
inline constexpr std::chrono::milliseconds kNoticeMinVisible = std::chrono::seconds(4);

// A running tool's spinner advances one frame per interval: visibly alive,
// calm enough not to distract. Every tool-status renderer shares it.
inline constexpr std::chrono::milliseconds kSpinnerFrameInterval{120};

// The status bar's session-name column.
inline constexpr std::size_t kStatusSessionColumnCap = 24;

// A plugin view's data feed (checklist, tasks, cost): after its push subscription
// fails it marks the cache stale and polls every poll interval for the
// fallback period before subscribing again; consecutive failures double the
// period up to the ceiling, so a server without the plugin is not hammered.
inline constexpr std::chrono::milliseconds kPluginFeedPollInterval = std::chrono::seconds(3);
inline constexpr std::chrono::milliseconds kPluginFeedFallbackPeriod = std::chrono::seconds(30);
inline constexpr std::chrono::milliseconds kPluginFeedMaxFallbackPeriod = std::chrono::minutes(5);
// A failing fallback poll is logged on the first failure and every this many
// after: visible in the log, not a line per poll.
inline constexpr int kPluginFeedLogEveryNthFailure = 10;

// The list widget (list_model.hpp): rows per page -- a screenful or two of
// any panel or finder, so a long list costs one short fetch per screen.
inline constexpr int kListPageSize = 50;
// Scopes (sessions) whose filter state, unfolded rows and cursor a list
// remembers: more than a session's worth of tabs, and a few dozen small
// records at most.
inline constexpr std::size_t kListMemoryScopes = 64;
// A tree deeper than this is cut there: a source answering a row as its own
// descendant must not recurse without end.
inline constexpr int kListMaxDepth = 32;
// Landed pages a single ListModel::Pump applies in rounds (a source in
// memory answers each child fetch at once, inside the round): enough for a
// whole tree's first screen, bounded so a misbehaving source cannot spin the
// UI thread.
inline constexpr int kListPumpRounds = 16;

}  // namespace minimal::client
