#include "minimal/agent/hook_observer_bridge.hpp"

#include "minimal/sidecar/launch_context.hpp"

namespace minimal::hooks {
namespace {

// session_created and session_ended describe the session the same way.
nlohmann::json SessionPayload(const agent::SessionInfo& info) {
    return nlohmann::json{
        {"session_id", info.session_id},
        {"launched_by_session_id", info.launched_by_session_id},
        {"depth", info.depth},
        {"name", info.name},
        {"agent_preset", info.agent_preset},
        {"project_root", info.project_root.string()},
    };
}

// The observer dispatch thread runs on no session's behalf, and EmitAsync
// carries the CALLING thread's launch context to the action: set to the
// session the event is about, its hook starts with MINIMAL_SESSION_ID and
// MINIMAL_GROUP_ID like one fired on the session's own worker.
sidecar::ScopedLaunchContext ContextOf(const agent::SessionInfo& info) {
    return sidecar::ScopedLaunchContext({info.session_id, info.group_id});
}

}  // namespace

void HookObserverBridge::OnSessionCreated(const agent::SessionInfo& info) {
    const auto launch = ContextOf(info);
    dispatcher_.EmitAsync(kSessionCreated, SessionPayload(info));
}

void HookObserverBridge::OnSessionEnded(const agent::SessionInfo& info) {
    const auto launch = ContextOf(info);
    dispatcher_.EmitAsync(kSessionEnded, SessionPayload(info));
}

void HookObserverBridge::OnTurnCompleted(const agent::SessionInfo& info,
                                         const agent::TurnSummary& summary) {
    const auto launch = ContextOf(info);
    dispatcher_.EmitAsync(kStop, nlohmann::json{
                                     {"session_id", info.session_id},
                                     {"project_root", info.project_root.string()},
                                     {"stop_reason", StopReasonName(summary.stop_reason)},
                                     {"duration_ms", summary.duration.count()},
                                     {"tool_names_invoked", summary.tool_names_invoked},
                                 });
}

void HookObserverBridge::OnToolExecuted(const agent::SessionInfo& info,
                                        const agent::ToolInvocation& invocation) {
    const auto launch = ContextOf(info);
    dispatcher_.EmitAsync(kPostToolUse, nlohmann::json{
                                            {"session_id", info.session_id},
                                            {"project_root", info.project_root.string()},
                                            {"tool_use_id", invocation.tool_use_id},
                                            {"tool_name", invocation.tool_name},
                                            // The registered filter fields: without
                                            // them a `plugin`/`permission_key`
                                            // filter on this point never matched.
                                            {"permission_key", invocation.permission_key},
                                            {"plugin", invocation.plugin},
                                            {"summary", invocation.summary},
                                            {"is_error", invocation.is_error},
                                            {"duration_ms", invocation.duration.count()},
                                        });
}

}  // namespace minimal::hooks
