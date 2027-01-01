// provider-openai -- the OpenAI chat-completions provider.
//
// Registers a factory under the kind string "openai", which providers.json
// references. There is no ProviderKind enum: the registry is string-keyed
// precisely so a plugin can add a kind core has never heard of.
//
// Speaks the plain protocol to any OpenAI-compatible endpoint via base_url.
// What a platform does differently is a DIALECT, another plugin's object
// implementing minimal/ext/provider-openai/dialect.hpp, selected by an entry's
// "dialect" and looked up in the ServiceRegistry when the entry is used
// (openai_dialects.hpp).
//
// Thread-safety contract: instances are shared across concurrent sessions by the
// provider instance cache, so implementations must hold NO mutable state across
// calls -- one CURL handle per call, stream-reassembly state local to the call.

#include <memory>

#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/llm/token_counter.hpp"
#include "minimal/llm/variant_params.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "openai_dialects.hpp"
#include "openai_model_catalog.hpp"
#include "openai_options.hpp"
#include "openai_provider.hpp"
#include "openai_token_counter.hpp"
#include "openai_variant_params.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("provider-openai")

// The dialect is resolved when the entry's provider is built -- after every
// plugin loaded -- and one no loaded plugin provides fails that build, naming
// the ones that are.
void minimal_plugin_register_provider_factories(
    minimal::llm::ProviderFactoryRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    const minimal::plugins::ServiceRegistry* services = context.services;
    registry.Register("openai", [services](const minimal::llm::ProviderConfig& config) {
        return std::make_unique<minimal::provider_openai::OpenAiProvider>(
            config, minimal::provider_openai::ResolveDialect(services, config.dialect));
    });
}

void minimal_plugin_register_model_catalogs(
    minimal::llm::ModelCatalogRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // The SAME kind string as the factory above: a providers.json entry's
    // `backend` selects both how to chat and how to list. The catalog is a
    // stateless utility (one CURL handle per call), so one shared instance is
    // safe across concurrent resolvers.
    registry.Register("openai", std::make_shared<minimal::provider_openai::OpenAiModelCatalog>(
                                    minimal::net::HttpClient{}, context.services));
}

// The "@effort" ladder a model's dialect reads from its catalog metadata, and
// the verbatim wire word for its rungs (openai_variant_params.hpp).
void minimal_plugin_register_variant_params(
    minimal::llm::VariantParamsRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    registry.Register("openai",
                      std::make_shared<minimal::provider_openai::OpenAiVariantParams>(context.services));
}

// Checks each openai entry's "dialect" and "options" when providers.json is
// parsed, so a typo there is a config error at startup rather than a request
// that silently ignores it (openai_options.hpp).
void minimal_plugin_register_provider_config_extensions(
    minimal::config::ProviderConfigExtensions& extensions,
    const minimal::plugins::PluginRegistrationContext& context) {
    extensions.AddTranslator(
        std::make_shared<minimal::provider_openai::OpenAiEntryValidator>(context.services));
}

// "openai": the entry's dialect counts the chat body this plugin would send
// (Dialect::CountTokens) -- llama-server's own template and tokenizer, for
// one. Opt-in: a providers.json entry or model names it as its
// token_counter; a dialect with no count hands it to the next counter.
void minimal_plugin_register_token_counters(
    minimal::llm::TokenCounterRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    registry.Register("openai", std::make_shared<minimal::provider_openai::OpenAiTokenCounter>(
                                    minimal::net::HttpClient{}, context.services));
}

}  // extern "C"
