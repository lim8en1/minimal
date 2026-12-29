#include "tasks_rpc_service.hpp"

#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::tasks {

plugins::PluginRpcHandler::Reply TasksRpcService::Handle(const std::string& method,
                                                         std::string_view json_payload) {
    if (method != "list") {
        return Reply{false, "", "tasks: unknown method \"" + method + "\" (expected \"list\")"};
    }

    nlohmann::json body;
    try {
        body = json_payload.empty() ? nlohmann::json::object()
                                    : nlohmann::json::parse(json_payload);
    } catch (const std::exception& error) {
        return Reply{false, "", std::string("tasks: payload is not valid JSON: ") + error.what()};
    }
    if (!body.is_object()) return Reply{false, "", "tasks: payload must be a JSON object"};

    std::vector<std::string> session_ids;
    if (const auto filter = body.find("session_ids"); filter != body.end()) {
        if (!filter->is_array()) {
            return Reply{false, "", "tasks: 'session_ids' must be an array of strings"};
        }
        for (const auto& id : *filter) {
            if (!id.is_string()) {
                return Reply{false, "", "tasks: 'session_ids' must be an array of strings"};
            }
            session_ids.push_back(id.get<std::string>());
        }
    } else {
        session_ids = index_.SessionIds();
    }

    auto sessions = nlohmann::json::array();
    for (const auto& session_id : session_ids) {
        auto tasks = index_.List(session_id);
        // A named session with no tasks is absent, as in the unfiltered form.
        if (tasks.empty()) continue;
        sessions.push_back({{"session_id", session_id}, {"tasks", TasksJson(tasks)}});
    }
    // A label is producer text verbatim (a bash command, python code), so it
    // can carry ill-formed UTF-8; the strict dump would throw on it.
    return Reply{true,
                 nlohmann::json({{"sessions", std::move(sessions)}})
                     .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                 ""};
}

}  // namespace minimal::tasks
