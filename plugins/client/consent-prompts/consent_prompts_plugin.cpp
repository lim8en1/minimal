// consent-prompts -- the permission, batched-permission and confirmation
// prompt renderers (consent_prompts.hpp).

#include "consent_prompts.hpp"
#include "minimal/client/sdk/client_plugin_abi.h"

namespace plugins = minimal::client::plugins;

extern "C" {

MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS("consent-prompts")

void minimal_client_plugin_register_prompt_renderers(
    plugins::PromptRendererRegistry& registry,
    const plugins::ClientPluginRegistrationContext& context) {
    namespace consent = minimal::client::consent_prompts;
    // First: a bad value fails the plugin, naming the field, with or
    // without a kit.
    const auto config = consent::ParseConsentConfig(context.config);
    // Without a kit there is nothing to draw with; the kinds stay unclaimed
    // and the host refuses to start (they are required).
    if (context.widgets == nullptr) return;
    for (auto& renderer : consent::MakeRenderers(context.widgets, context.keys,
                                                 consent::HostTiming(config, context.ui))) {
        registry.Register(std::move(renderer));
    }
}

}  // extern "C"
