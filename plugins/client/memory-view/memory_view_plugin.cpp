// memory-view -- the client half of the memory plugin pair: the "memory"
// modal the server's bare `/memory` opens (view_hint "memory"). It talks to
// the server only through the generic PluginCall channel ("memory.endpoint");
// with the server-side memory plugin disabled, the view says so instead of
// listing.

#include <memory>

#include "memory_view.hpp"
#include "minimal/client/sdk/client_plugin_abi.h"

namespace plugins = minimal::client::plugins;

extern "C" {

MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS("memory-view")

void minimal_client_plugin_register_views(plugins::ViewRegistry& registry,
                                          const plugins::ClientPluginRegistrationContext& context) {
    // No data path or widget kit offered (a test host): nothing to show.
    if (context.client_api == nullptr || context.widgets == nullptr) return;
    registry.Register(std::make_unique<minimal::memory_view::MemoryView>(
        context.client_api, context.focus, context.widgets, context.ui));
}

}  // extern "C"
