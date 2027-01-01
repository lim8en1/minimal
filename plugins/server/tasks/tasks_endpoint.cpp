#include "tasks_endpoint.hpp"

#include <utility>

#include "minimal/plugins/plugin_refusal.hpp"

namespace minimal::tasks {

std::string TasksEndpoint::Call(const std::string& method, const std::string& json_payload) {
    auto reply = rpc_.Handle(method, json_payload);
    // A Reply the handler refused (bad arguments, no stored state) is an
    // answer for the caller, not a plugin fault the server should log.
    if (!reply.ok) throw plugins::PluginRefusal(reply.error);
    return std::move(reply.payload);
}

bool TasksEndpoint::Subscribe(const std::string& method, const std::string& /*json_payload*/,
                              std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    if (method != "changes") return false;
    // A refused sink (the hub shut down) must not read as a live stream that
    // never pushes.
    return hub_.AddSink(std::move(sink));
}

}  // namespace minimal::tasks
