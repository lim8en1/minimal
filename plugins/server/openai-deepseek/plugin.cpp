// openai-deepseek -- provider-openai's dialect for DeepSeek's API
// (deepseek_dialect.hpp). Inert until a providers.json entry says
// "dialect": "deepseek".

#include "minimal/ext/provider-openai/dialect.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "deepseek_dialect.hpp"

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("openai-deepseek")

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& services,
                                      const minimal::plugins::PluginRegistrationContext&) {
    // Lives as long as the process: plugins are never unloaded.
    static minimal::openai_deepseek::DeepSeekDialect dialect;
    services.Provide(minimal::ext::provider_openai::DialectServiceName(minimal::openai_deepseek::kDialectName),
                     &dialect);
}

}  // extern "C"
