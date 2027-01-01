#pragma once

#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/common/logger.hpp"
#include "minimal/mcp/mcp_client_manager.hpp"
#include "minimal/mcp/naming.hpp"
#include "minimal/tools/tool_source.hpp"

namespace minimal::mcp {

// The MCP servers as a tool source (tools/tool_source.hpp): members are the
// mcps.json servers, activating one brings its shared connection up and
// answers its tool group ("mcp__<server>__").
inline constexpr const char* kMcpToolSourceName = "mcp";

class McpToolSource final : public tools::ToolSource {
public:
    McpToolSource(McpClientManager& manager, common::Logger& logger)
        : manager_(manager), logger_(logger) {}

    std::vector<std::string> Members() const override { return manager_.ToolServerNames(); }

    // A preset's options for this plugin: `servers: [<server>, ...]`, the
    // ones its sessions bring up. No `servers`: none.
    std::vector<std::string> MembersFor(const nlohmann::json& options) const override;

    std::string GroupOf(const std::string& member) const override { return McpGroup(member); }

    bool Activate(const std::string& member, std::string& error) override;

    std::string ReconnectHint(const std::string& member) const override {
        return "retry it with /mcp " + member + " enable";
    }

    // Core activates on a thread it detaches once the session's budget is
    // spent, so an activation can still be connecting when the plugin shuts
    // down -- and the manager it uses, and the registry that manager
    // publishes into, would be gone under it. Close() refuses every later
    // activation and waits out those in flight, with no ceiling of its own:
    // one can wait on the server's start_mu, ping (the request timeout),
    // reconnect (the connect budget, plus a failed handshake's teardown
    // graces) and list tools (the request timeout again). Called before the
    // manager is destroyed.
    void Close();

private:
    McpClientManager& manager_;
    common::Logger& logger_;
    std::mutex mu_;
    std::condition_variable idle_;
    int in_flight_ = 0;
    bool closed_ = false;
};

}  // namespace minimal::mcp
