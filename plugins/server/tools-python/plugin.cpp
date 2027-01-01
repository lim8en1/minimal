// tools-python -- the persistent python interpreter (python_exec), its
// polling/input surfaces (python_tasks, python_output, python_input), the stop
// surfaces (python_interrupt, python_restart), /python, and a SessionObserver.
//
// All of these live together deliberately: the per-session interpreter registry
// lives INSIDE this plugin (core holds no python state), so /python is
// registered here, not in commands-core -- a command belongs to the plugin
// that owns the state it touches -- and OnSessionEnded must be implemented
// here or every interpreter that ever ran would stay resident for the life of
// the process.
//
// THE LIFETIME CONTRACT (the deliberate deviation from background bash):
// bash's background tasks are stateless processes, so a timer may kill them;
// the interpreter is SHARED SESSION STATE, so no SYNCHRONOUS wait ever
// destroys it -- timeouts demote a sync wait to async. Kills are explicit
// (python_restart, /python restart) or structural
// (session terminate, server exit). The one destructive timer is a request's
// kill deadline -- the model's optional `timeout`, never past core's
// ToolContext::max_runtime, which applies when it passes none: interrupt on
// expiry, hard-kill only if the request ignores SIGINT for the grace period.
// The reader thread polls
// ToolContext::session_lifetime and killpg's on expiry -- the same mechanism
// background bash uses, because SessionObserver::OnSessionEnded is
// fire-and-forget and cannot be a kill path.
//
// THE ENVIRONMENT CONTRACT: state is per-session (one interpreter per
// session), environment is per-project (ONE shared .venv, created on demand
// when the agent preset declares packages/requirements). The preset's declared
// package contract rides agents/*.md as this plugin's options (`plugins:
// {tools-python: {options: {packages, requirements}}}`) -- the generic
// per-preset plugin options, bound once per preset -- and is diffed against the
// interpreter's on every call: additive entries auto-install into the shared
// venv (immediately importable by the running interpreter), spec conflicts are
// reported loudly instead of silently re-versioning the shared environment.
//
// SECURITY MODEL: executed code runs with the full privileges of the local
// user; the permission gate is the boundary. Category Execute (Ask by
// default), disclosure names the resolved interpreter binary, and the same
// "model error, not malice" threat model as bash applies: against an
// adversarial model holding an interpreter, only a container helps.

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/session_observer.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/plugins/config_check.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "permission.hpp"

#include "python_command.hpp"
#include "python_settings.hpp"
#include "python_store.hpp"
#include "python_tools.hpp"

namespace {

// One store for the whole plugin: both tools, /python and the SessionObserver
// operate on the same map. Process-lifetime (plugins are never unloaded),
// matching the registries it feeds.
minimal::tools_python::InterpreterStore& Interpreters() {
    static minimal::tools_python::InterpreterStore store;
    return store;
}

// The settings are parsed once in minimal_plugin_register_tools (the loader
// runs register_tools first) and handed to each tool by value; the plugin has
// no process-global settings state.

// Releases this plugin's per-session state AND kills the interpreter. The
// observer is fire-and-forget, so the kill promptness belongs to the reader
// thread's session_lifetime poll; doing it here too is belt and braces (idempotent).
class PythonSessionObserver : public minimal::agent::SessionObserver {
public:
    void OnSessionEnded(const minimal::agent::SessionInfo& info) override {
        Interpreters().EraseEnded(info.session_id);
    }
};

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "tools-python"),
    [](const nlohmann::json& config) {
        (void)minimal::tools_python::ParsePythonSettings(config);
    })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("tools-python")

void minimal_plugin_register_tools(
    minimal::tools::ToolRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    // The plugin's own config, plugins.d/tools-python.json, verbatim;
    // core imposes no schema, this plugin owns the shape of its own slice.
    // Per-preset DECLARED package contracts arrive separately: bound once per
    // preset from its options (register_preset_extensions), read per
    // invocation from ToolContext::preset_state.
    const auto settings = minimal::tools_python::ParsePythonSettings(context.config);
    registry.Register(minimal::tools_python::MakePythonExecTool(settings, Interpreters()));
    registry.Register(minimal::tools_python::MakePythonTasksTool(Interpreters()));
    registry.Register(
        minimal::tools_python::MakePythonOutputTool(settings, Interpreters()));
    registry.Register(
        minimal::tools_python::MakePythonInputTool(settings, Interpreters()));
    registry.Register(
        minimal::tools_python::MakePythonInterruptTool(settings, Interpreters()));
    registry.Register(minimal::tools_python::MakePythonRestartTool(Interpreters()));
}

// A preset's declared package contract (its options for this plugin),
// parsed once when the preset resolves: malformed options fail the preset.
void minimal_plugin_register_preset_extensions(
    minimal::agent::PresetExtensionRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.SetStateBinder(minimal::tools_python::MakeSliceBinder());
}

void minimal_plugin_register_commands(
    minimal::commands::CommandRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(std::make_unique<minimal::tools_python::PythonCommand>(&Interpreters()));
}

void minimal_plugin_register_session_observer(
    minimal::agent::SessionObserverRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(std::make_shared<PythonSessionObserver>());
}

// The interpreter runs.
void minimal_plugin_check_config(const nlohmann::json& config,
                                 const minimal::plugins::ConfigCheckContext&, nlohmann::json& out) {
    minimal::plugins::CheckReport report;
    const auto settings = minimal::tools_python::ParsePythonSettings(config);
    if (const auto problem = minimal::plugins::ExecutableProblem(settings.python)) {
        report.Fail("python", *problem);
    } else {
        report.Ok("python", settings.python + " runs");
    }
    out = report.rows();
}

// Every session has ended: stop the interpreters and join their reader
// threads now. Left to the store's static destructor, they died after the
// logger and the session handles their readers report through.
void minimal_plugin_shutdown() { Interpreters().KillAll("server shutting down"); }

// The permissions of this plugin's tools (permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& /*context*/) {
    registry.RegisterSpec(minimal::tools_python::MakePermissionSpec());
}

}  // extern "C"
