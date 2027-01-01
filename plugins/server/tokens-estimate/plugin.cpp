// tokens-estimate -- the "estimate" token counter: serialized bytes over
// plugins.d/tokens-estimate.json "bytes_per_token" (4 by default). The
// counter settings.json tokens.counter names out of the box; disabling the
// plugin leaves a session with no counter but the ones other plugins
// register, and core then knows the context only from the backend's reports.

#include <memory>

#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/llm/token_counter.hpp"
#include "minimal/plugins/plugin_abi.h"

#include "estimate_counter.hpp"

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "tokens-estimate"),
    [](const nlohmann::json& config) {
        (void)minimal::tokens_estimate::ParseEstimateConfig(config);
    })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("tokens-estimate")

// Read at startup: a session caches the counts it took, so a ratio changed
// under it would mix two bases in one figure.
void minimal_plugin_register_token_counters(
    minimal::llm::TokenCounterRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    registry.Register("estimate",
                      std::make_shared<minimal::tokens_estimate::EstimateCounter>(
                          minimal::tokens_estimate::ParseEstimateConfig(context.config)));
}

}  // extern "C"
