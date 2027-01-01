#pragma once

// A session's pause, as stored (sessions.pause_state, v20) and as the live
// session holds it (agent::PauseGate): whether new work is fenced, and
// whether the last turn ended paused and so owes a continuation. The values
// are the column's; a new one is a migration, never a renumbering.

#include <cstdint>

namespace minimal::session {

enum class PauseState : std::uint8_t {
    kNotPaused = 0,
    kPaused = 1,
    kPausedWithContinuation = 2,
    // Owed, not paused: an unpause racing the paused turn's last round. The
    // live worker runs the continuation; a reopen restores it as
    // kPausedWithContinuation (agent::PauseGate::Restore).
    kContinuationPending = 3,
};

// A stored column value: 0-3 as written; anything else (a damaged row) reads
// as paused too -- a reopen must not start work nobody asked for.
constexpr PauseState PauseStateFromColumn(int value) {
    switch (value) {
        case 0: return PauseState::kNotPaused;
        case 2: return PauseState::kPausedWithContinuation;
        case 3: return PauseState::kContinuationPending;
        default: return PauseState::kPaused;
    }
}

}  // namespace minimal::session
