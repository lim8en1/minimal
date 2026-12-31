// tools-bash -- the bash tool (synchronous and background), the /restart-shell
// command, the BashSessionState service, and a SessionObserver.
//
// All of these live together deliberately. The per-session cwd/env map AND the
// background task registry live INSIDE this plugin (core holds no bash state),
// so:
//   - /restart-shell must be registered here, not in commands-core:
//     a command should belong to the plugin that owns the state it touches.
//     Other plugins reach the shell state through the BashSessionStateService
//     provided below -- the sanctioned channel (docs/EXTENSIBILITY.md §2.2),
//     which is what lets /restart-shell resolve the store through
//     ServiceRegistry::Find instead of a plugin-internal static.
//   - OnSessionEnded must be implemented here, or those maps grow for the
//     lifetime of the process.
// This is the canonical example of plugin-owned per-session state needing a
// lifecycle signal.
//
// BACKGROUND BASH: the task registry is the second process-lifetime static.
// Its watchers are detached threads whose lifetimes are bounded by the
// sessions that spawned them (they poll ToolContext::session_lifetime and
// stop the group on expiry). That stop takes a moment after the session
// ends, and a watcher still in it when the process exits logs through
// spdlog's destroyed registry: minimal_plugin_shutdown waits for them, once
// every session has ended. Their setsid'd children can outlive a watcher
// stuck past that wait, so the sidecar keeps the process-global pgid set and
// an atexit SIGKILL sweep as the last-resort backstop.
//
// Split from tools-fs because it has a distinct security profile and is the one
// tool with a plausible alternate implementation (container / remote executor)
// someone would actually swap. Replacing it needs no new mechanism: disable this
// plugin and ship one registering `bash`.
//
// SECURITY MODEL: commands run through /bin/sh -c, and the permission gate is the
// boundary -- bash is category Execute (Ask by default) and the operator approves
// the command. There is no allowlist and no attempt at one: keyed on name it dies
// to `cp /bin/bash /tmp/git`, keyed on path or hash it dies to the interpreters
// you must allow anyway (git aliases, make, xargs, env). The threat model is model
// ERROR, not model malice; against an adversarial model holding a shell only a
// container helps, which is what the swap-out path above is for.
//
// Consent scoping (see ARCHITECTURE.md) makes Ask livable: an invocation discloses
// the binaries it names, by resolved path, and the operator may grant them for the
// session. That reduces prompts; it does not constrain what a command can do.
// A background task is the SAME command string through the SAME gate -- only the
// waiting differs -- so disclosure needs no background-specific path.

#include "minimal/agent/session_observer.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/plugins/config_check.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/sidecar/policy.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "permission.hpp"

#include "background_registry.hpp"
#include "bash_session_state.hpp"
#include "bash_settings.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "bash_tool.hpp"
#include "restart_shell.hpp"

namespace {

// One store for the whole plugin: the tool, /restart-shell and the
// SessionObserver all operate on this same map -- three callers, one owner,
// which is what "a plugin owns the commands that touch its own state" buys.
// Process-lifetime (plugins are never unloaded), matching the registries it feeds.
// `inherit_env` lands on first call: the tool registration is the first
// BashStore() touch (hook points need no store, and /restart-shell resolves
// through the service only at command time), so the parsed config is what
// seeds the process-lifetime store.
minimal::tools_bash::BashSessionStateStore& BashStore(
    const std::string* inherit_env = nullptr) {
    // Direct-initialization: the constructor is explicit.
    static minimal::tools_bash::BashSessionStateStore store(
        inherit_env != nullptr ? *inherit_env : std::string("allowlist"));
    return store;
}

// What the bash tool reads per call; swapped by minimal_plugin_reconfigure.
std::shared_ptr<minimal::common::LiveValue<minimal::tools_bash::BashSettings>>& LiveSettings() {
    static std::shared_ptr<minimal::common::LiveValue<minimal::tools_bash::BashSettings>> live;
    return live;
}

minimal::tools_bash::BackgroundTaskRegistry& BackgroundTasks() {
    static minimal::tools_bash::BackgroundTaskRegistry registry;
    return registry;
}

// This plugin's hook point handle, minted at registration and captured here
// (the same process-lifetime rule as BashStore). register_hook_points runs
// BEFORE register_tools in the loader precisely so the handle exists when the
// tool is constructed.
minimal::hooks::HookPoint& BeforeCommandPoint() {
    static minimal::hooks::HookPoint point;
    return point;
}

// Releases this plugin's per-session state. Core cannot do it: the maps live in
// this .so and nothing outside it can reach the stores. Without this hook the
// cwd/env of every session that ever ran -- and every background task record --
// would stay resident for the life of the process.
//
// The background PROCESSES are not killed here: observers are dispatched
// fire-and-forget, so ordering against session teardown is not guaranteed, and
// the kill belongs to the watchers' own expiry poll (prompt, ordered, and
// reached even when this observer never runs). This is bookkeeping only.
class BashSessionObserver : public minimal::agent::SessionObserver {
public:
    void OnSessionEnded(const minimal::agent::SessionInfo& info) override {
        BashStore().EraseEnded(info.session_id);
        BackgroundTasks().EraseSession(info.session_id);
    }
};

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "tools-bash"),
    [](const nlohmann::json& config) { (void)minimal::tools_bash::ParseBashSettings(config); })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("tools-bash")

void minimal_plugin_register_tools(
    minimal::tools::ToolRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // The plugin's own plugins.d/tools-bash.json, verbatim; core imposes no
    // schema, this plugin owns the shape of its own file.
    const auto settings = minimal::tools_bash::ParseBashSettings(context.config);
    LiveSettings() = std::make_shared<minimal::common::LiveValue<minimal::tools_bash::BashSettings>>(
        settings);
    registry.Register(
        minimal::tools_bash::MakeBashTool(LiveSettings(), BashStore(&settings.inherit_env),
                                          BackgroundTasks(), BeforeCommandPoint()));
}

// Only "live" fields reach here (the limits; not the shell or inherit_env,
// which seed state held for the process), so swapping the whole parsed
// struct changes nothing else.
bool minimal_plugin_reconfigure(const nlohmann::json& config, std::string& error) {
    if (!LiveSettings()) {
        error = "tools-bash is not registered";
        return false;
    }
    try {
        LiveSettings()->Set(minimal::tools_bash::ParseBashSettings(config));
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

// The worked example for plugin-declared hook points (docs/EXTENSIBILITY.md):
// a veto-capable event fired right before this plugin spawns a shell command.
// The point is declared here; what a Block MEANS is also declared here -- this
// plugin refuses the invocation -- which is exactly the division of labor the
// hook mechanism specifies: core owns dispatch and fail-open semantics, the
// plugin owns its events and their consequences.
void minimal_plugin_register_hook_points(
    minimal::hooks::HookDispatcher& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    BeforeCommandPoint() = registry.RegisterPoint(
        {minimal::tools_bash::kBeforeCommandPoint, /*veto_capable=*/true,
         /*filterable=*/{"program"}});
}

void minimal_plugin_register_commands(
    minimal::commands::CommandRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // /restart-shell is the consumer side of the service channel: it captures
    // the registry pointer here and resolves the store lazily at execute time.
    registry.Register(
        std::make_unique<minimal::tools_bash::RestartShellCommand>(context.services));
}

void minimal_plugin_register_session_observer(
    minimal::agent::SessionObserverRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(std::make_shared<BashSessionObserver>());
}

// Provides the per-session shell state under the shipped abstract contract
// (bash_state_service.hpp). Non-owning pointer is safe for the process
// lifetime: plugin handles are never dlclosed, and the store is a process-
// lifetime static inside this .so.
void minimal_plugin_register_services(
    minimal::plugins::ServiceRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Provide(minimal::tools_bash::kBashStateServiceName, &BashStore());
}

// The shell runs.
void minimal_plugin_check_config(const nlohmann::json& config,
                                 const minimal::plugins::ConfigCheckContext&, nlohmann::json& out) {
    minimal::plugins::CheckReport report;
    const auto settings = minimal::tools_bash::ParseBashSettings(config);
    if (const auto problem = minimal::plugins::ExecutableProblem(settings.shell)) {
        report.Fail("shell", *problem);
    } else {
        report.Ok("shell", settings.shell + " runs");
    }
    out = report.rows();
}

// Every session has ended, so every watcher is stopping its task: wait for
// them while the logger they report through still exists (the plugin
// comment above).
void minimal_plugin_shutdown() {
    if (!BackgroundTasks().WaitForWatchers(minimal::sidecar::kWatcherWindDownCeiling)) {
        minimal::common::DefaultLogger().warn(
            "bash: a background task's watcher was still stopping its process at shutdown");
    }
}

// The permissions of this plugin's tools (permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& /*context*/) {
    registry.RegisterSpec(minimal::tools_bash::MakePermissionSpec());
}

}  // extern "C"
