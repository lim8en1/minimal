// openai-litellm -- provider-openai's dialect for a LiteLLM proxy
// (litellm_dialect.hpp). Inert until a providers.json entry says
// "dialect": "litellm".

#include "minimal/ext/provider-openai/dialect.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "litellm_dialect.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("openai-litellm")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    // Lives as long as the process: plugins are never unloaded.
    static minimal::openai_litellm::LiteLlmDialect dialect;
    services.Provide(
        minimal::ext::provider_openai::DialectServiceName(minimal::openai_litellm::kDialectName),
        &dialect);
}

}  // extern "C"
