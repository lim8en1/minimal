#pragma once

// One client stream's attachment to a session, as a single owner.
//
// Attaching is three steps that must stay paired: subscribe to the session's
// broadcaster, tell the session a client arrived (Session::NotifyAttached keeps
// ever_attached()/has_subscribers() -- the reaper's initial-attach guard and
// detached-idle rule -- accurate), and, on the way out, unsubscribe and tell the
// session it left. They used to be spelled out at the top of OpenSession with an
// `attached` flag so a failed Subscribe never produced an unmatched
// NotifyDetached (which would leave has_subscribers() reading an underflowed
// non-zero and the session permanently unreapable). Here the pairing is the
// object's lifetime: construction either completes both halves or throws having
// done neither, and Detach() / destruction undoes exactly what was done, once.
//
// An OBSERVER attachment (Attach.mode OBSERVER) is a watcher subscription
// (EventBroadcaster::SubscribeObserver) and tells the session nothing: it is
// not a client a resume or the reaper waits for, and it never takes the
// backlog the next driver is owed. Promote() turns it into a driver in place.

#include <atomic>
#include <optional>

#include "minimal/agent/session.hpp"
#include "minimal/rpc/event_broadcaster.hpp"
#include "minimal/rpc/event_translator.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::rpc {

class StreamAttachment {
public:
    // The rpc transport a session was wired with (FinishSessionWiring). Checked:
    // a session wired with anything else is a programming error, not a cast to
    // trust. The one place the agent-side SessionTransport interface is
    // narrowed to the concrete type this layer built for it.
    static EventTranslator& TransportOf(agent::Session& session);

    enum class Mode { kDriver, kObserver };

    // Subscribes and, for a driver, notifies the session. Throws (leaving
    // nothing attached) if either step fails. `observer_reason` is an
    // observer's resync notice reason.
    explicit StreamAttachment(agent::Session& session, Mode mode = Mode::kDriver,
                              const char* observer_reason = "late_attach");
    ~StreamAttachment() { Detach(); }

    StreamAttachment(const StreamAttachment&) = delete;
    StreamAttachment& operator=(const StreamAttachment&) = delete;

    // This stream's subscriber handle (the broadcaster's per-stream queue).
    const EventBroadcaster::Handle& handle() const { return handle_; }

    // How many driver streams are subscribed to the session right now, this
    // one included when it is one.
    std::size_t SubscriberCount() const;

    bool observer() const { return observer_.load(std::memory_order_acquire); }
    // An observer becomes a driver: a stream subscriber, counted by the
    // session from now on. True when it is a driver (already, or now); false
    // when the session is closing and nothing changed.
    bool Promote();

    // Targets THIS stream only: attach-time metadata and prompt replay. Never
    // blocks; false when the stream's queue is closed.
    bool PublishTo(v1::ServerEvent event) const;

    // Replays the prompts the worker is still parked on to this stream (an
    // earlier client crashed or detached before answering), skipping any the
    // stream's backlog already holds.
    void ReplayOpenPrompts() const;

    // The writer thread's drain: blocks until an event, or nullopt once the
    // stream's queue is closed and drained. A resync notice comes out with its
    // snapshot filled (CompleteResync).
    std::optional<v1::ServerEvent> Pop() const;

    // Unsubscribes (closing the queue, which unwinds a writer parked in Pop) and
    // tells the session this client left. Idempotent.
    void Detach();

private:
    // A resync notice leaving for the client: fills its snapshot with the
    // session's state NOW -- the requests still owed an answer, the turns
    // still queued, the prompts still open -- and replays each open prompt
    // behind the notice (unless already queued here), so a prompt the gap
    // swallowed is shown again and never parks the worker on a question no
    // client sees. The open list and the replay are read under the lock an
    // answer's dismissal is published under, so a prompt is either listed and
    // replayed ahead of its dismissal, or neither.
    void CompleteResync(v1::ResyncRequiredEvent& resync) const;

    agent::Session& session_;
    EventTranslator& transport_;  // owned by the session's shared transport
    EventBroadcaster::Handle handle_;
    bool attached_ = false;
    // Read by the stream's writer (is a SessionEnded this stream's to
    // follow?), written by its reader (Promote).
    std::atomic<bool> observer_{false};
};

}  // namespace minimal::rpc
