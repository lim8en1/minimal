#pragma once

// The session and subagent pickers' rows: pure, (sessions, filter) -> rows,
// no FTXUI. Moved here with the pickers from client core.

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "minimal/v1/session_service.pb.h"

namespace minimal::session_view {

namespace v1 = minimal::v1;

enum class PickerSort { kRecent, kName };

struct PickerRow {
    std::string label;        // display text
    std::string session_id;   // empty => the synthetic "+ new session" row
                              // kGroupRowPrefix + id => a run group's row
};

// A group row's id: the prefix and the group's ULID (never a session id,
// which has no prefix).
inline constexpr const char* kGroupRowPrefix = "group:";

// The run groups of the picker's project, and which are unfolded (their
// members fetched). Rows: each group (▸/▾ plus its one-line summary,
// GroupSummaryLine -- tagged when another shown group has the same label)
// with its unfolded members indented below it, placed among the sessions in
// the sort's order: by its latest activity (kRecent) or its label (kName).
struct PickerGroups {
    std::vector<v1::GroupSummary> groups;
    std::set<std::string> expanded;
    std::map<std::string, std::vector<v1::SessionSummary>> members;
    std::string project_root;  // members from elsewhere are labelled with theirs
};

// A retention class's duration for the ctrl+k chooser: "forever" (-1),
// "when it ends" (0), else "7d" / "12h" / "90m".
std::string RetentionClassDetail(std::int64_t seconds);

// What a group is shown as: its display title, or its public name when it
// has none (the filter still matches the name). Control characters dropped.
std::string GroupDisplayName(const std::string& title, const std::string& name);

// "13:42 · Fix the login bug · 22 sessions · 1 failed · partial · report.md"
// -- when it started (GroupStartedLabel against `now_unix_ms`, 0 = the
// system clock), then the title, else the name; `tagged` puts the id's tag
// before it ("#7k2q Fix the login bug") -- for a label another row shares,
// and wherever the line stands alone naming one group (a delete's
// confirmation, asked away from the list). The
// status is GroupDisplayStatus's: "unfinished" for a group still running
// with nothing live.
std::string GroupSummaryLine(const v1::GroupSummary& group, std::int64_t now_unix_ms = 0,
                             bool tagged = false);

// The retention badge a row carries: "" for keep (and a run record shows
// "rec"), "?" for a class the server no longer defines, "end" for a class-0
// session still around, else the time left ("5d", "3h", "due").
std::string RetentionBadge(const v1::SessionSummary& session, std::int64_t now_unix_ms);

// Builds the picker's row list: a synthetic "+ new session" row first --
// ALWAYS, regardless of filter or sort, because the escape hatch to start
// fresh must never depend on what the user happened to type into the filter
// -- followed by every session whose name, id, or project_root contains
// `filter` case-insensitively, and every group shown (PickerGroups: its
// title, name, id or output path matches, or an unfolded member does), in
// `sort` order: a group by its last activity or its lowered label (ties
// among groups by id), ahead of a session it ties with. `sessions` is what
// has been paged in and `groups` is whole, so a group older than every
// session loaded comes after them all.
//
// `sessions` is the RAW accumulated list, in whatever order the caller
// fetched it (server delivery order, or with further pages appended by
// "load more"). Sorting here is a pure DISPLAY transform over a copy of
// that list and never reorders the caller's own vector: "load more" goes on
// from the server's next_cursor, whichever sort the user has selected.
//
// Session labels are COLUMNS: a live marker ("● " for a session still running
// server-side), the name padded to the widest shown (capped), the message
// count right-aligned, then the age relative to `now_unix_ms` ("2h ago";
// a date past a week). 0 = the system clock -- tests pass a fixed now.
//
// Past the age a row may carry " · <retention badge>", " · +N" (children:
// subagents and launched runs, opened with →) and, for a group member
// homed elsewhere, " · part of <group> (<home dir>)" -- or, when
// `groups.project_root` is set and the row is another project's (an
// all-projects listing), " · <its dir>". A session an unfolded group lists
// is not listed again below.
std::vector<PickerRow> BuildPickerRows(const std::vector<v1::SessionSummary>& sessions,
                                       const std::string& filter, PickerSort sort,
                                       std::int64_t now_unix_ms = 0,
                                       const PickerGroups& groups = {});

// "just now" / "5m ago" / "3h ago" / "2d ago", then "YYYY-MM-DD" (local) past
// a week; "" for an unknown (<= 0) timestamp.
std::string RelativeAge(std::int64_t unix_ms, std::int64_t now_unix_ms);


struct SubagentPickerRow {
    std::string label;        // "glyph [run ]name  ·  N msgs  ·  state  ·  age[  ·  badge]"
    std::string session_id;   // the child session the row opens
    bool is_live = false;     // a Session object still exists server-side
};

// A session's children -- its subagents and the runs its processes launched
// (labelled "run ") -- ACTIVE rows first (live and not ended: "running",
// "idle", "waiting (<prompt kind>)"), then ended ones; which of them are
// listed at all is the server's filter (the picker's ctrl+a). An ended child
// says how its last turn ended: "ended ✓" (a result), "ended ✗" (a
// failure), "ended …" (cut off: tokens, a plugin, a cancel), plain "ended"
// when it never finished a turn; a retention badge follows the age.
std::vector<SubagentPickerRow> BuildSubagentPickerRows(
    const std::vector<v1::SessionSummary>& sessions, const std::string& filter,
    std::int64_t now_unix_ms = 0);   // 0: the real clock

}  // namespace minimal::session_view
