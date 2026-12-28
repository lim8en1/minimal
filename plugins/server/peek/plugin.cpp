// peek -- watch a live session from a shell, read-only, through the generic
// plugin channel (`minimal plugin subscribe peek watch ...`; peek_endpoint.hpp).
// Reads core.session_events; disabled, nothing watches.

#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/service_registry.hpp"

#include "peek_endpoint.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("peek")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext& context) {
    // Process lifetime, like the registry that holds it.
    static minimal::peek::PeekEndpoint endpoint(context.services);
    registry.Provide(minimal::plugins::PluginEndpointServiceName("peek"), &endpoint);
}

}  // extern "C"
