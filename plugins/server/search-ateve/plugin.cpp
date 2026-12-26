// search-ateve -- web_search over the Ateve Search API (ateve_backend.hpp),
// for tools-web: "search": {"backend": "ateve", ...} in
// plugins.d/tools-web.json. Inert until a config selects it.

#include <string>

#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "ateve_backend.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("search-ateve")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    // Lives as long as the process: plugins are never unloaded.
    static const auto backend = minimal::search_ateve::MakeAteveBackend();
    services.Provide(std::string(minimal::tools_web::kSearchBackendServicePrefix) +
                         minimal::search_ateve::kBackendName,
                     backend.get());
}

}  // extern "C"
