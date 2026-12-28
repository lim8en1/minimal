#pragma once

// The generic client channel's endpoint, provided as "tasks.endpoint":
//   - Call(method, payload) is the ".rpc" service verbatim (tasks_rpc_service.hpp);
//     a refusal throws PluginRefusal: the caller gets the reason, and
//     nothing is logged as a plugin fault.
//   - Subscribe("changes", _) attaches the stream to the push hub
//     (tasks_hub.hpp); anything else is refused (NOT_FOUND).

#include <memory>
#include <string>

#include "minimal/plugins/plugin_endpoint.hpp"
#include "tasks_rpc_service.hpp"
#include "tasks_hub.hpp"

namespace minimal::tasks {

class TasksEndpoint final : public plugins::PluginEndpoint {
public:
    // Borrowed; process lifetime.
    TasksEndpoint(TasksRpcService& rpc, TasksHub& hub) : rpc_(rpc), hub_(hub) {}

    std::string Call(const std::string& method, const std::string& json_payload) override;

    bool Subscribe(const std::string& method, const std::string& json_payload,
                   std::shared_ptr<plugins::PluginSubscriptionSink> sink) override;

private:
    TasksRpcService& rpc_;
    TasksHub& hub_;
};

}  // namespace minimal::tasks
