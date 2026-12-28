// signals-message -- cross-session talk: message_session (the first producer
// on the core.signals service) and search_sessions (who is there to talk to).
// Ships ENABLED (unlike auto-naming it spends no tokens unprompted, and a
// message changes nothing but the recipient's conversation): gated twice --
// the sender by the tool's permission mode (allow by default; an operator
// sets `message_session: ask`), the receiver by its "sessions" subscription.
// This plugin registers that subscription as a default for every session at
// load, so disabling it turns cross-session messages off: no session
// subscribes, and nothing can send.

#include <memory>

#include "minimal/agent/signal_service.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "permission.hpp"

#include "message_tool.hpp"
#include "session_search_tool.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("signals-message")

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const minimal::plugins::PluginRegistrationContext& context) {
    // The service registry is resolved lazily at execute time (Find), so a
    // raw pointer travels inside the tool -- the titler's pattern. The
    // registry is main-owned and outlives every session and tool call.
    // Every session can be messaged while this plugin is enabled -- its
    // parent, its children, any session search_sessions lists. Registered
    // here, at load and before serving, like the mcp plugin's channels: a
    // host without core.signals simply has no cross-session messages.
    if (auto* signals = context.services != nullptr
                            ? static_cast<minimal::agent::SignalService*>(
                                  context.services->Find(minimal::agent::kSignalServiceName))
                            : nullptr) {
        std::string error;
        if (!signals->AddDefaultSubscription(minimal::agent::kInternalSignalSource, error)) {
            minimal::common::DefaultLogger().warn(
                "signals-message: sessions will not receive messages: {}", error);
        }
    }
    registry.Register(
        minimal::signals_message::MakeMessageSessionTool(context.services));
    registry.Register(minimal::signals_message::MakeSearchSessionsTool(context.services));
}

// The permissions of this plugin's tools (permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& /*context*/) {
    registry.RegisterSpec(minimal::signals_message::MakePermissionSpec());
}

}  // extern "C"
