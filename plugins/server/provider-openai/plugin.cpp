// provider-openai -- the OpenAI chat-completions provider.
//
// Registers a factory under the kind string "openai", which providers.json
// references. There is no ProviderKind enum: the registry is string-keyed
// precisely so a plugin can add a kind core has never heard of.
//
// Targets any OpenAI-compatible endpoint via base_url, including local
// llama.cpp / vLLM servers -- which is why llama.cpp needs no dedicated provider.
//
// Thread-safety contract: instances are shared across concurrent sessions by the
// provider instance cache, so implementations must hold NO mutable state across
// calls -- one CURL handle per call, stream-reassembly state local to the call.

#include <memory>

#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/plugins/plugin_abi.h"

#include "openai_model_catalog.hpp"
#include "openai_options.hpp"
#include "openai_provider.hpp"
#include "openai_variant_params.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("provider-openai")

void minimal_plugin_register_provider_factories(
    minimal::llm::ProviderFactoryRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("openai", [](const minimal::llm::ProviderConfig& config) {
        return std::make_unique<minimal::provider_openai::OpenAiProvider>(config);
    });
}

void minimal_plugin_register_model_catalogs(
    minimal::llm::ModelCatalogRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    // The SAME kind string as the factory above: a providers.json entry's
    // `backend` selects both how to chat and how to list. The catalog is a
    // stateless utility (one CURL handle per call), so one shared instance is
    // safe across concurrent resolvers.
    registry.Register("openai", std::make_shared<minimal::provider_openai::OpenAiModelCatalog>(
                                    minimal::net::HttpClient{}));
}

// The "@effort" ladder a LiteLLM proxy's /model/info advertises, and the
// verbatim wire word for its rungs (openai_variant_params.hpp).
void minimal_plugin_register_variant_params(
    minimal::llm::VariantParamsRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register("openai", std::make_shared<minimal::provider_openai::OpenAiVariantParams>());
}

// Checks each openai entry's "dialect" and "options" when providers.json is
// parsed, so a typo there is a config error at startup rather than a request
// that silently ignores it (openai_options.hpp).
void minimal_plugin_register_provider_config_extensions(
    minimal::config::ProviderConfigExtensions& extensions,
    const minimal::plugins::PluginRegistrationContext&) {
    extensions.AddTranslator(std::make_shared<minimal::provider_openai::OpenAiEntryValidator>());
}

}  // extern "C"
