// search-searxng -- web_search over SearXNG's JSON API (searxng_backend.hpp),
// for tools-web: "search": {"backend": "searxng", ...} in
// plugins.d/tools-web.json. Inert until a config selects it.

#include <string>

#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "searxng_backend.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("search-searxng")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    // Lives as long as the process: plugins are never unloaded.
    static const auto backend = minimal::search_searxng::MakeSearxngBackend();
    services.Provide(std::string(minimal::tools_web::kSearchBackendServicePrefix) +
                         minimal::search_searxng::kBackendName,
                     backend.get());
}

}  // extern "C"
