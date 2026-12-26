// openai-openrouter -- provider-openai's dialect for OpenRouter
// (openrouter_dialect.hpp). Inert until a providers.json entry says
// "dialect": "openrouter".

#include "minimal/ext/provider-openai/dialect.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "openrouter_dialect.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("openai-openrouter")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    // Lives as long as the process: plugins are never unloaded.
    static minimal::openai_openrouter::OpenRouterDialect dialect;
    services.Provide(minimal::ext::provider_openai::DialectServiceName(
                         minimal::openai_openrouter::kDialectName),
                     &dialect);
}

}  // extern "C"
