#include "endpoint.hpp"

#include <utility>

#include "minimal/plugins/plugin_refusal.hpp"

namespace minimal::cost_tracker {

std::string CostEndpoint::Call(const std::string& method, const std::string& json_payload) {
    auto reply = rpc_.Handle(method, json_payload);
    // A Reply the handler refused (bad arguments, no stored state) is an
    // answer for the caller, not a plugin fault the server should log.
    if (!reply.ok) throw plugins::PluginRefusal(reply.error);
    return std::move(reply.payload);
}

bool CostEndpoint::Subscribe(const std::string& method, const std::string& /*json_payload*/,
                             std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    if (method != "totals") return false;
    // A sink the hub could not keep would be an open stream nothing pushes
    // to: refused with the reason instead.
    if (!hub_.AddSink(std::move(sink))) {
        throw plugins::PluginRefusal(
            "the cost totals stream is unavailable (the server is stopping, or its push thread "
            "could not start)");
    }
    return true;
}

}  // namespace minimal::cost_tracker
