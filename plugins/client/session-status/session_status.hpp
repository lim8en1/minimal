#pragma once

// session-status -- the status bar's usual segments: {version}, {session},
// {watching}, {tokens}, {model}, {agent}, {permission_mode}, {paused},
// {retention}, {activity}, {members} and {member}. Each renders from the
// focused tab's state the host hands every segment (plugins::TabStatus);
// each segment places itself, and ui.json's status_segments may move or
// hide it.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "minimal/client/sdk/render.hpp"

namespace minimal::session_status {

namespace plugins = minimal::client::plugins;

// "62k/200k · 31%" (window known) or "4.2k tok" (not). Compact on purpose --
// the exact count was seven digits of noise at a glance -- but never
// truncated: every figure shown is the real one, rounded.
// "62k/200k · 31%"; an estimate (not a backend count) reads "~62k/...".
std::string FormatTokenUsage(std::int64_t used, std::int64_t max, bool estimated = false);

// The {permission_mode} value. A shift+tab sent but not yet confirmed by the
// server's metadata event is the tab's DESIRED state: while it differs from
// the applied mode -- and the tab has a session to apply into -- the desired
// value renders with the "→ " pending marker, the convention {model}/{agent}
// follow. Empty `desired` renders `applied`; both empty render "" (the
// segment renders nothing).
std::string PermissionModeSegmentValue(const std::string& applied, const std::string& desired,
                                       bool has_session);

// {activity} with the live-view cut notice: when the live-segment cap
// dropped older rows of this turn, the suffix says so, appended with the
// " · " the bar renders between segments; over an empty activity it stands
// alone. Composed, never overriding: the state word must survive.
std::string WithHiddenRowsSuffix(std::string activity);

// {members}: the tab's unit, once it has more than its root -- how many
// sessions, how many running, waiting on the user (attention) and failed
// (error, unless one waits). "" for a unit of one.
plugins::StatusValue MembersSegmentValue(const plugins::TabStatus& tab);

// {member}: the sessions above the shown member in its unit -- the root and
// its launcher, the ones between as "…" ("in auth-refactor › … ›
// explore-api") -- beside {session}'s name for the member itself; "" while
// the chat shows the root.
std::string MemberSegmentText(const plugins::TabStatus& tab);

// Every segment this plugin registers.
std::vector<std::unique_ptr<plugins::StatusSegment>> MakeSegments();

}  // namespace minimal::session_status
