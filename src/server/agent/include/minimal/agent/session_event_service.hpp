#pragma once

// core.session_events: a read-only tap on a live session's event stream --
// what an attached client receives, for a plugin (peek: watching a session
// from a shell). Interface only, header-only; the implementation lives where
// events become wire events (rpc::SessionEventTap) and is Provided by main
// before Seal, wired once the session registry exists.
//
// A watch writes nothing to the session: it starts no turn, answers no
// prompt, cancels nothing, and does not count as an attached client (it
// keeps no session or server alive). It never takes the backlog a session
// keeps for the client that attaches next, so watching cannot starve the tab
// that owns the session.

#include <chrono>
#include <memory>
#include <string>

namespace minimal::agent {

inline constexpr const char* kSessionEventServiceName = "core.session_events";

class SessionWatch {
public:
    enum class Status {
        kEvent,   // `event` holds the next one
        kIdle,    // nothing arrived within the wait
        kEnded,   // the session ended (or the watch was dropped); nothing follows
    };
    struct Next {
        Status status = Status::kEnded;
        // The wire event (ServerEvent) in protobuf's JSON encoding, proto
        // field names ("stream_event": {"text_delta": {"text": ...}}).
        std::string event;
    };

    virtual ~SessionWatch() = default;  // unsubscribes
    // The next event, waiting at most `wait`. The first is always a
    // resync_required ("late_attach"): earlier output is in the transcript.
    virtual Next Wait(std::chrono::milliseconds wait) = 0;
};

class SessionEventService {
public:
    virtual ~SessionEventService() = default;
    // A watch on live session `session_id` from now on; null when no such
    // session is open. Any thread.
    virtual std::unique_ptr<SessionWatch> Watch(const std::string& session_id) = 0;
};

}  // namespace minimal::agent
