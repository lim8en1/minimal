#pragma once

// core.session_events (agent/session_event_service.hpp), implemented where
// events are wire events: a watch is an observer subscription on the
// session's EventBroadcaster (SubscribeObserver), each event encoded with
// protobuf's own JSON -- no mapping of core's to keep in step with the proto.
//
// Same late-wiring shape as core.session_support: constructed and Provided
// before Seal, so the collision scan sees the name; Wire()d once the session
// registry exists, before serving. An unwired tap watches nothing.

#include <memory>
#include <string>

#include "minimal/agent/session_event_service.hpp"

namespace minimal::agent {
class SessionRegistry;
}

namespace minimal::rpc {

class SessionEventTap final : public agent::SessionEventService {
public:
    // Main, single-threaded, before serving. `sessions` outlives every watch
    // call (a watch itself holds only the session's transport block).
    void Wire(agent::SessionRegistry& sessions) { sessions_ = &sessions; }

    std::unique_ptr<agent::SessionWatch> Watch(const std::string& session_id) override;

private:
    agent::SessionRegistry* sessions_ = nullptr;
};

}  // namespace minimal::rpc
