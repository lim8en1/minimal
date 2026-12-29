#pragma once

// The gRPC surface. Implements CreateSession, OpenSession, GetMessages,
// ListSessions, SuggestPaths, ListCommands, DeleteSession and the generic
// plugin channel (PluginCall/PluginSubscribe dispatch through the sealed
// ServiceRegistry). Answering explicitly matters: a client that calls
// anything gets a clear status instead of a hang.
//
// The two read RPCs go to the DATABASE, not to a live Session, and that is the
// point: the picker lists sessions the server has no Session object for, and
// scrollback must read the same way whether or not a tab happens to be open.
//
// THREE THREADS PER SESSION, and this class owns two of the boundaries:
//
//   Reader -- the OpenSession handler thread itself. EVERY dispatch branch below
//             is non-blocking. It reads, dispatches, and goes straight back to
//             reading, because it is the only thread that can deliver the answer
//             a blocked worker is waiting for.
//   Writer -- one per attached stream, started here, and the SOLE caller of
//             stream->Write(). gRPC permits one concurrent reader and one
//             concurrent writer but not concurrent writes, and three independent
//             sources produce outbound events.
//
// See ARCHITECTURE.md "Concurrency model".

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>

#include <grpcpp/grpcpp.h>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/mention_resolver.hpp"
#include "minimal/agent/session_launch.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/agent/turn_sender.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/project_command_source.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/rpc/call_gate.hpp"
#include "minimal/rpc/command_executor.hpp"
#include "minimal/rpc/event_broadcaster.hpp"
#include "minimal/rpc/pending_requests.hpp"
#include "minimal/tools/permission_advisor.hpp"
#include "minimal/session/session_reader.hpp"
#include "minimal/v1/session_service.grpc.pb.h"
#include "minimal/rpc/policy.hpp"

namespace minimal::agent {
class SignalRouter;  // signal subscriptions + delivery (borrowed via setter)
}  // namespace minimal::agent

namespace minimal::plugins {
class ServiceRegistry;  // the generic plugin channel's dispatch target (E5)
}  // namespace minimal::plugins

namespace minimal::rpc {

class StreamAttachment;
class CatalogWatch;

class SessionServiceImpl final : public v1::SessionService::Service {
public:
    // Registries read from `registries`, all optional:
    //   commands            -- null: every command invocation answers "not
    //                          available" rather than being dropped.
    //   mention_resolvers   -- null: SuggestPaths uses the core-default
    //                          PrefixMentionResolver.
    //   services            -- the sealed PluginCall/PluginSubscribe dispatch
    //                          target; null: both RPCs answer UNAVAILABLE.
    //   permission_advisors -- null: settings.json's permissions.advisor never applies.
    // The process-wide wiring that arrives after the registries exist, injected at
    // construction (it used to be four setters main called one by one before
    // serving). All optional: unset degrades the feature, never the RPC.
    struct Options {
        // The project-scoped half of the catalog (ProjectCommandSource), consulted
        // BEFORE commands_ by both DispatchCommand's reader-thread pre-check and
        // ListCommands -- see FindEffective's own doc for why both must agree. Null
        // means every project-command lookup degrades to global-only.
        const commands::ProjectCommandSource* project_commands = nullptr;
        // Null means ListAgentPresets answers with an empty list rather than
        // dropping the RPC -- a picker that gets nothing back reads as "no presets
        // configured", which is at least honest, versus a hang.
        const agent::AgentPresetRegistry* presets = nullptr;
        // Null means signals are not offered -- a CreateSessionRequest naming any
        // signal answers INVALID_ARGUMENT rather than silently subscribing to
        // nothing. The router is also how signal channels reach their sessions.
        agent::SignalRouter* signal_router = nullptr;
        // Starts a background refresh of the stale discovery listings and
        // returns at once (main.cpp: a pending task on its own thread) -- what
        // ListModels(refresh_discovery_in_background), an interactive
        // client's start, asks for. Empty = such a request is ignored
        // (settings.json server.discovery_warmup false, and tests).
        std::function<void()> refresh_discovery_in_background;
        // What a client's Presence stream reports besides the hold: the
        // model-metadata fetches pending now, and the model catalog's
        // generation. Null: none pending, and a generation that never moves.
        const lifetime::PendingTasks* pending_tasks = nullptr;
        const CatalogWatch* catalog_watch = nullptr;
    };

    SessionServiceImpl(agent::SessionRegistry& sessions, session::SessionDatabase& db,
                       config::SettingsConfig settings, common::Logger& logger,
                       const plugins::HostRegistries& registries, Options options);
    SessionServiceImpl(agent::SessionRegistry& sessions, session::SessionDatabase& db,
                       config::SettingsConfig settings, common::Logger& logger,
                       const plugins::HostRegistries& registries = {})
        : SessionServiceImpl(sessions, db, std::move(settings), logger, registries, Options{}) {}

    grpc::Status CreateSession(grpc::ServerContext* context,
                               const v1::CreateSessionRequest* request,
                               v1::CreateSessionResponse* response) override;

    grpc::Status ForkSession(grpc::ServerContext* context,
                             const v1::ForkSessionRequest* request,
                             v1::ForkSessionResponse* response) override;

    grpc::Status OpenSession(
        grpc::ServerContext* context,
        grpc::ServerReaderWriter<v1::ServerEvent, v1::ClientEvent>* stream) override;

    grpc::Status GetMessages(grpc::ServerContext*, const v1::GetMessagesRequest*,
                             v1::GetMessagesResponse*) override;
    grpc::Status GetSession(grpc::ServerContext*, const v1::GetSessionRequest*,
                            v1::SessionSummary*) override;
    grpc::Status ListSessions(grpc::ServerContext*, const v1::ListSessionsRequest*,
                              v1::ListSessionsResponse*) override;
    // The status watch (session_watch.cpp).
    grpc::Status WatchSessions(grpc::ServerContext*, const v1::WatchSessionsRequest*,
                               grpc::ServerWriter<v1::SessionStatusEvent>*) override;
    grpc::Status ListAgentPresets(grpc::ServerContext*, const v1::ListAgentPresetsRequest*,
                                  v1::ListAgentPresetsResponse*) override;
    grpc::Status ListModels(grpc::ServerContext*, const v1::ListModelsRequest*,
                            v1::ListModelsResponse*) override;
    grpc::Status SuggestPaths(grpc::ServerContext*, const v1::SuggestPathsRequest*,
                              v1::SuggestPathsResponse*) override;
    grpc::Status ListCommands(grpc::ServerContext*, const v1::ListCommandsRequest*,
                              v1::ListCommandsResponse*) override;
    grpc::Status RunSessionlessCommand(grpc::ServerContext*,
                                       const v1::RunSessionlessCommandRequest*,
                                       v1::RunSessionlessCommandResponse*) override;
    grpc::Status DeleteSession(grpc::ServerContext*, const v1::DeleteSessionRequest*,
                               v1::DeleteSessionResponse*) override;
    // Session management (session_admin.cpp): retention, the on-demand
    // sweep, run groups.
    grpc::Status UpdateSession(grpc::ServerContext*, const v1::UpdateSessionRequest*,
                               v1::SessionSummary*) override;
    grpc::Status PruneSessions(grpc::ServerContext*, const v1::PruneSessionsRequest*,
                               v1::PruneSessionsResponse*) override;
    grpc::Status ListRetentionClasses(grpc::ServerContext*,
                                      const v1::ListRetentionClassesRequest*,
                                      v1::ListRetentionClassesResponse*) override;
    grpc::Status CreateGroup(grpc::ServerContext*, const v1::CreateGroupRequest*,
                             v1::CreateGroupResponse*) override;
    grpc::Status GetGroup(grpc::ServerContext*, const v1::GroupRef*,
                          v1::GroupSummary*) override;
    grpc::Status ListGroups(grpc::ServerContext*, const v1::ListGroupsRequest*,
                            v1::ListGroupsResponse*) override;
    grpc::Status UpdateGroup(grpc::ServerContext*, const v1::UpdateGroupRequest*,
                             v1::GroupSummary*) override;
    grpc::Status DeleteGroup(grpc::ServerContext*, const v1::GroupRef*,
                             v1::DeleteGroupResponse*) override;
    grpc::Status Presence(grpc::ServerContext*, const v1::PresenceRequest*,
                          grpc::ServerWriter<v1::PresenceEvent>*) override;
    grpc::Status GetServerInfo(grpc::ServerContext*, const v1::GetServerInfoRequest*,
                               v1::ServerInfo*) override;
    grpc::Status PluginCall(grpc::ServerContext*, const v1::PluginCallRequest*,
                            v1::PluginCallResponse*) override;
    grpc::Status PluginSubscribe(grpc::ServerContext*, const v1::PluginCallRequest*,
                                 grpc::ServerWriter<v1::PluginCallResponse>*) override;

    // Session streams, plugin subscriptions and client presences open now:
    // the idle exit's "is anybody here" input (main wires it through
    // ServerHousekeeping).
    std::size_t attached_clients() const;

    // The admission every handler passes first (call_gate.hpp): the calls in
    // flight and the drain the idle exit runs.
    CallGate& gate() { return gate_; }

private:
    // The head of every handler: admitted by the gate (refused with
    // DrainingStatus once the server is going) and counted in flight until
    // the returned admission is destroyed.
    CallGate::Admission Admit();

    // settings.sessions.scrollback_page_size, or the built-in floor when it is
    // unset. Shared by GetMessages, ListSessions and ListGroups -- all page,
    // all need a bound, and one default is easier to document than three.
    int ScrollbackPageSize() const;
    // A request's page size: 0 or less takes ScrollbackPageSize(), and the
    // store's maximum caps it.
    int ListPageSize(int requested) const;

    // Reader thread. Every branch is non-blocking -- that is the property the
    // three-thread topology depends on, not an implementation detail.
    // `sender` is the stream the event came on: a turn records it, and a
    // cancel's queue flush takes only that stream's turns.
    void Dispatch(const v1::ClientEvent& event, agent::Session& session,
                  agent::TurnSender sender);

    // Beside-turn commands go to the bounded command pool, everything else to the
    // session's work queue. Reader thread; must not block on either path, so
    // the project catalog comes from its cache (see the body).
    // `sender` as Dispatch's: a turn the command submits is that stream's.
    void DispatchCommand(const v1::CommandInvocation& invocation, agent::Session& session,
                         agent::TurnSender sender);
    // The routing itself, against the cached catalog `project_holder` (null:
    // no project catalog is wired). Reader thread, like DispatchCommand.
    void RouteCommand(agent::QueuedCommand queued, agent::Session& session,
                      std::shared_ptr<const commands::CommandRegistry> project_holder);

    // S5.3: broadcasts PromptResolvedEvent(request_id) to every subscriber
    // once Resolve() reports THIS answer as the winner -- called from
    // Dispatch, reader thread, so this must not block (Publish never does).
    void PublishPromptResolved(agent::Session& session, const std::string& request_id);
    // Resolves the slot and, only if this call took it, broadcasts the dismissal.
    void ResolvePrompt(agent::Session& session, const std::string& request_id,
                       PendingAnswer answer);

    // An OpenSession stream's session instance and attachment (the body has
    // the why); FollowResume moves an observer's to a resumed instance.
    struct StreamBinding;
    // An observer's write, refused on its own stream: a command's or a core
    // switch's with an ERROR CommandResult under its request_id, anything
    // else with an ErrorEvent (a turn's carrying its request_id).
    void RefuseObserverWrite(const v1::ClientEvent& event, StreamBinding& binding,
                             const std::string& session_id);
    // The observer's writer, after its session ended: binds the instance a
    // resume elsewhere opened under the same id, if one does
    // (SessionRegistry::AwaitReopened). False when the end stands.
    bool FollowResume(StreamBinding& binding, const std::string& session_id);

    // What agent::Launch/Fork borrow from this service.
    // What agent::Launch / Fork borrow from this service: built once, after the
    // options are known, instead of re-assembled from six members on every RPC.
    std::optional<agent::LaunchContext> launch_context_;

    // The one decrement of attached_, shared by every exit -- the successful
    // detach, the attach-refused exits (which counted themselves first, see
    // OpenSession), and the unwinding exits.
    void ReleaseClientSlot();

    // RAII for one attached_ client slot: the count leads the claim (see
    // OpenSession's comment), and the DECREMENT must be as unconditional as
    // the increment. A bare fetch_add left the fallible stretch between it
    // and the finish lambda unprotected -- an exception from Subscribe() or
    // EmitSessionMetadata() unwound past every restore and leaked the slot,
    // after which the idle-exit reaper would never see zero clients. Every scope that holds a slot constructs this; every exit,
    // exception or not, runs the decrement.
    class AttachedClientSlot {
    public:
        explicit AttachedClientSlot(SessionServiceImpl* self) : self_(self) {
            self_->attached_.fetch_add(1, std::memory_order_acq_rel);
        }
        AttachedClientSlot(const AttachedClientSlot&) = delete;
        AttachedClientSlot& operator=(const AttachedClientSlot&) = delete;
        ~AttachedClientSlot() { self_->ReleaseClientSlot(); }

    private:
        SessionServiceImpl* self_;
    };

    // What a session is doing now, as SessionSummary reports it (live_state,
    // pending_prompt_kind). A row absent from the registry is NOT_LIVE, and
    // so is a session terminating (ViewOf).
    struct LiveView {
        v1::SessionLiveState state = v1::SESSION_LIVE_STATE_NOT_LIVE;
        std::string pending_prompt_kind;
        std::string pending_prompt_request_id;
    };
    using LiveSnapshot = std::unordered_map<std::string, LiveView>;
    LiveView ViewOf(agent::Session& session) const;
    // Every live session's view, read once: a listing filtered on live state
    // describes its rows from the same reading it filtered by, so a row never
    // contradicts the filter that let it through.
    LiveSnapshot SnapshotLive() const;
    // A stored row as the wire shows it: liveness and live state (from
    // `live` when given, else the registry now), and the retention fields
    // derived from the settings' CURRENT class durations.
    v1::SessionSummary Describe(const session::SessionSummary& row,
                                const LiveSnapshot* live = nullptr) const;
    v1::GroupSummary Describe(const session::GroupRecord& group) const;
    // One watched member as WatchSessions sends it (session_watch.cpp): its
    // live state read where Describe reads it, its labels from the session
    // -- or, once it left, from the hub's record of it. nullopt for a member
    // caught leaving: the hub's Left() for it follows.
    std::optional<v1::SessionStatus> StatusOf(const agent::StatusMember& member) const;
    // The scope a WatchSessionsRequest names, checked against the store.
    grpc::Status ResolveWatchScope(const v1::WatchSessionsRequest& request,
                                   agent::StatusScope& out) const;
    // The retention fields of SessionMetadataEvent, from the session's row.
    // Store failures leave them empty.
    void FillRetention(const std::string& session_id, v1::SessionMetadataEvent& metadata) const;
    // Deletes exactly `ids` -- refused (FAILED_PRECONDITION) while any is
    // live; reserved for the duration, so no resume or fork races it -- and
    // their tool-output spills.
    grpc::Status DeleteReserved(const std::vector<std::string>& ids);
    // A group reference resolved, or the status saying why not.
    grpc::Status ResolveGroup(const v1::GroupRef& ref, session::GroupRecord& out) const;

    // The metadata event a freshly attached stream is sent: name,
    // agent_preset, model, permission_mode and the resolved context window --
    // the wire source for the status bar's {model}/{agent}/{permission_mode}
    // and {tokens} used/max. One emission per attach, targeted at THAT
    // subscriber (the streams already attached have theirs), before the
    // client's first event is dispatched, so a tab has everything it renders
    // from its first turn. Not necessarily the stream's first event: what
    // the stream was seeded with on subscribing may come ahead of it
    // (OpenSession).
    void EmitSessionMetadata(agent::Session& session,
                             const rpc::EventBroadcaster::Handle& subscriber);

    // Runs beside-turn commands off the reader thread. Its destructor joins the
    // pool, and a task may borrow `sessions_`/`commands_` -- both outlive this
    // service (main declares them first), so a task can never dangle.
    CommandExecutor command_executor_{kCommandExecutorThreads, kCommandExecutorBacklog};

    agent::SessionRegistry& sessions_;
    // Borrowed and optional: a service built without commands answers every
    // invocation with "not available" rather than dropping it.
    const commands::CommandRegistry* commands_ = nullptr;
    const commands::ProjectCommandSource* project_commands_ = nullptr;
    // Borrowed and optional: null = ListAgentPresets answers empty (see setter).
    const agent::AgentPresetRegistry* presets_ = nullptr;
    // Borrowed and optional: null falls back to the core default resolver.
    const agent::MentionResolverRegistry* mention_resolvers_ = nullptr;
    // Borrowed and optional: null = the generic plugin channel is not offered.
    const plugins::ServiceRegistry* services_ = nullptr;
    // Borrowed and optional: null = signals are not offered (see setter).
    agent::SignalRouter* signal_router_ = nullptr;
    // Options::refresh_discovery_in_background.
    std::function<void()> refresh_discovery_in_background_;
    // Options::pending_tasks / catalog_watch (Presence).
    const lifetime::PendingTasks* pending_tasks_ = nullptr;
    const CatalogWatch* catalog_watch_ = nullptr;
    // The server-wide state a Presence event carries, as it stands now.
    v1::PresenceEvent PresenceNow() const;
    session::SessionDatabase& db_;
    session::SessionReader reader_;
    config::SettingsConfig settings_;
    // Borrowed and optional: absent = no advisor can be selected, every Ask
    // reaches the human. Selected per session in the params producers below.
    const tools::PermissionAdvisorRegistry* permission_advisors_ = nullptr;
    common::Logger& logger_;

    std::atomic<std::size_t> attached_{0};
    // The last OpenSession stream's number (agent::TurnSender): each stream
    // takes the next, so none is kNoSender and none is reused -- a queued
    // turn outliving its stream is never a later stream's own.
    std::atomic<agent::TurnSender> last_stream_{agent::kNoSender};
    CallGate gate_;
};

}  // namespace minimal::rpc
