// tasks -- the operator's view of background tasks, whichever tool runs them.
//
// Owns no tasks. bash, python and any later producer run their own and report
// lifecycle events through ToolContext::emit_task_event; core forwards those
// to session observers (SessionObserver::OnBackgroundTask), and this plugin
// folds them into an in-memory index. Four seams read it:
//   - the "tasks.endpoint" (PluginCall `list` + the PluginSubscribe "changes"
//     push stream) -- the data path for tasks-view and any other frontend;
//   - the ".rpc" service, the same unary method for other consumers;
//   - /tasks, which opens the client's panel (or lists, without one);
//   - the `wait_tasks` and `wait_task` tools: the model waits inside its
//     turn for the session's tasks, or one of them, and gets their results
//     inline (wait_tasks_tool.hpp).
//
// VIEW SURFACE: not server-rendered (checklist's rule): structured tasks over
// the endpoint; presentation is the client's.

#include <memory>

#include "tasks_endpoint.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/plugin_rpc.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "permission.hpp"
#include "tasks_rpc_service.hpp"
#include "task_index.hpp"
#include "tasks_command.hpp"
#include "tasks_hub.hpp"
#include "tasks_observer.hpp"
#include "task_waiters.hpp"
#include "wait_tasks_tool.hpp"

namespace {

constexpr char kPluginName[] = "tasks";

// Process-lifetime statics (plugins are never unloaded). The hub's worker
// reads the index, so it is joined from TasksObserver's destructor, never
// from a static destructor.
minimal::tasks::TaskIndex& Index() {
    static minimal::tasks::TaskIndex index;
    return index;
}

minimal::tasks::TasksHub& Hub() {
    static minimal::tasks::TasksHub hub(Index());
    return hub;
}

minimal::tasks::TaskWaiters& Waiters() {
    static minimal::tasks::TaskWaiters waiters;
    return waiters;
}

minimal::tasks::TasksRpcService& Rpc() {
    static minimal::tasks::TasksRpcService rpc(Index());
    return rpc;
}

}  // namespace

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS(kPluginName)

void minimal_plugin_register_session_observer(
    minimal::agent::SessionObserverRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(std::make_shared<minimal::tasks::TasksObserver>(Index(), Hub(), Waiters()));
}

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(minimal::tasks::MakeWaitTasksTool(Index(), Waiters()));
    registry.Register(minimal::tasks::MakeWaitTaskTool(Index(), Waiters()));
}

// The permissions of this plugin's tool (permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    registry.RegisterSpec(minimal::tasks::MakePermissionSpec());
}

void minimal_plugin_register_commands(minimal::commands::CommandRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(std::make_unique<minimal::tasks::TasksCommand>(Index()));
}

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext&) {
    registry.Provide(minimal::plugins::PluginRpcServiceName(kPluginName), &Rpc());
    static minimal::tasks::TasksEndpoint endpoint(Rpc(), Hub());
    registry.Provide(minimal::plugins::PluginEndpointServiceName(kPluginName), &endpoint);
}

}  // extern "C"
