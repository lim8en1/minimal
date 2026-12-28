// subagents -- spawn_subagent and everything that makes a child session a
// subagent: whether one may start and how many, its model and prompt, what
// its parent reads, its hooks and its channels (spawn_tool.hpp). Core starts
// the child and keeps it safe (core.child_sessions); disabling this plugin
// is the off switch, and nothing of it remains.

#include <exception>
#include <memory>
#include <string>
#include <utility>

#include "minimal/agent/session_observer.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/live_value.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/plugins/config_check.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "model_choices.hpp"
#include "spawn_permission_model.hpp"
#include "spawn_tool.hpp"
#include "spawn_tree.hpp"
#include "subagents_config.hpp"

namespace {

using minimal::subagents::SubagentsConfig;

// Process lifetime, like the plugin handle; filled at registration.
std::shared_ptr<minimal::common::LiveValue<SubagentsConfig>>& LiveConfig() {
    static std::shared_ptr<minimal::common::LiveValue<SubagentsConfig>> config;
    return config;
}

// One tree for the process: the spawn tool counts in it, the session observer
// forgets a child that ended.
const std::shared_ptr<minimal::subagents::SpawnTree>& Tree() {
    static const auto tree = std::make_shared<minimal::subagents::SpawnTree>();
    return tree;
}

class TreeObserver final : public minimal::agent::SessionObserver {
public:
    void OnSessionEnded(const minimal::agent::SessionInfo& info) override {
        Tree()->Forget(info.session_id);
    }
};

std::shared_ptr<minimal::subagents::ModelChoices>& Choices() {
    static std::shared_ptr<minimal::subagents::ModelChoices> choices;
    return choices;
}

// Minted by register_hook_points, which the loader runs before
// register_tools, so the tool is built with live handles.
minimal::hooks::HookPoint& StartedPoint() {
    static minimal::hooks::HookPoint point;
    return point;
}
minimal::hooks::HookPoint& CompletedPoint() {
    static minimal::hooks::HookPoint point;
    return point;
}

std::shared_ptr<minimal::subagents::ModelChoices> ChoicesFor(
    const minimal::plugins::PluginRegistrationContext& context) {
    if (!Choices()) {
        Choices() = std::make_shared<minimal::subagents::ModelChoices>(context.storage);
    }
    return Choices();
}

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName,
                                       minimal::subagents::kPluginName),
    [](const nlohmann::json& config) { (void)minimal::subagents::ParseSubagentsConfig(config); })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS(minimal::subagents::kPluginName)

void minimal_plugin_register_hook_points(minimal::hooks::HookDispatcher& registry,
                                         const minimal::plugins::PluginRegistrationContext&) {
    // Observe-only. subagents.completed's stop_reason is filterable (a hook
    // for failed children only); the started payload's task is the parent
    // model's own text, deliberately not.
    StartedPoint() = registry.RegisterPoint(
        {minimal::subagents::kStartedPoint, /*veto_capable=*/false, /*filterable=*/{}});
    CompletedPoint() = registry.RegisterPoint(
        {minimal::subagents::kCompletedPoint, /*veto_capable=*/false, {"stop_reason"}});
}

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const minimal::plugins::PluginRegistrationContext& context) {
    LiveConfig() = std::make_shared<minimal::common::LiveValue<SubagentsConfig>>(
        minimal::subagents::ParseSubagentsConfig(context.config));
    minimal::subagents::SpawnDeps deps;
    deps.services = context.services;
    deps.config = LiveConfig();
    deps.tree = Tree();
    deps.choices = ChoicesFor(context);
    // Optional: an absent -- or unreadable -- file is no prefix, never a
    // plugin that fails to load.
    try {
        deps.system_prefix = minimal::common::ReadFileOrEmpty(minimal::common::ConfigDir() /
                                                              "prompts" / "subagent.md");
    } catch (const std::exception& e) {
        minimal::common::DefaultLogger().warn("subagents: prompts/subagent.md not read: {}",
                                              e.what());
    }
    deps.started = StartedPoint();
    deps.completed = CompletedPoint();
    registry.Register(minimal::subagents::MakeSpawnTool(std::move(deps)));
}

void minimal_plugin_register_session_observer(
    minimal::agent::SessionObserverRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(std::make_shared<TreeObserver>());
}

void minimal_plugin_register_preset_extensions(
    minimal::agent::PresetExtensionRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    registry.AddDefinitionBuilder(minimal::subagents::kSpawnToolName,
                                  minimal::subagents::MakeSpawnDefinitionBuilder(context.services));
}

void minimal_plugin_register_commands(minimal::commands::CommandRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext& context) {
    registry.Register(minimal::subagents::MakeSubagentModelCommand(ChoicesFor(context)));
}

// The permission of this plugin's tool, per target preset (permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(minimal::subagents::MakeSpawnPermissionModel());
}

// Every field is live: the next spawn reads the new values.
bool minimal_plugin_reconfigure(const nlohmann::json& config, std::string& error) {
    if (!LiveConfig()) {
        error = "subagents is not registered";
        return false;
    }
    try {
        LiveConfig()->Set(minimal::subagents::ParseSubagentsConfig(config));
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

// default_model resolves through providers.json (only the running server
// can say), and a limit past what the harness is meant for is worth a word.
void minimal_plugin_check_config(const nlohmann::json& config,
                                 const minimal::plugins::ConfigCheckContext& context,
                                 nlohmann::json& out) {
    minimal::plugins::CheckReport report;
    const auto settings = minimal::subagents::ParseSubagentsConfig(config);
    if (!settings.default_model) {
        report.Ok("default_model", "a child runs on its preset's model, else its parent's");
    } else if (const auto problem = minimal::plugins::ModelRefProblem(
                   context.services, settings.default_model->str())) {
        if (problem->rfind("not checked", 0) == 0) {
            report.Warn("default_model", *problem);
        } else {
            report.Warn("default_model", *problem + "; children use their parent's model");
        }
    } else {
        report.Ok("default_model", settings.default_model->str() + " resolves");
    }
    if (settings.max_concurrent > minimal::subagents::kMaxConcurrentWarning) {
        report.Warn("max_concurrent",
                    std::to_string(settings.max_concurrent) + " children at once; past " +
                        std::to_string(minimal::subagents::kMaxConcurrentWarning) +
                        " the task has outgrown the harness");
    } else {
        report.Ok("max_concurrent", std::to_string(settings.max_concurrent) + " at once");
    }
    out = report.rows();
}

}  // extern "C"
