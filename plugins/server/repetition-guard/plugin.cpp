// repetition-guard -- cuts off a response stuck repeating one block of text
// or thinking, through core's stream-guard point (agent/stream_guard.hpp), and
// stops a turn stuck making the same tool calls round after round, through
// its round-guard point (agent/round_guard.hpp). Core owns the stop (no
// retry, no further provider call, the stop reason, the error); this plugin
// owns only the judgment of what counts as stuck.

#include "minimal/agent/round_guard.hpp"
#include "minimal/agent/stream_guard.hpp"
#include "minimal/common/live_value.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/plugins/plugin_abi.h"

#include "repetition_guard.hpp"

namespace {

using minimal::repetition_guard::RepetitionConfig;

// What each new response and turn reads; swapped by
// minimal_plugin_reconfigure.
std::shared_ptr<minimal::common::LiveValue<RepetitionConfig>>& LiveConfig() {
    static std::shared_ptr<minimal::common::LiveValue<RepetitionConfig>> config;
    return config;
}

// Both registrations share one config: made by whichever runs first.
const std::shared_ptr<minimal::common::LiveValue<RepetitionConfig>>& SharedConfig(
    const minimal::plugins::PluginRegistrationContext& context) {
    if (!LiveConfig()) {
        LiveConfig() = std::make_shared<minimal::common::LiveValue<RepetitionConfig>>(
            minimal::repetition_guard::ParseRepetitionConfig(context.config));
    }
    return LiveConfig();
}

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "repetition-guard"),
    [](const nlohmann::json& config) {
        (void)minimal::repetition_guard::ParseRepetitionConfig(config);
    })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("repetition-guard")

void minimal_plugin_register_stream_guards(
    minimal::agent::StreamGuardRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    registry.Register(minimal::repetition_guard::MakeRepetitionGuardFactory(SharedConfig(context)));
}

void minimal_plugin_register_round_guards(
    minimal::agent::RoundGuardRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    registry.Register(
        minimal::repetition_guard::MakeRoundRepetitionGuardFactory(SharedConfig(context)));
}

// Every field is live: the next response or turn reads the new values.
bool minimal_plugin_reconfigure(const nlohmann::json& config, std::string& error) {
    if (!LiveConfig()) {
        error = "repetition-guard is not registered";
        return false;
    }
    try {
        LiveConfig()->Set(minimal::repetition_guard::ParseRepetitionConfig(config));
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

}  // extern "C"
