#include "endpoint.hpp"

#include <utility>

#include "minimal/plugins/plugin_refusal.hpp"

namespace minimal::checklist {

std::string ChecklistEndpoint::Call(const std::string& method, const std::string& json_payload) {
    auto reply = rpc_.Handle(method, json_payload);
    // A Reply the handler refused (bad arguments, no stored state) is an
    // answer for the caller, not a plugin fault the server should log.
    if (!reply.ok) throw plugins::PluginRefusal(reply.error);
    return std::move(reply.payload);
}

bool ChecklistEndpoint::Subscribe(const std::string& method, const std::string& /*json_payload*/,
                                  std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    if (method != "changes") return false;
    // What every call answers: heartbeats and empty pushes would read as a
    // session with no list.
    if (!rpc_.available()) throw plugins::PluginRefusal(ChecklistRpcService::kUnavailable);
    // Refused after shutdown: the caller then ends the stream, not waits on it.
    return hub_.AddSink(std::move(sink));
}

}  // namespace minimal::checklist
