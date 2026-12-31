// scheduler -- the model schedules a prompt to come back to its own session
// later: once (after a delay, or at a time) or on a cron schedule.
//
//   - tools: schedule_prompt_after, schedule_prompt_at,
//     schedule_recurring_prompt, list_schedules, cancel_schedule
//     (schedule_tools.hpp);
//   - commands: /schedules and /unschedule <id> (schedule_commands.hpp),
//     which tells the session that set the schedule;
//   - delivery: a signal on this plugin's "scheduler" channel, addressed to
//     the session that set it, reopened from the store when the reaper
//     closed it (session_fire_target.hpp);
//   - keep-alive: a pending schedule holds the server up the way a pending
//     task does, until it fires (scheduler.hpp);
//   - storage: the schedules survive a restart (schedule_store.hpp); a run
//     missed while the server was down fires once, late, at the next start.
//
// Ships ENABLED: it spends nothing until a model schedules something, and
// disabling it is the off switch -- nothing fires, and no schedule holds the
// server (the stored ones wait for it to come back).

#include <memory>
#include <string>

#include "minimal/agent/session_observer.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/agent/signal_service.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/lifetime/pending_task_service.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_context.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "permission.hpp"
#include "schedule_commands.hpp"
#include "schedule_store.hpp"
#include "schedule_tools.hpp"
#include "scheduler.hpp"
#include "session_fire_target.hpp"

namespace {

// Process-lifetime state (plugins are never unloaded), built by the first
// registration hook that runs; the timer is joined by minimal_plugin_shutdown.
struct State {
    minimal::scheduler::SystemClock clock;
    std::unique_ptr<minimal::scheduler::ScheduleStore> store;
    std::unique_ptr<minimal::scheduler::SessionFireTarget> target;
    std::unique_ptr<minimal::scheduler::Scheduler> scheduler;
    // Why the tools refuse, when the host cannot deliver a prompt; "" works.
    std::string unavailable;
};

State& Shared() {
    static State state;
    return state;
}

void Warn(const minimal::plugins::PluginRegistrationContext& context, const std::string& message) {
    if (context.report_warning) {
        context.report_warning(message);
    } else {
        minimal::common::DefaultLogger().warn("scheduler: {}", message);
    }
}

// The channel the prompts arrive on: restricted to its two signals (a due
// prompt, the person's cancel), ungated beyond the tool call that set the
// schedule. False when it cannot be had.
bool RegisterChannel(minimal::agent::SignalService& signals,
                     const minimal::plugins::PluginRegistrationContext& context) {
    minimal::agent::ExternalChannel channel;
    channel.name = minimal::scheduler::kChannel;
    channel.signals = {minimal::scheduler::kSignal, minimal::scheduler::kCancelSignal};
    std::string error;
    if (signals.RegisterExternalChannel(channel, nullptr, error)) return true;
    Warn(context, "scheduled prompts cannot be delivered: " + error);
    return false;
}

State& EnsureState(const minimal::plugins::PluginRegistrationContext& context) {
    State& state = Shared();
    if (state.scheduler) return state;
    auto* signals = context.services != nullptr
                        ? static_cast<minimal::agent::SignalService*>(
                              context.services->Find(minimal::agent::kSignalServiceName))
                        : nullptr;
    const bool registered = signals != nullptr && RegisterChannel(*signals, context);
    if (signals == nullptr) {
        state.unavailable = "scheduling is not available here: this host delivers no prompts";
    } else if (!registered) {
        state.unavailable = "scheduling is not available here: its channel could not be set up";
    }
    // No storage (a check run, or a host without the seam): schedules live
    // in memory only. A log line, not a startup warning: a check run has
    // none by design.
    if (context.storage == nullptr) {
        minimal::common::DefaultLogger().info(
            "scheduler: no plugin storage; schedules will not survive a restart");
    }
    state.store = std::make_unique<minimal::scheduler::ScheduleStore>(context.storage);
    state.target =
        std::make_unique<minimal::scheduler::SessionFireTarget>(context.services, registered);
    // No hold when nothing can fire: a stored schedule would keep the
    // server up for a prompt it can never deliver.
    auto* pending = context.services != nullptr && state.unavailable.empty()
                        ? static_cast<minimal::lifetime::PendingTaskService*>(
                              context.services->Find(minimal::lifetime::kPendingTaskServiceName))
                        : nullptr;
    state.scheduler = std::make_unique<minimal::scheduler::Scheduler>(
        minimal::scheduler::Scheduler::Deps{*state.store, *state.target, state.clock, pending,
                                            minimal::common::DefaultLogger()});
    return state;
}

// A deleted session's schedules go with it.
class DeletedSessions final : public minimal::agent::SessionObserver {
public:
    explicit DeletedSessions(minimal::scheduler::Scheduler& scheduler) : scheduler_(scheduler) {}
    void OnSessionDeleted(const std::string& session_id) override {
        scheduler_.DropSession(session_id);
    }

private:
    minimal::scheduler::Scheduler& scheduler_;
};

}  // namespace

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("scheduler")

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const minimal::plugins::PluginRegistrationContext& context) {
    State& state = EnsureState(context);
    for (auto& tool :
         minimal::scheduler::MakeScheduleTools(*state.scheduler, state.clock, state.unavailable)) {
        registry.Register(std::move(tool));
    }
}

// The permissions of this plugin's tools (permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& /*context*/) {
    registry.RegisterSpec(minimal::scheduler::MakePermissionSpec());
}

void minimal_plugin_register_commands(minimal::commands::CommandRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext& context) {
    State& state = EnsureState(context);
    for (auto& command : minimal::scheduler::MakeScheduleCommands(*state.scheduler, state.clock)) {
        registry.Register(std::move(command));
    }
}

// The observer drops a deleted session's schedules; the timer -- and with it
// the hold on the server -- starts here, once every piece it fires through
// exists. A host without session observers never calls this: nothing fires,
// and nothing holds the server for it.
void minimal_plugin_register_session_observer(
    minimal::agent::SessionObserverRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    State& state = EnsureState(context);
    registry.Register(std::make_shared<DeletedSessions>(*state.scheduler));
    if (state.unavailable.empty()) state.scheduler->Start();
}

// Every session has ended: the timer stops while the store still exists.
void minimal_plugin_shutdown() {
    if (Shared().scheduler) Shared().scheduler->Stop();
}

}  // extern "C"
