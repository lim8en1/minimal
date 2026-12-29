#pragma once

// The session's outbound FAN-OUT point: many producers, N draining consumers.
// Replaces the single-consumer EventQueue the session used to own (that class
// remains in the tree for other bounded-queue users) once sessions support more
// than one attached stream.
//
// THE INVARIANT THAT REPLACES "ONE CONSUMER BY DESIGN": the session's progress
// is never gated on any subscriber. The old queue BLOCKED its producer when a
// sole attached client stopped draining -- defensible when that client was the
// session's whole audience, unacceptable the moment a second client (or a
// detached period with nobody attached) can stall a turn it is not part of.
// Every queue here is therefore DROP-OLDEST: a full subscriber has its oldest
// event evicted, a resync latch is set, and a ResyncRequiredEvent is appended
// so the client knows to refetch the transcript. Publish never blocks.
//
// THE DURABLE LOG IS THE TRANSCRIPT IN SQLITE; events are ephemeral
// notifications. That is what makes dropping safe and what makes detach safe:
// a client that misses events recovers through GetMessages, a path it already
// has, not through event replay.
//
// THREE storage sites, one policy:
//
//   * per-subscriber queues -- one per attached stream, each bounded and
//     drop-oldest on its own. A slow client degrades alone.
//   * the backlog -- where events go while NO subscriber exists. Bounded and
//     drop-oldest exactly the same way; a drop latches the backlog. This is
//     the old pre-attach buffer's successor: a subagent's loop still starts
//     producing before its tab attaches, and a detached session's output
//     still lands somewhere bounded instead of stalling the worker.
//   * the resync notice -- per subscriber, appended by a drop, surfaced as a
//     ResyncRequiredEvent ("overflow"); on the backlog, a latch the next
//     subscriber receives as that notice. One notice covers every drop older
//     than it, so a queue holds at most one; once the writer pops it (or a
//     further overflow evicts it) the next drop queues a fresh one -- a gap
//     the client never hears about is the one thing this must not allow.
//
// Every notice carries turn_in_flight: the broadcaster sees every turn edge
// (TurnStarted / TurnCompleted / SessionEnded) in publish order, so it knows
// whether a turn is running at the point in the stream where the notice sits
// -- the fact the dropped edges took with them. The rest of what a client
// replaces on a resync (the answers still owed, the queued turns, the open
// prompts, each replayed) is not the broadcaster's to know: the stream's
// writer fills it in as it delivers the notice (StreamAttachment::Pop).
//
// Subscribe decides between REPLAY and RESYNC. A session's FIRST subscriber
// seeds from the backlog -- byte-for-byte the old pre-attach semantics, which
// is what subagent attach depends on. Any LATER subscriber has provably missed
// events (everything delivered to the earlier subscriber), so it is told to
// resync ("late_attach") and then seeded with whatever the detached period
// left in the backlog. Either way the backlog is consumed: it exists for the
// zero-subscriber window only.
//
// Threading: producers (session worker, gRPC reader, watcher threads) call
// Publish from any thread; the gRPC handler calls Subscribe/Unsubscribe; each
// stream's writer thread calls Pop on its own handle. Every publish (Publish,
// PublishTo, PublishToIfAbsent) runs whole under one publish mutex, so
// publishes are totally ordered and none follows SessionEnded. One set mutex
// guards the subscriber set and the backlog; each subscriber has its own
// mutex. Lock order: publish -> set -> subscriber, never the reverse. A
// caller may hold PendingRequests' lock around a publish (prompt registration
// and replay); nothing under the publish lock calls back out.

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "minimal/v1/session_service.pb.h"
#include "minimal/common/units.hpp"
#include "minimal/common/queue_policy.hpp"
#include "minimal/rpc/policy.hpp"

namespace minimal::rpc {

class EventBroadcaster {
public:
    // Opaque per-stream state. Held by shared_ptr so a writer thread can keep
    // popping (and drain a close) while the handler unsubscribes concurrently.
    struct SubscriberState;
    using Handle = std::shared_ptr<SubscriberState>;

    // Bounds (rpc/policy.hpp, common/queue_policy.hpp): ceilings that
    // catch a runaway producer, not tuning knobs. Overflow is drop-oldest plus
    // a resync latch everywhere.

    // session_id is stamped onto the ResyncRequiredEvents this broadcaster
    // synthesizes -- they must be wire-valid ServerEvents like any other.
    // A byte bound of 0 means "events-count bound only".
    explicit EventBroadcaster(std::string session_id,
                              std::size_t max_events = common::kDefaultEventQueueMaxSize,
                              std::size_t max_bytes = kSubscriberMaxBytes,
                              std::size_t max_backlog_bytes = kBacklogMaxBytes);
    ~EventBroadcaster();

    EventBroadcaster(const EventBroadcaster&) = delete;
    EventBroadcaster& operator=(const EventBroadcaster&) = delete;

    // Attaches one stream. The FIRST subscriber receives the backlog (the
    // pre-attach buffer semantics subagent attach relies on); any later one
    // receives a ResyncRequiredEvent("late_attach") first -- it has
    // provably missed everything the earlier subscriber saw. Returns a handle
    // the stream's writer thread pops from.
    Handle Subscribe();

    // Attaches a WATCHER (an observer stream): it receives every event
    // published from now on, after a ResyncRequiredEvent("late_attach") --
    // it has missed what came before -- and it is invisible to the attach
    // semantics: it never takes or empties the backlog, never counts as the
    // first subscriber, and its presence does not stop the backlog from
    // filling while no stream is attached. So watching a session cannot
    // starve the tab that attaches to it next. Unsubscribe and Pop as for a
    // stream. `reason` is the notice's ("resumed" for an observer stream
    // following a session onto its resumed instance).
    Handle SubscribeObserver(const char* reason = "late_attach");
    // Turns a watcher into a stream subscriber in place (an observer stream
    // becoming a driver): from here it counts as a subscriber, and when it is
    // the first one it consumes the backlog -- which holds nothing it lacks:
    // it has received every event published since it subscribed, and its own
    // late-attach notice covers the rest. Serialized with every publish, so
    // no event reaches it twice or not at all. False when the handle is not
    // a watcher here (already a subscriber, unsubscribed, or closed), or the
    // session already ended (SessionEndedEvent published).
    bool Promote(const Handle& handle);
    // Detaches one stream. Idempotent; safe for a handle from an already-
    // closed broadcaster. The subscriber's queue is closed drain-first, so a
    // writer parked in Pop unwinds after delivering whatever it still holds.
    void Unsubscribe(const Handle& handle);

    // Broadcasts to every subscriber, or to the backlog when none exist.
    // Returns whether the event was accepted: false when the broadcaster is
    // closed (the stream-sink abort contract the old Push carried -- the
    // loop treats a refusal as "stop the request"), or when a SessionEnded
    // already went out: that event is terminal, so a late publisher (the
    // worker still winding down, a background watcher) is refused rather
    // than landing after it on the wire. Never blocks on a subscriber, never
    // refuses for capacity: a full destination drops its oldest and latches.
    // Publishes are serialized whole, so no subscriber sees two producers'
    // events in different orders around the terminal one.
    bool Publish(v1::ServerEvent event);

    // Targets ONE subscriber -- attach-time metadata, prompt replay. Same
    // contract as Publish, plus false when the handle is unknown or closed.
    // Never a turn edge (TurnStarted/TurnCompleted/SessionEnded): those go
    // through Publish, whose tracking stamps every later resync notice; one
    // routed here is refused (false).
    bool PublishTo(const Handle& handle, v1::ServerEvent event);

    // PublishTo, unless an identical event is already queued for this
    // subscriber -- prompt replay on attach: the first subscriber's backlog may
    // already carry the prompt, and showing it twice is worse than once.
    bool PublishToIfAbsent(const Handle& handle, v1::ServerEvent event);

    // The writer thread's drain. Blocks until an event is available or this
    // subscriber's queue is closed AND drained (nullopt = no more, ever).
    std::optional<v1::ServerEvent> Pop(const Handle& handle);

    // Pop waiting at most `wait`: nullopt on timeout, and also once the queue
    // is closed and drained -- which sets `ended`.
    std::optional<v1::ServerEvent> PopFor(const Handle& handle, std::chrono::milliseconds wait,
                                          bool& ended);
    // Non-blocking variant, for tests and any consumer that polls.
    std::optional<v1::ServerEvent> TryPop(const Handle& handle);

    // Terminate's teardown: every subscriber queue closes drain-first (the
    // SessionEndedEvent published just before this still goes out), and the
    // broadcaster refuses further publishes. Idempotent.
    void CloseAll();

    bool closed() const;
    std::size_t subscriber_count() const;
    // Events waiting in the zero-subscriber backlog. Diagnostic; the count a
    // test needs when it wants "everything the session produced while nobody
    // was attached".
    std::size_t backlog_size() const;
    // Events waiting in one subscriber's queue. Diagnostic (tests, metrics);
    // not part of the producer contract -- Publish never reads it.
    std::size_t queued(const Handle& handle) const;
    // Whether this one subscription is closed (unsubscribed, or the
    // broadcaster closed -- a late subscriber gets one closed from the start).
    bool closed(const Handle& handle) const;

private:
    // A queued event with its wire size, computed ONCE at enqueue: eviction
    // and dequeue read it back instead of re-running ByteSizeLong().
    struct QueuedEvent {
        v1::ServerEvent event;
        std::size_t bytes = 0;
    };

    // Takes the subscriber's mutex itself. The *Locked helpers require the
    // caller to already hold it -- never nest them.
    bool Deliver(SubscriberState& sub, v1::ServerEvent event);
    // Deliver's body, for a caller that already holds the subscriber's mutex
    // (PublishToIfAbsent's scan and enqueue are one critical section). The
    // caller notifies the subscriber's cv after unlocking.
    bool DeliverLocked(SubscriberState& sub, v1::ServerEvent event);
    void AcceptLocked(SubscriberState& sub, v1::ServerEvent event, std::size_t bytes);
    // Evicts the oldest item(s) from `items` until `incoming_bytes` fits under
    // max_events_ and `max_bytes` (0 = no byte bound), or the container
    // empties -- the drop-oldest rule shared by Deliver's per-subscriber queue
    // and Publish's zero-subscriber backlog. Returns whether anything was
    // evicted.
    // A subscriber queue passes its resync_queued flag, so evicting the notice
    // unlatches it; the backlog holds no notices and passes null.
    bool EvictOldestUntilFits(std::deque<QueuedEvent>& items, std::size_t& bytes_total,
                              std::size_t incoming_bytes, std::size_t max_bytes,
                              bool* resync_queued = nullptr) const;
    // Appends the resync notice unless one is already queued.
    void TakeResyncLocked(SubscriberState& sub, const char* reason);
    // Publish's turn tracking: a TurnStarted sets turn_in_flight_, a
    // TurnCompleted or SessionEnded clears it (a TurnCompleted also counts in
    // turns_completed_). Noted at the start of a
    // Publish, which runs whole under publish_mutex_: a notice any delivery
    // stamps is in step with every edge published before it.
    void NoteTurnEdge(const v1::ServerEvent& event);
    static bool IsTurnEdge(const v1::ServerEvent& event);
    static std::size_t SizeOf(const v1::ServerEvent& event);

    const std::string session_id_;
    const std::size_t max_events_;
    const std::size_t max_bytes_;
    const std::size_t max_backlog_bytes_;

    // Held across a whole Publish (lock order: publish -> set -> sub). The
    // multi-subscriber delivery runs outside set_mutex_, so without it a
    // SessionEnded could overtake an event published just before it.
    std::mutex publish_mutex_;
    // A SessionEnded was published: every later publish is refused. Guarded
    // by publish_mutex_.
    bool ended_ = false;
    mutable std::mutex set_mutex_;
    std::vector<Handle> subscribers_;
    std::vector<Handle> observers_;   // SubscribeObserver: a copy of each event
    std::deque<QueuedEvent> backlog_;
    std::size_t backlog_bytes_ = 0;
    bool backlog_latched_ = false;
    // Set by the first Subscribe: from then on the backlog is a PARTIAL
    // record (everything the earlier subscriber took is gone), so later
    // subscribers always get a resync notice rather than a silent gap.
    bool ever_subscribed_ = false;
    bool closed_ = false;
    // Written under set_mutex_ by Publish; read by TakeResyncLocked, which a
    // multi-subscriber Deliver runs outside set_mutex_ -- hence atomic.
    std::atomic<bool> turn_in_flight_{false};
    // The running turn's TurnStartedEvent.turn_id (0 between turns, and for
    // a turn the server started itself); stamped beside turn_in_flight_.
    std::atomic<std::uint64_t> running_turn_id_{0};
    // TurnCompleted events published so far; stamped beside turn_in_flight_.
    std::atomic<std::uint64_t> turns_completed_{0};
};

}  // namespace minimal::rpc
