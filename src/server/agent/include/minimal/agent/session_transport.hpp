#pragma once

// What a Session needs from whatever carries its events to clients, without
// naming the carrier. rpc::EventTranslator is the production implementation
// (gRPC subscribers plus the pending-request rendezvous); a test may supply
// any fake. Held by shared_ptr: background watchers and tool callbacks that
// capture the transport may outlive the Session itself, and must then find
// Publish refusing harmlessly rather than a dangling object.

#include <functional>

#include "minimal/agent/session_event.hpp"

namespace minimal::agent {

// THREADS AND LOCKS. Publish is called from any thread -- the session's
// worker, the gRPC reader, tool pool threads, background watchers -- often
// at once, and must be thread-safe. CancelPending is called on the reader
// with the Session's own mutex held (Cancel, CancelTurn), so neither it nor
// anything else here may block, wait for the worker, or call back into the
// Session: each takes at most a leaf lock of the transport's own.
// ShutdownPending and Close run once each, in Terminate, ShutdownPending
// first; Close only after the terminal event is published. None of them
// throws in normal operation; Terminate contains a throw from any (it costs
// that step's work only).
class SessionTransport {
public:
    virtual ~SessionTransport() = default;

    // Hands one event to every attached client. Never blocks. False when the
    // event was dropped: the transport is closed, or SessionEnded -- the
    // terminal event -- was already published. Terminate publishes it before
    // the worker is joined, so whatever the worker or a watcher publishes
    // after it must be refused, never delivered behind it.
    virtual bool Publish(const SessionEvent& event) = 0;

    // Fails every outstanding client prompt (permission, confirmation, ask)
    // as "no answer" -- Cancel(): the turn is being abandoned.
    virtual void CancelPending() = 0;
    // As CancelPending, and refuses every future prompt -- Terminate().
    virtual void ShutdownPending() = 0;
    // Whether the turn now running is cancelled, bound once by the Session
    // before its worker starts: a tool's prompt raised on a cancelled turn is
    // refused instead of waiting for an answer nobody will give. Read only
    // until ShutdownPending, so the predicate may borrow the Session. Bound
    // exactly once, before ShutdownPending: an implementation may throw on a
    // second binding or one after it (a programming error).
    virtual void BindTurnCancelled(std::function<bool()> is_cancelled) = 0;
    // Closes every client stream after the terminal event was published.
    virtual void Close() = 0;
};

}  // namespace minimal::agent
