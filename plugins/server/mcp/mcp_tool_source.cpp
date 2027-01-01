#include "minimal/mcp/mcp_tool_source.hpp"

#include <algorithm>
#include <stdexcept>

namespace minimal::mcp {

std::vector<std::string> McpToolSource::MembersFor(const nlohmann::json& options) const {
    std::vector<std::string> servers;
    if (options.is_null()) return servers;
    if (!options.is_object()) throw std::runtime_error("must be a map");
    for (const auto& [key, value] : options.items()) {
        if (key != "servers") {
            throw std::runtime_error("unknown key '" + key + "' (want servers)");
        }
        if (!value.is_array()) throw std::runtime_error("servers must be a list of server names");
        for (const auto& item : value) {
            if (!item.is_string() || item.get_ref<const std::string&>().empty()) {
                throw std::runtime_error("servers must contain server names");
            }
            const auto& name = item.get_ref<const std::string&>();
            if (std::find(servers.begin(), servers.end(), name) == servers.end()) {
                servers.push_back(name);
            }
        }
    }
    return servers;
}

bool McpToolSource::Activate(const std::string& member, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) {
            error = "MCP is shutting down";
            return false;
        }
        ++in_flight_;
    }
    // Counted out however this returns (EnsureAlive must not throw, but a
    // missed decrement would hang Close for good).
    struct Done {
        McpToolSource& source;
        ~Done() {
            std::lock_guard<std::mutex> lock(source.mu_);
            --source.in_flight_;
            source.idle_.notify_all();
        }
    } done{*this};
    // A disabled server (mcps.json / SetEnabled) stays disabled even when a
    // preset names it, and that is not a failure: the session (or subagent)
    // starts with its group empty, and /mcp <name> enable connects it and
    // fills the group live. Enabling is an explicit user action.
    const auto status = manager_.StatusOf(member);
    // A channels.json channel shares the handle map but publishes no tools:
    // named in a preset's servers, it would spawn for an empty group.
    if (status.configured) {
        const auto servers = manager_.ToolServerNames();
        if (std::find(servers.begin(), servers.end(), member) == servers.end()) {
            error = "'" + member + "' is a signal channel (channels.json), not an MCP tool server";
            return false;
        }
    }
    const auto disabled = [this, &member] {
        logger_.info("MCP server '{}' is disabled; its tools appear when it is enabled", member);
        return true;
    };
    if (status.configured && !status.enabled) return disabled();
    if (manager_.EnsureAlive(member, error)) return true;
    // A disable that landed between the status read and the check is the
    // same deliberate off, not a failure.
    if (const auto now = manager_.StatusOf(member); now.configured && !now.enabled) {
        error.clear();
        return disabled();
    }
    return false;
}

void McpToolSource::Close() {
    std::unique_lock<std::mutex> lock(mu_);
    closed_ = true;
    idle_.wait(lock, [this] { return in_flight_ == 0; });
}

}  // namespace minimal::mcp
