// signals-message -- cross-session talk: message_session (the first producer
// on the core.signals service) and search_sessions (who is there to talk to).
// Ships ENABLED (unlike session-titler it spends no tokens unprompted and
// message_session's default permission is Ask): gated twice -- the sender by
// the tool's permission mode, the receiver by its "sessions" subscription,
// which every session holds by default (settings.json session_messages).

#include <memory>

#include "minimal/plugins/plugin_abi.h"

#include "message_tool.hpp"
#include "session_search_tool.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("signals-message")

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const minimal::plugins::PluginRegistrationContext& context) {
    // The service registry is resolved lazily at execute time (Find), so a
    // raw pointer travels inside the tool -- the titler's pattern. The
    // registry is main-owned and outlives every session and tool call.
    registry.Register(
        minimal::signals_message::MakeMessageSessionTool(context.services));
    registry.Register(minimal::signals_message::MakeSearchSessionsTool(context.services));
}

}  // extern "C"
