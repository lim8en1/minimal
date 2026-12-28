#pragma once

// The wire-facing half of what SessionChannels used to bundle whole
// (agent/session.hpp's SessionChannels keeps the domain half: InjectionQueue
// and background_tasks_live). Split so agent::Session never needs to name
// EventBroadcaster or PendingRequests -- see EventTranslator, the one thing
// built against this block that agent/ code ever touches, and only through
// the opaque agent::SessionEventSink / Session::transport() handle.
//
// Same shared_ptr-by-value lifetime pattern SessionChannels used: a sink or
// checker that must outlive the worker thread (or Session itself) captures
// this block, not `this` or a raw reference, so Publish/Resolve into a torn-
// down session refuses harmlessly instead of dangling.

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "minimal/rpc/event_broadcaster.hpp"
#include "minimal/rpc/pending_requests.hpp"

namespace minimal::rpc {

// The request_ids a client is waiting on a CommandResult for: accepted on the
// reader (a CommandInvocation, a SetAgentPreset / SetModel) and not yet
// answered. What a resync snapshot lists as commands in flight -- the answer
// itself may be among the events the gap dropped. Bounded by the answer
// contract: every accepted request is answered (run, refused or timed out),
// and the answer's publish removes it. A multiset: request_ids are each
// client's own counter, so two clients can owe the same id. Any thread.
class InFlightRequests {
public:
    void Accepted(const std::string& request_id) {
        const std::lock_guard<std::mutex> lock(mutex_);
        ids_.insert(request_id);
    }
    // Before the answer is published, never after: a resync snapshot taken in
    // between would list a request whose answer is already queued ahead of the
    // notice -- and possibly evicted, pinning it in flight on the client.
    void Answered(const std::string& request_id) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = ids_.find(request_id);
        if (it != ids_.end()) ids_.erase(it);   // one of them
    }
    std::vector<std::string> Snapshot() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return {ids_.begin(), ids_.end()};
    }

private:
    mutable std::mutex mutex_;
    std::multiset<std::string> ids_;
};

struct TransportChannels {
    // session_id is threaded to EventBroadcaster because the resync notices it
    // synthesizes must be wire-valid ServerEvents (see event_broadcaster.hpp).
    explicit TransportChannels(std::string session_id) : queue(std::move(session_id)) {}

    EventBroadcaster queue;
    PendingRequests pending;
    InFlightRequests in_flight;
};

inline std::shared_ptr<TransportChannels> MakeTransportChannels(std::string session_id) {
    return std::make_shared<TransportChannels>(std::move(session_id));
}

}  // namespace minimal::rpc
