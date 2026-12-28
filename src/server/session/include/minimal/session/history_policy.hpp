#pragma once

// session history policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md "Policy
// constants". Apart from policy.hpp because HistoryWindow, which every tool
// header reaches, clamps to it.

namespace minimal::session {

// Ceiling on one page of messages, for every pager (the scrollback RPCs and
// HistoryWindow alike). Load-bearing: the store binds `limit + 1` to probe for
// more, and an unbounded page pulls a whole transcript in one response -- the
// O(n) blowup keyset paging exists to prevent. Generous against any sane pager.
inline constexpr int kMaxHistoryPageSize = 1000;

}  // namespace minimal::session
