#pragma once

// signals-message policy: judgment calls, each saying why. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::signals_message {

// search_sessions lists at most this many sessions: enough to find a parent,
// the children and the recent work of a project; past it the model narrows
// with a pattern instead of reading a wall of ids.
inline constexpr std::size_t kMaxSessionsListed = 50;

// With active=false the stored sessions are scanned newest first up to this
// many rows before the pattern filters them: stored sessions grow without
// bound, and an old match is what the pattern (or the picker) is for.
inline constexpr int kStoredSessionScanLimit = 500;

// A listed session's name is cut to this many bytes: a name is the first
// message by default, and one line per session keeps the list readable.
inline constexpr std::size_t kListedNameBytes = 80;

// The longest search pattern compiled: a name or an id is matched, and
// std::regex's backtracking cost grows with the pattern -- no real search
// needs more than this.
inline constexpr std::size_t kMaxPatternChars = 200;

}  // namespace minimal::signals_message
