#pragma once

// Which of a SHARED session's events belong to one client's own turn.
//
// `minimal run --resume ID` on a session another client has open (a TUI
// watching a headless run, a second `minimal run` continuing it) attaches to the live
// session instead of resuming it, and submits its turn there. Its stream then
// carries everything the session does: the turn another client is running,
// turns queued ahead of its own and after it, their prompts and errors. A
// headless run reports ITS turn -- output, exit code, structured result -- so
// this picks out what is the run's and nothing else:
//
//   * its submission, by the request id it sent (UserChatTurn.request_id,
//     echoed on TurnQueuedEvent and on a refusal's ErrorEvent): the text
//     cannot tell two clients' identical prompts apart;
//   * its turn, from the TurnStartedEvent naming that turn's id to the
//     TurnCompletedEvent after it (one worker: a session's turns never
//     interleave);
//   * when that turn started detached work (a background task, an owned run),
//     the turns the server starts on its own afterwards (turn id 0: a task's
//     result waking the session), and the session's settle -- what a run that
//     started such work waits for, as on a session of its own;
//   * the switches the run applied before its turn (the CommandResults of its
//     SetAgentPreset / SetModel), and the session's end;
//   * a gap in the stream (an overflow resync) before the run's turn ended:
//     what it swallowed cannot be told apart, so it ends the run as an error.
//
// Another client's turns, prompts and errors are not the run's, and are not
// answered by it. Pure state, fed one event at a time by the stream's reader.

#include <cstdint>
#include <optional>
#include <set>
#include <string>

#include "minimal/v1/session_service.pb.h"

namespace minimal::client {

class OwnTurnScope {
public:
    explicit OwnTurnScope(std::string request_id) : request_id_(std::move(request_id)) {}

    // A request id of the run's own (a switch it sent before its turn): its
    // CommandResult is the run's.
    void ExpectResult(const std::string& request_id) { results_.insert(request_id); }
    // The run's turn went out: from now a gap in the stream may have taken
    // its edges, and a resync is read for them.
    void Submitted() { submitted_ = true; }

    // Whether `event` is the run's: true means hand it on. Updates the state
    // below either way.
    bool Observe(const v1::ServerEvent& event);

    // A turn of the run's is running now: a prompt arriving is the run's to
    // answer (the headless rule: denied, or unavailable).
    bool in_own_turn() const { return in_turn_; }
    // With in_own_turn: the id of the turn running -- the run's own, or 0 for
    // a turn the server started itself after it. What the run's cancel
    // names, so one sent as that turn ends never reaches the next.
    std::uint64_t running_turn_id() const { return own_done_ ? 0 : turn_id_.value_or(0); }
    // The id the server gave the run's turn, once its TurnQueuedEvent came.
    std::optional<std::uint64_t> turn_id() const { return turn_id_; }
    // The run's turn has been submitted and seen started.
    bool started() const { return started_; }
    // Nothing more of the run's will come: its turn was refused, withdrawn
    // before it ran (another client's cancel), lost to a gap in the stream
    // (an overflow before its end was seen), or the session ended.
    bool finished() const { return refused_ || withdrawn_ || ended_in_gap_ || session_ended_; }
    bool ended_in_gap() const { return ended_in_gap_; }
    bool withdrawn() const { return withdrawn_; }

private:
    // A gap in the stream (an overflow resync). Before the run's turn ended
    // it ends the run (ended_in_gap): the edges it may have swallowed cannot
    // be told apart. After it, the notice's running turn says whether one of
    // the run's wake turns runs.
    void Repair(const v1::ResyncRequiredEvent& resync);

    std::string request_id_;
    std::set<std::string> results_;
    std::optional<std::uint64_t> turn_id_;
    bool submitted_ = false;  // the run's turn went out (Submitted)
    bool started_ = false;    // the run's own turn has started
    bool own_done_ = false;   // ... and its TurnCompletedEvent was seen
    bool in_turn_ = false;    // a turn of the run's is running now
    bool detached_ = false;   // a turn of the run's started detached work
    bool refused_ = false;
    bool withdrawn_ = false;
    bool ended_in_gap_ = false;
    bool session_ended_ = false;
};

}  // namespace minimal::client
