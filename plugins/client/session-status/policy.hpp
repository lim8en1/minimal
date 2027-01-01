#pragma once

// session-status policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>
#include <cstdint>

namespace minimal::session_status {

// Which segment gives way first when the bar overflows: lowest first. The
// live, decision-relevant state (mode, activity, model, context, a paused
// session) outranks reference detail the user can get elsewhere (the tab
// bar's own session name, the version); a plugin segment that declares
// nothing sits at kPluginStatusSegmentPriority (30), between the two.
inline constexpr int kPermissionModePriority = 100;
inline constexpr int kActivityPriority = 90;
inline constexpr int kModelPriority = 80;
inline constexpr int kTokensPriority = 70;
inline constexpr int kAgentPriority = 60;
inline constexpr int kPausedPriority = 50;
// That this tab only watches (another client drives the session) decides
// what the next keystroke does: kept as long as the activity.
inline constexpr int kWatchingPriority = 85;
// How long the session is kept is reference detail: shown when there is
// room, first to go after the version.
inline constexpr int kRetentionPriority = 15;
inline constexpr int kSessionPriority = 20;
// The unit's counts give way before the session's own state (activity,
// mode, model) -- the tab bar carries the unit's `!` too -- but after its
// name; where the shown member sits is reference detail, like the name.
inline constexpr int kMembersPriority = 40;
inline constexpr int kMemberPriority = 18;
inline constexpr int kVersionPriority = 10;
// That the server is fetching model metadata is passing news: it gives way
// before the session's own state, after its name.
inline constexpr int kModelMetadataPriority = 25;

// Where the segments sit (placement(), ascending within a side). Left, which
// build, which session and where it sits in its unit (first: the bar's
// identity), whether the tab only watches it, then what is happening: activity, then the context it
// fills. Right, what it runs on: model, agent, mode, how long it is kept,
// and a paused session last, where the eye lands at the line's end. Spaced
// so another plugin's segment can sit between (cost-view's cost lands at
// left 30, right after tokens). version, retention, member and session
// drop first when the bar overflows, in that order (their priorities).
inline constexpr int kVersionOrder = 2;
inline constexpr int kSessionOrder = 4;
// Right after the shown session's name: where it sits in its unit.
inline constexpr int kMemberOrder = 5;
// Then whether the tab drives it or only watches.
inline constexpr int kWatchingOrder = 6;
inline constexpr int kActivityOrder = 10;
// Right after what the shown session does: what the rest of its unit does.
inline constexpr int kMembersOrder = 15;
inline constexpr int kTokensOrder = 20;
inline constexpr int kModelOrder = 10;
inline constexpr int kAgentOrder = 20;
inline constexpr int kPermissionModeOrder = 30;
inline constexpr int kPausedOrder = 40;
// Retention after the mode: a property of the session, like it, read last.
inline constexpr int kRetentionOrder = 35;
// Right of the split, ahead of the model whose window it may change.
inline constexpr int kModelMetadataOrder = 5;

// A member named nothing yet is shown by the start of its id: enough to
// tell two apart in one unit.
inline constexpr std::size_t kMemberIdChars = 8;
// What {member} keeps of a long root name when it gives way to the launcher.
inline constexpr std::size_t kMemberRootMinColumns = 4;

// Context occupancy that tints the token segment: attention as compaction
// nears, error when the window is all but full.
inline constexpr std::int64_t kContextAttentionPercent = 80;
inline constexpr std::int64_t kContextErrorPercent = 95;

}  // namespace minimal::session_status
