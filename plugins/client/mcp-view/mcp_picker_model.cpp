#include "mcp_picker_model.hpp"

#include <algorithm>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/json_fields.hpp"
#include "minimal/client/sdk/utf8.hpp"

namespace minimal::mcp_view {
namespace {

// One menu row: the name, transport and an MCP server's own error text are
// the server's, and a multi-line error (a stderr dump) made the row as tall.
// Line breaks read as spaces; the other controls draw nothing anyway.
std::string OneLine(std::string text) {
    std::replace_if(text.begin(), text.end(),
                    [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
    return client::StripControlChars(text);
}

}  // namespace

std::optional<std::vector<McpServerStatus>> ParseServerList(const std::string& json) {
    const auto doc = nlohmann::json::parse(json, nullptr, /*allow_exceptions=*/false);
    if (!doc.is_object() || !doc.contains("servers") || !doc.at("servers").is_array()) {
        return std::nullopt;
    }
    std::vector<McpServerStatus> out;
    for (const auto& server : doc.at("servers")) {
        if (!server.is_object()) continue;
        McpServerStatus status;
        // Typed reads (FieldOr): json::value() threw on a mistyped member.
        status.name = client::FieldOr(server, "name", "");
        if (status.name.empty()) continue;
        status.transport = client::FieldOr(server, "transport", "stdio");
        status.enabled = client::FieldOr(server, "enabled", false);
        status.alive = client::FieldOr(server, "alive", false);
        status.error = client::FieldOr(server, "error", "");
        out.push_back(std::move(status));
    }
    return out;
}

std::vector<McpPickerRow> BuildMcpPickerRows(const std::vector<McpServerStatus>& servers,
                                             const std::string& filter) {
    const std::string lowered_filter = client::ToLower(filter);

    std::vector<const McpServerStatus*> ordered;
    ordered.reserve(servers.size());
    for (const auto& server : servers) ordered.push_back(&server);
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const McpServerStatus* a, const McpServerStatus* b) {
                         return a->name < b->name;
                     });

    std::vector<McpPickerRow> rows;
    for (const auto* server : ordered) {
        if (!lowered_filter.empty() &&
            client::ToLower(server->name).find(lowered_filter) == std::string::npos) {
            continue;
        }
        std::string label = server->name + "  [" + server->transport + ", ";
        if (!server->enabled) {
            label += "disabled]";
        } else if (server->alive) {
            label += "enabled, connected]";
        } else if (!server->error.empty()) {
            label += "enabled, error: " + server->error + "]";
        } else {
            label += "enabled, not yet connected]";
        }
        rows.push_back(McpPickerRow{OneLine(std::move(label)), server->name});
    }
    return rows;
}

}  // namespace minimal::mcp_view
