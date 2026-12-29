#include "minimal/mcp/mcp_tool_source.hpp"

namespace minimal::mcp {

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
    if (status.configured && !status.enabled) {
        logger_.info("MCP server '{}' is disabled; its tools appear when it is enabled", member);
        return true;
    }
    return manager_.EnsureAlive(member, error);
}

void McpToolSource::Close() {
    std::unique_lock<std::mutex> lock(mu_);
    closed_ = true;
    idle_.wait(lock, [this] { return in_flight_ == 0; });
}

}  // namespace minimal::mcp
