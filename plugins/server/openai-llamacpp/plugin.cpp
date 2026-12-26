// openai-llamacpp -- provider-openai's dialect for llama.cpp's llama-server
// (llamacpp_dialect.hpp). Inert until a providers.json entry says
// "dialect": "llamacpp".

#include "minimal/ext/provider-openai/dialect.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "llamacpp_dialect.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("openai-llamacpp")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    // Lives as long as the process: plugins are never unloaded.
    static minimal::openai_llamacpp::LlamaCppDialect dialect;
    services.Provide(minimal::ext::provider_openai::DialectServiceName(minimal::openai_llamacpp::kDialectName),
                     &dialect);
}

}  // extern "C"
