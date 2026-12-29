#include "mcp_plugin_endpoint.hpp"

#include <algorithm>

#include <nlohmann/json.hpp>

#include "minimal/plugins/plugin_refusal.hpp"

namespace minimal::mcp {

std::string McpPluginEndpoint::Call(const std::string& method, const std::string& json_payload) {
    if (method == "list") {
        auto names = manager_.ServerNames();
        std::sort(names.begin(), names.end());
        nlohmann::json servers = nlohmann::json::array();
        for (const auto& name : names) {
            const auto status = manager_.StatusOf(name);
            servers.push_back({{"name", name},
                               {"transport",
                                status.transport == config::McpTransport::Http ? "http" : "stdio"},
                               {"configured", status.configured},
                               {"enabled", status.enabled},
                               {"alive", status.alive},
                               {"error", status.error}});
        }
        // Replace, not throw: a status error may quote a server's output cut
        // mid-character, and one such server must not fail the whole list.
        return nlohmann::json{{"servers", std::move(servers)}}.dump(
            -1, ' ', false, nlohmann::json::error_handler_t::replace);
    }
    if (method == "set_enabled") {
        // A bad request is the caller's to fix: refused, not a plugin fault.
        const auto payload = nlohmann::json::parse(json_payload.empty() ? "{}" : json_payload,
                                                   nullptr, /*allow_exceptions=*/false);
        if (!payload.is_object()) {
            throw plugins::PluginRefusal("set_enabled needs a JSON object payload");
        }
        const auto name = payload.find("name");
        if (name == payload.end() || !name->is_string() || name->get<std::string>().empty()) {
            throw plugins::PluginRefusal("set_enabled needs a server name");
        }
        // Required: a request that left it out must not connect a server.
        const auto enabled = payload.find("enabled");
        if (enabled == payload.end() || !enabled->is_boolean()) {
            throw plugins::PluginRefusal("set_enabled: \"enabled\" must be true or false");
        }
        std::string error;
        const bool ok = manager_.SetEnabled(name->get<std::string>(), enabled->get<bool>(), error);
        return nlohmann::json{{"ok", ok}, {"error", error}}.dump(
            -1, ' ', false, nlohmann::json::error_handler_t::replace);
    }
    throw plugins::PluginRefusal("unknown mcp method '" + method + "'");
}

}  // namespace minimal::mcp
