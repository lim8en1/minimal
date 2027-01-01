// sdk-tools -- tools served by a connected SDK client, as a bundled plugin.
//
// The plugin reaches core only through generic seams:
//
//   register_tools              reserves "sdk__" and builds the hub; toolsets
//                               publish as groups "sdk__<toolset>__" when a
//                               client serves them
//   register_tool_sources       toolsets as tool source "sdk": presets allow
//                               them in their options (toolsets: [...])
//   register_permission_models  the sdk__ permission model (default: allow);
//                               lints rules naming a toolset never served
//   register_session_observer   subagent parent links, binding cleanup
//   register_services           "sdk-tools.endpoint": serve (subscription),
//                               result / bind / unbind / hello / status
//   shutdown                    fails pending calls, stops the watcher
//
// Inert until a client subscribes: no toolsets, no threads beyond the watcher.

#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/tools/tool_source.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/common/logger.hpp"
#include "sdk_tools.hpp"

namespace {

using minimal::plugins::PluginRegistrationContext;

struct State {
    std::shared_ptr<minimal::sdk_tools::Hub> hub;
    std::shared_ptr<minimal::sdk_tools::SdkToolSource> tool_source;
    std::unique_ptr<minimal::sdk_tools::SdkEndpoint> endpoint;
};

State& state() {
    static State instance;
    return instance;
}

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "sdk-tools"),
    [](const nlohmann::json& config) { (void)minimal::sdk_tools::ParseSettings(config); })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("sdk-tools")

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const PluginRegistrationContext& context) {
    auto& s = state();
    if (s.hub) return;
    s.hub = std::make_shared<minimal::sdk_tools::Hub>(
        registry, minimal::sdk_tools::ParseSettings(context.config),
        minimal::common::DefaultLogger(), context.storage);
    s.hub->Start();
    s.tool_source = std::make_shared<minimal::sdk_tools::SdkToolSource>(s.hub);
    s.endpoint = std::make_unique<minimal::sdk_tools::SdkEndpoint>(s.hub);
}

void minimal_plugin_register_tool_sources(minimal::tools::ToolSourceRegistry& registry,
                                          const PluginRegistrationContext&) {
    if (state().tool_source) {
        registry.Register(std::string(minimal::sdk_tools::kToolSourceName), state().tool_source);
    }
}

void minimal_plugin_register_permission_models(minimal::tools::PermissionModelRegistry& registry,
                                               const PluginRegistrationContext&) {
    // Weak: the model never keeps the hub alive; with the hub gone, it lints
    // nothing.
    std::weak_ptr<minimal::sdk_tools::Hub> hub = state().hub;
    registry.Register(minimal::sdk_tools::MakePermissionModel(
        [hub]() -> std::optional<std::vector<std::string>> {
            const auto live = hub.lock();
            if (!live) return std::nullopt;
            return live->LintableToolsets();
        }));
}

void minimal_plugin_register_session_observer(minimal::agent::SessionObserverRegistry& registry,
                                              const PluginRegistrationContext&) {
    if (state().hub) {
        registry.Register(std::make_shared<minimal::sdk_tools::SdkSessionObserver>(state().hub));
    }
}

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& registry,
                                      const PluginRegistrationContext&) {
    if (state().endpoint) {
        registry.Provide(minimal::plugins::PluginEndpointServiceName("sdk-tools"),
                         state().endpoint.get());
    }
}

void minimal_plugin_shutdown() {
    auto& s = state();
    if (s.hub) s.hub->Shutdown();
    s.endpoint.reset();
    s.tool_source.reset();
    s.hub.reset();
}

}  // extern "C"
