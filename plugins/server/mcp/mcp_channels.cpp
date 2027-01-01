#include "mcp_channels.hpp"

#include <algorithm>
#include <utility>

#include "minimal/common/logger.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "minimal/mcp/signal_protocol.hpp"

namespace minimal::mcp {

ChannelWiring MakeChannelWiring(config::ChannelsConfig channels, agent::SignalService* signals) {
    ChannelWiring wiring;
    wiring.config = std::move(channels);
    // No service, no sink: the plugin warned once at load, and a log line per
    // frame from the read thread would only repeat it.
    if (signals == nullptr) return wiring;
    wiring.on_notification = [signals](const std::string& channel, const std::string& raw) {
        // Runs on the channel's read thread: decode, hand over, never block.
        SignalFrame frame;
        std::string error;
        if (!ParseSignalNotification(raw, frame, error)) {
            if (!error.empty()) {
                common::DefaultLogger().warn("signal channel '{}': {}", channel, error);
            }
            return;
        }
        signals->DeliverExternal(channel, frame.signal, frame.content, frame.meta);
    };
    wiring.on_connected = [signals](const std::string& channel, const std::string& instructions) {
        signals->SetChannelInstructions(channel, instructions);
    };
    return wiring;
}

void RegisterChannels(const config::ChannelsConfig& channels, McpClientManager& manager,
                      agent::SignalService& signals, McpChannelSource& source,
                      const std::function<void(const std::string&)>& warn) {
    // Disabled channels too: the router entry is a declaration, delivery
    // depends on the connection, and a channel enabled at run time must be
    // deliverable without a restart.
    const auto built = manager.ChannelNames();
    for (const auto& entry : channels.entries) {
        if (std::find(built.begin(), built.end(), entry.name) == built.end()) continue;
        std::string error;
        if (!signals.RegisterExternalChannel(
                agent::ExternalChannel{entry.name, entry.extended, entry.signals,
                                       std::string(kMcpPluginName)},
                &source,
                error)) {
            warn("signal channel '" + entry.name + "' skipped: " + error);
        }
    }
}

}  // namespace minimal::mcp
