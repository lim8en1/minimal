// openai-vllm -- provider-openai's dialect for vLLM's OpenAI-compatible server
// (vllm_dialect.hpp). Inert until a providers.json entry says
// "dialect": "vllm".

#include "minimal/ext/provider-openai/dialect.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "vllm_dialect.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("openai-vllm")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    // Lives as long as the process: plugins are never unloaded.
    static minimal::openai_vllm::VllmDialect dialect;
    services.Provide(minimal::ext::provider_openai::DialectServiceName(minimal::openai_vllm::kDialectName),
                     &dialect);
}

}  // extern "C"
