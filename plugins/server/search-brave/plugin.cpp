// search-brave -- web_search over the Brave Search API (brave_backend.hpp),
// for tools-web: "search": {"backend": "brave", ...} in
// plugins.d/tools-web.json. Inert until a config selects it.

#include <string>

#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "brave_backend.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("search-brave")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    // Lives as long as the process: plugins are never unloaded.
    static const auto backend = minimal::search_brave::MakeBraveBackend();
    services.Provide(std::string(minimal::tools_web::kSearchBackendServicePrefix) +
                         minimal::search_brave::kBackendName,
                     backend.get());
}

}  // extern "C"
