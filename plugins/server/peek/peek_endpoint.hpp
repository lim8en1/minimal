#pragma once

// peek's endpoint ("peek.endpoint"): watch a live session from a shell.
//
//   minimal plugin subscribe peek watch '{"session_id": "<id>"}'
//       the session's events, one JSON object per line (core.session_events'
//       encoding: the wire ServerEvent, proto field names), until its next
//       turn completes
//   ... '{"session_id": "<id>", "follow": true}'          until the session ends
//   ... '{"session_id": "<id>", "format": "text"}'        the assistant's words
//
// Read-only: a watch starts no turn, answers no prompt and cancels nothing
// (core.session_events), and leaving -- Ctrl-C -- only drops the watch. A
// session that is not live is refused with the reason. There is no Call:
// every method is a subscription.

#include <memory>
#include <string>

#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/service_registry.hpp"

namespace minimal::peek {

class PeekEndpoint final : public plugins::PluginEndpoint {
public:
    // `services` is the host's, resolved per subscription (the service is
    // core's, Provided before any plugin loads).
    explicit PeekEndpoint(const plugins::ServiceRegistry* services) : services_(services) {}

    std::string Call(const std::string& method, const std::string& json_payload) override;
    bool Subscribe(const std::string& method, const std::string& json_payload,
                   std::shared_ptr<plugins::PluginSubscriptionSink> sink) override;

private:
    const plugins::ServiceRegistry* services_;
};

}  // namespace minimal::peek
