#pragma once

// session-view policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::session_view {

// The session picker's message-count column ("12345 msgs").
inline constexpr std::size_t kMessageCountColumnWidth = 9;
// An unnamed subagent is labelled by its session id's prefix: the ULID's
// timestamp part plus a little randomness, enough to tell siblings apart.
inline constexpr std::size_t kUnnamedSessionIdPrefixChars = 12;
// A waiting child names its prompt ("waiting (permission)"); a plugin's kind
// is server data of any length, kept to what fits beside the rest.
inline constexpr std::size_t kPromptKindWidth = 16;

// The member tree: a node's live runs come whole on its first page, this
// many rows a query page and at most this many pages. The server's run
// limits keep a node's live set far below it; a live row past it would not
// be listed (the stored pages hold only stored rows).
inline constexpr std::int32_t kUnitLivePageRows = 100;
inline constexpr int kUnitLivePages = 4;
// An unfolded run group lists its members page by page (the session list's
// page size), at most this many pages: a group the size of a sweep shows
// whole, a runaway one stops with a line saying how many it holds here.
inline constexpr int kGroupMemberPages = 25;
// The finder's text matches client-side (the server filters by state and
// preset, not by title): one answer scans at most this many stored pages
// for a page of matches before handing back "more" -- a rare match in a long
// history costs a few short fetches per screen, never an unbounded walk.
inline constexpr int kUnitTextScanPages = 5;
// A preset's name in the side column's row (the title gets the rest) and in
// the drop-down's chip (the column is 30 wide inside its border).
inline constexpr std::size_t kTreePresetColumns = 8;
inline constexpr std::size_t kPresetChoiceColumns = 10;

// The member tree's cost column: one cost-tracker call answers at most this
// many of a page's rows (a node's live runs whole plus a stored page fit in
// one), under the cost-tracker's own bound per call.
inline constexpr std::size_t kTreeCostIdsPerCall = 500;
// Its cell: under a cent reads "<$0.01" rather than a "$0.00" that looks
// free; from this many dollars the cents are dropped, to fit the column.
inline constexpr double kCostCellCentFloor = 0.005;
inline constexpr double kCostCellWholeDollarsFrom = 100.0;

}  // namespace minimal::session_view
