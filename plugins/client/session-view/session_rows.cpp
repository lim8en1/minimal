#include "session_rows.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "minimal/client/sdk/group_rows.hpp"
#include "minimal/client/sdk/picker_model.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/clock.hpp"
#include "policy.hpp"

namespace minimal::session_view {

using namespace minimal::client;  // the shared row helpers (picker_model.hpp), utf8, policy


namespace {

std::string DisplayName(const v1::SessionSummary& session) {
    std::string name = StripControlChars(session.name());
    return name.empty() ? std::string("(unnamed)") : name;
}

// A project's last path component, made safe for a row (a directory name is
// server data like any other). "/" and a trailing slash fall back to the
// whole path rather than an empty label.
std::string BaseName(std::string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    const auto slash = path.find_last_of('/');
    std::string base = slash == std::string::npos || slash + 1 == path.size()
                           ? path
                           : path.substr(slash + 1);
    return StripControlChars(base);
}

// The tail a session row may carry past its age (see BuildPickerRows).
std::string Extras(const v1::SessionSummary& session, std::int64_t now_unix_ms,
                   const std::string& project_root) {
    std::string out;
    const std::string badge = RetentionBadge(session, now_unix_ms);
    if (!badge.empty()) out += "  · " + badge;
    if (session.child_count() > 0) out += "  · +" + std::to_string(session.child_count());
    if (!session.group_name().empty() && !session.group_project_root().empty() &&
        session.group_project_root() != session.project_root()) {
        out += "  · part of " +
               GroupDisplayName(session.group_title(), session.group_name()) + " (" +
               BaseName(session.group_project_root()) + ")";
    } else if (!project_root.empty() && session.project_root() != project_root) {
        out += "  · " + BaseName(session.project_root());
    }
    return out;
}

// "  12 msgs", right-aligned in its column: a session row's and a group
// member's alike.
std::string MessageCountCell(const v1::SessionSummary& session) {
    std::string count = std::to_string(session.message_count()) + " msgs";
    if (count.size() < kMessageCountColumnWidth) {
        count.insert(0, kMessageCountColumnWidth - count.size(), ' ');
    }
    return count;
}

std::string Label(const v1::SessionSummary& session, std::size_t name_width,
                  std::int64_t now_unix_ms, const std::string& project_root) {
    // S5.4: "live" marks a session with a Session object still running
    // server-side (attached or detached). Selecting the row ATTACHES to the
    // running instance (PickerController::OpenPickedSession); resume from the
    // stored transcript is for the non-live rows, and a resume sent for a
    // live session is refused server-side ("already open") -- the two verbs
    // are not interchangeable. A leading dot, so it scans down the column.
    std::string name = DisplayName(session);
    if (Utf8ColumnWidth(name) > name_width) name = TruncateUtf8Columns(name, name_width);
    const std::size_t pad = name_width - std::min(name_width, Utf8ColumnWidth(name));
    return std::string(LiveMarker(session.is_live())) + name + std::string(pad, ' ') + "  " +
           MessageCountCell(session) + "  " + RelativeAge(session.updated_at_unix_ms(), now_unix_ms) +
           Extras(session, now_unix_ms, project_root);
}

}  // namespace

std::string RelativeAge(std::int64_t unix_ms, std::int64_t now_unix_ms) {
    if (unix_ms <= 0) return "";
    using std::chrono::duration_cast;
    const std::chrono::milliseconds age(now_unix_ms - unix_ms);
    // Under a minute includes a clock slightly behind the server's.
    if (age < std::chrono::minutes(1)) return "just now";
    if (age < std::chrono::hours(1)) {
        return std::to_string(duration_cast<std::chrono::minutes>(age).count()) + "m ago";
    }
    if (age < std::chrono::days(1)) {
        return std::to_string(duration_cast<std::chrono::hours>(age).count()) + "h ago";
    }
    if (age < std::chrono::weeks(1)) {
        return std::to_string(duration_cast<std::chrono::days>(age).count()) + "d ago";
    }
    const std::time_t stamp = common::UnixMillisToTimeT(unix_ms);
    std::tm local{};
    // A stamp out of the calendar's range fails either call: the buffer was
    // then read unwritten.
    if (localtime_r(&stamp, &local) == nullptr) return {};
    char buffer[sizeof("YYYY-MM-DD")];
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &local) == 0) return {};
    return buffer;
}

std::string RetentionClassDetail(std::int64_t seconds) {
    if (seconds < 0) return "forever";
    if (seconds == 0) return "when it ends";
    using std::chrono::duration_cast;
    const std::chrono::seconds span(seconds);
    if (span % std::chrono::days(1) == std::chrono::seconds::zero()) {
        return std::to_string(duration_cast<std::chrono::days>(span).count()) + "d";
    }
    if (span % std::chrono::hours(1) == std::chrono::seconds::zero()) {
        return std::to_string(duration_cast<std::chrono::hours>(span).count()) + "h";
    }
    // A part minute rounds up, as the badge and the server's formatter do:
    // a positive span under a minute read "0m".
    const auto minutes = duration_cast<std::chrono::minutes>(span);
    return std::to_string(minutes.count() + (span == minutes ? 0 : 1)) + "m";
}

std::string GroupDisplayName(const std::string& title, const std::string& name) {
    std::string shown = StripControlChars(title);
    return shown.empty() ? StripControlChars(name) : shown;
}

std::string GroupSummaryLine(const v1::GroupSummary& group, std::int64_t now_unix_ms,
                             bool tagged) {
    std::string line =
        GroupStartedLabel(group.created_at_unix_ms(), NowUnixMsOr(now_unix_ms));
    if (!line.empty()) line += " · ";
    if (tagged) line += GroupIdTag(StripControlChars(group.group_id())) + " ";
    line += GroupDisplayName(group.title(), group.name()) + " · " +
            std::to_string(group.member_count()) +
            (group.member_count() == 1 ? " session" : " sessions");
    if (group.failed_count() > 0) line += " · " + std::to_string(group.failed_count()) + " failed";
    if (group.live_count() > 0) line += " · " + std::to_string(group.live_count()) + " live";
    line += " · " + StripControlChars(GroupDisplayStatus(group.status(), group.live_count()));
    if (!group.output_path().empty()) line += " · " + StripControlChars(group.output_path());
    return line;
}

std::string RetentionBadge(const v1::SessionSummary& session, std::int64_t now_unix_ms) {
    if (session.pruned_at_unix_ms() > 0) return "rec";
    if (session.retention_unknown()) return "?";
    if (session.expires_at_unix_ms() == 0) return "";  // kept
    // Class 0: expires the moment it ends -- "end" says that better than a
    // countdown already at zero.
    if (session.expires_at_unix_ms() <= session.updated_at_unix_ms()) return "end";
    const std::int64_t left_ms = session.expires_at_unix_ms() - now_unix_ms;
    if (left_ms <= 0) return "due";
    using std::chrono::duration_cast;
    const std::chrono::milliseconds left(left_ms);
    if (left < std::chrono::hours(1)) {
        return std::to_string(std::max<std::int64_t>(
                   1, duration_cast<std::chrono::minutes>(left).count())) + "m";
    }
    if (left < std::chrono::days(1)) {
        return std::to_string(duration_cast<std::chrono::hours>(left).count()) + "h";
    }
    // Nearest whole day: a fresh 7-day session reads "7d", not "6d".
    const auto half_day = duration_cast<std::chrono::hours>(std::chrono::days(1)) / 2;
    return std::to_string(duration_cast<std::chrono::days>(left + half_day).count()) + "d";
}

std::vector<PickerRow> BuildPickerRows(const std::vector<v1::SessionSummary>& sessions,
                                       const std::string& filter, PickerSort sort,
                                       std::int64_t now_unix_ms, const PickerGroups& groups) {
    now_unix_ms = NowUnixMsOr(now_unix_ms);
    const std::string lowered_filter = ToLower(filter);

    std::vector<const v1::SessionSummary*> matched;
    matched.reserve(sessions.size());
    for (const auto& session : sessions) {
        if (MatchesFilter(lowered_filter,
                          {session.name(), session.session_id(), session.project_root()})) {
            matched.push_back(&session);
        }
    }

    if (sort == PickerSort::kName) {
        // Each name lowered once, not twice per comparison: the list is every
        // page loaded, re-sorted on each keystroke of the filter.
        std::vector<std::pair<std::string, const v1::SessionSummary*>> keyed;
        keyed.reserve(matched.size());
        for (const auto* session : matched) keyed.emplace_back(ToLower(session->name()), session);
        std::stable_sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) {
            if (a.first != b.first) return a.first < b.first;
            return a.second->session_id() < b.second->session_id();
        });
        for (std::size_t i = 0; i < keyed.size(); ++i) matched[i] = keyed[i].second;
    } else {
        // kRecent: newest first. stable_sort preserves the server's own
        // (updated_at DESC, id ASC) tie-break for equal timestamps, since the
        // raw list already arrives in that order.
        std::stable_sort(matched.begin(), matched.end(),
                         [](const v1::SessionSummary* a, const v1::SessionSummary* b) {
                             return a->updated_at_unix_ms() > b->updated_at_unix_ms();
                         });
    }

    std::vector<PickerRow> rows;
    rows.reserve(matched.size() + 1);
    rows.push_back(PickerRow{"+ new session", ""});
    // The name column is as wide as the widest name SHOWN (so a filter
    // narrows it too), capped.
    // The groups shown, and which of them are unfolded with their members
    // held: the name column is sized from what is shown, and a session that
    // an unfolded group lists is not listed again at the top level.
    const auto member_matches = [&](const v1::SessionSummary& member) {
        return MatchesFilter(lowered_filter,
                             {member.name(), member.session_id(), member.project_root()});
    };
    std::vector<const v1::GroupSummary*> shown_groups;
    std::set<std::string> listed_members;
    for (const auto& group : groups.groups) {
        const bool open = groups.expanded.count(group.group_id()) != 0;
        const auto found = groups.members.find(group.group_id());
        const bool has_members = open && found != groups.members.end();
        const bool any_member_matches =
            has_members && std::any_of(found->second.begin(), found->second.end(), member_matches);
        if (!MatchesFilter(lowered_filter,
                           {group.title(), group.name(), group.group_id(), group.output_path()}) &&
            !any_member_matches) {
            continue;
        }
        shown_groups.push_back(&group);
        if (!has_members) continue;
        for (const auto& member : found->second) listed_members.insert(member.session_id());
    }
    std::erase_if(matched, [&](const v1::SessionSummary* session) {
        return listed_members.count(session->session_id()) != 0;
    });
    std::size_t name_width = 0;
    for (const auto* session : matched) {
        name_width = std::max(name_width, Utf8ColumnWidth(DisplayName(*session)));
    }
    for (const auto* group : shown_groups) {
        const auto found = groups.members.find(group->group_id());
        if (groups.expanded.count(group->group_id()) == 0 || found == groups.members.end()) continue;
        for (const auto& member : found->second) {
            name_width = std::max(name_width, Utf8ColumnWidth(DisplayName(member)));
        }
    }
    name_width = std::min(name_width, kNameColumnCap);
    // Groups shown under the same label (a tool's reruns, titled by the same
    // request) carry their id's tag; the start time alone repeats too.
    std::vector<std::string> shown_labels;
    shown_labels.reserve(shown_groups.size());
    for (const auto* group : shown_groups) {
        shown_labels.push_back(GroupDisplayName(group->title(), group->name()));
    }
    const std::set<std::string> repeated = RepeatedLabels(shown_labels);
    // Groups and sessions interleaved in the one order (after "+ new
    // session"): a group stands where its latest activity (or its display
    // name) puts it, with its unfolded members under it, so a stale run does
    // not push today's sessions down. On a tie the group goes first.
    // Sessions come a page at a time and groups all at once: a group older
    // than the oldest session loaded waits at the end until its page is in.
    std::vector<std::string> group_keys;  // lowered display names (kName)
    if (sort == PickerSort::kName) {
        std::vector<std::pair<std::string, std::size_t>> keyed;
        keyed.reserve(shown_groups.size());
        for (std::size_t i = 0; i < shown_groups.size(); ++i) {
            keyed.emplace_back(ToLower(shown_labels[i]), i);
        }
        // Ties by id, as the sessions break theirs.
        std::stable_sort(keyed.begin(), keyed.end(), [&](const auto& a, const auto& b) {
            if (a.first != b.first) return a.first < b.first;
            return shown_groups[a.second]->group_id() < shown_groups[b.second]->group_id();
        });
        std::vector<const v1::GroupSummary*> sorted;
        sorted.reserve(keyed.size());
        for (auto& [key, index] : keyed) {
            sorted.push_back(shown_groups[index]);
            group_keys.push_back(std::move(key));
        }
        shown_groups = std::move(sorted);
    } else {
        // The server lists them newest activity first already; sorted here
        // too, as the sessions are, since the merge below needs it.
        std::stable_sort(shown_groups.begin(), shown_groups.end(),
                         [](const v1::GroupSummary* a, const v1::GroupSummary* b) {
                             return a->last_activity_unix_ms() > b->last_activity_unix_ms();
                         });
    }
    const auto group_goes_first = [&](std::size_t group_index,
                                      const v1::SessionSummary& session) {
        if (sort == PickerSort::kName) {
            return group_keys[group_index] <= ToLower(session.name());
        }
        return shown_groups[group_index]->last_activity_unix_ms() >=
               session.updated_at_unix_ms();
    };
    const auto add_group = [&](const v1::GroupSummary& group) {
        const bool open = groups.expanded.count(group.group_id()) != 0;
        const auto found = groups.members.find(group.group_id());
        const bool tagged =
            repeated.count(GroupDisplayName(group.title(), group.name())) != 0;
        std::string line = std::string(open ? "▾ " : "▸ ") +
                           GroupSummaryLine(group, now_unix_ms, tagged);
        // Every project's groups (ctrl+a): another project's says whose, as
        // its sessions do.
        if (!groups.project_root.empty() && !group.project_root().empty() &&
            group.project_root() != groups.project_root) {
            line += "  · " + BaseName(group.project_root());
        }
        rows.push_back(PickerRow{std::move(line), kGroupRowPrefix + group.group_id()});
        if (!open || found == groups.members.end()) return;
        for (const auto& member : found->second) {
            std::string name = DisplayName(member);
            if (Utf8ColumnWidth(name) > name_width) name = TruncateUtf8Columns(name, name_width);
            const std::size_t pad = name_width - std::min(name_width, Utf8ColumnWidth(name));
            rows.push_back(PickerRow{
                "    " + std::string(LiveMarker(member.is_live())) + name +
                    std::string(pad, ' ') + "  " + MessageCountCell(member) + "  " +
                    RelativeAge(member.updated_at_unix_ms(), now_unix_ms) +
                    (member.outcome().failure().empty() ? "" : "  · failed") +
                    Extras(member, now_unix_ms, groups.project_root),
                member.session_id()});
        }
    };
    std::size_t next_group = 0;
    for (const auto* session : matched) {
        while (next_group < shown_groups.size() && group_goes_first(next_group, *session)) {
            add_group(*shown_groups[next_group++]);
        }
        rows.push_back(PickerRow{Label(*session, name_width, now_unix_ms, groups.project_root),
                                 session->session_id()});
    }
    while (next_group < shown_groups.size()) add_group(*shown_groups[next_group++]);
    return rows;
}


// --- subagents ---------------------------------------------------------------

namespace {

// A subagent row is created nameless server-side (the server's child start
// mints the row with name=""); a titler or /rename may have named it since. The raw
// id as the fallback label (truncated) beats a row of empty strings.
std::string SubagentName(const v1::SessionSummary& session) {
    std::string name = StripControlChars(session.name());
    if (name.empty()) {
        // The server's id, drawn as any server text is: controls out, and
        // cut on a character boundary, never mid-byte.
        name = StripControlChars(session.session_id());
        std::size_t end = 0;
        for (std::size_t chars = 0; end < name.size() && chars < kUnnamedSessionIdPrefixChars;
             ++chars) {
            Utf8Decode(name, end);
        }
        name.resize(end);
        return name;
    }
    if (Utf8ColumnWidth(name) > kNameColumnCap) name = TruncateUtf8Columns(name, kNameColumnCap);
    return name;
}

// Still at work: live and not ended. A server that predates live_state
// (UNSPECIFIED), or one newer than this client (a state it does not know),
// is read by is_live.
bool Active(const v1::SessionSummary& session) {
    switch (session.live_state()) {
        case v1::SESSION_LIVE_STATE_IDLE:
        case v1::SESSION_LIVE_STATE_RUNNING:
        case v1::SESSION_LIVE_STATE_WAITING: return true;
        case v1::SESSION_LIVE_STATE_NOT_LIVE:
        case v1::SESSION_LIVE_STATE_ENDED: return false;
        default: return session.is_live();
    }
}

std::string SubagentLabel(const v1::SessionSummary& session, std::int64_t now_unix_ms) {
    // Same leading-glyph convention as the session picker's Label
    // (picker_model.cpp): the live dot scans down the column; ended rows
    // indent to align. The state word is the server's live_state.
    // A run the session's process launched (a `minimal run`; depth 0) says
    // so; a child session is the plain case. The outcome follows the state:
    // ✓ a result, ✗ a failure, … cut off (tokens, a plugin, a cancel).
    const std::string kind = session.depth() == 0 ? "run " : "";
    const bool active = Active(session);
    std::string state = active ? "running" : "ended";
    if (session.live_state() == v1::SESSION_LIVE_STATE_IDLE) state = "idle";
    if (session.live_state() == v1::SESSION_LIVE_STATE_WAITING) {
        state = "waiting";
        std::string kind = StripControlChars(session.pending_prompt_kind());
        if (Utf8ColumnWidth(kind) > kPromptKindWidth) kind = TruncateUtf8Columns(kind, kPromptKindWidth);
        if (!kind.empty()) state += " (" + kind + ")";
    }
    if (!active) {
        const auto& outcome = session.outcome();
        if (!outcome.failure().empty()) {
            state += " ✗";
        } else if (outcome.stop_reason() == "end_turn") {
            state += " ✓";
        } else if (!outcome.stop_reason().empty()) {
            state += " …";
        }
    }
    std::string count = std::to_string(session.message_count()) + " msgs";
    const std::string badge = RetentionBadge(session, now_unix_ms);
    // The dot marks a child still at work: a finished subagent whose tab is
    // open is live but done, and reads as the ended rows do.
    return std::string(LiveMarker(active)) + kind + SubagentName(session) + "  ·  " +
           count + "  ·  " + state + "  ·  " + RelativeAge(session.updated_at_unix_ms(), now_unix_ms) +
           (badge.empty() ? "" : "  ·  " + badge);
}

}  // namespace

std::vector<SubagentPickerRow> BuildSubagentPickerRows(
    const std::vector<v1::SessionSummary>& sessions, const std::string& filter,
    std::int64_t now_unix_ms) {
    now_unix_ms = NowUnixMsOr(now_unix_ms);
    const std::string lowered_filter = ToLower(filter);

    std::vector<const v1::SessionSummary*> matched;
    matched.reserve(sessions.size());
    for (const auto& session : sessions) {
        if (!MatchesFilter(lowered_filter, {session.name(), session.session_id()})) continue;
        matched.push_back(&session);
    }

    // Active first, newest activity within each group (stable_sort preserves
    // the server's updated_at DESC delivery order for ties).
    std::stable_sort(matched.begin(), matched.end(),
                     [](const v1::SessionSummary* a, const v1::SessionSummary* b) {
                         return Active(*a) && !Active(*b);
                     });

    std::vector<SubagentPickerRow> rows;
    rows.reserve(matched.size());
    for (const auto* session : matched) {
        rows.push_back(SubagentPickerRow{SubagentLabel(*session, now_unix_ms), session->session_id(),
                                         session->is_live()});
    }
    return rows;
}

}  // namespace minimal::session_view
