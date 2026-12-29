#pragma once

#include <cstdint>

namespace minimal::agent {

// The client stream a user turn arrived on, as the rpc layer numbers its
// streams (one per OpenSession call, never reused while the server runs).
// Several clients drive one session, and CancelTurn{include_queued} -- the
// TUI's Esc -- means "stop what I was going to do": its flush takes the
// sender's own queued and steered turns, never another client's (a
// `minimal run --resume` queued behind the TUI's turn would otherwise die of
// the TUI user's Esc). A turn a /-command submits is the command's stream's.
// kNoSender: no client's -- a turn the server started itself (a fork's
// instruction), or a flush nobody sent.
using TurnSender = std::uint64_t;
inline constexpr TurnSender kNoSender{};   // no stream is numbered 0

// Whether a flush `flusher` asked for takes a turn `sender` sent: its own,
// and one with no sender, which there is no telling whose it is. A flush with
// no sender takes every turn -- what every flush did before turns had one.
inline bool FlushTakes(TurnSender flusher, TurnSender sender) {
    return flusher == kNoSender || sender == kNoSender || sender == flusher;
}

}  // namespace minimal::agent
