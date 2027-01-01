#include "minimal/rpc/session_service.hpp"

#include "minimal/rpc/catalog_watch.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <thread>
#include <utility>

#include "minimal/agent/mention_resolver.hpp"
#include "minimal/agent/signal_router.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/commands/command_dispatcher.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/config/permission_codec.hpp"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/rpc/event_translator.hpp"
#include "minimal/rpc/proto_convert.hpp"
#include "minimal/rpc/stream_attachment.hpp"
#include "minimal/session/history_policy.hpp"

#include "minimal/plugins/plugin_rpc.hpp"
#include "minimal/rpc/policy.hpp"
#include "minimal/session/history_policy.hpp"

namespace minimal::rpc {
namespace {

// kDefaultPageSize is the floor under both paged RPCs when settings.json leaves
// scrollback_page_size unset, which is its default.

// CEILING on a client-supplied page size, and it is load-bearing rather than
// tidy. `limit` arrives as a wire int32 with a floor and nothing above it, and
// SessionDatabase binds `limit + 1` to reserve the has-more probe: INT32_MAX is
// signed-overflow UB, and in practice binds a NEGATIVE limit, which SQLite reads
// as no limit at all. One GetMessages{limit: 2147483647} then loads an entire
// transcript -- every row, every JSON decode, every proto copy, in one response
// -- which is precisely the O(n) blowup the keyset paging exists to prevent.
// ListSessions' proto comment already documented a bound it did not have.
// (session::kMaxHistoryPageSize.)

// Clamped, never rejected: a client asking for more than we will serve is not
// making an error, and paging is the caller's answer either way. `has_more`
// already tells it there is another page.
int ClampPageSize(int requested, int fallback) {
    if (requested <= 0) requested = fallback;
    return std::min(requested, session::kMaxHistoryPageSize);
}

// The fallback when no registry was wired (tests, or a service built before
// plugin load completes). Stateless and const, so one shared instance is safe.
const agent::MentionResolver& DefaultMentionResolver() {
    static const agent::PrefixMentionResolver resolver;
    return resolver;
}

// The store's outcome class for a wire filter value; nullopt for
// UNSPECIFIED or a value this server does not know.
std::optional<session::OutcomeClass> OutcomeClassOf(int value) {
    switch (value) {
        case v1::SESSION_OUTCOME_NONE: return session::OutcomeClass::kNone;
        case v1::SESSION_OUTCOME_DONE: return session::OutcomeClass::kDone;
        case v1::SESSION_OUTCOME_FAILED: return session::OutcomeClass::kFailed;
        case v1::SESSION_OUTCOME_CUT_OFF: return session::OutcomeClass::kCutOff;
        default: return std::nullopt;
    }
}

// Session only knows its transport as an agent::SessionTransport; the
// subscriber and pending-request operations belong to the concrete rpc type this
// layer built for it (FinishSessionWiring). The checked narrowing lives in one
// place, StreamAttachment::TransportOf.
EventTranslator& Transport(agent::Session& session) {
    return StreamAttachment::TransportOf(session);
}

// Whether an EndSession stops the session: true for TERMINATE, false for
// DETACH, nullopt for anything else. The mode is REQUIRED and closed, never
// defaulted: a `!= DETACH` test sent MODE_UNSPECIFIED (a proto3 zero-value
// slip) and any value a newer client knows and this server does not into
// TERMINATE, stopping the session and destroying its in-flight turn. A bare
// stream drop already detaches; the one destructive outcome must be spelled.
std::optional<bool> TerminatesSession(const v1::EndSession& end) {
    switch (end.mode()) {
        case v1::EndSession::TERMINATE: return true;
        case v1::EndSession::DETACH: return false;
        default: return std::nullopt;
    }
}

grpc::Status EndSessionModeRefused() {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                        "end_session.mode must be TERMINATE or DETACH; refusing to guess the "
                        "destructive default");
}

}  // namespace

SessionServiceImpl::SessionServiceImpl(agent::SessionRegistry& sessions,
                                       session::SessionDatabase& db,
                                       config::SettingsConfig settings,
                                       common::Logger& logger,
                                       const plugins::HostRegistries& registries, Options options)
    : sessions_(sessions),
      db_(db),
      reader_(db),
      settings_(std::move(settings)),
      permission_advisors_(registries.permission_advisors),
      logger_(logger) {
    commands_ = registries.commands;
    mention_resolvers_ = registries.mention_resolvers;
    services_ = registries.services;
    project_commands_ = options.project_commands;
    presets_ = options.presets;
    signal_router_ = options.signal_router;
    refresh_discovery_in_background_ = std::move(options.refresh_discovery_in_background);
    pending_tasks_ = options.pending_tasks;
    catalog_watch_ = options.catalog_watch;
    launch_context_.emplace(agent::LaunchContext{sessions_, db_, settings_, logger_,
                                                 permission_advisors_, signal_router_,
                                                 registries.round_gates});
}


std::size_t SessionServiceImpl::attached_clients() const {
    return attached_.load(std::memory_order_acquire);
}

CallGate::Admission SessionServiceImpl::Admit() { return gate_.Admit(); }

v1::PresenceEvent SessionServiceImpl::PresenceNow() const {
    v1::PresenceEvent event;
    if (pending_tasks_ != nullptr) {
        for (const auto& task : pending_tasks_->Snapshot()) {
            if (task.kind == lifetime::PendingTaskKind::kModelMetadata) {
                event.add_model_metadata_fetches(task.name);
            }
        }
    }
    if (catalog_watch_ != nullptr) event.set_model_catalog_generation(catalog_watch_->generation());
    return event;
}

// Client presence (see PresenceRequest in the proto): the call IS the hold.
// Counted in flight by its admission and as an attached client for as long
// as it is open; the first event confirms the hold to the client, which
// waits for it before trusting the server to stay, and each later one says
// the server-wide state it carries changed. Ends when the client goes away
// -- noticed within kPresenceCancelPoll, the sync API's only disconnect
// signal being IsCancelled() -- or the gate closes (the server is stopping).
// The state is read at the same poll: a fetch shorter than it may never be
// shown, which is what an indicator for it should do anyway.
grpc::Status SessionServiceImpl::Presence(grpc::ServerContext* context,
                                          const v1::PresenceRequest*,
                                          grpc::ServerWriter<v1::PresenceEvent>* writer) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    const AttachedClientSlot presence_slot(this);
    v1::PresenceEvent sent = PresenceNow();
    if (!writer->Write(sent)) return grpc::Status::OK;  // already gone
    while (!context->IsCancelled() && !gate_.WaitClosed(kPresenceCancelPoll)) {
        v1::PresenceEvent now = PresenceNow();
        const auto& was = sent.model_metadata_fetches();
        const auto& is = now.model_metadata_fetches();
        if (now.model_catalog_generation() == sent.model_catalog_generation() &&
            std::equal(is.begin(), is.end(), was.begin(), was.end())) {
            continue;
        }
        if (!writer->Write(now)) break;  // the client is gone
        sent = std::move(now);
    }
    return grpc::Status::OK;
}

// Build identity (see ServerInfo in the proto).
grpc::Status SessionServiceImpl::GetServerInfo(grpc::ServerContext*,
                                               const v1::GetServerInfoRequest*,
                                               v1::ServerInfo* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    response->set_version(common::Version());
    response->set_abi_tag(common::AbiTag());
    response->set_pid(static_cast<std::int64_t>(::getpid()));
    return grpc::Status::OK;
}

int SessionServiceImpl::ScrollbackPageSize() const {
    const auto configured = static_cast<int>(settings_.sessions.scrollback_page_size);
    return configured > 0 ? configured : kDefaultPageSize;
}

int SessionServiceImpl::ListPageSize(int requested) const {
    return ClampPageSize(requested, ScrollbackPageSize());
}

namespace {

grpc::Status ToStatus(const agent::LaunchError& error) {
    using Code = agent::LaunchError::Code;
    switch (error.code()) {
        case Code::kInvalidArgument:
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, error.what());
        case Code::kFailedPrecondition:
            return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, error.what());
        case Code::kNotFound: return grpc::Status(grpc::StatusCode::NOT_FOUND, error.what());
        case Code::kAlreadyExists:
            return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, error.what());
        case Code::kInternal: return grpc::Status(grpc::StatusCode::INTERNAL, error.what());
    }
    return grpc::Status(grpc::StatusCode::INTERNAL, error.what());
}

}  // namespace

// An exception leaving an RPC handler is UB, so every throw below the launch
// functions is mapped here; LaunchError already carries the status it means.
grpc::Status SessionServiceImpl::CreateSession(grpc::ServerContext*,
                                               const v1::CreateSessionRequest* request,
                                               v1::CreateSessionResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    agent::LaunchRequest launch;
    launch.session_id = request->session_id();
    launch.name = request->name();
    launch.agent_preset = request->agent_preset();
    launch.project_root = request->project_root();
    launch.run_mode = FromProto(request->run_mode());
    launch.model = request->model();
    launch.signals.assign(request->signals().begin(), request->signals().end());
    launch.max_steps = request->max_steps();
    launch.plugin_options.insert(request->plugin_options().begin(),
                                 request->plugin_options().end());
    launch.origin = request->origin() == v1::SESSION_ORIGIN_HEADLESS ? "headless" : "interactive";
    launch.launched_by_session_id = request->launched_by_session_id();
    launch.retention_class = request->retention_class();
    launch.group = request->group();
    // A remembered selection is a preference: when it no longer resolves, the
    // session starts without it -- the model dropped first, then the agent
    // (keeping the model, then not) -- rather than leaving the user with a tab
    // that cannot start. A stale agent must not cost a model that still
    // resolves. A failed attempt rolls its row back (Create), so retrying
    // leaves no residue.
    std::vector<agent::LaunchRequest> attempts{launch};
    if (request->remembered_selection() && launch.session_id.empty()) {
        const auto attempt = [&](bool keep_agent, bool keep_model) {
            attempts.push_back(launch);
            if (!keep_agent) attempts.back().agent_preset.clear();
            if (!keep_model) attempts.back().model.clear();
        };
        const bool has_model = !launch.model.empty();
        const bool has_agent = !launch.agent_preset.empty();
        if (has_model) attempt(/*keep_agent=*/true, /*keep_model=*/false);
        if (has_agent && has_model) attempt(/*keep_agent=*/false, /*keep_model=*/true);
        if (has_agent) attempt(/*keep_agent=*/false, /*keep_model=*/false);
    }
    for (std::size_t i = 0; i < attempts.size(); ++i) {
        std::optional<session::SessionSummary> launched;
        try {
            launched = agent::Launch(*launch_context_, attempts[i]);
        } catch (const agent::LaunchError& error) {
            // Only a refusal of the selection itself (a malformed or unknown
            // preset or model is invalid, an unusable one a precondition): a
            // store failure, or another request check (max_steps, the
            // project root, a group), retried would start a session on
            // defaults instead -- or fail the same way again.
            const bool refusal = error.of_selection() &&
                                 (error.code() == agent::LaunchError::Code::kInvalidArgument ||
                                  error.code() == agent::LaunchError::Code::kFailedPrecondition);
            if (!refusal || i + 1 == attempts.size()) return ToStatus(error);
            continue;
        } catch (const std::exception& error) {
            return grpc::Status(grpc::StatusCode::INTERNAL, error.what());
        }
        // Outside the retried block: the session is live now, and a second
        // attempt would launch another one.
        try {
            *response->mutable_session() = Describe(*launched);
            if (i > 0) {
                logger_.warn("CreateSession: the remembered selection (agent '{}', model '{}') "
                             "did not resolve; started with agent '{}' and {}",
                             launch.agent_preset, launch.model, response->session().agent_preset(),
                             response->session().model().empty()
                                 ? std::string("the default model")
                                 : "model '" + response->session().model() + "'");
            }
            return grpc::Status::OK;
        } catch (const std::exception& error) {
            return grpc::Status(grpc::StatusCode::INTERNAL, error.what());
        }
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::ForkSession(grpc::ServerContext*,
                                             const v1::ForkSessionRequest* request,
                                             v1::ForkSessionResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    agent::ForkRequest fork;
    fork.source_session_id = request->source_session_id();
    fork.name = request->name();
    fork.instruction = request->instruction();
    fork.model = request->model();
    fork.agent_preset = request->agent_preset();
    fork.run_mode = FromProto(request->run_mode());
    try {
        *response->mutable_session() = Describe(agent::Fork(*launch_context_, fork));
    } catch (const agent::LaunchError& error) {
        return ToStatus(error);
    } catch (const std::exception& error) {
        return grpc::Status(grpc::StatusCode::INTERNAL, error.what());
    }
    return grpc::Status::OK;
}

void SessionServiceImpl::PublishPromptResolved(agent::Session& session,
                                               const std::string& request_id) {
    v1::ServerEvent event;
    event.set_session_id(session.info().session_id);
    event.mutable_prompt_resolved()->set_request_id(request_id);
    Transport(session).queue().Publish(std::move(event));
}

void SessionServiceImpl::ResolvePrompt(agent::Session& session, const std::string& request_id,
                                       PendingAnswer answer) {
    // Only the call that actually took the slot broadcasts: a duplicate or a
    // late answer must not dismiss modals twice, and an unknown id is dropped.
    // Published inside Resolve, under the lock prompt replay holds: a stream
    // attaching now gets the prompt before its dismissal, never after.
    Transport(session).pending().Resolve(request_id, std::move(answer),
                                         [&] { PublishPromptResolved(session, request_id); });
}

void SessionServiceImpl::Dispatch(const v1::ClientEvent& event, agent::Session& session,
                                  agent::TurnSender sender) {
    switch (event.payload_case()) {
        case v1::ClientEvent::kChatTurn: {
            // Queues and returns. Running the turn here would block the reader,
            // which is the deadlock this whole topology exists to avoid. The
            // raw ref strings ride as-is: splitting and resolution happen at
            // pop, so a malformed or unknown name fails the TURN with a named
            // error rather than being dropped reader-side.
            agent::QueuedTurn turn;
            turn.text = event.chat_turn().text();
            turn.model = event.chat_turn().model();
            turn.agent_preset = event.chat_turn().agent_preset();
            turn.request_id = event.chat_turn().request_id();
            turn.own_turn = event.chat_turn().own_turn();
            turn.sender = sender;
            session.SubmitTurnWithOverrides(std::move(turn));
            return;
        }

        case v1::ClientEvent::kPermissionResponse: {
            // Carried across as the typed variant, still unparsed: parsing
            // belongs on the worker, which can afford to fail, not on the
            // reader, which must not stall. The payload case IS the type --
            // the variant makes a wrong-kind answer structurally unreadable
            // at the waiter rather than merely failing to parse there.
            const auto& permission_response = event.permission_response();
            const auto& request_id = permission_response.request_id();
            PermissionAnswer answer;
            answer.decision = FromProto(permission_response.decision());
            answer.granted_keys.assign(permission_response.granted_keys().begin(),
                                       permission_response.granted_keys().end());
            answer.deny_message = permission_response.deny_message();
            answer.stop_turn = permission_response.stop_turn();
            ResolvePrompt(session, request_id, std::move(answer));
            return;
        }

        case v1::ClientEvent::kConfirmationResponse: {
            ResolvePrompt(session, event.confirmation_response().request_id(),
                          ConfirmationAnswer{event.confirmation_response().chosen_option()});
            return;
        }

        case v1::ClientEvent::kPluginPromptResponse: {
            // Same shape as the confirmation case: the payload case IS the
            // type, Resolve is a no-op for an id with no live slot, and the
            // resolved broadcast dismisses the modal on every OTHER attached
            // client. The answer rides unparsed -- parsing is the waiter's
            // (WirePluginPromptBroker), validation the asking tool's.
            const auto& response = event.plugin_prompt_response();
            const auto& request_id = response.request_id();
            PluginPromptAnswer answer;
            switch (response.outcome()) {
                case v1::PROMPT_OUTCOME_ANSWERED:
                    answer.outcome = tools::PromptOutcome::Answered;
                    break;
                case v1::PROMPT_OUTCOME_DISMISSED:
                    answer.outcome = tools::PromptOutcome::Dismissed;
                    break;
                default:   // UNAVAILABLE, UNSPECIFIED, or a value this build does not know
                    answer.outcome = tools::PromptOutcome::Unavailable;
                    break;
            }
            answer.answer_json = response.answer_json();
            ResolvePrompt(session, request_id, std::move(answer));
            return;
        }

        case v1::ClientEvent::kCancel:
            // A cancel naming its turn acts on that turn alone (the session
            // decides, against its pop): one sent as its turn ended must not
            // reach the next, which on a shared session is another client's.
            // include_queued takes this stream's queued turns alone, either
            // way: another client's queued behind it are that client's.
            if (event.cancel().has_turn_id()) {
                session.CancelTurn(event.cancel().turn_id(), event.cancel().include_queued(),
                                   sender);
                return;
            }
            // include_queued: the interrupt takes this stream's queued
            // messages with it (submitted mid-turn and not yet started or
            // steered in). Each dropped turn announces itself; the in-flight
            // turn unwinds as cancelled either way. Withdrawn BEFORE the
            // cancel: the unwinding worker would otherwise pop the next queued
            // turn, or flush a steered message into the history, in between.
            if (event.cancel().include_queued()) session.CancelAllQueuedTurns(sender);
            session.Cancel();
            return;

        case v1::ClientEvent::kCancelQueuedTurn:
            session.CancelQueuedTurn(event.cancel_queued_turn().turn_id());
            return;

        case v1::ClientEvent::kAttach:
            // Nothing to dispatch: naming the stream on its first event IS the
            // attach. This payload exists so a client can honour its attach
            // obligation toward an owned run without submitting a turn to
            // a session that will never run one.
            return;

        case v1::ClientEvent::kCommand:
            // In flight from here until its CommandResult publishes: every
            // path below answers it, refusals included (a resync snapshot
            // lists what is still owed).
            Transport(session).in_flight().Accepted(event.command().request_id());
            DispatchCommand(event.command(), session, sender);
            return;

        case v1::ClientEvent::kRewind: {
            // Queued for the worker like a mutating command: the rewind runs
            // at a turn boundary and refuses itself on the wire if the target
            // is not a rewoundable position. Nothing here blocks.
            //
            // The oneof is carried across explicitly: an UNSET action must
            // reach the session as "neither", not as the proto3 default that
            // `target_seq()` returns -- which would silently read as a rewind
            // to seq 0.
            agent::QueuedRewind queued;
            if (event.rewind().has_target_seq()) {
                queued.target_seq = event.rewind().target_seq();
            } else if (event.rewind().redo()) {
                queued.redo = true;
            } else if (event.rewind().step()) {
                queued.step = true;
            }
            session.SubmitRewind(queued);
            return;
        }

        case v1::ClientEvent::kSetAgentPreset: {
            // Queued for the worker like a mutating command (a preset swap
            // must not land mid-turn); the worker answers the request_id.
            Transport(session).in_flight().Accepted(event.set_agent_preset().request_id());
            agent::QueuedSelection selection;
            selection.request_id = event.set_agent_preset().request_id();
            selection.target = agent::QueuedSelection::Target::kAgentPreset;
            selection.value = event.set_agent_preset().name();
            session.SubmitSelection(std::move(selection));
            return;
        }

        case v1::ClientEvent::kSetModel: {
            Transport(session).in_flight().Accepted(event.set_model().request_id());
            agent::QueuedSelection selection;
            selection.request_id = event.set_model().request_id();
            selection.target = agent::QueuedSelection::Target::kModel;
            selection.value = event.set_model().model();
            session.SubmitSelection(std::move(selection));
            return;
        }

        case v1::ClientEvent::kSetRunMode: {
            // Applied on the READER, like kSetPaused: the executor's run mode
            // is a single atomic enum read lock-free by every tool dispatch,
            // so an immediate flip is safe -- and a mid-turn press takes
            // effect at the very next gated tool call of the running turn,
            // instead of at the turn boundary a queued work item would wait
            // for. UNSPECIFIED carries no mode -- ignored with a warning
            // rather than silently flipping the session to the enum's
            // default. False (terminated session) needs no wire answer: the
            // stream is ending anyway.
            const auto mode = FromProto(event.set_run_mode().run_mode());
            if (!mode.has_value()) {
                logger_.warn("session {}: set_run_mode with no mode; ignored",
                             session.info().session_id);
                return;
            }
            session.SetRunMode(*mode);
            return;
        }

        case v1::ClientEvent::kSetPaused:
            // THE reader-thread control event, like Cancel: pause must be
            // able to land MID-TURN, and a mutating command would queue for
            // the worker and only apply at a turn boundary -- which is
            // precisely the delay pause exists to avoid. Session::SetPaused
            // flips an atomic, publishes metadata, and notifies the worker;
            // nothing here blocks.
            session.SetPaused(event.set_paused().paused());
            return;

        case v1::ClientEvent::kBackgroundTools:
            // Reader thread, like Cancel: the request must reach a tool call
            // that is running now, and the worker is the thread parked in it.
            // Session::BackgroundTools bumps a token generation; nothing
            // here blocks.
            session.BackgroundTools();
            return;

        case v1::ClientEvent::kEndSession:
            // Never reached: OpenSession's read loop intercepts has_end_session()
            // before calling Dispatch, for both the first event and every
            // subsequent one, because ending the stream is a decision only
            // that loop can unwind around. Kept as an explicit case (rather
            // than falling to no case at all) so the switch stays exhaustive
            // and a future call site cannot reintroduce the silent-no-op bug
            // this once was.
            logger_.warn("session {}: end_session reached Dispatch (should be unreachable)",
                        session.info().session_id);
            return;

        case v1::ClientEvent::PAYLOAD_NOT_SET:
            logger_.warn("session {}: client event with no payload", session.info().session_id);
            return;

        default:
            // An UNKNOWN future payload case (a NEWER client against this
            // binary). The old exhaustive-but-closed switch let it fall
            // through silently -- backwards versus the unset case, which
            // warns: a warning on "nothing sent" but silence on "something
            // we cannot understand" is exactly wrong for wire evolution.
            // Warn-and-ignore keeps the server alive with an older schema;
            // the client should upgrade.
            logger_.warn("session {}: client event with unknown payload case {} (newer client?)",
                         session.info().session_id,
                         static_cast<int>(event.payload_case()));
            return;
    }
}

void SessionServiceImpl::DispatchCommand(const v1::CommandInvocation& invocation,
                                          agent::Session& session, agent::TurnSender sender) {
    agent::QueuedCommand queued;
    queued.sender = sender;
    queued.request_id = invocation.request_id();
    queued.name = invocation.name();
    queued.args = FromProto(invocation.args());

    // The project half of the catalog, from the CACHE: For() fingerprints the
    // project's command files and, after an edit, rebuilds through plugin
    // hooks -- filesystem I/O this reader thread must not do. With nothing
    // cached for this root yet (or a build holding the cache), the command is
    // not classified here at all: it queues for the worker, whose dispatch
    // resolves the catalog fresh and answers everything -- unknown, refused,
    // or run -- in this stream's order. The pool warms the cache meanwhile,
    // so later commands classify here again. (A name the cache does not know
    // is answered "unknown" at once; a command file added since the cache was
    // built is seen on the next refresh, which ListCommands also drives.)
    std::shared_ptr<const commands::CommandRegistry> project_holder;
    if (project_commands_ != nullptr) {
        const std::filesystem::path& root = session.info().project_root;
        project_holder = project_commands_->Cached(root);
        if (project_holder == nullptr) {
            // Captures the source, never `this`: the source outlives the
            // service (main declares it first). Keyed by root, not session,
            // so a warm never takes a slot of the session's command share; a
            // refused one (pool full) just leaves the next command to warm.
            const commands::ProjectCommandSource* source = project_commands_;
            (void)command_executor_.TryPost([source, root] { (void)source->For(root); },
                                            "project-commands:" + root.string());
            // A fencing command is known without the project half: queued
            // plainly, /compact or /reload would wait out the whole turn
            // instead of landing at its next tool-call return.
            const commands::ReplaceableSnapshot replaceable =
                commands_ != nullptr ? commands_->Snapshot() : commands::ReplaceableSnapshot{};
            const commands::Command* global =
                commands_ != nullptr
                    ? commands::FindEffective(*commands_, replaceable, nullptr, queued.name)
                    : nullptr;
            if (global != nullptr && !global->RunsBesideTurnFor(queued.args) &&
                global->FencesTurn()) {
                session.SubmitFenced(std::move(queued),
                                     dynamic_cast<const commands::LLMCommand*>(global) != nullptr);
                return;
            }
            session.SubmitCommand(std::move(queued));
            return;
        }
    }
    RouteCommand(std::move(queued), session, std::move(project_holder));
}

void SessionServiceImpl::RouteCommand(
    agent::QueuedCommand queued, agent::Session& session,
    std::shared_ptr<const commands::CommandRegistry> project_holder) {
    // THE DISPATCH SPLIT (ARCHITECTURE.md, "/-command system"). A command that
    // runs beside a turn touches nothing of it, so it answers while one is in
    // flight -- but on a SHORT-LIVED TASK, never inline here: this is the
    // reader thread, and a command that blocked it would deadlock the very
    // stream its answer has to travel back down.
    //
    // Everything else queues for the worker, which pops only between turns. That
    // is what keeps a mutation from landing between a tool_use and its
    // tool_result -- a hard 400 on both wire formats.
    // FindEffective, not a bare commands_->Find: a command that exists ONLY
    // in this session's project registry must not read as "unknown" here and
    // then run fine through Session::ExecuteCommand's own Dispatch call --
    // both must agree, or the unknown-command refusal below fires before the
    // command ever gets a chance to run.
    const commands::CommandRegistry* project_registry = project_holder.get();
    // The replaceable sets as they are now -- a pointer copy, no I/O, never a
    // wait on a rescan -- held while `command` is read below.
    const commands::ReplaceableSnapshot replaceable =
        commands_ != nullptr ? commands_->Snapshot() : commands::ReplaceableSnapshot{};
    const commands::Command* command =
        commands_ != nullptr
            ? commands::FindEffective(*commands_, replaceable, project_registry, queued.name)
            : nullptr;
    // No child guard: only a person sends commands, and a person's command
    // in a child's tab runs as in any session. One queued behind the child's
    // task runs when the task ends; one the session ends before is answered
    // (Session::AnswerUnrunWork).
    //
    // RunsBesideTurnFor, not RunsBesideTurn: the invocation decides where it runs (a
    // bare /model opens a picker now, not after the turn). Never for a confirming
    // command, whatever it answers: it would park a bounded pool slot on a human.
    if (command != nullptr && command->RunsBesideTurnFor(queued.args) &&
        !command->RequiresConfirmation()) {
        // On the bounded command pool, not a detached thread: a detached task
        // per command made a flood of beside-turn commands an unbounded pile of
        // never-joined threads and left a shutdown window where a still-running
        // one held shared_ptrs into registries being destroyed. The pool is
        // joined in this service's destructor, before those registries die.
        auto shared = sessions_.Find(session.info().session_id);
        if (shared != nullptr) {
            // Keyed by session: one session's hung commands cannot occupy
            // every pool thread. A command still running at the deadline is
            // answered with a timeout error (its thread is replaced; see
            // CommandExecutor).
            if (command_executor_.TryPost(
                    [shared, queued] { shared->RunCommandNow(queued); },
                    session.info().session_id,
                    [shared, queued] {
                        shared->RejectCommand(queued,
                                              "the command did not finish in time; it may still "
                                              "complete in the background");
                    })) {
                return;
            }
            // Saturated (pool, this session's share, or stuck threads): the
            // caller holds a request_id a client waits on, so refusal must
            // still produce an answer.
            shared->RejectCommand(queued, "the command pool is saturated; retry shortly");
            return;
        }
        // The registry already erased this session_id -- SessionRegistry::
        // Terminate() erases the map entry before Session::Terminate() finishes
        // tearing the session down, so `session` (this call's own reference)
        // can still be a live, valid object here even though the lookup just
        // failed. Reject immediately rather than falling through into the
        // busy/unknown-command checks below, which have nothing useful to say
        // about a session that is no longer registered.
        session.RejectCommand(queued, "session is no longer registered");
        return;
    }

    // A FENCING command (/compact, /reload: Command::FencesTurn) PAUSES THE
    // TURN mid-turn rather than queueing behind it or being refused. Plain
    // queueing would run /compact minutes later against a context that had
    // moved on; refusing made the user pause, wait and resume by hand.
    // SubmitFenced does exactly that sequence -- the turn stops at its next
    // tool-call return, the command runs at that boundary, the pause it
    // raised is lifted so the turn continues -- and, for an LLMCommand
    // (/compact), refuses a second one while the first is still pending.
    //
    // Only a fencing command: a mutating HarnessCommand (`/agent`, `/model`)
    // queues for the next boundary with the turn left running -- that is
    // what the shared work queue is for.
    if (command != nullptr && command->FencesTurn()) {
        session.SubmitFenced(std::move(queued),
                             dynamic_cast<const commands::LLMCommand*>(command) != nullptr);
        return;
    }
    // An unknown command is answered now too. Queueing it to be told "unknown
    // command" after a minutes-long turn is a worse answer than the same answer
    // immediately, and nothing about the reply depends on the worker.
    //
    // Only when a registry EXISTS to be unknown to: with commands_ unset the
    // right answer is the session's "the /-command subsystem is not available",
    // which is a different fact and belongs where it already lives.
    if (commands_ != nullptr && command == nullptr) {
        session.RejectCommand(queued, commands::UnknownCommandMessage(queued.name));
        return;
    }

    session.SubmitCommand(std::move(queued));
}

namespace {

// The mode the stream's first event names: an Attach{OBSERVER} watches, and
// everything else -- an Attach with no mode (every client before modes), or
// a stream named by a turn or a command -- drives.
StreamAttachment::Mode FirstEventMode(const v1::ClientEvent& first) {
    return first.has_attach() && first.attach().mode() == v1::Attach::OBSERVER
               ? StreamAttachment::Mode::kObserver
               : StreamAttachment::Mode::kDriver;
}

// What an observer's refused write was, for the refusal's wording.
const char* WriteKind(const v1::ClientEvent& event) {
    switch (event.payload_case()) {
        case v1::ClientEvent::kChatTurn: return "a message";
        case v1::ClientEvent::kCommand: return "a command";
        case v1::ClientEvent::kPermissionResponse:
        case v1::ClientEvent::kConfirmationResponse:
        case v1::ClientEvent::kPluginPromptResponse: return "a prompt answer";
        case v1::ClientEvent::kCancel:
        case v1::ClientEvent::kCancelQueuedTurn: return "a cancel";
        case v1::ClientEvent::kEndSession: return "an end of the session";
        default: return "a change to the session";
    }
}

}  // namespace

// THE STREAM'S BINDING: the session instance it serves and its attachment to
// it. Fixed for a driver. An observer's moves when a resume elsewhere
// releases the session it watches and opens it again (FollowResume), and its
// mode changes when it is promoted -- so the reader and the writer read both
// through this, under its lock.
struct SessionServiceImpl::StreamBinding {
    std::mutex mu;
    std::shared_ptr<agent::Session> session;
    std::shared_ptr<StreamAttachment> attachment;
    // The handler is unwinding: an observer's writer waiting for a resumed
    // instance stops waiting, and binds nothing more.
    std::atomic<bool> closing{false};
    // This stream's own answers (an observer's refusals) its attachment could
    // not take: it ended, and the writer is between instances. The writer
    // hands them on -- to the instance it follows, or ahead of the end.
    // Bounded (a client writing on through the wait loses the excess), and
    // closed once the writer took the last of them: nothing after reaches
    // the client.
    std::vector<v1::ServerEvent> pending;
    bool drained = false;
    // A promotion was refused on the ended instance, and the stream was told
    // to open the session again: the end stands, and FollowResume binds no
    // resumed instance that would contradict it, nor waits for one. Set
    // under `mu`, with the refusal queued in the same section; read bare by
    // the wait.
    std::atomic<bool> promotion_refused{false};

    std::pair<std::shared_ptr<agent::Session>, std::shared_ptr<StreamAttachment>> Current() {
        std::lock_guard<std::mutex> lock(mu);
        return {session, attachment};
    }
    // Targets this stream alone, whichever instance it is bound to now.
    void PublishToStream(v1::ServerEvent event) {
        std::lock_guard<std::mutex> lock(mu);
        PublishToStreamLocked(std::move(event));
    }
    // `mu` held.
    void PublishToStreamLocked(v1::ServerEvent event) {
        if (attachment != nullptr && attachment->PublishTo(event)) return;
        if (drained || pending.size() >= kObserverPendingMax) return;
        pending.push_back(std::move(event));
    }
    // `last`: the writer is ending the stream with these.
    std::vector<v1::ServerEvent> TakePending(bool last = false) {
        std::lock_guard<std::mutex> lock(mu);
        drained = drained || last;
        return std::exchange(pending, {});
    }
};

void SessionServiceImpl::RefuseObserverWrite(const v1::ClientEvent& event, StreamBinding& binding,
                                             const std::string& session_id) {
    const std::string message =
        std::string("this stream is watching session ") + session_id + " (an observer): " +
        WriteKind(event) + " was not sent; attach as a driver to take part";
    v1::ServerEvent refusal;
    refusal.set_session_id(session_id);
    // A command's or a core switch's sender waits on its request_id:
    // answered, not left to wait for a result that will never come.
    const std::string* answered = nullptr;
    if (event.has_command()) answered = &event.command().request_id();
    if (event.has_set_agent_preset()) answered = &event.set_agent_preset().request_id();
    if (event.has_set_model()) answered = &event.set_model().request_id();
    if (answered != nullptr) {
        auto* result = refusal.mutable_command_result();
        result->set_request_id(*answered);
        result->set_status(v1::COMMAND_STATUS_ERROR);
        result->set_message(message);
        result->set_display(v1::COMMAND_DISPLAY_STATUS);
    } else {
        auto* error = refusal.mutable_error();
        error->set_category(v1::LLM_ERROR_CATEGORY_UNSPECIFIED);
        error->set_message(message);
        if (event.has_chat_turn()) error->set_request_id(event.chat_turn().request_id());
    }
    binding.PublishToStream(std::move(refusal));
}

bool SessionServiceImpl::FollowResume(StreamBinding& binding, const std::string& session_id) {
    const auto previous = binding.Current();
    // Waited for WITHOUT the binding's lock: the reader (a promotion, a
    // refusal) is never held up by a resume's construction.
    auto successor = sessions_.AwaitReopened(
        session_id, previous.first.get(), kObserverFollowWait, kObserverFollowPoll, [&binding] {
            return binding.closing.load(std::memory_order_acquire) ||
                   binding.promotion_refused.load(std::memory_order_acquire);
        });
    if (successor == nullptr) return false;
    std::shared_ptr<StreamAttachment> next;
    try {
        next = std::make_shared<StreamAttachment>(*successor, StreamAttachment::Mode::kObserver,
                                                  "resumed");
    } catch (const std::exception& e) {
        logger_.warn("session {}: an observer could not follow its resume: {}", session_id,
                     e.what());
        return false;
    }
    // Ended again before the subscription: it came back closed and empty,
    // and would never deliver that end. (One ending after it delivers its
    // SessionEndedEvent, which the writer follows again.) Terminate flips
    // terminated() before it closes the broadcaster.
    if (successor->terminated()) {
        next->Detach();
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(binding.mu);
        // Promoted meanwhile, or its promotion failed on the ended instance
        // and was refused, or unwinding: the end stands.
        if (binding.closing.load(std::memory_order_acquire) || binding.attachment != previous.second ||
            !binding.attachment->observer() ||
            binding.promotion_refused.load(std::memory_order_acquire)) {
            next->Detach();
            return false;
        }
        binding.session = successor;
        binding.attachment = next;
    }
    previous.second->Detach();
    // What a fresh attach gets: the metadata first, then any prompt the
    // resumed worker is already parked on (for display) -- and the answers
    // owed to this stream from the wait.
    EmitSessionMetadata(*successor, next->handle());
    next->ReplayOpenPrompts();
    for (auto& owed : binding.TakePending()) binding.PublishToStream(std::move(owed));
    logger_.info("session {}: an observer's stream followed it onto its resumed instance",
                 session_id);
    return true;
}

grpc::Status SessionServiceImpl::OpenSession(
    grpc::ServerContext* context,
    grpc::ServerReaderWriter<v1::ServerEvent, v1::ClientEvent>* stream) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    // OpenSession carries no request message: the stream is named by the
    // session_id on its first ClientEvent (deliberately redundant on every
    // message rather than bound once via metadata). So attach happens on the
    // first read, and the initial-attach guard covers the window until then.
    v1::ClientEvent first;
    if (!stream->Read(&first)) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "stream closed before naming a session");
    }

    StreamBinding binding;
    binding.session = sessions_.Find(first.session_id());
    if (binding.session == nullptr) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "unknown session_id '" + first.session_id() + "'");
    }
    const std::string& session_id = first.session_id();
    // Who this stream's turns are, for a cancel's queue flush (Dispatch).
    const agent::TurnSender sender = last_stream_.fetch_add(1, std::memory_order_relaxed) + 1;

    // THE COUNT LEADS THE CLAIM. attached_ used to be incremented only AFTER
    // the attach succeeded, which opened a window between the two: this stream
    // was provably attached but not yet counted, so another stream's
    // ReleaseClientSlot could fetch_sub from 1 to 0 -- zeroing the attached
    // count, the idle-exit reaper's input, while a client was attached.
    // Counted here via RAII (and released on every exit
    // path below, including the unwind paths): the count is accurate from the
    // moment the stream is committed to serving this session, and no throw
    // between here and `finish` can leak it anymore. An observer counts too:
    // a client watching keeps the server up like any other.
    const AttachedClientSlot client_slot(this);

    // S5: this stream SUBSCRIBES. N streams may attach to one session; the
    // broadcaster owns the fan-out (one drop-oldest queue per stream, backlog
    // seeding for the first subscriber, a resync notice for a later one), so
    // there is no single-consumer claim to race for and no ALREADY_EXISTS to
    // refuse with. The old refusal existed because one queue had one consumer.
    // NotifyAttached is this layer's obligation in exchange for owning
    // Subscribe/Unsubscribe directly: it keeps ever_attached()/
    // has_subscribers() (the reaper's initial-attach guard and detached-idle
    // rule) accurate now that Session itself cannot see subscriber_count().
    //
    // The stream's attachment to the session: Subscribe + NotifyAttached on
    // construction, Unsubscribe + NotifyDetached on Detach()/destruction, paired
    // by the object's lifetime (see StreamAttachment). Constructed inside the try
    // below because Subscribe() allocates a queue and can throw; the binding's
    // attachment stays empty until both halves succeeded, so finish() never
    // fires a NotifyDetached without its NotifyAttached -- the pairing that
    // keeps has_subscribers() and the detached-idle reaper accurate.

    // The one and only Write() caller for this stream. It drains THIS stream's
    // subscriber queue, not a shared one, so concurrent streams never split
    // each other's events.
    std::thread writer;
    bool terminate_requested = false;
    auto finish = [&](bool terminate, grpc::Status status) -> grpc::Status {
        // Order is the whole point, and it DIFFERS by outcome:
        //  * TERMINATE: Terminate broadcasts SessionEndedEvent to every
        //    subscriber and closes every queue drain-first -- so a client
        //    that explicitly asked to terminate (and is still reading) SEES
        //    the terminal event before its stream ends. The writer drains
        //    and unwinds from Pop; the join below cannot hang.
        //  * DETACH (and every bare drop): only THIS stream's queue closes,
        //    which is what unwinds a writer parked in Pop.
        //
        // Why no TryCancel before the join despite the wedge risk: a writer
        // can sit in a flow-control-blocked Write to a client that stopped
        // reading, and sync gRPC's Write has no deadline -- only
        // context->TryCancel() unblocks it, and TryCancel REPLACES whatever
        // status this handler returns with CANCELLED on the wire. That would
        // turn every graceful bare-drop close (client half-closes, then
        // waits on Finish for OK) into an error, breaking the ordinary
        // client. The wedge therefore stays a known trade: it requires a
        // connected-but-deaf client, and the queue close above unwinds the
        // writer in every well-behaved case.
        binding.closing.store(true, std::memory_order_release);
        const auto [session, attachment] = binding.Current();
        if (terminate) sessions_.Terminate(session->info().session_id);
        if (attachment) attachment->Detach();
        if (writer.joinable()) writer.join();
        // An observer's writer may have bound a resumed instance just before
        // it saw `closing`: that attachment is let go too.
        if (const auto last = binding.Current().second; last && last != attachment) last->Detach();
        // The attached_ slot is released by client_slot's destructor, after
        // this lambda returns -- the decrement still precedes the RPC
        // handler's return.
        return status;
    };
    // An exception unwinding THIS stream (EmitSessionMetadata, Dispatch, a throw in
    // a handler) used to terminate the session outright -- for every other client
    // attached to it too. Terminate only when this stream is the session's only
    // subscriber (nobody else is affected); otherwise just drop this stream. A
    // stream whose attach itself threw never subscribed: it is nobody's sole
    // stream, and the session may be serving others (or holding detached work)
    // that its failure has no business ending. An observer is never the
    // session's to end.
    const auto sole_stream = [&binding] {
        // The pair, not the attachment alone: its session (whose transport
        // the count reads) stays alive with it.
        const auto current = binding.Current();
        return current.second && !current.second->observer() &&
               current.second->SubscriberCount() <= 1;
    };
    try {
        {
            auto attachment =
                std::make_shared<StreamAttachment>(*binding.session, FirstEventMode(first));
            std::lock_guard<std::mutex> lock(binding.mu);
            binding.attachment = std::move(attachment);
        }
        agent::Session& session = *binding.session;
        StreamAttachment& attachment = *binding.attachment;

        // A session the reaper or another stream is already tearing down must
        // not be served: its broadcaster is closed, so the subscription above
        // came back closed and empty, and the client would hold a stream that
        // never delivers an event nor an error. Checked AFTER subscribing, not
        // before: a Terminate landing between a check and the Subscribe left
        // exactly that stream. Terminate flips terminated() before it closes
        // the broadcaster, so a closed subscription always reads true here; a
        // Terminate after this check finds the subscription open and delivers
        // SessionEnded through it.
        if (session.terminated()) {
            return finish(/*terminate=*/false,
                          grpc::Status(grpc::StatusCode::NOT_FOUND,
                                       "session '" + session_id + "' is already terminated"));
        }

        // Before anything the client's first event produces: a freshly
        // attached tab has everything its status bar renders from its first
        // turn. Not necessarily first on the stream: whatever Subscribe
        // seeded it with (a resync notice, the backlog kept while nobody
        // listened -- a child's turn so far, the question it parked on) and
        // whatever the session published since come ahead of it. The client
        // does not wait on it to name a question's asker
        // (AppState::UnitPrompts). Targeted at THIS subscriber -- the other
        // streams attached already have their metadata. This is the RPC
        // thread: PublishTo never blocks.
        EmitSessionMetadata(session, attachment.handle());

        // A prompt the worker is still parked on may have been published before
        // this stream existed (the earlier client crashed or detached): replay
        // it so SOMEONE can answer. Before the writer starts, so a duplicate of
        // what the subscriber's backlog already holds is detected, not raced.
        // An observer gets it too, for display: its answer is refused.
        attachment.ReplayOpenPrompts();

        writer = std::thread([this, context, stream, &binding, &session_id] {
            // Nothing may leave the thread (std::terminate): a throw (the
            // follow's metadata or replay, an allocation) ends the stream --
            // cancelled, so the client sees it end and opens it again rather
            // than wait on a stream nothing writes to.
            try {
                while (true) {
                    const auto attachment_now = binding.Current().second;
                    std::optional<v1::ServerEvent> ended;
                    while (auto event = attachment_now->Pop()) {
                        // An observer's session ended: held back while a
                        // resume elsewhere may be reopening it
                        // (ReleaseForResume closes a finished run nobody
                        // drives) -- the stream then follows the session
                        // instead of ending with it.
                        if (event->has_session_ended() && attachment_now->observer()) {
                            ended = std::move(event);
                            break;
                        }
                        if (!stream->Write(*event)) return;  // client went away
                    }
                    if (!ended) return;
                    if (!FollowResume(binding, session_id)) {
                        // What the stream was owed while it waited, then the end.
                        for (const auto& owed : binding.TakePending(/*last=*/true)) {
                            if (!stream->Write(owed)) return;
                        }
                        stream->Write(*ended);
                        return;
                    }
                }
            } catch (const std::exception& e) {
                logger_.warn("session {}: a stream's writer stopped: {}", session_id, e.what());
                context->TryCancel();
            } catch (...) {
                logger_.warn("session {}: a stream's writer stopped", session_id);
                context->TryCancel();
            }
        });

        // has_end_session() must be checked on `first` too: session_id and
        // end_session are both fields on the same ClientEvent, so a client is
        // free to name the session and ask to end it in one message. Routing
        // that into Dispatch() would silently no-op it (no kEndSession case
        // there -- the decision belongs here, where the read loop can unwind
        // around it) and this stream would then sit reading for a session it
        // already asked to leave.
        //
        // Returns false once the stream is done reading: an EndSession, or a
        // refusal that ends the RPC (`refused`).
        std::optional<grpc::Status> refused;
        const auto handle = [&](const v1::ClientEvent& event) -> bool {
            const auto [current, current_attachment] = binding.Current();
            if (event.has_attach()) {
                // The mode is the stream's own: DRIVER promotes an observer
                // in place (its first input), OBSERVER never demotes a
                // driver, and no mode changes nothing.
                const auto mode = event.attach().mode();
                if (mode == v1::Attach::DRIVER && current_attachment->observer()) {
                    v1::ServerEvent error;
                    error.set_session_id(session_id);
                    error.mutable_error()->set_message(
                        "session " + session_id +
                        " is no longer running here (it ended, or a resume is reopening "
                        "it); open it again");
                    // The refusal is recorded and queued in the promotion's
                    // own section: a follow between them would land "open it
                    // again" on a stream watching the resumed instance, and
                    // an end taking what is owed between them would drop it.
                    std::lock_guard<std::mutex> lock(binding.mu);
                    if (!binding.attachment->Promote()) {
                        binding.promotion_refused.store(true, std::memory_order_release);
                        binding.PublishToStreamLocked(std::move(error));
                    }
                } else if (mode == v1::Attach::OBSERVER && !current_attachment->observer()) {
                    v1::ServerEvent error;
                    error.set_session_id(session_id);
                    error.mutable_error()->set_message(
                        "a driver's stream cannot become an observer; open another stream to "
                        "watch");
                    binding.PublishToStream(std::move(error));
                }
                return true;
            }
            if (event.has_end_session()) {
                // Handled HERE, not in Dispatch: the decision ends THIS
                // stream's read loop, and only the handler knows how to
                // unwind around it. TERMINATE stops the session; DETACH is
                // the graceful form of a drop.
                const auto terminate = TerminatesSession(event.end_session());
                if (!terminate) {
                    refused = EndSessionModeRefused();
                    return false;
                }
                if (*terminate && current_attachment->observer()) {
                    // Ending the session is a driver's to do; an observer
                    // leaving is a detach.
                    RefuseObserverWrite(event, binding, session_id);
                    return true;
                }
                terminate_requested = *terminate;
                return false;
            }
            if (current_attachment->observer()) {
                RefuseObserverWrite(event, binding, session_id);
                return true;
            }
            Dispatch(event, *current, sender);
            return true;
        };

        if (handle(first)) {
            v1::ClientEvent event;
            while (stream->Read(&event)) {
                // The stream is bound to the session `first` named. A later
                // event naming a DIFFERENT session is a client routing bug;
                // the field is redundant by design ("self-describing
                // messages"), so it is tolerated -- but never silently, or a
                // misrouted event would be undiagnosable.
                if (!event.session_id().empty() && event.session_id() != session_id &&
                    !event.has_end_session()) {
                    logger_.warn("session {}: stream received an event naming session '{}'; "
                                 "routing bug on the client",
                                 session_id, event.session_id());
                }
                if (!handle(event)) break;
            }
        }
        if (refused) return finish(/*terminate=*/false, *refused);
    } catch (const std::exception& e) {
        // Unwinding without restoring the attach count would leak it, and the
        // refcounted server would then never believe it has zero clients. The
        // Dispatch branches are non-throwing by contract; this guard exists so
        // that contract can be violated without bricking shutdown.
        logger_.warn("session {}: OpenSession failed: {}", session_id, e.what());
        return finish(/*terminate=*/sole_stream(),
                      grpc::Status(grpc::StatusCode::INTERNAL, e.what()));
    } catch (...) {
        // The SAME containment for an exception of an unknown flavor: the
        // contract above was guarded only against std::exception, so anything
        // else would have unwound past the refcount restore and bricked
        // shutdown outright.
        logger_.warn("session {}: OpenSession failed (unknown exception)", session_id);
        return finish(/*terminate=*/sole_stream(),
                      grpc::Status(grpc::StatusCode::INTERNAL, "unknown exception"));
    }

    // S5 LIFETIME: a bare stream drop DETACHES -- a crashed terminal must not
    // destroy in-flight work, which is the whole feature. The session stays
    // live with zero subscribers: its turn keeps going, output lands in the
    // SQLite transcript, and the idle reaper collects it only after it has
    // been fully quiescent for sessions.detached_idle_ttl_seconds. The
    // never-attached guard is untouched: a stream that never named a session
    // never reaches this path, and a session nobody ever attaches to still
    // dies on the guard. Exceptions still terminate (conservative).
    return finish(/*terminate=*/terminate_requested, grpc::Status::OK);
}

void SessionServiceImpl::ReleaseClientSlot() {
    // ONE decrement of attached_, used by EVERY exit of OpenSession: the
    // idle-exit reaper (ServerHousekeeping) reads attached_clients(), and an
    // exit path that skipped the decrement kept a server alive forever.
    attached_.fetch_sub(1, std::memory_order_acq_rel);
}

grpc::Status SessionServiceImpl::GetMessages(grpc::ServerContext*,
                                             const v1::GetMessagesRequest* request,
                                             v1::GetMessagesResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    if (request->session_id().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "session_id is required");
    }
    // Existence is checked separately because an unknown session and a session
    // with no messages both page as empty, and the client needs to tell them
    // apart -- one is a bug, the other is a brand-new tab. Guarded like every
    // sibling: a store fault (locked database, I/O error) must not leave the
    // handler via an exception (UB).
    bool exists = false;
    bool pruned = false;
    try {
        // The row, not just its presence: a run record pages as empty BECAUSE
        // it was pruned, and the client says so instead of showing nothing.
        const auto row = db_.GetSession(request->session_id());
        exists = row.has_value();
        pruned = row && row->pruned_at_unix_ms.has_value();
    } catch (const std::exception& e) {
        logger_.warn("GetMessages({}): existence check failed: {}", request->session_id(),
                     e.what());
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    }
    if (!exists) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "no such session: " + request->session_id());
    }

    const int limit = ClampPageSize(request->limit(), ScrollbackPageSize());
    if (request->has_after_seq() && request->has_before_seq()) {
        // The two cursors page in opposite directions; honoring both has no
        // coherent meaning, so name the misuse instead of silently picking
        // one -- whatever the session is.
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "after_seq and before_seq are mutually exclusive");
    }
    if (pruned) {
        response->set_pruned(true);
        return grpc::Status::OK;
    }

    try {
        // has_before_seq()/has_after_seq(), not value tests: the wire fields
        // are optional precisely so "page from the newest" and "page before
        // seq 0" stay distinguishable.
        if (request->has_after_seq()) {
            // Delta fetch: only the rows the client does not hold, ascending.
            const auto page =
                reader_.GetMessagesAfter(request->session_id(), request->after_seq(), limit);
            for (const auto& stored : page.messages) {
                *response->add_messages() = ToProto(stored);
            }
            for (const auto& record : page.compactions) {
                *response->add_compactions() = ToProto(record);
            }
            // Note the flipped meaning vs. the before_seq path: more NEWER
            // rows remain (the page was full), not older pages -- see the
            // proto comment.
            response->set_has_more(page.has_more);
            return grpc::Status::OK;
        }
        const std::optional<std::int64_t> cursor =
            request->has_before_seq() ? std::optional<std::int64_t>(request->before_seq())
                                      : std::nullopt;
        const auto page = reader_.GetMessages(request->session_id(), cursor, limit);
        for (const auto& stored : page.messages) {
            *response->add_messages() = ToProto(stored);
        }
        for (const auto& record : page.compactions) {
            *response->add_compactions() = ToProto(record);
        }
        response->set_has_more(page.has_more);
    } catch (const std::exception& e) {
        // The codec is strict on decode by design: an undecodable row means
        // corruption or a database written by a newer binary. Surfacing it as
        // INTERNAL keeps that visible instead of returning a short page that
        // looks like the end of the transcript.
        logger_.warn("GetMessages({}): {}", request->session_id(), e.what());
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::GetSession(grpc::ServerContext*,
                                            const v1::GetSessionRequest* request,
                                            v1::SessionSummary* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();
    if (request->session_id().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "session_id is required");
    }

    // GetSession throws on a store failure (locked database, I/O error,
    // corruption) rather than answering "no such session" -- same mapping the
    // resume path uses for the same call.
    std::optional<session::SessionSummary> stored;
    try {
        stored = db_.GetSession(request->session_id());
    } catch (const std::exception& e) {
        logger_.warn("GetSession({}): {}", request->session_id(), e.what());
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    }
    if (!stored) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "no such session: " + request->session_id());
    }
    // Liveness from the registry, not the row -- the caller's attach-vs-resume
    // decision reads THIS flag, so it must answer the same question
    // ListSessions' is_live does (Describe fills both).
    *response = Describe(*stored);
    // The detail read alone: what a delete's confirmation names.
    try {
        const auto tree = db_.CountDeleteTree(request->session_id());
        response->set_subtree_count(tree.sessions);
        response->set_subtree_launched_count(tree.launched);
    } catch (const std::exception& e) {
        logger_.warn("GetSession({}): {}", request->session_id(), e.what());
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::ListSessions(grpc::ServerContext*,
                                              const v1::ListSessionsRequest* request,
                                              v1::ListSessionsResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    session::ListSessionsFilter filter;
    // Children, group members and a unit are listed across projects, so
    // none needs a project.
    const bool cross_project = !request->children_of().empty() || !request->group_id().empty() ||
                               !request->root_session_id().empty();
    if (!request->include_all_dirs() && !cross_project) {
        if (request->project_root().empty()) {
            // Without this the query would match sessions whose project_root is
            // literally "" -- an empty result that reads like "no sessions here"
            // rather than like the caller forgetting a field.
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "project_root is required unless include_all_dirs is set");
        }
        filter.project_root = request->project_root();
    }
    filter.roots_only = request->roots_only();
    filter.include_pruned = request->include_pruned();
    // Children, group members and a unit's sessions are listed across
    // projects: a run launched into another repository, or a group member
    // from one, is still theirs.
    if (!request->children_of().empty()) {
        filter.children_of = request->children_of();
        filter.project_root.reset();
    }
    if (!request->group_id().empty()) {
        filter.group_id = request->group_id();
        filter.project_root.reset();
    }
    if (!request->root_session_id().empty()) {
        filter.root_session_id = request->root_session_id();
        filter.project_root.reset();
    }
    filter.limit = ClampPageSize(request->limit(), ScrollbackPageSize());
    // Both halves or neither: the cursor is a (updated_at, id) pair because the
    // sort key is, and half a cursor would silently page from the wrong place.
    if (request->has_before_updated_at() && request->has_before_id()) {
        filter.before_updated_at = request->before_updated_at();
        filter.before_id = request->before_id();
    } else if (request->has_before_updated_at() || request->has_before_id()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "before_updated_at and before_id must be set together");
    }

    for (const auto value : request->outcomes()) {
        const auto outcome = OutcomeClassOf(value);
        if (!outcome) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "outcomes: " + std::to_string(value) + " is not an outcome");
        }
        filter.outcomes.push_back(*outcome);
    }
    for (const auto& preset : request->agent_presets()) {
        if (preset.empty()) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "agent_presets: an empty preset name");
        }
        filter.agent_presets.push_back(preset);
    }
    // The live-state filter in the store's terms: the registry decides which
    // live ids are in the asked states, and "not live" is every row outside
    // the live set. Read once, and the rows below are described from the
    // same reading.
    std::optional<LiveSnapshot> live;
    if (!request->live_states().empty()) {
        std::set<int> wanted;
        for (const auto value : request->live_states()) {
            if (value == v1::SESSION_LIVE_STATE_UNSPECIFIED ||
                !v1::SessionLiveState_IsValid(value)) {
                return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                    "live_states: " + std::to_string(value) +
                                        " is not a live state");
            }
            wanted.insert(value);
        }
        live = SnapshotLive();
        session::ListSessionsFilter::IdFilter ids;
        for (const auto& [id, view] : *live) {
            if (wanted.count(view.state) != 0) ids.in.push_back(id);
        }
        if (wanted.count(v1::SESSION_LIVE_STATE_NOT_LIVE) != 0) {
            auto& all_live = ids.or_not_in.emplace();
            for (const auto& [id, view] : *live) all_live.push_back(id);
        }
        filter.ids = std::move(ids);
    }
    // One probe row past the page: whether more rows match is the store's
    // answer, not a guess from a page's length (next_cursor).
    const int page_size = filter.limit;
    filter.limit = page_size + 1;

    try {
        auto rows = db_.ListSessions(filter);
        if (rows.size() > static_cast<std::size_t>(page_size)) {
            rows.resize(page_size);
            auto* cursor = response->mutable_next_cursor();
            cursor->set_updated_at_unix_ms(rows.back().updated_at_unix_ms);
            cursor->set_session_id(rows.back().session_id);
        }
        for (const auto& summary : rows) {
            // S5.4: is_live from the live registry, not the stored row -- true
            // iff a Session object for this id exists right now (attached or
            // detached-but-running). One Find() per row; ListSessions pages
            // are bounded (ClampPageSize above), so this is not an unbounded
            // registry-mutex-under-lock scan.
            *response->add_sessions() = Describe(summary, live ? &*live : nullptr);
        }
    } catch (const std::exception& e) {
        logger_.warn("ListSessions: {}", e.what());
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::ListAgentPresets(grpc::ServerContext*,
                                                  const v1::ListAgentPresetsRequest* request,
                                                  v1::ListAgentPresetsResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    if (presets_ == nullptr) return grpc::Status::OK;  // empty list; see set_presets
    // Contained like every sibling: listing reads the preset files.
    try {
        for (const auto& summary : presets_->ListAvailable(request->project_root())) {
            auto* proto_summary = response->add_presets();
            proto_summary->set_name(summary.name);
            proto_summary->set_description(summary.description);
            proto_summary->set_color(summary.color);
            proto_summary->set_display_name(summary.display_name);
        }
        response->set_default_agent_preset(
            presets_->DefaultAgentPreset(request->project_root()).value_or(""));
    } catch (const std::exception& error) {
        return grpc::Status(grpc::StatusCode::INTERNAL, error.what());
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::ListModels(grpc::ServerContext*,
                                            const v1::ListModelsRequest* request,
                                            v1::ListModelsResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    if (presets_ == nullptr) return grpc::Status::OK;  // empty list; see set_presets
    const auto& providers = presets_->providers();

    // refresh_discovery is the /providers refresh role, relocated into the
    // picker: an explicit re-fetch of every discover-entry's catalog before
    // listing. It is caller-requested network I/O with a bounded cost (each
    // endpoint fetched once, all in parallel, each under its own timeout; a
    // refresh already in flight is joined, not repeated), which is why the
    // listing RPC ITSELF never triggers a fetch -- it lists static models
    // and the cached (persisted) listings. An interactive client's start
    // asks for the stale listings to be refreshed in the background instead:
    // this answer does not wait, and the next listing serves what landed.
    // Contained: an exception leaving a handler is undefined behavior. An
    // explicit refresh that throws fails the call (the caller asked for it);
    // a background one that cannot start costs only its refresh -- the
    // listing is what the client came for.
    if (request->refresh_discovery()) {
        try {
            providers.RefreshDiscovery();
        } catch (const std::exception& error) {
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                std::string("refreshing the model lists failed: ") + error.what());
        } catch (...) {
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                "refreshing the model lists failed (non-standard exception)");
        }
    } else if (request->refresh_discovery_in_background() && refresh_discovery_in_background_) {
        try {
            refresh_discovery_in_background_();
        } catch (const std::exception& error) {
            logger_.warn("ListModels: the background model-list refresh did not start: {}",
                         error.what());
        } catch (...) {
            logger_.warn("ListModels: the background model-list refresh did not start "
                         "(non-standard exception)");
        }
    }

    // What is built, never a resolve (BuildModelList) -- the same list the
    // catalog watch compares to announce a change.
    try {
        *response = BuildModelList(*presets_);
    } catch (const std::exception& error) {
        return grpc::Status(grpc::StatusCode::INTERNAL, error.what());
    }
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::SuggestPaths(grpc::ServerContext*,
                                              const v1::SuggestPathsRequest* request,
                                              v1::SuggestPathsResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    // Two scopes, mutually exclusive by contract (see the proto comment):
    // a session id, whose project root is looked up (live row first, database
    // fallback), or a bare project root for a SESSIONLESS tab -- a tab that
    // has not sent its first message yet owns no session row, and the
    // sessionless-tab model must not silence '@' autocomplete until one
    // exists. Setting both (or neither) is INVALID_ARGUMENT, not a silent
    // guess; a root that does not exist is NOT_FOUND, the same honest-answer
    // rule as the unknown-session case below -- an empty page would read as
    // "no matches here".
    std::filesystem::path project_root;
    if (!request->project_root().empty()) {
        if (!request->session_id().empty()) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                                "session_id and project_root are mutually exclusive");
        }
        const std::filesystem::path root(request->project_root());
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec)) {
            return grpc::Status(grpc::StatusCode::NOT_FOUND,
                                "unknown project root: " + request->project_root());
        }
        project_root = root;
    } else if (!request->session_id().empty()) {
        // The project root of the session named in the request. A LIVE session wins;
        // a terminated one still answers from its database row, matching GetMessages,
        // which reads the same way whether or not a tab happens to be open. An id
        // that is neither is NOT_FOUND, not an empty result that reads like "no
        // matches here".
        if (const auto session = sessions_.Find(request->session_id())) {
            project_root = session->info().project_root;
        } else {
            // Guarded: GetSession can throw on a store failure (locked database,
            // I/O error), and an exception leaving an RPC handler is UB -- the
            // same rule ResumeSession's own comment states.
            std::optional<session::SessionSummary> row;
            try {
                row = db_.GetSession(request->session_id());
            } catch (const std::exception& e) {
                return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
            }
            if (!row) {
                return grpc::Status(grpc::StatusCode::NOT_FOUND,
                                    "unknown session: " + request->session_id());
            }
            project_root = row->project_root;
        }
    } else {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "one of session_id or project_root is required");
    }

    const agent::MentionResolver& resolver =
        mention_resolvers_ != nullptr ? mention_resolvers_->Active() : DefaultMentionResolver();
    // Client-supplied page size, clamped like every other paged RPC: an
    // unclamped limit makes one keystroke enumerate a directory at arbitrary
    // depth of the response.
    const int limit = ClampPageSize(request->limit(), kDefaultPathSuggestions);
    // The resolver is plugin-replaceable and not trusted to return normally,
    // like every other plugin boundary in this file: an exception leaving an
    // RPC handler is UB.
    std::vector<std::string> paths;
    try {
        paths = resolver.Suggest(request->prefix(), project_root, limit);
    } catch (const std::exception& e) {
        logger_.warn("mention resolver threw for '{}': {}", request->prefix(), e.what());
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            "the mention resolver failed: " + std::string(e.what()));
    } catch (...) {
        logger_.warn("mention resolver threw a non-standard exception for '{}'",
                     request->prefix());
        return grpc::Status(grpc::StatusCode::INTERNAL, "the mention resolver failed");
    }
    for (auto& path : paths) response->add_paths(std::move(path));
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::PluginCall(grpc::ServerContext*,
                                            const v1::PluginCallRequest* request,
                                            v1::PluginCallResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    if (services_ == nullptr) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "the plugin channel is not offered");
    }

    // Two dispatch conventions share this one generic RPC, and they cannot
    // collide: the E5 client-channel convention (PluginEndpoint) is Provided
    // under PluginEndpointServiceName(name) -- "<plugin_name>.endpoint" --
    // while the RPC-handler convention (PluginRpcHandler, e.g. checklist) is
    // Provided under PluginRpcServiceName(name) -- "<plugin_name>.rpc". Both
    // suffixed, deliberately: ServiceRegistry is one flat void*-typed
    // namespace shared with plain §2.2 services, and a bare plugin_name key
    // let ANY interface a plugin registered under its own name get
    // static_cast to PluginEndpoint here -- a real vtable call through the
    // wrong type, not a theoretical mismatch.
    if (void* service = services_->Find(plugins::PluginEndpointServiceName(request->plugin_name()));
        service != nullptr) {
        auto* endpoint = static_cast<plugins::PluginEndpoint*>(service);
        try {
            response->set_payload(endpoint->Call(request->method(), request->json_payload()));
            return grpc::Status::OK;
        } catch (const plugins::PluginRefusal& refusal) {
            return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, refusal.what());
        } catch (const std::exception& e) {
            logger_.warn("plugin '{}' Call('{}') threw: {}", request->plugin_name(),
                        request->method(), e.what());
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                "plugin endpoint threw: " + std::string(e.what()));
        } catch (...) {
            logger_.warn("plugin '{}' Call('{}') threw a non-standard exception",
                        request->plugin_name(), request->method());
            return grpc::Status(grpc::StatusCode::INTERNAL,
                                "plugin endpoint threw a non-standard exception");
        }
    }

    // Nothing registered under either convention: NOT_FOUND regardless of what
    // else is wrong with the request. Checked here, before delegating, because
    // DispatchPluginCall validates plugin_name/method emptiness BEFORE lookup
    // (its own documented contract for direct callers) -- which would answer
    // INVALID_ARGUMENT for a method-less call to a plugin that does not exist
    // under either name, when NOT_FOUND is the more useful (and tested) answer.
    if (services_->Find(plugins::PluginRpcServiceName(request->plugin_name())) == nullptr) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "no plugin provides a service under '" + request->plugin_name() + "'");
    }

    // The dispatch itself (validation, resolution, handler invocation,
    // exception containment) is plugins::DispatchPluginCall, grpc-free so it is
    // unit-testable without a channel. Only the outcome -> status mapping
    // lives here.
    const auto result = plugins::DispatchPluginCall(services_, request->plugin_name(),
                                                    request->method(), request->json_payload());
    switch (result.outcome) {
        case plugins::RpcOutcome::kOk:
            response->set_payload(result.payload);
            return grpc::Status::OK;
        case plugins::RpcOutcome::kNotFound:
            return grpc::Status(grpc::StatusCode::NOT_FOUND, result.error);
        case plugins::RpcOutcome::kInvalid:
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, result.error);
        case plugins::RpcOutcome::kInternal:
            return grpc::Status(grpc::StatusCode::INTERNAL, result.error);
    }
    return grpc::Status(grpc::StatusCode::INTERNAL, "unreachable outcome");
}

grpc::Status SessionServiceImpl::ListCommands(grpc::ServerContext*,
                                              const v1::ListCommandsRequest* request,
                                              v1::ListCommandsResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    // No registry wired: an empty list is the honest answer ("nothing to
    // autocomplete"), not an error -- the same session still answers an
    // invocation with "the /-command subsystem is not available".
    if (commands_ == nullptr) return grpc::Status::OK;

    const auto append = [response](const commands::CommandRegistry::Entry& entry) {
        const commands::Command* command = entry.command;
        // The SURFACE name -- the alias applied, the key Find() resolves --
        // not the command's own Name(): an aliased command advertised under
        // its original name would be undispatchable from the client.
        v1::CommandInfo* info = response->add_commands();
        info->set_name(entry.surface);
        info->set_summary(std::string(command->Summary()));
        info->set_runs_beside_turn(command->RunsBesideTurn());
        info->set_requires_session(command->RequiresSession());
        info->set_sensitive_args(command->SensitiveArgs());

        // The taxonomy IS the type (the same rule the busy-check runs on), so
        // the kind is derived from it rather than carried as a flag a command
        // could forget to keep in step with its own base class.
        if (dynamic_cast<const commands::PromptShorthandCommand*>(command) != nullptr) {
            info->set_kind(v1::COMMAND_KIND_PROMPT_SHORTHAND);
        } else if (dynamic_cast<const commands::LLMCommand*>(command) != nullptr) {
            info->set_kind(v1::COMMAND_KIND_LLM);
        } else {
            info->set_kind(v1::COMMAND_KIND_HARNESS);
        }
    };

    // The effective catalog -- the same shadowing rule dispatch applies
    // (commands::EffectiveCatalog). request->project_root() empty (no
    // project_root given, or the requester has none yet) means global only:
    // For("") would be a permanently-empty registry anyway. The project slice
    // is resolved fresh per call, since a client may ask about a different
    // project_root on a later call within the same connection.
    // A session id names its own root (the client need not track roots per
    // tab) -- live or stored, as SuggestPaths reads it, so a tab on a session
    // not resumed yet still autocompletes its project commands; an unknown id
    // falls back to the explicit project_root.
    std::filesystem::path project_root = request->project_root();
    if (!request->session_id().empty()) {
        if (const auto session = sessions_.Find(request->session_id())) {
            project_root = session->info().project_root;
        } else {
            try {
                if (const auto row = db_.GetSession(request->session_id())) {
                    project_root = row->project_root;
                }
            } catch (const std::exception& e) {
                // A store failure must not leave the handler via an exception.
                return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
            }
        }
    }
    try {
        // The project slice stats the trust store and the command files and
        // may rebuild through plugin hooks: a failure is this call's error,
        // as the store's is above.
        const std::shared_ptr<const commands::CommandRegistry> project_registry =
            project_commands_ != nullptr && !project_root.empty()
                ? project_commands_->For(project_root)
                : nullptr;
        // The replaceable sets as they are in memory: listing never rescans.
        const commands::ReplaceableSnapshot replaceable = commands_->Snapshot();
        for (const auto& entry :
             commands::EffectiveCatalog(*commands_, replaceable, project_registry.get())) {
            append(entry);
        }
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    } catch (...) {
        return grpc::Status(grpc::StatusCode::INTERNAL, "listing the project's commands failed");
    }
    return grpc::Status::OK;
}

namespace {

// Never consulted. DispatchSessionless refuses RequiresConfirmation commands
// before Execute, so the broker a CommandContext structurally requires has no
// sessionless caller; it exists to keep the context's shape uniform rather
// than to fork a second context type for one missing member.
class NullConfirmationBroker final : public commands::ConfirmationBroker {
    commands::ConfirmationResponse RequestConfirmation(
        const commands::ConfirmationRequest&) override {
        return {};
    }
};

}  // namespace

grpc::Status SessionServiceImpl::RunSessionlessCommand(
    grpc::ServerContext*, const v1::RunSessionlessCommandRequest* request,
    v1::RunSessionlessCommandResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    // Answered, never a gRPC error: the client maps the result onto its notice
    // line exactly like an on-stream command outcome, so refusals travel as
    // COMMAND_STATUS_ERROR payloads.
    auto* result = response->mutable_result();
    if (commands_ == nullptr || presets_ == nullptr) {
        result->set_status(v1::COMMAND_STATUS_ERROR);
        result->set_message("the /-command subsystem is not available");
        return grpc::Status::OK;
    }

    // Inline on the handler thread, deliberately. A sessionless command runs
    // beside a turn by the dispatcher's guard -- registry scans and listing
    // requests, the same bounded class of work CreateSession does here -- and
    // unlike the OpenSession reader thread there is no stream starving behind
    // this call, so the command pool earns nothing by being involved.
    static NullConfirmationBroker null_confirmations;
    commands::CommandContext command_context(/*session=*/nullptr, *presets_, null_confirmations,
                                             logger_);
    const commands::CommandResult outcome =
        commands::DispatchSessionless(*commands_, request->name(), FromProto(request->args()),
                                      command_context);
    FillProto(*result, outcome);
    return grpc::Status::OK;
}

grpc::Status SessionServiceImpl::DeleteSession(grpc::ServerContext*,
                                               const v1::DeleteSessionRequest* request,
                                               v1::DeleteSessionResponse* response) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    if (request->session_id().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "session_id is required");
    }
    // The whole set -- the session, its child sessions, and (unless kept) the runs
    // it launched, recursively -- is checked for liveness and reserved before
    // anything is deleted (DeleteReserved). Checking only the root let a live
    // child lose its rows under it, and left a gap a concurrent resume could
    // slip through. Guarded: a store failure must not leave the handler via
    // an exception (UB).
    std::vector<std::string> ids;
    try {
        ids = db_.SubtreeIds(request->session_id(), !request->keep_launched());
    } catch (const std::exception& e) {
        return grpc::Status(grpc::StatusCode::INTERNAL, e.what());
    }
    if (ids.empty()) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "no such session: " + request->session_id());
    }
    if (auto status = DeleteReserved(ids); !status.ok()) return status;
    for (const auto& id : ids) response->add_deleted_session_ids(id);
    return grpc::Status::OK;
}

void SessionServiceImpl::EmitSessionMetadata(
    agent::Session& session, const rpc::EventBroadcaster::Handle& subscriber) {
    // Snapshots, never the live refs: this runs on the RPC thread while the
    // worker mutates preset_ and SetName/ApplyPreset mutate info_ fields
    // (name, agent_preset) under the session mutex -- an unlocked info() read
    // here raced a concurrent std::string write (torn read, UB).
    // The labels in one locked read (StatusLabels): a key, display name and
    // model that belong to the same preset.
    const auto labels = session.StatusLabels();
    const auto preset = session.preset_snapshot();
    const std::string& session_id = session.info().session_id;  // immutable
    v1::ServerEvent event;
    event.set_session_id(session_id);
    auto* metadata = event.mutable_session_metadata();
    // Redundant with the envelope on purpose, like the message's own field
    // comment says: events are self-describing on their own.
    metadata->set_session_id(session_id);
    metadata->set_name(labels.name);
    metadata->set_agent_preset(labels.agent_preset);
    // Frontmatter text: scrubbed like every other emission of it.
    metadata->set_agent_preset_display_name(common::ScrubUtf8(labels.agent_preset_name));
    metadata->set_model(labels.model);
    metadata->set_permission_mode(config::ToString(session.run_mode()));
    metadata->set_context_window_tokens(preset.context_window_tokens.value_or(0));
    // Every other emission carries the pause state; leaving it out here made
    // every attach to a paused session read "running" -- the client applies
    // the field as stated, and proto3's default is false.
    metadata->set_paused(session.paused());
    FillRetention(session_id, *metadata);
    // Targeted at the new subscriber only -- the streams already attached have
    // their metadata. Never blocks; a refusal means the stream went away mid-
    // attach, which the handler unwind below handles.
    if (!Transport(session).queue().PublishTo(subscriber, std::move(event))) {
        logger_.warn("session {}: stream closed during attach; SessionMetadataEvent dropped",
                     session_id);
    }
}

grpc::Status SessionServiceImpl::PluginSubscribe(grpc::ServerContext* context,
                                                 const v1::PluginCallRequest* request,
                                                 grpc::ServerWriter<v1::PluginCallResponse>* writer) {
    const auto admission = Admit();
    if (!admission.ok()) return admission.status();

    if (services_ == nullptr) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "the plugin channel is not offered");
    }
    void* service = services_->Find(plugins::PluginEndpointServiceName(request->plugin_name()));
    if (service == nullptr) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND,
                            "no plugin provides a service under '" + request->plugin_name() + "'");
    }
    auto* endpoint = static_cast<plugins::PluginEndpoint*>(service);

    // Push never writes: it queues, and this handler's thread -- the only
    // one that ever touches the writer -- sends. A synchronous Write blocks
    // while the client does not read, and a producer pushing from a plugin
    // thread (under its own lock, with Drop/Shutdown waiting on it) was held
    // as long; End and Close waited on the same mutex. Bounded by bytes
    // queued (kPluginSubscriptionMaxBytes): a client that stops reading ends
    // its stream instead of growing the queue. Shared ownership: the
    // endpoint may hold the sink past this call's lifetime, and every Push
    // after close just fails -- no dangling writer.
    class WriterSink final : public plugins::PluginSubscriptionSink {
    public:
        bool Push(std::string payload) override {
            std::lock_guard<std::mutex> lock(mtx_);
            if (Closed()) return false;
            if (payload.size() > kPluginSubscriptionMaxBytes - queued_bytes_) {
                overflowed_ = true;
                closed_.store(true, std::memory_order_release);
                cv_.notify_all();
                return false;
            }
            queued_bytes_ += payload.size();
            queue_.push_back(std::move(payload));
            cv_.notify_all();
            return true;
        }

        // What is still queued is released: a plugin may hold the sink
        // after the stream is over.
        void Close() {
            std::lock_guard<std::mutex> lock(mtx_);
            closed_.store(true, std::memory_order_release);
            queue_.clear();
            queued_bytes_ = 0;
            cv_.notify_all();
        }
        // True once End ran too, as the interface promises, while what was
        // pushed before it still drains.
        bool Closed() const override {
            return closed_.load(std::memory_order_acquire) ||
                   ending_.load(std::memory_order_acquire);
        }
        // The producer's end: what was pushed still goes out, then the
        // stream completes.
        void End() override {
            std::lock_guard<std::mutex> lock(mtx_);
            ending_.store(true, std::memory_order_release);
            cv_.notify_all();
        }

        // The handler's loop: sends what is queued, in order, until the sink
        // is closed or ended and drained, or `stop` answers true -- asked
        // before each send and at least every `poll` (the caller's
        // IsCancelled() backstop, the only client-disconnect signal the sync
        // API offers). False when
        // the stream ended because its client fell kPluginSubscriptionMaxBytes
        // behind.
        bool Pump(grpc::ServerWriter<v1::PluginCallResponse>* writer,
                  const std::function<bool()>& stop, std::chrono::milliseconds poll) {
            std::unique_lock<std::mutex> lock(mtx_);
            while (!closed_.load(std::memory_order_acquire)) {
                cv_.wait_for(lock, poll, [this] {
                    return Closed() || !queue_.empty();
                });
                if (closed_.load(std::memory_order_acquire)) break;
                // Every round, not only an idle one: a producer pushing
                // steadily would otherwise never let a stop be seen.
                lock.unlock();
                const bool stopping = stop();
                lock.lock();
                if (stopping) break;
                if (!queue_.empty()) {
                    v1::PluginCallResponse response;
                    response.set_payload(std::move(queue_.front()));
                    queue_.pop_front();
                    queued_bytes_ -= response.payload().size();
                    lock.unlock();
                    const bool written = writer->Write(response);
                    lock.lock();
                    if (!written) closed_.store(true, std::memory_order_release);
                    continue;
                }
                if (ending_.load(std::memory_order_acquire)) break;
            }
            closed_.store(true, std::memory_order_release);
            queue_.clear();
            queued_bytes_ = 0;
            return !overflowed_;
        }

    private:
        std::mutex mtx_;
        std::condition_variable cv_;
        std::atomic<bool> closed_{false};
        std::atomic<bool> ending_{false};  // set under mtx_
        bool overflowed_ = false;          // guarded by mtx_
        std::deque<std::string> queue_;  // guarded by mtx_
        std::size_t queued_bytes_ = 0;   // guarded by mtx_
    };

    auto sink = std::make_shared<WriterSink>();
    // Closed on EVERY exit, by scope: the endpoint may keep the sink (a plugin
    // that registered it, then refused or threw), and a Push after this handler
    // returns must fail, not Write through a destroyed ServerWriter. Each exit
    // closing it by hand missed the plain refusal below.
    struct CloseOnExit {
        WriterSink& sink;
        ~CloseOnExit() { sink.Close(); }
    } close_on_exit{*sink};
    // Plugin code is not trusted to return normally (the same rule PluginCall's
    // dispatch states), and an exception leaving an RPC handler is UB.
    try {
        if (!endpoint->Subscribe(request->method(), request->json_payload(), sink)) {
            return grpc::Status(grpc::StatusCode::NOT_FOUND,
                                "plugin '" + request->plugin_name() +
                                    "' refused subscription to '" + request->method() + "'");
        }
    } catch (const plugins::PluginRefusal& refusal) {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, refusal.what());
    } catch (const std::exception& e) {
        logger_.warn("plugin '{}' Subscribe('{}') threw: {}", request->plugin_name(),
                     request->method(), e.what());
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            "plugin endpoint threw: " + std::string(e.what()));
    } catch (...) {
        logger_.warn("plugin '{}' Subscribe('{}') threw a non-standard exception",
                     request->plugin_name(), request->method());
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            "plugin endpoint threw a non-standard exception");
    }

    // The call stays open while the subscriber lives. The endpoint pushes from
    // its own threads; this thread wakes at once on a push, an End or a Close
    // (the condition variable), and otherwise every 500ms to check
    // IsCancelled() -- the one client-disconnect signal the sync API offers
    // that nothing else can push a wakeup for.
    //
    // A live plugin subscription IS an attached client: attached_clients() is
    // what the idle-exit reaper consults, and a checklist or cost-tracker view
    // holding a stream open for a session's whole duration used to be
    // invisible to it -- the process could conclude it was idle and shut down
    // under a live stream. Counted only while the stream is actually live
    // (every refusal path above already returned), and released on every exit
    // of the scope, exceptions included.
    const AttachedClientSlot subscription_slot(this);
    // Or the gate closes (the server is stopping), as Presence ends: a live
    // subscription otherwise held shutdown for its whole grace.
    const bool kept_up = sink->Pump(
        writer,
        [&] { return context->IsCancelled() || gate_.state() == CallGate::State::kClosed; },
        kSubscriptionCancelPoll);
    if (!kept_up) {
        return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED,
                            "the subscriber fell " + std::to_string(kPluginSubscriptionMaxBytes) +
                                " bytes behind its plugin's pushes");
    }
    return grpc::Status::OK;
}

}  // namespace minimal::rpc
