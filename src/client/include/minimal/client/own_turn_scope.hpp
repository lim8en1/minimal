#pragma once

// Which of a SHARED session's events belong to one client's own turns.
//
// Several clients may drive one session: `minimal run --resume ID` on a
// session another client has open (a TUI watching a headless run, a second
// `minimal run` continuing it) attaches to the live session and submits its
// turn there, and any run's session can be joined that way while it waits on
// its detached work. A stream then carries everything the session does: the
// turns other clients run, before its own and after it, their prompts and
// errors. A headless run reports ITS turns -- output, exit code, structured
// result -- so this picks out what is the run's and nothing else:
//
//   * its submission, by the request id it sent (UserChatTurn.request_id, or
//     the command's whose turn it is, echoed on TurnQueuedEvent and on a
//     refusal's ErrorEvent): the text cannot tell two clients' identical
//     prompts apart;
//   * its turn, from the TurnStartedEvent naming that turn's id to the
//     TurnCompletedEvent after it (one worker: a session's turns never
//     interleave);
//   * the wake turns its own detached work causes: the turns the server
//     starts itself (turn id 0) once a background task or an owned run its
//     turns started has ended -- its result is what wakes the session -- and
//     the rewake after one of those failed; and the session's settle, which a
//     run that started such work waits for. A turn of anyone's that starts in
//     between takes the staged results with it, so the next wake owes the run
//     nothing unless more of its work ends;
//   * the switches the run applied before its turn (the CommandResults of its
//     SetAgentPreset / SetModel, or its command's), and the session's end;
//   * a gap in the stream (an overflow resync) before the run's turn ended:
//     what it swallowed cannot be told apart, so it ends the run as an error.
//
// A run on a session of its own (kOwner: it created or resumed it) also has
// what happens outside any turn -- a notice, a rename, a wake on a signal it
// subscribed to -- but never another client's turn or a wake that client's
// detached work brought. Another client's turns, prompts and errors are not
// the run's, and are not answered by it. Pure state, fed one event at a time
// by the stream's reader.

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>

#include "minimal/v1/session_service.pb.h"

namespace minimal::client {

class OwnTurnScope {
public:
    // kGuest: the run attached to a session another client has open.
    // kOwner: the session is the run's own (it created or resumed it).
    enum class Session { kGuest, kOwner };

    explicit OwnTurnScope(std::string request_id, Session session = Session::kGuest)
        : request_id_(std::move(request_id)), owner_(session == Session::kOwner) {}

    // A request id of the run's own (a switch it sent before its turn, or
    // its command): its CommandResult is the run's, and so is a
    // confirmation that command asks. Awaited until the result comes: a gap
    // in the stream meanwhile may have swallowed it, and ends the run.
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
    // the run's wake turns runs. A run already over -- refused, withdrawn or
    // its session ended -- keeps that end: a gap after it changes nothing.
    void Repair(const v1::ResyncRequiredEvent& resync);
    // An event outside the run's turns that is the run's all the same: on a
    // session of its own, anything while no other client's turn runs.
    bool Ambient() const { return in_turn_ || (owner_ && !other_turn_); }
    // A server-started turn (id 0) is the run's: its own work ended since
    // the last turn started, or -- on its own session -- nothing another
    // client started did.
    bool WakeIsOwn() const {
        if (!own_done_) return false;
        if (wake_owed_) return true;
        return owner_ && !foreign_wake_owed_;
    }

    std::string request_id_;
    bool owner_ = false;
    std::set<std::string> results_;   // awaited: erased as each result comes
    std::optional<std::uint64_t> turn_id_;
    bool submitted_ = false;  // the run's turn went out (Submitted)
    bool started_ = false;    // the run's own turn has started
    bool own_done_ = false;   // ... and its TurnCompletedEvent was seen
    bool in_turn_ = false;    // a turn of the run's is running now
    bool other_turn_ = false; // a turn that is not the run's is running now
    bool wake_turn_ = false;  // the run's running turn is a wake turn (id 0)
    // The turns that started after the run's submission, before its
    // TurnQueuedEvent named the run's id -- by id, true once ended: the
    // run's own is the one the announcement names. Every one, ended ones
    // too: a quick turn can run whole before its announcement, and one slot
    // lost it (and the run waited on an end that had already come). Only
    // filled between the submission and the announcement.
    std::map<std::uint64_t, bool> unclaimed_starts_;
    bool error_in_turn_ = false;  // the run's running turn reported an error
    // The run's own detached work ended (or its turn failed, and the server
    // rewakes it) since the last turn started: the next wake turn is its.
    bool wake_owed_ = false;
    // Likewise for another client's detached work.
    bool foreign_wake_owed_ = false;
    // The background tasks (by tool_use_id) and launched runs (by session
    // id, their own runs included) the run's turns started, and those of
    // other clients' turns. A run maps to whether it is owned: only an owned
    // run's end hands its launcher a result, and so a wake.
    std::set<std::string> own_tasks_;
    std::map<std::string, bool> own_runs_;
    std::set<std::string> foreign_tasks_;
    std::map<std::string, bool> foreign_runs_;
    // The owned runs launched here, by the run's turns or another's, not
    // ended yet: work whose end still wakes this session (Repair's guess).
    std::set<std::string> own_waiting_;
    std::set<std::string> foreign_waiting_;
    bool refused_ = false;
    bool withdrawn_ = false;
    bool ended_in_gap_ = false;
    bool session_ended_ = false;
};

}  // namespace minimal::client
