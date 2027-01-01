#include "minimal/client/session_client.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <system_error>
#include <utility>

#include <grpcpp/channel.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/support/channel_arguments.h>

#include "minimal/v1/session_service.grpc.pb.h"

#include "minimal/common/policy.hpp"
#include "minimal/common/units.hpp"
#include "minimal/client/connection_policy.hpp"
#include "minimal/client/own_turn_scope.hpp"
#include "minimal/client/rpc_policy.hpp"
#include "minimal/client/sdk/policy.hpp"

namespace minimal::client {

namespace {

// The session-management half of a CreateSessionRequest, shared by both
// builders (CreateSession, Stream::Open).
void FillSessionManagement(v1::CreateSessionRequest& request,
                           const SessionClient::CreateOptions& options) {
    request.set_origin(options.origin);
    request.set_group(options.group);
    if (options.resume_session_id.empty()) {
        request.set_launched_by_session_id(options.launched_by_session_id);
        request.set_retention_class(options.retention_class);
    }
}
// Unary deadlines: client/rpc_policy.hpp.

std::chrono::system_clock::time_point In(std::chrono::milliseconds d) {
    return std::chrono::system_clock::now() + d;
}

// Symmetric with the server's explicit limit (server.cpp): the gRPC default
// capped RECEIVE at 4 MB -- a large tool result streamed into the client's
// GetMessages/attach path failed with an opaque RESOURCE_EXHAUSTED -- while
// leaving send unlimited. Both directions pinned at 64 MiB, matching the
// tool-output cap every producer applies.
//
// Keepalive (common/policy.hpp): pings only while a call is open -- with no
// call there is nothing to wedge, and the next call finds out on its own.
// Unlimited pings without data: the default stops pinging after two, and a
// session stream idles between turns for as long as the user is away.
// A request id no other client of the session can have sent: the process
// and a random tag, not a per-client counter (two `minimal run` processes each start
// at 1).
std::string UniqueRequestId(const char* prefix) {
    static std::atomic<std::uint64_t> counter{0};
    static const std::uint64_t tag = [] {
        std::random_device device;
        std::mt19937_64 engine(device());
        return static_cast<std::uint64_t>(engine());
    }();
    char buffer[kRequestIdBufferBytes];
    std::snprintf(buffer, sizeof(buffer), "%s-%ld-%016llx-%llu", prefix,
                  static_cast<long>(getpid()), static_cast<unsigned long long>(tag),
                  static_cast<unsigned long long>(counter.fetch_add(1) + 1));
    return buffer;
}

// A stream that ended fine but lost what it carried of the run (a gap
// before its turn's end): reported, not passed off as the turn's outcome.
grpc::Status LostEndStatus() {
    return grpc::Status(grpc::StatusCode::DATA_LOSS,
                        "events were dropped and the end of this run's turn went with them; "
                        "its outcome is in the session's transcript");
}

// What a headless stream answers for a prompt nobody here can see: a
// permission is denied (the run's mode should never let one arise -- degrade
// loudly, never hang), a plugin prompt is UNAVAILABLE (a real outcome the
// model adapts to, never an invented answer). False for anything else.
bool HeadlessPromptAnswer(const std::string& session_id, const v1::ServerEvent& event,
                          v1::ClientEvent* answer) {
    if (event.has_permission_request()) {
        answer->set_session_id(session_id);
        auto* response = answer->mutable_permission_response();
        response->set_request_id(event.permission_request().request_id());
        response->set_decision(v1::PERMISSION_DECISION_DENY);
        return true;
    }
    if (event.has_plugin_prompt()) {
        answer->set_session_id(session_id);
        auto* response = answer->mutable_plugin_prompt_response();
        response->set_request_id(event.plugin_prompt().request_id());
        response->set_outcome(v1::PROMPT_OUTCOME_UNAVAILABLE);
        return true;
    }
    return false;
}

std::shared_ptr<grpc::Channel> MakeChannel(const std::string& target) {
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(static_cast<int>(common::kMaxWireMessageBytes));
    args.SetMaxSendMessageSize(static_cast<int>(common::kMaxWireMessageBytes));
    args.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS,
                static_cast<int>(common::kWireKeepaliveInterval.count()));
    args.SetInt(GRPC_ARG_KEEPALIVE_TIMEOUT_MS,
                static_cast<int>(common::kWireKeepaliveTimeout.count()));
    args.SetInt(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, 0);
    args.SetInt(GRPC_ARG_HTTP2_MAX_PINGS_WITHOUT_DATA, 0);
    return grpc::CreateCustomChannel(target, grpc::InsecureChannelCredentials(), args);
}

// Runs `fn` when the scope ends, an exception's unwind included.
template <typename Fn>
class OnExit {
public:
    explicit OnExit(Fn fn) : fn_(std::move(fn)) {}
    OnExit(const OnExit&) = delete;
    OnExit& operator=(const OnExit&) = delete;
    ~OnExit() { fn_(); }

private:
    Fn fn_;
};

// A presence listener is the caller's code, run on the hold's reader thread
// (or on the SetPresenceListener caller's for the replay): contained there,
// as the stream callbacks are -- a throw escaping a thread function is
// std::terminate for the whole client.
void CallPresenceListener(const SessionClient::PresenceListener& listener,
                          const v1::PresenceEvent& event) {
    try {
        listener(event);
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("presence listener threw: {}", error.what());
    } catch (...) {
        common::DefaultLogger().warn("presence listener threw a non-standard exception");
    }
}
}  // namespace

// Built in place: the generated Stub holds a pointer to itself (its async
// half), so it is never moved. Equivalent to NewStub with default options.
struct SessionClient::ServiceStub {
    explicit ServiceStub(const std::shared_ptr<grpc::Channel>& channel) : rpc(channel) {}
    v1::SessionService::Stub rpc;
};

// ---------------------------------------------------------------------------
// SessionClient (shared channel + stub for headless single-turn plumbing)
// ---------------------------------------------------------------------------

// The hold's reader (see HoldServer): the call is opened here and read until
// it ends -- the server's confirming event, then one per change of the
// server-wide state, handed to the feed (SetPresenceListener), until the
// client cancels or the server goes. Holds only the shared state and the stub, which
// ~SessionClient keeps alive until this thread is joined.
struct SessionClient::Presence {
    grpc::ClientContext context;
    std::mutex mutex;
    std::condition_variable changed;
    bool ending = false;  // End() was called: the call is cancelled as it starts
    bool confirmed = false;
    bool ended = false;
    grpc::Status status;
    std::thread reader;

    // Cancels the call and joins its reader. The call has no deadline -- a
    // hold has none -- so the cancel must reach it whenever this runs, even
    // before the reader has started the call: grpc::ClientContext promises
    // no pre-start cancel. Whichever comes second, `ending` set here or the
    // reader's check once its call exists, issues a cancel the call sees.
    void End() {
        {
            const std::lock_guard lock(mutex);
            ending = true;
        }
        context.TryCancel();
        if (reader.joinable()) reader.join();
    }
};

struct SessionClient::PresenceFeed {
    std::mutex mutex;
    std::optional<v1::PresenceEvent> latest;
    PresenceListener listener;

    void Deliver(v1::PresenceEvent event) {
        const std::lock_guard lock(mutex);
        latest = std::move(event);
        if (listener) CallPresenceListener(listener, *latest);
    }
};

SessionClient::SessionClient(std::string server_address)
    : server_address_(std::move(server_address)),
      channel_(MakeChannel(server_address_)),
      stub_(std::make_unique<ServiceStub>(channel_)),
      presence_feed_(std::make_shared<PresenceFeed>()) {}

void SessionClient::SetPresenceListener(PresenceListener listener) {
    const std::lock_guard lock(presence_feed_->mutex);
    presence_feed_->listener = std::move(listener);
    if (presence_feed_->listener && presence_feed_->latest) {
        CallPresenceListener(presence_feed_->listener, *presence_feed_->latest);
    }
}

SessionClient::~SessionClient() {
    // The hold ends with this client: cancelled, its reader joined while the
    // stub it reads through still exists.
    if (presence_ != nullptr) presence_->End();
    // Cancel any live PluginSubscribe readers so their Read()s return instead
    // of racing this destruction. The registry is shared with the subscribers
    // (see SubscribeRegistry in the header): each subscriber holds its own
    // reference, so a subscriber woken by this cancel can still run its
    // erase AFTER this destructor body -- against a registry that is still
    // alive. (The previous plain-member version raced that erase against
    // the member set's own destruction: use-after-destroy.)
    CancelSubscriptions();
}

void SessionClient::CancelSubscriptions() {
    std::lock_guard lk(subscribes_->mtx);
    // Latched, not just a one-time sweep -- see SubscribeRegistry::shutting_down.
    subscribes_->shutting_down = true;
    for (auto* context : subscribes_->active) context->TryCancel();
}

bool SessionClient::SubscriptionsCancelled() const {
    std::lock_guard lk(subscribes_->mtx);
    return subscribes_->shutting_down;
}

bool SessionClient::WaitForConnected(std::chrono::milliseconds timeout) {
    return channel_->WaitForConnected(std::chrono::system_clock::now() + timeout);
}

std::shared_ptr<SessionClient::Stream> SessionClient::MakeStream(EventCallback cb) {
    // Not make_shared: Stream's constructor is private, and friendship does not
    // extend through std::allocate_shared's internals -- only a `new` expression
    // written in SessionClient's own code (this function) is covered by the
    // `friend class SessionClient;` declaration.
    return std::shared_ptr<Stream>(new Stream(channel_, std::move(cb)));
}

SessionClient::CreateResult SessionClient::CreateSession(const CreateOptions& options) {
    grpc::ClientContext context;
    // Deadline like every other unary call: a wedged (or still-spawning)
    // server must surface as DEADLINE_EXCEEDED, not hang headless startup
    // forever. Generous -- session creation touches the DB -- but bounded.
    context.set_deadline(In(kCreateDeadline));
    v1::CreateSessionRequest request;
    if (!options.resume_session_id.empty()) {
        // Resume: the stored session keeps its name and project_root.
        // Sending them would be refused server-side, so they are not sent.
        request.set_session_id(options.resume_session_id);
    } else {
        request.set_project_root(options.project_root);
        request.set_name(options.name);
    }
    // Sent either way: on a resume, a named preset replaces the stored one.
    request.set_agent_preset(options.agent_preset);
    // Sent either way -- see CreateOptions::model.
    request.set_model(options.model);
    // Sent either way, as Stream::Open does: without it a remembered pick
    // the server can no longer honor is refused instead of falling back.
    request.set_remembered_selection(options.remembered_selection);
    request.set_run_mode(options.run_mode);
    for (const auto& selector : options.signals) {
        request.add_signals(selector);
    }
    request.set_max_steps(options.max_steps);
    request.mutable_plugin_options()->insert(options.plugin_options.begin(),
                                             options.plugin_options.end());
    FillSessionManagement(request, options);

    v1::CreateSessionResponse response;
    const grpc::Status status = stub_->rpc.CreateSession(&context, request, &response);
    return CreateResult{response.session().session_id(), status, response.session()};
}

SessionClient::GetMessagesResult SessionClient::GetMessagesPage(
    const v1::GetMessagesRequest& request) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    GetMessagesResult result;
    result.status = stub_->rpc.GetMessages(&context, request, &result.response);
    return result;
}

SessionClient::GetMessagesResult SessionClient::GetMessages(const std::string& session_id,
                                                            std::optional<int64_t> before_seq,
                                                            int32_t limit) {
    v1::GetMessagesRequest request;
    request.set_session_id(session_id);
    if (before_seq) request.set_before_seq(*before_seq);
    request.set_limit(limit);
    return GetMessagesPage(request);
}

SessionClient::ListAllSessionsResult SessionClient::ListAllSessions(
    ListSessionsOptions options, const std::function<bool(const v1::SessionSummary&)>& keep,
    std::size_t max_rows) {
    ListAllSessionsResult out;
    options.before_updated_at.reset();
    options.before_id.reset();
    if (options.limit <= 0) options.limit = kSessionListPageSize;
    for (;;) {
        const auto page = ListSessions(options);
        if (!page.status.ok()) {
            out.status = page.status;
            return out;
        }
        const auto& rows = page.response.sessions();
        for (const auto& row : rows) {
            if (keep && !keep(row)) continue;
            if (max_rows != 0 && out.sessions.size() >= max_rows) {
                out.truncated = true;
                return out;
            }
            out.sessions.push_back(row);
        }
        // The server says whether more match; a page's length does not
        // (it clamps a page to its own maximum without saying so).
        if (!page.response.has_next_cursor()) break;
        if (max_rows != 0 && out.sessions.size() >= max_rows) {
            out.truncated = true;   // more may match: the caller holds no more
            return out;
        }
        const auto& next = page.response.next_cursor();
        // A cursor must move on in the listing's order (updated_at DESC, id
        // ASC), as ListGroups checks: one that repeats the request's, steps
        // back or names no row could ask forever, A -> B -> A included.
        const bool advanced =
            !next.session_id().empty() &&
            (!options.before_id.has_value() ||
             next.updated_at_unix_ms() < *options.before_updated_at ||
             (next.updated_at_unix_ms() == *options.before_updated_at &&
              next.session_id() > *options.before_id));
        if (!advanced) {
            out.status = grpc::Status(grpc::StatusCode::INTERNAL,
                                      "the server's session-list cursor did not advance");
            return out;
        }
        options.before_updated_at = next.updated_at_unix_ms();
        options.before_id = next.session_id();
    }
    return out;
}

SessionClient::ListSessionsResult SessionClient::ListSessions(const ListSessionsOptions& options) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    v1::ListSessionsRequest request;
    request.set_project_root(options.project_root);
    request.set_include_all_dirs(options.include_all_dirs);
    request.set_limit(options.limit);
    if (options.before_updated_at.has_value()) request.set_before_updated_at(*options.before_updated_at);
    if (options.before_id.has_value()) request.set_before_id(*options.before_id);
    request.set_roots_only(options.roots_only);
    request.set_children_of(options.children_of);
    request.set_group_id(options.group_id);
    request.set_include_pruned(options.include_pruned);
    for (const auto state : options.live_states) request.add_live_states(state);
    for (const auto outcome : options.outcomes) request.add_outcomes(outcome);
    for (const auto& preset : options.agent_presets) request.add_agent_presets(preset);
    request.set_root_session_id(options.root_session_id);

    ListSessionsResult result;
    result.status = stub_->rpc.ListSessions(&context, request, &result.response);
    return result;
}

SessionClient::GetSessionResult SessionClient::GetSession(const std::string& session_id) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    v1::GetSessionRequest request;
    request.set_session_id(session_id);

    GetSessionResult result;
    result.status = stub_->rpc.GetSession(&context, request, &result.summary);
    return result;
}

SessionClient::ForkSessionResult SessionClient::ForkSession(const std::string& source_session_id,
                                                           const std::string& instruction) {
    grpc::ClientContext context;
    context.set_deadline(In(kStoreMutationDeadline));
    v1::ForkSessionRequest request;
    request.set_source_session_id(source_session_id);
    request.set_instruction(instruction);

    v1::ForkSessionResponse response;
    ForkSessionResult result;
    result.status = stub_->rpc.ForkSession(&context, request, &response);
    if (result.status.ok()) result.summary = std::move(*response.mutable_session());
    return result;
}

SessionClient::ServerInfoResult SessionClient::GetServerInfo() {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    ServerInfoResult result;
    result.status = stub_->rpc.GetServerInfo(&context, v1::GetServerInfoRequest{}, &result.info);
    return result;
}

grpc::Status SessionClient::HoldServer(std::chrono::milliseconds timeout) {
    // Held throughout: a concurrent caller waits for this answer, and the
    // call below becomes presence_ only once it holds.
    const std::lock_guard hold_lock(presence_mutex_);
    if (presence_ != nullptr) {
        bool ended = false;
        {
            const std::lock_guard lock(presence_->mutex);
            ended = presence_->ended;
        }
        if (!ended) {
            return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                "the server is already held");
        }
        // Its server went: nothing holds the next one. The reader is past
        // its call (it set `ended` after Finish), so the join is brief.
        presence_->End();
        presence_.reset();
    }
    auto started = std::make_unique<Presence>();
    Presence& presence = *started;
    // Not held: the call ends here, not with this client -- on the failure
    // returns below, and on a throw (a joinable reader destroyed would
    // terminate). Disarmed once the call becomes presence_.
    struct EndUnlessHeld {
        std::unique_ptr<Presence>& presence;
        ~EndUnlessHeld() {
            if (presence != nullptr) presence->End();
        }
    } end_unless_held{started};
    presence.reader = std::thread([&presence, stub = stub_.get(), feed = presence_feed_] {
        auto stream = stub->rpc.Presence(&presence.context, v1::PresenceRequest{});
        bool ending = false;
        {
            const std::lock_guard lock(presence.mutex);
            ending = presence.ending;
        }
        if (ending) presence.context.TryCancel();  // End() came before the call existed
        v1::PresenceEvent event;
        if (stream->Read(&event)) {
            feed->Deliver(event);
            {
                const std::lock_guard lock(presence.mutex);
                presence.confirmed = true;
            }
            presence.changed.notify_all();
            // Each later event says the server-wide state changed.
            while (stream->Read(&event)) feed->Deliver(event);
        }
        grpc::Status status = stream->Finish();
        {
            const std::lock_guard lock(presence.mutex);
            presence.status = std::move(status);
            presence.ended = true;
        }
        presence.changed.notify_all();
    });
    grpc::Status answer;
    {
        std::unique_lock lock(presence.mutex);
        if (!presence.changed.wait_for(
                lock, timeout, [&presence] { return presence.confirmed || presence.ended; })) {
            answer = grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                                  "the server did not confirm this client's presence in time");
        } else if (presence.ended) {
            // Ended before this woke -- confirmed first or not: not held. A
            // clean end is the server draining, which a caller hands over on.
            answer = presence.status.ok()
                         ? grpc::Status(grpc::StatusCode::UNAVAILABLE,
                                        "the server ended this client's presence at once")
                         : presence.status;
        }
    }
    if (answer.ok()) presence_ = std::move(started);
    return answer;
}

grpc::Status SessionClient::Reconnect(std::chrono::milliseconds timeout) {
    grpc::experimental::ChannelResetConnectionBackoff(channel_.get());
    if (!WaitForConnected(timeout)) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "the server is not reachable");
    }
    bool ended = false;
    {
        // Held through the bounded wait: the hold is not replaced under it.
        const std::lock_guard hold_lock(presence_mutex_);
        if (presence_ == nullptr) return grpc::Status::OK;   // never held (a build without it)
        // A hold that rode a connection that went ends with it -- its reader
        // may just not have seen that yet, and taken for live it would leave
        // the next server unheld. One still up past the wait is live: only
        // a stream went.
        std::unique_lock lock(presence_->mutex);
        presence_->changed.wait_for(lock, kReconnectHoldEndWait,
                                    [this] { return presence_->ended; });
        ended = presence_->ended;
    }
    if (!ended) return grpc::Status::OK;
    return HoldServer(kPresenceConfirmDeadline);
}

v1::CommandResult SessionClient::RunSessionlessCommand(const std::string& name,
                                                       const std::vector<std::string>& positional,
                                                       const std::string& raw) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    v1::RunSessionlessCommandRequest request;
    request.set_name(name);
    for (const auto& value : positional) request.mutable_args()->add_positional(value);
    request.mutable_args()->set_raw(raw);
    v1::RunSessionlessCommandResponse response;
    const grpc::Status status = stub_->rpc.RunSessionlessCommand(&context, request, &response);
    if (!status.ok()) {
        // The caller surfaces the result on a notice line; a transport-level
        // refusal must arrive as the same shape, never as a lost answer.
        v1::CommandResult failed;
        failed.set_status(v1::COMMAND_STATUS_ERROR);
        failed.set_message(status.error_message());
        return failed;
    }
    return response.result();
}

SessionClient::ListCommandsResult SessionClient::ListCommands(const std::string& project_root,
                                                              const std::string& session_id) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    v1::ListCommandsRequest request;
    request.set_project_root(project_root);
    request.set_session_id(session_id);
    ListCommandsResult result;
    result.status = stub_->rpc.ListCommands(&context, request, &result.response);
    return result;
}

SessionClient::ListAgentPresetsResult SessionClient::ListAgentPresets(
    const std::string& project_root) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    v1::ListAgentPresetsRequest request;
    request.set_project_root(project_root);
    ListAgentPresetsResult result;
    result.status = stub_->rpc.ListAgentPresets(&context, request, &result.response);
    return result;
}

SessionClient::ListModelsResult SessionClient::ListModels(const ListModelsOptions& options) {
    grpc::ClientContext context;
    // A refresh waits on every discover-entry's catalog fetch (parallel
    // server-side, bounded by the slowest provider's own timeout); a bare
    // listing touches only config. The 15 s covers the refresh path's worst
    // case without letting a hung provider wedge the picker indefinitely.
    context.set_deadline(
        In(options.refresh_discovery ? std::chrono::milliseconds(kListModelsRefreshDeadline)
                                     : std::chrono::milliseconds(kUnaryDeadline)));
    ListModelsResult result;
    v1::ListModelsRequest request;
    request.set_refresh_discovery(options.refresh_discovery);
    request.set_refresh_discovery_in_background(options.refresh_discovery_in_background);
    result.status = stub_->rpc.ListModels(&context, request, &result.response);
    return result;
}

SessionClient::DeleteSessionResult SessionClient::DeleteSessionSet(const std::string& session_id,
                                                                  bool keep_launched) {
    grpc::ClientContext context;
    context.set_deadline(In(kStoreMutationDeadline));
    v1::DeleteSessionRequest request;
    request.set_session_id(session_id);
    request.set_keep_launched(keep_launched);
    DeleteSessionResult result;
    result.status = stub_->rpc.DeleteSession(&context, request, &result.response);
    return result;
}

SessionClient::Answer<v1::SessionSummary> SessionClient::UpdateSessionRetention(
    const std::string& session_id, const std::string& retention_class) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    v1::UpdateSessionRequest request;
    request.set_session_id(session_id);
    request.set_retention_class(retention_class);
    Answer<v1::SessionSummary> answer;
    answer.status = stub_->rpc.UpdateSession(&context, request, &answer.response);
    return answer;
}

SessionClient::Answer<v1::PruneSessionsResponse> SessionClient::PruneSessions(
    const v1::PruneSessionsRequest& request) {
    grpc::ClientContext context;
    // A page purges up to a sweep batch's worth: the create deadline, the
    // generous one, rather than a listing's.
    context.set_deadline(In(kCreateDeadline));
    Answer<v1::PruneSessionsResponse> answer;
    answer.status = stub_->rpc.PruneSessions(&context, request, &answer.response);
    return answer;
}

SessionClient::Answer<v1::ListRetentionClassesResponse> SessionClient::ListRetentionClasses() {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    Answer<v1::ListRetentionClassesResponse> answer;
    answer.status = stub_->rpc.ListRetentionClasses(&context, v1::ListRetentionClassesRequest{},
                                                &answer.response);
    return answer;
}

SessionClient::Answer<v1::CreateGroupResponse> SessionClient::CreateGroup(
    const v1::CreateGroupRequest& request) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    Answer<v1::CreateGroupResponse> answer;
    answer.status = stub_->rpc.CreateGroup(&context, request, &answer.response);
    return answer;
}

SessionClient::Answer<v1::GroupSummary> SessionClient::GetGroup(const std::string& ref,
                                                                const std::string& project_root) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    v1::GroupRef request;
    request.set_ref(ref);
    request.set_project_root(project_root);
    Answer<v1::GroupSummary> answer;
    answer.status = stub_->rpc.GetGroup(&context, request, &answer.response);
    return answer;
}

SessionClient::Answer<v1::ListGroupsResponse> SessionClient::ListGroups(
    const std::string& project_root, bool all_dirs) {
    v1::ListGroupsRequest request;
    request.set_project_root(project_root);
    request.set_include_all_dirs(all_dirs);
    Answer<v1::ListGroupsResponse> answer;
    // A failure answers no groups: a partial list is not the list.
    const auto fail = [&answer](grpc::Status status) {
        answer.response.Clear();
        answer.status = std::move(status);
        return answer;
    };
    for (;;) {
        grpc::ClientContext context;
        context.set_deadline(In(kUnaryDeadline));
        v1::ListGroupsResponse page;
        answer.status = stub_->rpc.ListGroups(&context, request, &page);
        if (!answer.status.ok()) return fail(answer.status);
        for (auto& group : *page.mutable_groups()) *answer.response.add_groups() = std::move(group);
        if (!page.has_next_cursor()) return answer;
        const auto& next = page.next_cursor();
        // A cursor must move on in the listing's order (last activity DESC,
        // id ASC), or this could ask forever.
        const bool advanced =
            !next.group_id().empty() &&
            (!request.has_before_id() ||
             next.last_activity_unix_ms() < request.before_last_activity() ||
             (next.last_activity_unix_ms() == request.before_last_activity() &&
              next.group_id() > request.before_id()));
        if (!advanced) {
            return fail(grpc::Status(grpc::StatusCode::INTERNAL,
                                     "the server's group-list cursor did not advance"));
        }
        request.set_before_last_activity(next.last_activity_unix_ms());
        request.set_before_id(next.group_id());
    }
}

SessionClient::Answer<v1::GroupSummary> SessionClient::UpdateGroup(
    const v1::UpdateGroupRequest& request) {
    grpc::ClientContext context;
    context.set_deadline(In(kUnaryDeadline));
    Answer<v1::GroupSummary> answer;
    answer.status = stub_->rpc.UpdateGroup(&context, request, &answer.response);
    return answer;
}

SessionClient::Answer<v1::DeleteGroupResponse> SessionClient::DeleteGroup(
    const std::string& ref, const std::string& project_root) {
    grpc::ClientContext context;
    context.set_deadline(In(kStoreMutationDeadline));
    v1::GroupRef request;
    request.set_ref(ref);
    request.set_project_root(project_root);
    Answer<v1::DeleteGroupResponse> answer;
    answer.status = stub_->rpc.DeleteGroup(&context, request, &answer.response);
    return answer;
}

grpc::Status SessionClient::DeleteSession(const std::string& session_id) {
    grpc::ClientContext context;
    context.set_deadline(In(kStoreMutationDeadline));
    v1::DeleteSessionRequest request;
    request.set_session_id(session_id);
    v1::DeleteSessionResponse response;
    return stub_->rpc.DeleteSession(&context, request, &response);
}

SessionClient::PluginCallResult SessionClient::PluginCall(const std::string& plugin_name,
                                                          const std::string& method,
                                                          const std::string& json_payload,
                                                          std::chrono::milliseconds deadline) {
    grpc::ClientContext context;
    context.set_deadline(In(deadline));
    v1::PluginCallRequest request;
    request.set_plugin_name(plugin_name);
    request.set_method(method);
    request.set_json_payload(json_payload);
    PluginCallResult result;
    v1::PluginCallResponse response;
    result.status = stub_->rpc.PluginCall(&context, request, &response);
    if (result.status.ok()) result.payload = response.payload();
    return result;
}

void SessionClient::CallCanceller::Cancel() {
    std::lock_guard lk(mtx_);
    cancelled_ = true;
    if (context_ != nullptr) context_->TryCancel();
}

bool SessionClient::CallCanceller::Register(grpc::ClientContext* context) {
    std::lock_guard lk(mtx_);
    if (cancelled_) return false;
    context_ = context;
    return true;
}

void SessionClient::CallCanceller::Started() {
    // A Cancel() between Register and the call's creation reached a context
    // with no call yet, which gRPC drops: the call that exists now takes it.
    std::lock_guard lk(mtx_);
    if (cancelled_ && context_ != nullptr) context_->TryCancel();
}

void SessionClient::CallCanceller::Unregister() {
    std::lock_guard lk(mtx_);
    context_ = nullptr;
}

template <typename Message, typename Open>
SubscribeOutcome SessionClient::RunStream(Open open,
                                          const std::function<bool(const Message&)>& on_message,
                                          grpc::Status* status, CallCanceller* canceller) {
    grpc::ClientContext context;
    // OUR OWN channel + stub, not `this->channel_`/`this->stub_`: this call
    // can run on a plugin's own thread for the plugin's whole lifetime (no
    // deadline, see below), and ~SessionClient's CancelSubscriptions only
    // REQUESTS cancellation -- it does not wait for this call to actually
    // finish. A subscriber still inside Read()/Finish() when SessionClient
    // (and its channel_/stub_ members) is destroyed would otherwise
    // dereference a freed grpc::Channel through the completion queue. A
    // local shared_ptr copy keeps the channel alive for exactly as long as
    // THIS call needs it, independent of SessionClient's own lifetime -- the
    // same "OUR reference, not this->" rule `registry` below already
    // follows.
    const auto channel = channel_;
    const auto stub = v1::SessionService::NewStub(channel);
    // No deadline: a subscription lives as long as the subscriber does. The
    // escape hatch is on_message returning false, which cancels the call.
    // Registered for teardown: a subscriber still blocked in Read() at client
    // destruction is unblocked by ~SessionClient's cancel sweep instead of
    // racing destruction. `registry` is OUR reference to the shared registry
    // (not `this->subscribes_` re-read each time): it keeps the mutex and set
    // alive even if ~SessionClient finishes while this subscriber is still
    // winding down -- every access below touches the shared_ptr's object,
    // never a member that could already be destroyed.
    const auto registry = subscribes_;
    {
        std::lock_guard lk(registry->mtx);
        // Re-checked under the lock, same pattern Stream::Send() uses
        // against closing_: shutting_down can only flip to true while we
        // hold this lock, so seeing it false here means CancelSubscriptions
        // cannot have swept (or ever will sweep) this context -- refuse
        // instead of registering a context nothing will ever cancel.
        if (registry->shutting_down) return SubscribeOutcome::kCancelled;
        registry->active.insert(&context);
    }
    // Whatever way this call leaves -- including a throwing on_message --
    // `context` dies with this frame, so it leaves the registry first:
    // CancelSubscriptions would otherwise TryCancel freed memory. Declared
    // after `context` and before `reader`: it runs after the reader is gone
    // and before the context is.
    struct Unregister {
        const std::shared_ptr<SubscribeRegistry>& registry;
        grpc::ClientContext* context;
        ~Unregister() {
            std::lock_guard lk(registry->mtx);
            registry->active.erase(context);
        }
    } unregister{registry, &context};
    // The caller's own handle on this call, released before `context` dies
    // (declared after it): a Cancel() racing the exit must not touch it.
    struct ReleaseCanceller {
        CallCanceller* canceller;
        ~ReleaseCanceller() {
            if (canceller != nullptr) canceller->Unregister();
        }
    } release{nullptr};
    if (canceller != nullptr) {
        if (!canceller->Register(&context)) return SubscribeOutcome::kCancelled;
        release.canceller = canceller;
    }
    auto reader = open(*stub, context);
    if (canceller != nullptr) canceller->Started();
    {
        // CancelSubscriptions between the registration and the call's
        // creation reached a context with no call yet, which gRPC drops: the
        // call that exists now takes it.
        std::lock_guard lk(registry->mtx);
        if (registry->shutting_down) context.TryCancel();
    }
    Message message;
    while (reader->Read(&message)) {
        bool keep = true;
        try {
            keep = !on_message || on_message(message);
        } catch (...) {
            // The call ends before the throw leaves: the reader must not be
            // destroyed mid-call, unfinished.
            context.TryCancel();
            (void)reader->Finish();
            throw;
        }
        if (!keep) {
            context.TryCancel();
            const grpc::Status cancel_status = reader->Finish();
            if (status != nullptr) *status = cancel_status;
            return SubscribeOutcome::kCancelled;
        }
    }
    const grpc::Status final_status = reader->Finish();
    if (status != nullptr) *status = final_status;
    return final_status.ok() ? SubscribeOutcome::kEnded : SubscribeOutcome::kError;
}

SubscribeOutcome SessionClient::PluginSubscribe(
    const std::string& plugin_name, const std::string& method, const std::string& json_payload,
    const std::function<bool(const std::string& json_payload)>& on_payload,
    grpc::Status* status) {
    v1::PluginCallRequest request;
    request.set_plugin_name(plugin_name);
    request.set_method(method);
    request.set_json_payload(json_payload);
    const std::function<bool(const v1::PluginCallResponse&)> on_message =
        [&on_payload](const v1::PluginCallResponse& response) {
            return !on_payload || on_payload(response.payload());
        };
    return RunStream<v1::PluginCallResponse>(
        [&request](v1::SessionService::Stub& stub, grpc::ClientContext& context) {
            return stub.PluginSubscribe(&context, request);
        },
        on_message, status);
}

SubscribeOutcome SessionClient::Watch(
    const v1::WatchSessionsRequest& request,
    const std::function<bool(const v1::SessionStatusEvent&)>& on_event, grpc::Status* status,
    const std::shared_ptr<CallCanceller>& canceller) {
    return RunStream<v1::SessionStatusEvent>(
        [&request](v1::SessionService::Stub& stub, grpc::ClientContext& context) {
            return stub.WatchSessions(&context, request);
        },
        on_event, status, canceller.get());
}

SessionClient::SuggestPathsResult SessionClient::SuggestPaths(const std::string& session_id,
                                                              const std::string& prefix,
                                                              int32_t limit) {
    grpc::ClientContext context;
    context.set_deadline(In(kSuggestPathsDeadline));
    v1::SuggestPathsRequest request;
    request.set_session_id(session_id);
    request.set_prefix(prefix);
    request.set_limit(limit);

    SuggestPathsResult result;
    result.status = stub_->rpc.SuggestPaths(&context, request, &result.response);
    return result;
}

SessionClient::SuggestPathsResult SessionClient::SuggestPathsForRoot(
    const std::string& project_root, const std::string& prefix, int32_t limit) {
    grpc::ClientContext context;
    context.set_deadline(In(kSuggestPathsDeadline));
    v1::SuggestPathsRequest request;
    request.set_project_root(project_root);
    request.set_prefix(prefix);
    request.set_limit(limit);

    SuggestPathsResult result;
    result.status = stub_->rpc.SuggestPaths(&context, request, &result.response);
    return result;
}

// Published (on the calling thread) before the first read so a cancel can
// land at any point of the run. The stream is cleared before the run returns,
// which turns every later Cancel into a no-op rather than a write on a
// finished stream.
std::shared_ptr<SessionClient::TurnControl> SessionClient::PublishTurnControl(
    const std::string& session_id,
    grpc::ClientReaderWriter<v1::ClientEvent, v1::ServerEvent>* stream,
    const std::function<void(const std::shared_ptr<TurnHandle>&)>& on_handle,
    bool detach_on_terminate) {
    auto control = std::make_shared<TurnControl>();
    control->cancel_event.set_session_id(session_id);
    if (detach_on_terminate) {
        control->cancel_event.mutable_attach();   // nothing of the run's to cancel yet
    } else {
        control->cancel_event.mutable_cancel();
    }
    control->terminate_event.set_session_id(session_id);
    control->terminate_event.mutable_end_session()->set_mode(
        detach_on_terminate ? v1::EndSession::DETACH : v1::EndSession::TERMINATE);
    if (on_handle) {
        on_handle(std::make_shared<TurnHandle>(control, TurnHandle::Token{}));
    }
    std::lock_guard<std::mutex> lock(control->mu);
    control->stream = stream;
    // Deferred-cancel handoff: a Cancel published by on_handle (above) ran
    // before the stream was stored and latched cancel_pending instead of
    // no-op'ing. Deliver it now, BEFORE the first Read(), so the interrupt
    // cannot be lost to the publication window.
    // Recorded as written, as Cancel() records its own: a second Cancel()
    // must not write the same interrupt again.
    if (control->cancel_pending) {
        if (stream->Write(control->cancel_event)) {
            control->cancel_written.store(static_cast<int>(control->cancel_event.payload_case()),
                                          std::memory_order_release);
        } else {
            minimal::common::DefaultLogger().warn(
                "deferred turn cancel could not be written (stream already dead)");
        }
    }
    if (control->terminate_pending) {
        if (!stream->Write(control->terminate_event)) {
            minimal::common::DefaultLogger().warn(
                "deferred session terminate could not be written (stream already dead)");
        }
        stream->WritesDone();
        control->half_closed = true;
    }
    return control;
}

grpc::Status SessionClient::RunTurn(
    const std::string& session_id, const std::string& text,
    const std::function<bool(const ServerEvent&)>& on_event,
    const std::function<void(const std::shared_ptr<TurnHandle>&)>& on_handle,
    bool until_idle) {
    grpc::ClientContext context;
    auto stream = stub_->rpc.OpenSession(&context);

    // The first ClientEvent is what names the session server-side and attaches this
    // stream to it -- OpenSession carries no request message of its own.
    // Correlated, and a turn of its own: another client may join the session
    // while this run waits on its detached work, and its turns are not this
    // run's (OwnTurnScope).
    const std::string turn_request_id = UniqueRequestId("turn");
    OwnTurnScope scope(turn_request_id, OwnTurnScope::Session::kOwner);
    v1::ClientEvent turn;
    turn.set_session_id(session_id);
    auto* chat = turn.mutable_chat_turn();
    chat->set_text(text);
    chat->set_request_id(turn_request_id);
    chat->set_own_turn(true);
    scope.Submitted();
    if (!stream->Write(turn)) {
        stream->WritesDone();
        return stream->Finish();
    }

    const auto control = PublishTurnControl(session_id, stream.get(), on_handle);
    // However the run leaves -- a throwing on_event or on_confirm included --
    // the handle it published must not write through the call it destroys.
    const OnExit forget_stream([&control] {
        std::lock_guard<std::mutex> lock(control->mu);
        control->half_closed = true;
        control->stream = nullptr;
    });

    v1::ServerEvent event;
    // A peek, not under mu: a Cancel() blocked in Write() holds it.
    const auto closed = [&control] { return control->half_closed.load(); };
    while (stream->Read(&event)) {
        const bool half_closed = closed();
        // Another client's turn, prompt or error: not this run's to show,
        // answer or end on.
        if (!scope.Observe(event)) continue;
        if (!half_closed && event.has_permission_request()) {
            // RunTurn write-closes nothing but sends no answers either -- this
            // client cannot respond to a mid-turn permission prompt, and the
            // server worker would block on one forever. Auto-deny instead of
            // wedging: the headless path forces AllowOnly at the session level
            // (app.cpp), so reaching here means a non-conforming run-mode
            // arrived somehow -- degrade loudly, never hang.
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(event.permission_request().request_id());
            response->set_decision(v1::PERMISSION_DECISION_DENY);
            // Re-checked under the lock, as RunCommand does: a Terminate()
            // from another thread may have half-closed the stream since the
            // snapshot above, and a Write after WritesDone is invalid.
            std::lock_guard<std::mutex> lock(control->mu);
            if (!control->half_closed) stream->Write(answer);
        }
        if (!half_closed && event.has_plugin_prompt()) {
            // A plugin prompt has no headless answer. Unlike the permission
            // case above this is EXPECTED here (ask_user is ReadOnly, so no
            // run mode gates it), and UNAVAILABLE is a real outcome: the tool
            // tells the model no user can answer, and the model decides on
            // its own. Never hang waiting for input that cannot come, and
            // never invent an answer -- bypass's blind first-option answer is
            // for destructive-command confirmations, not for putting opinions
            // in the user's mouth.
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_plugin_prompt_response();
            response->set_request_id(event.plugin_prompt().request_id());
            response->set_outcome(v1::PROMPT_OUTCOME_UNAVAILABLE);
            std::lock_guard<std::mutex> lock(control->mu);
            if (!control->half_closed) stream->Write(answer);
        }
        bool done = false;
        if (!half_closed) {
            // TurnCompletedEvent is the ONLY reliable end-of-turn signal. A
            // tool-using turn emits several message_deltas before it is actually
            // finished, so stop_reason alone would half-close mid-turn.
            // SessionEndedEvent is the OTHER terminal: the session was killed
            // server-side, so no turn_completed will ever follow.
            // A refused or withdrawn turn has no TurnCompletedEvent.
            done = !on_event(event) ||
                   (event.has_turn_completed() && !until_idle) ||
                   event.has_session_ended() || scope.finished();
        }
        if (done && !half_closed) {
            {
                // Same mutex as TurnHandle::Cancel's Write: gRPC's sync stream
                // allows one write-side operation at a time, and a Cancel that
                // lands exactly here raced the bare WritesDone.
                std::lock_guard<std::mutex> lock(control->mu);
                if (!control->half_closed) stream->WritesDone();
                control->half_closed = true;
            }
            // Keep reading. Half-closing says we are done SENDING; it does not
            // entitle us to stop receiving, and abandoning the read side would
            // wedge the server's writer mid-Write().
        }
    }
    {
        // stream is nulled under the same lock, so a late Cancel no-ops and
        // this final WritesDone cannot overlap one.
        std::lock_guard<std::mutex> lock(control->mu);
        if (!control->half_closed) stream->WritesDone();
        control->half_closed = true;
        control->stream = nullptr;
    }
    const grpc::Status status = stream->Finish();
    if (status.ok() && scope.ended_in_gap()) return LostEndStatus();
    return status;
}

grpc::Status SessionClient::RunCommand(
    const std::string& session_id, const CommandOptions& options,
    const std::function<bool(const v1::ServerEvent&)>& on_event,
    const std::function<void(const std::shared_ptr<TurnHandle>&)>& on_handle, bool until_idle) {
    grpc::ClientContext context;
    auto stream = stub_->rpc.OpenSession(&context);

    // Named client-side. The wire carries structured args precisely so the
    // server never re-splits a command line: this side is the one holding the
    // text a human typed.
    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    auto* command = invocation.mutable_command();
    // Unique across processes: the turn the command submits echoes it, and
    // is how this run tells that turn from another client's -- a per-client
    // counter's "cmd-1" is every client's first.
    const std::string command_request_id = UniqueRequestId("cmd");
    OwnTurnScope scope(command_request_id, OwnTurnScope::Session::kOwner);
    scope.ExpectResult(command_request_id);
    command->set_request_id(command_request_id);
    command->set_name(options.name);
    for (const auto& value : options.positional) command->mutable_args()->add_positional(value);
    command->mutable_args()->set_raw(options.raw);
    scope.Submitted();
    if (!stream->Write(invocation)) {
        stream->WritesDone();
        return stream->Finish();
    }

    const auto control = PublishTurnControl(session_id, stream.get(), on_handle);
    // However the run leaves -- a throwing on_event or on_confirm included --
    // the handle it published must not write through the call it destroys.
    const OnExit forget_stream([&control] {
        std::lock_guard<std::mutex> lock(control->mu);
        control->half_closed = true;
        control->stream = nullptr;
    });
    // A peek, not under mu: a Cancel() blocked in Write() holds it.
    const auto closed = [&control] { return control->half_closed.load(); };

    v1::ServerEvent event;
    // A prompt command's CommandResult (submitted_turn) is not the end: the
    // turn it queued runs next, and its events arrive on THIS stream. Stopping
    // at the CommandResult drained them unseen -- and a caller re-attaching
    // afterwards waited forever for a turn_completed already gone by.
    bool following_turn = false;
    while (stream->Read(&event)) {
        // Read once per event: a Terminate() from another thread may close
        // the write side at any point.
        const bool half_closed = closed();
        // Another client's command's question: not this run's to answer --
        // nor to see. No turn of anyone's need be running for it to come.
        if (event.has_confirmation_request() &&
            event.confirmation_request().command_request_id() != command_request_id) {
            continue;
        }
        // Another client's turn and what it brings: not this run's.
        if (!scope.Observe(event)) continue;
        if (!half_closed && event.has_confirmation_request()) {
            // Answered on the stream, mid-flight. The server's worker is blocked
            // in RequestConfirmation until this lands.
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_confirmation_response();
            response->set_request_id(event.confirmation_request().request_id());
            response->set_chosen_option(options.on_confirm
                                            ? options.on_confirm(event.confirmation_request())
                                            : std::string());
            std::lock_guard<std::mutex> lock(control->mu);
            if (!control->half_closed) stream->Write(answer);
        }
        // A prompt command's turn is a turn like RunTurn's: a permission or an
        // ask_user in it would park the server's worker, and this run, for
        // good.
        if (v1::ClientEvent answer; !half_closed && HeadlessPromptAnswer(session_id, event, &answer)) {
            std::lock_guard<std::mutex> lock(control->mu);
            if (!control->half_closed) stream->Write(answer);
        }

        bool done = false;
        if (!half_closed) {
            // CommandResult is the terminator here, the way TurnCompletedEvent
            // is for a turn -- unless it says a turn was submitted, which
            // then ends at THAT turn's TurnCompletedEvent. A confirming
            // command emits at least one other event before it, so anything
            // less specific would half-close too early.
            // SessionEndedEvent terminals this stream too -- a killed session
            // will never produce the CommandResult.
            if (event.has_command_result() && event.command_result().submitted_turn()) {
                following_turn = true;
            }
            const bool turn_over =
                until_idle ? event.has_session_idle() : event.has_turn_completed();
            // As RunTurn ends on its scope: the command's turn refused or
            // withdrawn, or the gap an overflow left (the result, or the
            // turn's end, may be in it) -- nothing more of the run's comes.
            const bool terminal =
                event.has_session_ended() ||
                (event.has_command_result() && !event.command_result().submitted_turn()) ||
                (following_turn && turn_over) ||
                (scope.finished() && (following_turn || event.has_resync_required()));
            done = !on_event(event) || terminal;
        }
        if (done && !half_closed) {
            // Under the handle's mutex, as in RunTurn: a Cancel or Terminate
            // from another thread is the stream's other writer.
            std::lock_guard<std::mutex> lock(control->mu);
            if (!control->half_closed) stream->WritesDone();
            control->half_closed = true;
            // Keep reading, for the same reason RunTurn does: half-closing
            // says we are done SENDING, and abandoning the read side would
            // wedge the server's writer mid-Write().
        }
    }
    {
        std::lock_guard<std::mutex> lock(control->mu);
        if (!control->half_closed) stream->WritesDone();
        control->half_closed = true;
        control->stream = nullptr;
    }
    const grpc::Status status = stream->Finish();
    if (status.ok() && scope.ended_in_gap()) return LostEndStatus();
    return status;
}

grpc::Status SessionClient::Attach(const std::string& session_id,
                                   const std::function<bool(const v1::ServerEvent&)>& on_event) {
    grpc::ClientContext context;
    auto stream = stub_->rpc.OpenSession(&context);

    // The attach payload names the stream and nothing more: the session on the
    // other end runs its own work (a subagent's single turn), and this client
    // is here for its events.
    v1::ClientEvent attach;
    attach.set_session_id(session_id);
    attach.mutable_attach();
    if (!stream->Write(attach)) {
        stream->WritesDone();
        return stream->Finish();
    }

    v1::ServerEvent event;
    bool half_closed = false;
    while (stream->Read(&event)) {
        // Same headless rule as RunTurn's: a subagent asking on its own
        // stream would block this whole run's teardown on input that cannot
        // come -- a plugin prompt, and a permission too.
        if (v1::ClientEvent answer; !half_closed && HeadlessPromptAnswer(session_id, event, &answer)) {
            stream->Write(answer);
        }
        if (!half_closed && !on_event(event)) {
            // Consumer is done (a subagent's turn_completed is the ordinary
            // signal). Half-close, then keep reading to end of stream --
            // abandoning the read side would wedge the server's writer.
            stream->WritesDone();
            half_closed = true;
        }
    }
    if (!half_closed) stream->WritesDone();
    return stream->Finish();
}

grpc::Status SessionClient::Observe(
    const std::string& session_id, const std::function<bool(const v1::ServerEvent&)>& on_event,
    const std::function<void(const std::shared_ptr<TurnHandle>&)>& on_handle) {
    grpc::ClientContext context;
    auto stream = stub_->rpc.OpenSession(&context);
    v1::ClientEvent attach;
    attach.set_session_id(session_id);
    attach.mutable_attach()->set_mode(v1::Attach::OBSERVER);
    if (!stream->Write(attach)) {
        stream->WritesDone();
        return stream->Finish();
    }
    const auto control =
        PublishTurnControl(session_id, stream.get(), on_handle, /*detach_on_terminate=*/true);
    // However the run leaves -- a throwing on_event or on_confirm included --
    // the handle it published must not write through the call it destroys.
    const OnExit forget_stream([&control] {
        std::lock_guard<std::mutex> lock(control->mu);
        control->half_closed = true;
        control->stream = nullptr;
    });
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        // Nothing is answered: a watcher's answer would be refused, and the
        // prompt belongs to whoever drives the session.
        if (control->half_closed.load()) continue;   // left: drain to the end
        if (!on_event(event) || event.has_session_ended()) {
            std::lock_guard<std::mutex> lock(control->mu);
            if (!control->half_closed) stream->WritesDone();
            control->half_closed = true;
        }
    }
    {
        std::lock_guard<std::mutex> lock(control->mu);
        if (!control->half_closed) stream->WritesDone();
        control->half_closed = true;
        control->stream = nullptr;
    }
    return stream->Finish();
}

grpc::Status SessionClient::RunLiveTurn(
    const std::string& session_id, const LiveTurnOptions& options,
    const std::function<bool(const v1::ServerEvent&)>& on_event,
    const std::function<void(const std::shared_ptr<TurnHandle>&)>& on_handle) {
    grpc::ClientContext context;
    auto stream = stub_->rpc.OpenSession(&context);
    v1::ClientEvent attach;
    attach.set_session_id(session_id);
    attach.mutable_attach()->set_mode(v1::Attach::DRIVER);
    if (!stream->Write(attach)) {
        stream->WritesDone();
        return stream->Finish();
    }
    const auto control =
        PublishTurnControl(session_id, stream.get(), on_handle, /*detach_on_terminate=*/true);
    // However the run leaves -- a throwing on_event or on_confirm included --
    // the handle it published must not write through the call it destroys.
    const OnExit forget_stream([&control] {
        std::lock_guard<std::mutex> lock(control->mu);
        control->half_closed = true;
        control->stream = nullptr;
    });
    // Every write after the first under the handle's mutex (gRPC's one
    // writer at a time), and none after the write side closed.
    const auto send = [&](const v1::ClientEvent& out) {
        std::lock_guard<std::mutex> lock(control->mu);
        return !control->half_closed && stream->Write(out);
    };

    // Unique across processes, not per client: two `minimal run`s continuing one
    // session each pick their own results and turn out of the same stream.
    const std::string turn_request_id = UniqueRequestId("turn");
    OwnTurnScope scope(turn_request_id);
    std::vector<v1::ClientEvent> switches;
    if (!options.agent_preset.empty()) {
        v1::ClientEvent pick;
        pick.set_session_id(session_id);
        pick.mutable_set_agent_preset()->set_request_id(UniqueRequestId("agent"));
        pick.mutable_set_agent_preset()->set_name(options.agent_preset);
        scope.ExpectResult(pick.set_agent_preset().request_id());
        switches.push_back(std::move(pick));
    }
    if (!options.model.empty()) {
        v1::ClientEvent pick;
        pick.set_session_id(session_id);
        pick.mutable_set_model()->set_request_id(UniqueRequestId("model"));
        pick.mutable_set_model()->set_model(options.model);
        scope.ExpectResult(pick.set_model().request_id());
        switches.push_back(std::move(pick));
    }
    // One at a time: the next switch, and the turn, only once the one before
    // was answered OK -- a refused switch must not leave the turn running on
    // what the caller asked to replace.
    std::size_t next_switch = 0;
    std::string awaited;
    const auto cancelled = [&control] {
        return control->cancel_requested.load(std::memory_order_acquire);
    };
    // A cancel before the turn went out: none goes out.
    bool unsent = false;
    const auto send_next = [&] {
        if (cancelled()) {
            awaited.clear();
            unsent = true;
            return;
        }
        if (next_switch < switches.size()) {
            const auto& pick = switches[next_switch++];
            awaited = pick.has_set_agent_preset() ? pick.set_agent_preset().request_id()
                                                  : pick.set_model().request_id();
            send(pick);
            return;
        }
        awaited.clear();
        v1::ClientEvent turn;
        turn.set_session_id(session_id);
        auto* chat = turn.mutable_chat_turn();
        chat->set_text(options.text);
        chat->set_request_id(turn_request_id);
        chat->set_own_turn(true);
        scope.Submitted();
        send(turn);
    };
    send_next();
    if (unsent) {
        // Cancelled before anything was sent: nothing of the run's to wait
        // for. Half-closed, then drained like any end.
        std::lock_guard<std::mutex> lock(control->mu);
        if (!control->half_closed) stream->WritesDone();
        control->half_closed = true;
    }

    // What a Cancel() sends now: the run's queued turn withdrawn, its running
    // turn cancelled, or nothing (another client's turn runs).
    const auto retarget_cancel = [&] {
        v1::ClientEvent cancel;
        cancel.set_session_id(session_id);
        if (scope.in_own_turn()) {
            cancel.mutable_cancel()->set_turn_id(scope.running_turn_id());
        } else if (scope.turn_id() && !scope.started()) {
            cancel.mutable_cancel_queued_turn()->set_turn_id(*scope.turn_id());
        } else {
            cancel.mutable_attach();   // a no-op on a driver's stream
        }
        std::lock_guard<std::mutex> lock(control->mu);
        control->cancel_event = std::move(cancel);
    };

    // A cancel asked for before the run's turn could be named (it was not
    // queued yet, or still queued when it was popped): sent once the turn's
    // place is known. Decided and written under the handle's lock, where
    // Cancel() writes too, and recorded in cancel_written: the run's turn is
    // withdrawn once and cancelled once -- a second CancelTurn landing after
    // the run's turn ended would cancel whoever's turn runs next.
    const auto follow_cancel = [&] {
        if (!cancelled()) return;
        v1::ClientEvent out;
        out.set_session_id(session_id);
        std::lock_guard<std::mutex> lock(control->mu);
        if (control->half_closed) return;
        const int written = control->cancel_written.load(std::memory_order_acquire);
        const int cancel = static_cast<int>(v1::ClientEvent::kCancel);
        const int withdraw = static_cast<int>(v1::ClientEvent::kCancelQueuedTurn);
        if (scope.in_own_turn() && written != cancel) {
            out.mutable_cancel()->set_turn_id(scope.running_turn_id());
        } else if (scope.turn_id() && !scope.started() && written != cancel &&
                   written != withdraw) {
            out.mutable_cancel_queued_turn()->set_turn_id(*scope.turn_id());
        } else {
            return;
        }
        if (stream->Write(out)) {
            control->cancel_written.store(static_cast<int>(out.payload_case()),
                                          std::memory_order_release);
        }
    };

    v1::ServerEvent event;
    bool lost_end = false;
    while (stream->Read(&event)) {
        const bool half_closed = control->half_closed.load();
        const bool own = scope.Observe(event);
        retarget_cancel();
        if (!half_closed) follow_cancel();
        if (half_closed || !own) continue;
        if (scope.in_own_turn() && event.has_permission_request()) {
            // RunTurn's rule, for the run's own turn only: no one here can
            // answer, so deny rather than wedge the worker. Another client's
            // prompt is that client's.
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(event.permission_request().request_id());
            response->set_decision(v1::PERMISSION_DECISION_DENY);
            send(answer);
        }
        if (scope.in_own_turn() && event.has_plugin_prompt()) {
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_plugin_prompt_response();
            response->set_request_id(event.plugin_prompt().request_id());
            response->set_outcome(v1::PROMPT_OUTCOME_UNAVAILABLE);
            send(answer);
        }
        bool done = !on_event(event) || scope.finished();
        lost_end = lost_end || scope.ended_in_gap();
        if (!done && !awaited.empty() && event.has_command_result() &&
            event.command_result().request_id() == awaited) {
            if (event.command_result().status() == v1::COMMAND_STATUS_OK) {
                send_next();
                // Cancelled before the turn went out: nothing of the run's
                // is left to wait for.
                done = unsent;
            } else {
                done = true;   // refused: the turn is not sent
            }
        }
        // Cancelled: the run ends with its turn (the cancelled turn's end),
        // not at the settle a detached task's result would bring.
        if (cancelled() && scope.started() && !scope.in_own_turn()) done = true;
        if (done) {
            std::lock_guard<std::mutex> lock(control->mu);
            if (!control->half_closed) stream->WritesDone();
            control->half_closed = true;
        }
    }
    {
        std::lock_guard<std::mutex> lock(control->mu);
        if (!control->half_closed) stream->WritesDone();
        control->half_closed = true;
        control->stream = nullptr;
    }
    const grpc::Status status = stream->Finish();
    // The stream itself ended fine, but what it carried of the run did not:
    // reported, not passed off as the turn's outcome.
    if (status.ok() && lost_end) return LostEndStatus();
    return status;
}

// ---------------------------------------------------------------------------
// Stream (persistent per-session bidi + reader/writer threads).
// Lifecycle is deliberately two-phase: Open()/Attach() create the session and queue
// the naming event but DO NOT start threads; Resume() launches them only after the
// owning AppState has registered the tab. This prevents a dispatched event from ever
// racing an entry that does not exist yet (which would otherwise need-lock on an
// uninitialised TabEntry).
// ---------------------------------------------------------------------------

SessionClient::Stream::Stream(std::shared_ptr<grpc::Channel> ch, EventCallback cb)
    : channel_(std::move(ch)),
      stub_(std::make_unique<ServiceStub>(channel_)),
      event_cb_(std::move(cb)) {}

SessionClient::Stream::~Stream() { Close(); }

std::optional<std::string> SessionClient::Stream::Open(const CreateOptions& opts) {
    grpc::ClientContext context;
    // Bounded like every other unary call here: the TUI calls Open on its
    // RPC worker (ConnectSlot), and a hung server must not hold that worker
    // -- and every request queued behind it -- past this.
    context.set_deadline(In(kCreateDeadline));
    v1::CreateSessionRequest request;
    if (!opts.resume_session_id.empty()) {
        // RESUME of a stored session: the stored row governs name and
        // project_root, and the server REJECTS a resume carrying either --
        // so the id goes out in their place. Mirrors the headless --resume
        // path; the TUI's picker resume rides the same branch. Skipping this
        // step and only naming the bidi was the "picked a past session, then
        // typing did nothing" bug: OpenSession resolves its id against the
        // LIVE registry only, answered NOT_FOUND, and the dead stream
        // swallowed every prompt.
        request.set_session_id(opts.resume_session_id);
    } else {
        request.set_project_root(opts.project_root);
        request.set_name(opts.name);
    }
    // Sent either way: on a resume, a named preset replaces the stored one --
    // the way back into a session whose stored preset was deleted.
    request.set_agent_preset(opts.agent_preset);
    request.set_run_mode(opts.run_mode);
    // Sent either way -- see CreateOptions::model/signals. A /model choice
    // staged on a sessionless tab rides these; dropping them here silently
    // discarded the staged selection. Applies on resume too, mirroring
    // CreateOptions::model's documented contract and SessionClient::CreateSession's
    // unconditional send.
    request.set_model(opts.model);
    for (const auto& selector : opts.signals) {
        request.add_signals(selector);
    }
    request.set_max_steps(opts.max_steps);
    request.mutable_plugin_options()->insert(opts.plugin_options.begin(),
                                             opts.plugin_options.end());
    request.set_remembered_selection(opts.remembered_selection);
    FillSessionManagement(request, opts);

    v1::CreateSessionResponse response;
    SetStatus(stub_->rpc.CreateSession(&context, request, &response));
    if (!status().ok()) {
        return std::nullopt;
    }
    session_id_ = response.session().session_id();
    created_ = response.session();

    // Name the stream with an Attach{} payload (see EnqueueNamingEvent):
    // server attaches the bidi to this session without firing a turn/command.
    // Sent FIRST (FIFO queue) before any user turn, so attach is complete even
    // if the app queues its first payload fast.
    EnqueueNamingEvent();
    OpenBidi();   // create the bidi (lazy); threads start later
    return session_id_;
}

std::optional<std::string> SessionClient::Stream::Attach(const std::string& sid,
                                                         AttachMode mode) {
    session_id_ = sid;
    // Same side-effect-free naming for attach/resume, carrying the mode (and
    // marking the stream a watcher with it, under the queue's lock).
    EnqueueNamingEvent(mode);
    OpenBidi();
    return session_id_;
}

namespace {

// Whether an event takes part in the session (and so promotes a watching
// stream): everything but an Attach and a detach.
bool IsWrite(const v1::ClientEvent& event) {
    if (event.has_attach()) return false;
    if (event.has_end_session()) return event.end_session().mode() == v1::EndSession::TERMINATE;
    return true;
}

v1::ClientEvent Promotion(const std::string& session_id) {
    v1::ClientEvent promote;
    promote.set_session_id(session_id);
    promote.mutable_attach()->set_mode(v1::Attach::DRIVER);
    return promote;
}

}  // namespace

void SessionClient::Stream::Resume() {
    std::lock_guard<std::mutex> lk(launch_mtx_);
    // Idle -> Running at most once: covers a second Resume() call (the
    // existing rule) AND a Resume() racing a Close()/Detach() that already
    // closed this stream before it ever started (see launch_mtx_'s comment
    // in the header) -- in the latter case the threads below must never
    // launch at all.
    if (launch_state_ != LaunchState::kIdle) return;
    launch_state_ = LaunchState::kRunning;
    ever_resumed_ = true;
    // Launched INSIDE the lock: the thread constructors return immediately
    // (nothing in them can block on launch_mtx_), so this can't deadlock --
    // and it closes the narrower race where Close()/Detach() could otherwise
    // observe kRunning before writer_/reader_ are actually assigned.
    //
    // A launch can fail (std::system_error under thread exhaustion). Each
    // thread's exit flag is then latched for the one that never ran, so
    // nothing waits on it: the reader waits out the writer before its
    // Finish, and Close/Detach wait on both. The call is cancelled, so a
    // reader already running sees its Read() end, and Send() refuses.
    const auto abandon = [this](bool reader_running) {
        {
            std::lock_guard lk(qmtx_);
            closing_ = true;
            writer_exited_ = true;
            launch_abandoned_ = true;
            if (!reader_running) reader_exited_ = true;
        }
        context_.TryCancel();
        send_cv_.notify_all();
        writer_cv_.notify_all();
        reader_cv_.notify_all();
    };
    try {
        LaunchReaderThread();
    } catch (const std::system_error&) {
        abandon(/*reader_running=*/false);
        throw;
    }
    try {
        LaunchWriterThread();
    } catch (const std::system_error&) {
        abandon(/*reader_running=*/true);
        throw;
    }
}

void SessionClient::Stream::Promote() {
    {
        std::lock_guard lk(qmtx_);
        if (closing_.load() || !observing_.load(std::memory_order_acquire)) return;
        // A stalled stream stays watching: its first write promotes it, or
        // is refused, as any write there is.
        if (send_queue_.size() + 1 > kStreamSendQueueCap) return;
        send_queue_.push_back(Promotion(session_id_));
        observing_.store(false, std::memory_order_release);
    }
    send_cv_.notify_one();
}

void SessionClient::Stream::SetOnClosed(std::function<void(const grpc::Status&)> cb) {
    on_closed_ = std::move(cb);   // set before Resume(); the reader thread reads it once
}

bool SessionClient::Stream::Send(const v1::ClientEvent& event) {
    // closing_ is re-checked UNDER qmtx_: Close() sets it under the same lock,
    // so an event can no longer slip into the queue after the writer has
    // already observed an empty queue and exited (the lost-event race).
    {
        std::lock_guard lk(qmtx_);
        if (closing_.load()) return false;
        // A watching stream's first write: the promotion goes out ahead of
        // it, on the same stream, so the server takes the write from a
        // driver. Under qmtx_ with the push: two racing writes promote once.
        // The cap counts both entries.
        const bool promote = IsWrite(event) && observing_.load(std::memory_order_acquire);
        if (send_queue_.size() + (promote ? 2 : 1) > kStreamSendQueueCap) {
            return false;   // stalled stream: refuse
        }
        if (promote) {
            send_queue_.push_back(Promotion(session_id_));
            observing_.store(false, std::memory_order_release);
        }
        send_queue_.push_back(event);
    }
    send_cv_.notify_one();
    return true;
}

void SessionClient::Stream::Close() {
    {
        std::lock_guard<std::mutex> lk(launch_mtx_);
        if (launch_state_ == LaunchState::kClosed) return;   // idempotent latch
        launch_state_ = LaunchState::kClosed;   // a racing Resume() now sees this and no-ops
    }
    {
        std::lock_guard lk(qmtx_);
        closing_ = true;                    // under qmtx_: see Send()
    }
    send_cv_.notify_all();                  // wake writer so it can exit

    // Cancel BEFORE the joins. A writer blocked in Write() (server stopped
    // reading) or a reader blocked in Read() (wedged connection) would hang
    // these joins forever -- and Close() runs on the UI thread from
    // CloseTab/quit. Cancel costs queued-but-unsent events, which is
    // consistent with Close's destructiveness: the session is being torn down
    // regardless.
    context_.TryCancel();

    if (writer_.joinable()) writer_.join();
    // Reader keeps reading until the server finishes (it will, once our
    // half-close or the cancel arrives). Read-to-EOF first -- the headless client's
    // hard-won lesson: Finish() before the reader drains deadlocks both sides.
    // The reader thread itself Finish()es the call when Read() returns false.
    if (reader_.joinable()) {
        JoinReaderOrDetachSelf();
    } else if (bidi_) {
        // Threads never started (Open/Attach failed, or an abandoned
        // duplicate): nothing can race us; reap the call directly.
        SetStatus(bidi_->Finish());
    }
}

void SessionClient::Stream::JoinReaderOrDetachSelf() {
    if (!reader_.joinable()) return;
    if (reader_.get_id() == std::this_thread::get_id()) {
        // We ARE the reader thread: ~Stream is running here because the
        // on_closed_ callback dropped the last Stream reference. Joining
        // the current thread throws (and ~Stream would then std::terminate
        // on the still-joinable member it destroys), so detach instead.
        // Safe ONLY in this configuration -- the reader lambda's tail after
        // on_closed_ is empty (the self-join invariant on Close() in the
        // header), so this thread touches no member again before it
        // finishes -- and the detach keeps ~Stream's destruction of the
        // std::thread member legal. Nothing waits for that tail, but no
        // caller reaches here today: AppState's on_closed holds no last
        // reference (every stream goes to the closer, or is closed on the UI
        // or RPC thread), so no detached reader runs into the client's exit.
        reader_.detach();
    } else {
        reader_.join();
    }
}

void SessionClient::Stream::Detach(EndSessionMode mode) {
    bool was_running;
    {
        std::lock_guard<std::mutex> lk(launch_mtx_);
        if (launch_state_ == LaunchState::kClosed) return;   // idempotent latch, shared with Close()
        was_running = (launch_state_ == LaunchState::kRunning);
        launch_state_ = LaunchState::kClosed;   // a racing Resume() now sees this and no-ops
    }

    if (!was_running) {
        // Resume() never ran, and per launch_state_ (kClosed now) never
        // will: there is no writer thread to flush the graceful EndSession
        // below, and the naming event this stream's Open()/Attach() queued
        // is still sitting unsent in send_queue_ -- the server is still
        // waiting to read it. The graceful path deliberately skips an
        // up-front cancel (see below); that assumption only holds once a
        // writer thread exists to actually deliver the EndSession. Cancel
        // and reap directly instead -- the same "abandoned before ever
        // attaching" handling AttachTab's duplicate-registration race
        // already uses (see AppState::AttachTab). closing_ latches first, as
        // on every other way a stream ends: Send() must refuse on a stream
        // that will never send, not queue into it and report success.
        {
            std::lock_guard lk(qmtx_);
            closing_ = true;
        }
        context_.TryCancel();
        if (bidi_) SetStatus(bidi_->Finish());
        // The cancelled call never named the session, and the server reads
        // that as no request at all: "close anyway" would leave the session
        // running. TERMINATE goes out on a fresh call, as for a TERMINATE the
        // graceful path below could not prove delivered.
        if (mode == EndSessionMode::kTerminate && !session_id_.empty()) TerminateOnFreshCall();
        return;
    }

    // The promotion a watcher's TERMINATE rode on can be refused (the
    // instance it watched ended, a resume reopening it), and the TERMINATE
    // with it: unproven, so said again on a fresh call, which drives.
    bool promoted_to_end = false;
    v1::ClientEvent end_session;
    end_session.set_session_id(session_id_);
    end_session.mutable_end_session()->set_mode(mode == EndSessionMode::kTerminate
                                                    ? v1::EndSession::TERMINATE
                                                    : v1::EndSession::DETACH);
    {
        std::lock_guard lk(qmtx_);
        // Queued before closing_ flips, under the same lock Send() checks --
        // so this is never refused the way a Send() after Close() would be,
        // and the writer sees (and flushes) it before it observes closing_.
        // A watcher ending the session promotes first (Send's rule).
        if (IsWrite(end_session) && observing_.load(std::memory_order_acquire)) {
            send_queue_.push_back(Promotion(session_id_));
            observing_.store(false, std::memory_order_release);
            promoted_to_end = true;
        }
        send_queue_.push_back(std::move(end_session));
        closing_ = true;
    }
    send_cv_.notify_all();

    // No TryCancel up front: see the header. The writer flushes the
    // EndSession (and anything queued ahead of it) and calls WritesDone() on
    // its own; the server reads the mode, unsubscribes this stream (and
    // TERMINATEs the session, for TERMINATE), and returns -- ending the RPC
    // without needing to be cancelled.
    //
    // BOUNDED join, though: a server wedged mid-turn leaves the writer
    // blocked in a flow-control-stalled Write() where no amount of waiting
    // helps, and Detach runs at quit -- a plain join hung the whole client.
    // Past the bound the cancel IS issued (teardown; a cancelled status is
    // acceptable there, and any unsent tail is lost the same way Close()
    // would lose it). writer_exited_ -- latched under qmtx_ just before the
    // writer's final WritesDone -- is the timed wait's predicate; the
    // join() below only reaps an already-finishing thread.
    bool cancelled = false;
    if (writer_.joinable()) {
        // After the cancel (inside WaitForExit, past the bound) a blocked
        // Write() returns false, the writer breaks out, and the flag lands;
        // no further timeout is needed (a second one could only paper over
        // a genuine gRPC bug worth surfacing as a hang).
        cancelled = !WaitForExit(writer_cv_, writer_exited_);
        writer_.join();
    }
    if (reader_.joinable()) {
        // Bounded exactly like the writer's wait above, and for the same
        // reason Detach() runs at quit -- but the writer finishing (fast:
        // WritesDone() needs no reply) says nothing about whether the
        // SERVER is still alive. A server that stopped responding but never
        // closed the socket leaves the reader blocked in Read() forever;
        // the graceful path above deliberately skips an up-front cancel,
        // and without this bound that left quit hanging regardless of the
        // writer's own bound already firing. reader_exited_ -- latched
        // under qmtx_ right after the reader's own Finish() -- is the timed
        // wait's predicate.
        cancelled = !WaitForExit(reader_cv_, reader_exited_) || cancelled;
        JoinReaderOrDetachSelf();
    } else if (bidi_) {
        SetStatus(bidi_->Finish());
    }

    // A cancel can drop the queued EndSession unsent, a write error ahead of
    // it leaves it in the queue (the writer still half-closes cleanly, so
    // the call can finish OK), and a transport failure ends the call before
    // it arrives -- and the server reads a bare drop as DETACH. For TERMINATE
    // that silently downgrades "close anyway" into a session left running
    // headless. Only an EndSession written AND an OK finish prove the server
    // acted on the mode; anything else says it again on a fresh call.
    bool written = false;
    {
        std::lock_guard lk(qmtx_);
        written = end_session_written_;
    }
    if (mode == EndSessionMode::kTerminate &&
        (cancelled || !written || !status().ok() || promoted_to_end)) {
        TerminateOnFreshCall();
    }
}

bool SessionClient::Stream::WaitForExit(std::condition_variable& cv, bool& exited_flag) {
    const auto deadline = std::chrono::steady_clock::now() + kDetachJoinTimeout;
    std::unique_lock lk(qmtx_);
    if (!cv.wait_until(lk, deadline, [&exited_flag] { return exited_flag; })) {
        context_.TryCancel();
        cv.wait(lk, [&exited_flag] { return exited_flag; });
        return false;
    }
    return true;
}

void SessionClient::Stream::TerminateOnFreshCall() {
    // The server honours EndSession as a stream's FIRST event (OpenSession
    // checks it before dispatching anything), so a one-message stream is a
    // complete "terminate this session" request in the existing protocol.
    // Bounded: this runs on the closing path, and a server that wedged the
    // first call may well wedge this one.
    grpc::ClientContext context;
    context.set_deadline(In(kTerminateRetryDeadline));
    auto call = stub_->rpc.OpenSession(&context);
    v1::ClientEvent end_session;
    end_session.set_session_id(session_id_);
    end_session.mutable_end_session()->set_mode(v1::EndSession::TERMINATE);
    if (call->Write(end_session)) call->WritesDone();
    // Read to end before Finish (see the reader thread): the server sends
    // this stream the session's SessionEnded on its way out.
    v1::ServerEvent discarded;
    while (call->Read(&discarded)) {
    }
    const grpc::Status status = call->Finish();
    // NOT_FOUND: the first EndSession did land after all, or the session was
    // already gone -- either way nothing is left running.
    if (!status.ok() && status.error_code() != grpc::StatusCode::NOT_FOUND) {
        common::DefaultLogger().warn("session {}: terminate could not be delivered ({}); the "
                                     "session may still be running on the server",
                                     session_id_, status.error_message());
    }
}

void SessionClient::Stream::Cancel() {
    context_.TryCancel();
}

grpc::Status SessionClient::Stream::status() const {
    std::lock_guard lk(status_mtx_);
    return status_;
}

void SessionClient::Stream::SetStatus(const grpc::Status& status) {
    std::lock_guard lk(status_mtx_);
    status_ = status;
}

void SessionClient::Stream::EnqueueNamingEvent(AttachMode mode) {
    // The naming event MUST carry the empty Attach{} payload, not just the
    // id: a payload-less ClientEvent falls through the server's Dispatch to
    // its PAYLOAD_NOT_SET case, which logs "client event with no payload" on
    // every ordinary TUI open. Attach{} is the documented mechanism for
    // naming a stream without submitting work (session_service.proto), and
    // Dispatch's kAttach case is a deliberate no-op for an already-attached
    // stream -- idempotent, zero cost.
    v1::ClientEvent ev;
    ev.set_session_id(session_id_);
    if (mode == AttachMode::kObserver) {
        ev.mutable_attach()->set_mode(v1::Attach::OBSERVER);
    } else {
        ev.mutable_attach();
    }
    std::unique_lock lk(qmtx_);
    if (mode == AttachMode::kObserver) observing_.store(true, std::memory_order_release);
    send_queue_.push_back(ev);
}

void SessionClient::Stream::OpenBidi() {
    // context_ is a member (not a local): gRPC requires it to outlive the call,
    // and this call outlives OpenBidi() by design -- Read()/Write() happen from
    // the reader/writer threads long after this function returns.
    //
    // Returns void, deliberately: OpenSession() only constructs the call
    // (gRPC connects lazily), so there is no status to check here -- a
    // connection failure surfaces later, as the reader's Finish() status, not
    // as a false "open succeeded". The first draft returned an unconditional
    // OK and the callers' !ok() checks were dead.
    bidi_ = stub_->rpc.OpenSession(&context_);   // concrete type: grpc::ClientReaderWriter<Client,Server>
}

void SessionClient::Stream::LaunchReaderThread() {
    reader_ = std::thread([this] {
        v1::ServerEvent event;
        while (bidi_ && bidi_->Read(&event)) {
            received_any_.store(true, std::memory_order_release);
            if (event_cb_) {
                // Contained, not propagated: this delivers into AppState's
                // DispatchToSlot (which may itself Send()), and an uncaught
                // throw here escapes the thread function -- std::terminate,
                // taking the whole client down (a std::thread constructor's
                // std::system_error under thread pressure, reachable from
                // AttachTab->Resume, is the concrete example, but any
                // throwing path in the dispatch chain works).
                try {
                    event_cb_(event);
                } catch (const std::exception& error) {
                    common::DefaultLogger().warn(
                        "session {}: event callback threw: {}", session_id_, error.what());
                } catch (...) {
                    common::DefaultLogger().warn(
                        "session {}: event callback threw a non-standard exception",
                        session_id_);
                }
            }
        }
        // Read() returned false: the server closed its send side -- because the
        // session terminated, because our own half-close or Close()'s cancel
        // led it to finish, or because the TRANSPORT FAILED (server died).
        // This thread drained the call, so it owns Finish() -- whose status is
        // the only way a transport death is distinguishable from a clean close.
        // The stream is over either way -- closing_ is latched FIRST: a Send()
        // accepted by a dead stream used to be dropped by the writer's failed
        // Write() with no error ever surfaced (the "picked a stored session,
        // then typing did nothing" bug), and Send() refuses from here on. The
        // writer is then waited out before the Finish: it may be inside a
        // Write() (or its closing WritesDone), and Finish() racing either is
        // not an operation the call allows. Bounded like Detach's waits (a
        // stalled Write() is cancelled past it).
        {
            std::lock_guard lk(qmtx_);
            closing_.store(true, std::memory_order_release);
        }
        send_cv_.notify_all();   // wake the writer onto the latch
        WaitForExit(writer_cv_, writer_exited_);
        if (bidi_) SetStatus(bidi_->Finish());
        bool abandoned = false;
        {
            std::lock_guard lk(qmtx_);
            reader_exited_ = true;   // Detach()'s bounded reader join predicate
            abandoned = launch_abandoned_;
        }
        reader_cv_.notify_all();   // wake Detach()'s bounded wait, not its timeout
        // The status is captured BEFORE the callback, and the callback moved
        // out of the Stream: its last act can release the last shared_ptr
        // holding this Stream, and ~Stream (running right here, inside it)
        // must neither race the read nor destroy the function it is running.
        // A throw is contained -- the contract forbids one, but escaping a
        // thread function is std::terminate for the whole client.
        if (on_closed_ && !abandoned) {
            const grpc::Status final_status = status();
            const auto on_closed = std::move(on_closed_);
            try {
                on_closed(final_status);
            } catch (const std::exception& error) {
                common::DefaultLogger().warn("stream on-closed callback threw: {}", error.what());
            } catch (...) {
                common::DefaultLogger().warn("stream on-closed callback threw");
            }
        }
    });
}

void SessionClient::Stream::LaunchWriterThread() {
    writer_ = std::thread([this] {
        while (true) {
            v1::ClientEvent ev;
            bool enqueued = false;
            {
                std::unique_lock lk(qmtx_);
                // No poll timer: every enqueue (Send) and every closing_ flip
                // (Close, Detach, the reader's exit latch) happens under qmtx_
                // and is followed by a notify, so a plain wait cannot miss
                // one. The old 50 ms wait_for woke every idle stream's writer
                // 20 times a second for nothing.
                send_cv_.wait(lk, [this] { return closing_.load() || !send_queue_.empty(); });
                if (send_queue_.empty()) break;   // closing_, with the queue drained
                ev = std::move(send_queue_.front());
                send_queue_.pop_front();
                enqueued = true;
            }
            if (!enqueued) continue;   // wakeup with no event — re-check closing_ next loop

            // Blocks freely here (writer thread), but never on the reader: gRPC permits one
            // concurrent Read + one Write per bidi. A blocked Write() means the server stopped
            // reading — a protocol bug worth surfacing loudly (see ARCHITECTURE.md Concurrency).
            // An unnamed stream (Resume() without Open()/Attach()) has no
            // call: what was queued fails as a write would.
            if (!bidi_ || !bidi_->Write(ev)) {
                // Write error -- let Close() drain/Finish safely. Nothing will
                // be written again, so Send() must refuse from here on rather
                // than accept events into a queue nobody drains until the
                // reader (which may never see the failure) latches it.
                std::lock_guard lk(qmtx_);
                closing_ = true;
                break;
            }
            if (ev.has_end_session()) {
                std::lock_guard lk(qmtx_);
                end_session_written_ = true;
            }
        }
        // Half-close our send side now that we have stopped writing. The reader continues
        // consuming the server's final output until Read()==false, then Finish().
        if (bidi_) bidi_->WritesDone();
        // Latch the exit for Detach()'s bounded join (see there): the wait
        // predicate needs a signal under qmtx_, since a thread blocked in
        // Write() gives a plain join() no timeout handle. Latched AFTER the
        // WritesDone -- once the flag is set, Detach may proceed to destroy
        // the stream, so nothing may touch `this` below it.
        {
            std::lock_guard lk(qmtx_);
            writer_exited_ = true;
        }
        writer_cv_.notify_all();
    });
}

}  // namespace minimal::client
