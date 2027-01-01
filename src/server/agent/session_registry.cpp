#include "minimal/agent/session_registry.hpp"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <memory>
#include <shared_mutex>
#include <stdexcept>
#include <utility>

#include "minimal/agent/context_policy.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/agent/request_builder.hpp"
#include "minimal/agent/signal_router.hpp"
#include "minimal/agent/transcript_repair.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/session/session_reader.hpp"
#include "minimal/session/sqlite_history_store.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/permission_model_util.hpp"
#include "minimal/tools/tool_source.hpp"
#include "minimal/agent/policy.hpp"

namespace minimal::agent {

namespace {

constexpr const char* kRegistryClosed = "the server is shutting down; no new session";

template <typename T>
T& Required(T* registry, const char* name) {
    if (registry == nullptr) {
        throw std::invalid_argument(std::string("SessionRegistry needs the ") + name + " registry");
    }
    return *registry;
}

}  // namespace

std::uint64_t SessionRegistry::FirstLaunchGeneration() {
    // The clock's microseconds: a server started later starts above every
    // generation an earlier one could have reached.
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

SessionRegistry::SessionRegistry(const AgentPresetRegistry& presets, SessionWiring wire_session,
                                 const plugins::HostRegistries& registries,
                                 session::SessionDatabase& db, LoopConfig loop_config,
                                 common::Logger& logger, Options options)
    : presets_(presets),
      wire_session_(wire_session ? std::move(wire_session)
                                 : throw std::invalid_argument(
                                       "SessionRegistry needs a session wiring step")),
      registries_(registries),
      tools_(Required(registries.tools, "tool")),
      resolver_(presets.providers(), Required(registries.providers, "provider factory"), logger),
      observers_(Required(registries.observers, "session observer")),
      db_(db),
      history_reader_(std::make_shared<session::SessionReader>(db_)),
      loop_config_(loop_config),
      compaction_strategy_(loop_config_.compaction_strategy),
      prompt_timeout_(options.prompt_timeout),
      logger_(logger),
      initial_attach_guard_(std::chrono::duration_cast<std::chrono::milliseconds>(
          options.reaper.initial_attach_guard)),
      reaper_config_(options.reaper),
      status_hub_(SessionStatusHub::Make(options.status_limits)) {
    project_commands_ = options.project_commands;
    signal_router_ = options.signal_router;
    if (!options.compaction_model.empty()) ApplyCompactionModel(options.compaction_model);
    // Started last, once every member it reads exists.
    reaper_ = std::make_unique<common::PeriodicTask>([this] { return ReapInterval(); },
                                                     [this] { ReapOnce(); });
    // Always: /retention and the re-announcement work with the shipped
    // classes even where nothing sweeps (a registry without Options.retention).
    retention_access_ = std::make_unique<RetentionAccess>(
        db_, options.retention.value_or(config::RetentionSettings{}),
        [this](const std::string& session_id) { AnnounceRetention(session_id); });
    if (options.retention) {
        RetentionSweeper::Registry hooks;
        hooks.is_live = [this](const std::string& id) { return Find(id) != nullptr; };
        hooks.try_reserve = [this](const std::vector<std::string>& ids) {
            return TryReserveForRemoval(ids);
        };
        hooks.release = [this](const std::vector<std::string>& ids) { ReleaseRemoval(ids); };
        hooks.removed = [this](const std::vector<std::string>& ids) { NotifySessionsDeleted(ids); };
        sweeper_ = std::make_unique<RetentionSweeper>(db_, *options.retention, std::move(hooks),
                                                      logger_, options.retention_sweep_interval,
                                                      options.pending_tasks);
        sweeper_->Start();
    }
    // core.signals' per-session Subscribe finds live sessions here, for as
    // long as this registry exists: the lookup holds the gate, so a registry
    // gone first answers "no session" without the destructor having to
    // reach a router that may itself be gone (a test's local). Last, after
    // everything that can throw: a constructor that throws runs no
    // destructor, and would leave the gate pointing at a dead registry.
    if (signal_router_ != nullptr) {
        signal_router_->SetSessionLookup(
            [gate = lookup_gate_](const std::string& session_id) -> std::shared_ptr<Session> {
                std::shared_lock<std::shared_mutex> lock(gate->mu);
                return gate->registry != nullptr ? gate->registry->Find(session_id) : nullptr;
            });
    }
    lookup_gate_->registry = this;
}

void SessionRegistry::NotifySessionsDeleted(std::vector<std::string> session_ids) {
    status_hub_->Forgotten(session_ids);
    observers_.NotifySessionsDeleted(std::move(session_ids));
}

void SessionRegistry::JoinStatusHub(const Session& session) {
    const SessionInfo& info = session.info();
    StatusMember member;
    member.session_id = info.session_id;
    member.launched_by_session_id = info.launched_by_session_id;
    member.root_session_id = info.root_session_id;
    member.depth = info.depth;
    member.group_id = session.group_id();
    member.project_root = info.project_root.string();
    member.opened_at_unix_ms = common::NowMillis();
    status_hub_->Joined(std::move(member));
}

void SessionRegistry::LeaveRegistry(const Session& session) noexcept {
    LeaveStatusHub(session);
    // Its hold on the unit's grants (CreateResolved took it for every session
    // it built, by the same key).
    ReleaseUnitGrants(session.root_session_id());
}

void SessionRegistry::LeaveStatusHub(const Session& session) noexcept {
    // On every teardown path, so it must not throw past them: a failure
    // (allocation) costs watchers the end, never the teardown its release.
    try {
        status_hub_->Left(session.info().session_id, session.StatusLabels());
    } catch (...) {
        logger_.warn("session {}: the status hub could not record its end",
                     session.info().session_id);
    }
}

void SessionRegistry::AnnounceRetention(const std::string& session_id) {
    if (const auto session = Find(session_id)) session->AnnounceRetention();
}

bool SessionRegistry::TryReserveForRemoval(const std::vector<std::string>& ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) return false;
    for (const auto& id : ids) {
        if (sessions_.count(id) != 0 || reserved_.count(id) != 0) return false;
    }
    for (const auto& id : ids) {
        reserved_.insert(id);
        removing_.insert(id);
    }
    return true;
}

bool SessionRegistry::TryReserveForDelete(const std::vector<std::string>& ids) {
    // A session whose last turn (or command) the clients were told is over
    // may still be in its bookkeeping: waited out first, outside the lock,
    // since the delete is a reaction to that end (a run removing the empty
    // session its refused prompt left). The check below then sees it as it
    // settled. Only what that check could take: a closed registry, a claimed
    // id, and a session a client has open or never attached to are refused
    // without waiting.
    std::vector<std::shared_ptr<Session>> told;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return false;
        for (const auto& id : ids) {
            if (reserved_.count(id) != 0) return false;
            const auto it = sessions_.find(id);
            if (it == sessions_.end()) continue;
            if (!it->second->ever_attached() || it->second->has_subscribers()) return false;
            told.push_back(it->second);
        }
    }
    for (const auto& session : told) session->AwaitToldItemEnd();
    std::vector<std::shared_ptr<Session>> closing;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return false;
        const auto live_child_counts = LiveChildCountsLocked();
        for (const auto& id : ids) {
            if (reserved_.count(id) != 0) return false;
            const auto it = sessions_.find(id);
            if (it != sessions_.end() &&
                !DetachedQuiescentLocked(id, *it->second, live_child_counts)) {
                return false;
            }
        }
        for (const auto& id : ids) {
            if (const auto it = sessions_.find(id); it != sessions_.end()) {
                closing.push_back(it->second);
                sessions_.erase(it);
                quiescent_since_.erase(id);
                idle_marks_.erase(id);
                if (signal_router_ != nullptr) signal_router_->Unsubscribe(id);
            }
            reserved_.insert(id);
            removing_.insert(id);
        }
    }
    // Every one is torn down, whatever one of them throws: each is out of
    // the registry already, and what it owned must not outlive it.
    std::exception_ptr failure;
    for (const auto& session : closing) {
        try {
            logger_.info("session {}: detached and idle; closing it to delete it",
                         session->info().session_id);
            TerminateReserved(session, /*keep_reserved=*/true);
        } catch (...) {
            if (!failure) failure = std::current_exception();
        }
    }
    if (failure) {
        ReleaseRemoval(ids);
        std::rethrow_exception(failure);
    }
    return true;
}

void SessionRegistry::ReleaseRemoval(const std::vector<std::string>& ids) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& id : ids) {
            if (removing_.erase(id) != 0) reserved_.erase(id);
        }
    }
    reservations_cv_.notify_all();
}

void SessionRegistry::ApplyCompactionModel(const std::string& provider_model) {
    std::string error;
    auto resolved = resolver_.ResolveLlm(provider_model, error);
    if (!resolved) {
        logger_.warn(
            "settings.compaction.compaction_model {}; compaction uses each session's own model", error);
        return;
    }
    const config::ResolvedModel& model = *resolved->model;
    LoopConfig::CompactionModel compaction;
    compaction.provider = std::move(resolved->provider);
    compaction.model_name = model.provider.model_name;
    compaction.parameters = model.parameters;
    compaction.max_tokens = model.max_tokens;
    compaction.context_window_tokens = model.context_window_tokens;
    compaction.backend = model.backend;
    compaction.connection = model.provider;
    compaction.token_counter = model.token_counter;
    compaction.billed_provider =
        agent::RequestProvider{model.ref.provider, model.provider.base_url, model.listing};
    loop_config_.compaction_model = std::move(compaction);
}

SessionRegistry::~SessionRegistry() {
    {
        // Waits out a lookup already in Find; every later one finds nothing.
        std::unique_lock<std::shared_mutex> lock(lookup_gate_->mu);
        lookup_gate_->registry = nullptr;
    }
    StopReaper();
    TerminateAll();
}

// Idempotent: PeriodicTask::Stop is.
void SessionRegistry::StopReaper() {
    if (reaper_ != nullptr) reaper_->Stop();
    if (sweeper_ != nullptr) sweeper_->Stop();
}

std::shared_ptr<Session> SessionRegistry::Create(SessionParams params) {
    // Resolve() throws for an unknown preset, and for a preset naming a provider
    // that providers.json does not define. Both propagate: they are the caller's
    // to report, and a session with no provider could not run a single turn.
    //
    // Resolved BEFORE the move: argument evaluation order would otherwise let
    // the lookup read a moved-from name. A copy, not the cached reference: a
    // --model override mutates it, and the registry's cache must keep describing
    // the preset as written.
    //
    // The session's own model_override is passed straight into Resolve() so an
    // unresolvable settings.default_model cannot throw ahead of it: the user
    // named a model, and that has to win even when the preset/settings fallback
    // is broken. CreateResolved's own ResolveModel (below) re-applies the same
    // override afterward -- see its comment -- for the preset-resolves-fine,
    // override-still-wins case; passing it here as well is what rescues the
    // preset-does-NOT-resolve case, which ResolveModel runs too late to fix.
    // A child (depth > 0) resolves as one -- its preset's own `model:`
    // applies -- whether it is started or a person resumes it: its row keeps
    // no model when it ran on that one.
    AgentPreset preset =
        presets_.Resolve(params.agent_preset, params.project_root, /*for_child=*/params.depth > 0,
                         params.model_override);
    // The operator's step ceiling replaces the preset's (a spawn's request can
    // only lower it; that path calls CreateResolved itself).
    const std::optional<int> max_steps = params.max_steps;
    return CreateResolved(std::move(params), std::move(preset), max_steps);
}

std::shared_ptr<Session> SessionRegistry::ForkSession(
    const std::string& source_session_id, const std::string& name, const std::string& instruction,
    const std::optional<config::ModelRef>& model, const std::optional<std::string>& agent_preset,
    std::optional<tools::PermissionRunMode> run_mode) {
    // The store mints the child row and copies the transcript prefix in one
    // transaction -- the same "the DATABASE mints the id" ordering every other
    // creation path follows. The fork transaction copies the source's
    // persisted model column verbatim, and the returned row reports it.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (removing_.count(source_session_id) != 0) {
            throw std::runtime_error("cannot fork '" + source_session_id +
                                     "': it is being pruned or deleted");
        }
    }
    session::SessionSummary row = db_.ForkSession(source_session_id, name, agent_preset);

    // The fork's model: an explicit request override wins; otherwise the
    // source's own choice (a /model the user pinned) rides the row -- so a
    // fork of a /model session starts on THAT model, not the preset's
    // default. SplitModelRef re-validates whatever the row holds; an
    // unparseable value is dropped (the fork runs its preset's default)
    // rather than failing a fork whose transcript is perfectly good.
    std::optional<config::ModelRef> fork_model;
    if (model) {
        fork_model = model;
    } else if (row.model) {
        fork_model = config::SplitModelRef(*row.model);
    }

    SessionParams params;
    params.session_id = row.session_id;
    params.name = row.name;  // "fork of ..." or empty: default naming from the first user text
    params.agent_preset = row.agent_preset;  // the row already carries the effective one
    params.project_root = row.project_root;
    params.run_mode_override = run_mode;
    params.model_override = fork_model;
    // The fork's store already holds the copied prefix; params.resume routes
    // creation through LoadResumeSeed exactly like a reopened session --
    // [summary + tail] from a copied checkpoint, occupancy reseeding, and the
    // pre-first-call compact all come for free.
    params.resume = true;

    std::shared_ptr<Session> session;
    try {
        if (model) {
            // Persist the EXPLICIT override durably: db_.ForkSession only ever
            // copies the source's own model column into the new row, with no
            // parameter for a request-level override. Without this, the
            // override lives only in params.model_override for this
            // process's lifetime -- a restart resumes the forked session by
            // re-reading the row, which still holds the source's model,
            // silently discarding the user's explicit fork-time choice.
            // Inside this try so a failure here rolls back the row exactly
            // like a failed Create() does.
            db_.UpdateSessionModel(row.session_id, model->str());
        }
        session = Create(std::move(params));
    } catch (...) {
        // The fork transaction committed, but the session could not be built
        // (unresolvable preset/model). A failed fork leaves nothing behind --
        // the same rollback obligation ChildSessions::Start carries.
        try {
            db_.DeleteSession(row.session_id);
        } catch (...) {
            // DeleteSession throwing here would mask the real failure; the
            // orphan row is inert (no messages beyond what the next
            // DeleteSession of the source would cascade... it has none -- it
            // is simply a stub row) and the original error is rethrown below.
        }
        throw;
    }
    // The instruction is the fork's first user turn, queued here so the fork
    // and its divergence are one step -- no attach-then-send race. Outside the
    // rollback: the session is published and live by now. A refusal is
    // already answered on the session's own queue (SubmitTurn's contract);
    // the fork itself stands either way.
    if (!instruction.empty()) session->SubmitTurn(instruction);
    return session;
}

std::shared_ptr<Session> SessionRegistry::CreateResolved(SessionParams params,
                                                           AgentPreset preset,
                                                           std::optional<int> max_turns_override) {
    // THE RESERVATION, before anything else. The session_id is claimed under
    // the registry mutex (against live sessions AND other in-flight
    // constructions), and released either when the built session is inserted
    // or by the guard below when construction throws. Every path into this
    // funnel -- fresh creation, resume, subagent spawn -- pays the same
    // ordering, so a concurrent duplicate of any of them is refused before
    // the transcript load, the torn-tail repair append, or the worker start.
    const std::string session_id = params.session_id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A ReleaseForResume handoff: the id is already reserved for THIS
        // resume -- claimed here, it carries on as the construction's own.
        const bool handed_over = resume_handoff_.erase(session_id) != 0;
        if (closed_) {
            if (handed_over) {
                reserved_.erase(session_id);
                reservations_cv_.notify_all();
            }
            throw std::runtime_error(kRegistryClosed);
        }
        if (!handed_over) {
            if (removing_.count(session_id) != 0) {
                throw SessionAlreadyOpen("session '" + session_id +
                                         "' is being pruned or deleted; try again in a moment");
            }
            if (sessions_.count(session_id) || reserved_.count(session_id)) {
                throw SessionAlreadyOpen("session '" + session_id + "' is already open");
            }
            reserved_.insert(session_id);
        }
    }
    struct ReleaseReservation {
        SessionRegistry& registry;
        const std::string& id;
        bool committed = false;
        std::string unit_root;   // set once the unit's grants are held
        ~ReleaseReservation() {
            if (committed) return;
            if (!unit_root.empty()) registry.ReleaseUnitGrants(unit_root);
            std::lock_guard<std::mutex> lock(registry.mutex_);
            registry.reserved_.erase(id);
            registry.reservations_cv_.notify_all();
        }
    } guard{*this, session_id, false, {}};

    // A resume of a row the retention sweeper purged after the caller read
    // it: the reservation above now excludes the sweeper, so this check is
    // final. Without it the session would start over an empty transcript.
    // Likewise a row a delete removed meanwhile: resumed, the session would
    // run over an empty history with no row behind it, and be told it was
    // deleted (OnSessionDeleted) while it runs.
    if (params.resume) {
        const auto row = db_.GetSession(session_id);
        if (!row) {
            throw std::runtime_error("session " + session_id + " was deleted");
        }
        if (row->pruned_at_unix_ms) {
            throw std::runtime_error("session " + session_id +
                                     "'s transcript was pruned; only its run record is left");
        }
        // The pause its last session stored: a reopen after any close -- idle
        // exit, SIGTERM, the reaper, a scheduler's reopen -- is still paused,
        // and still owes what the pause stopped on.
        params.stored_pause_state = row->pause_state;
    }

    // Every reloadable cache is brought in step with its files before the
    // session is built, so a new session -- created, resumed, forked or
    // spawned -- reads prompt content as it is on disk now
    // (reload_registry.hpp). Its preset was resolved already, but a resolve
    // reads no registered cache: presets, prompts and skills are read or
    // stat-checked on every resolve.
    RefreshReloadables(params.project_root);
    // A child's prefix, from its prompt as it is now: the starter read it at
    // a start; a resume reads it here, by the name its row keeps.
    if (!params.system_prefix && !params.system_prefix_prompt.empty()) {
        params.system_prefix = presets_.LoadPrefixPrompt(params.system_prefix_prompt);
    }

    // Read before params is moved from.
    SignalRouter* signal_router = params.signal_router;
    std::vector<std::string> signal_selectors = std::move(params.signal_selectors);
    const bool resume = params.resume;
    // The defaults plugins registered (SignalService::AddDefaultSubscription):
    // here, in the one funnel, so a top-level or resumed session receives
    // them whatever it declared. Not a session that starts owned, nor a
    // child at all -- started, continued from the store, or resumed by a
    // person: what it is subscribed to is wired by whoever started it
    // (SignalService::Subscribe), so a child hears nothing its starter did
    // not mean it to. They do not force
    // wake_on_injection the way a declared subscription does: a signal is
    // user text, which wakes an idle worker on its own (wake_policy.hpp), so
    // background_wake keeps governing background results.
    if (signal_router_ != nullptr && !params.on_turn_finished && params.depth == 0) {
        for (const auto& selector : signal_router_->DefaultSelectors()) {
            signal_router = signal_router_;
            if (std::find(signal_selectors.begin(), signal_selectors.end(), selector) ==
                signal_selectors.end()) {
                signal_selectors.push_back(selector);
            }
        }
    }

    // S5.3: same funnel, same reasoning -- a producer that built its own
    // permission_checker (an advised session) owns its own timeout policy, so
    // this only takes effect on the default WirePermissionChecker/
    // WireConfirmationBroker Session builds when params.permission_checker is
    // null. Overwriting an explicit non-zero value a producer already set
    // would defeat that override, so only the funnel default applies.
    if (params.unattended_prompt_timeout == std::chrono::milliseconds::zero()) {
        params.unattended_prompt_timeout = prompt_timeout_;
    }
    // The transport, the (possibly advisor-composed) permission checker and
    // the confirmation/ask brokers. AFTER unattended_prompt_timeout resolves
    // just above -- the defaults are built against it -- and here because this
    // is the one funnel every session (top-level, resume, subagent) passes.
    // Before the wiring step, which hands it to the prompt rendezvous.
    params.status_changed = status_hub_->NotifierFor(session_id);
    // The unit's grants: an approval "for this run" in any of its sessions
    // answers the same ask in all of them (a top-level session, a resume, a
    // child alike -- each by the unit it sits in). Held from here until the
    // session leaves the registry (LeaveRegistry), or `guard` lets go of a
    // construction that failed.
    // The guard learns of the hold once it is taken: set first, a throwing
    // HoldUnitGrants would have it release a hold that never was.
    const std::string unit_root =
        params.root_session_id.empty() ? session_id : params.root_session_id;
    params.grants = HoldUnitGrants(unit_root);
    guard.unit_root = unit_root;
    wire_session_(params);

    // The user's model outranks the preset's. Applied here rather than inside
    // the preset registry because it is a property of this SESSION, not of the
    // preset -- two sessions on one preset can be running different models. In
    // CreateResolved rather than Create so a SUBAGENT spawned with an inherited
    // preset honours it too.
    preset = resolver_.ResolveModel(std::move(preset), params.model_override);

    LoopConfig loop_config = loop_config_;
    loop_config.compaction_strategy = *compaction_strategy_.Get();
    if (max_turns_override.has_value()) loop_config.max_turns = *max_turns_override;
    loop_config.withheld_tools = params.withheld_tools;
    // Track O: the same funnel property wires the hook dispatcher. A producer
    // that set one explicitly (a test with its own) wins; everyone else gets
    // the process-wide one without knowing it exists. One field now, not two
    // (Phase 5 step 8): Session reads this LoopConfig, not a second copy on
    // SessionParams.
    if (loop_config.hooks == nullptr) loop_config.hooks = registries_.hooks;
    if (loop_config.turn_gates == nullptr) loop_config.turn_gates = registries_.turn_gates;
    if (loop_config.stream_guards == nullptr) loop_config.stream_guards = registries_.stream_guards;
    if (loop_config.round_gates == nullptr) loop_config.round_gates = registries_.round_gates;
    if (loop_config.round_guards == nullptr) loop_config.round_guards = registries_.round_guards;

    auto provider = resolver_.Acquire(preset);

    // Track M (docs/EXTENSIBILITY.md §2.1): the read side of the transcript.
    // Set here because this is the one funnel every session passes through --
    // top-level sessions and children alike -- so a child's window is
    // bound to the child's own id with no extra code, and its tools see its
    // transcript only. Sessions built outside the registry (plain tests on
    // fake stores) leave it null, and ctx.history is null with it. The SAME
    // registry-lifetime reader every session shares -- see history_reader_.
    params.history_reader = history_reader_;

    // Process-wide wiring reaches Session's constructor on `params`, so it is
    // never null while the worker thread runs.
    ApplyConstructorWiring(params);

    std::optional<llm::Message> pending_repair;
    ResumeSeed seed = resume ? LoadResumeSeed(session_id, pending_repair) : ResumeSeed{};

    // The context tail, once the steps a session commonly fails on (its
    // model, its provider, its stored transcript) are behind it: a
    // contributor may record per-session state that only OnSessionEnded
    // releases (memory's roots), and a session refused before it existed
    // never ends.
    AssembleContext(params, preset);

    auto store = std::make_unique<session::SqliteHistoryStore>(db_, session_id);
    session::SqliteHistoryStore* const store_handle = store.get();  // owned by the Session below
    // loop_config, not loop_config_: CreateResolved may have overridden max_turns
    // for a subagent, whose task is one bounded turn.
    auto session = std::make_shared<Session>(std::move(params), std::move(preset),
                                             std::move(provider), std::move(store), tools_,
                                             loop_config, observers_, logger_, std::move(seed));
    // The synthesized resume repair (answers for tool_use blocks the crashed
    // run left unpaired) is persisted HERE: after the Session exists, so a
    // construction failure (unresolvable preset/model) leaves nothing
    // committed to a transcript for a session that was never created -- and
    // BEFORE it is published. Published first, an incoming turn, signal wake
    // or second client could persist ahead of the repair row, leaving
    // [assistant(tool_use), user(turn), user(results)] -- a permanent 400 on
    // every later request. Nothing can address the session until
    // PublishSession, and going through the store keeps its seq accounting
    // (last_appended_seq) in step with the row. A failure here unwinds: the unpublished
    // Session is destroyed (its worker joined) and `guard` releases the id.
    if (pending_repair) {
        store_handle->Append(*pending_repair, 0, session::MessageAttribution{});
    }

    // Made findable last: the session is fully wired (constructor-injected)
    // and constructed before PublishSession's locked block registers signal
    // subscriptions and inserts it into sessions_ -- an internal signal or
    // command addressed to this session_id must never be able to observe it
    // before that.
    // Refused once TerminateAll closed the registry: unpublished, the session
    // is destroyed on the unwind (its worker joined) and `guard` releases the
    // id -- which is what TerminateAll waits for.
    if (!PublishSession(session_id, session, signal_router, signal_selectors, resume)) {
        throw std::runtime_error(kRegistryClosed);
    }
    // Published: its leaving the registry lets go of the unit's grants now.
    guard.unit_root.clear();

    AnnounceIgnoredProjectContent(*session);

    guard.committed = true;
    return session;
}

void SessionRegistry::AnnounceIgnoredProjectContent(Session& session) const {
    // A top-level session in a project that ships its own agents/skills/commands
    // that are being IGNORED (project_local.mode "trusted", directory not
    // trusted) says so once. Silence would read as "the repo has no agents"; the
    // notice names the one command that changes it. Not after a recorded no:
    // the operator already decided. Child sessions never announce: their
    // unit's root already did.
    if (session.info().depth > 0) return;
    const config::ProjectTrust* trust = presets_.project_trust();
    if (trust == nullptr || trust->mode() != config::ProjectLocalMode::kTrusted) return;
    const std::filesystem::path& root = session.info().project_root;
    if (trust->Decision(root) != config::TrustDecision::kUndecided) return;
    const config::ProjectLocalInventory found = trust->Inspect(root);
    if (found.empty()) return;
    // A notice, not an error: the session runs fine without that content.
    session.EmitOrWarn(
        SessionEvent{SessionNotice{"project-local " + found.Describe() +
                                   " in this directory are ignored until you run /trust-directory"}},
        "project trust notice");
}

void SessionRegistry::RefreshReloadables(const std::filesystem::path& project_root) const {
    if (registries_.reloadables == nullptr) return;
    for (const auto& outcome : registries_.reloadables->ReloadAll(ReloadScope{project_root})) {
        // A change is worth a line; a standing problem was logged by its
        // cache when it first met it, and repeats at every session start.
        for (const auto& line : outcome.report.changed) {
            logger_.info("reloaded {}: {}", outcome.name, line);
        }
        for (const auto& line : outcome.report.problems) {
            logger_.debug("reloaded {}: {}", outcome.name, line);
        }
    }
}

void SessionRegistry::AssembleContext(SessionParams& params, const AgentPreset& preset) const {
    // The session's context tail -- plugin sections (project instructions,
    // the permissions brief, ...) and core's signal-channel instructions,
    // ordered by priority (0 first; ties keep registration order) -- rendered
    // here, the funnel creation, resume and subagent spawns share, and again
    // at each preset switch (SessionParams::render_context): a section that
    // describes the preset must follow it. AgentLoop renders it after the
    // preset body on every request and knows nothing of where it came from.
    ContextTailInputs inputs;
    inputs.session_id = params.session_id;
    inputs.launched_by_session_id = params.launched_by_session_id;
    inputs.project_root = params.project_root;
    inputs.resume = params.resume;
    inputs.withheld_tools = params.withheld_tools;
    if (!params.signal_context.empty()) {
        // Capped and framed like any plugin section: the text is the
        // subscribed channels' own instructions (an MCP server's, say), so it
        // gets no unbounded or unmarked place in the tail either. Rendered
        // once and kept: the subscriptions are the session's, fixed at
        // creation.
        ContextSection signals{"Signal channels", std::move(params.signal_context), ""};
        inputs.signal_section =
            registries_.context_contributors != nullptr
                ? registries_.context_contributors->RenderCoreSection(
                      kSignalContextPriority, std::move(signals), params.session_id)
                : RenderedContextSection{kSignalContextPriority, RenderContextSection(signals)};
        params.signal_context.clear();
    }
    params.project_context = RenderContextTail(
        inputs, preset, params.run_mode_override.value_or(preset.run_mode));
    params.render_context = [this, inputs = std::move(inputs)](
                                const AgentPreset& next, tools::PermissionRunMode run_mode) {
        return RenderContextTail(inputs, next, run_mode);
    };
}

std::string SessionRegistry::RenderContextTail(const ContextTailInputs& inputs,
                                               const AgentPreset& preset,
                                               tools::PermissionRunMode run_mode) const {
    std::vector<RenderedContextSection> sections;
    if (registries_.context_contributors != nullptr) {
        ContextRequest request;
        request.session_id = inputs.session_id;
        request.launched_by_session_id = inputs.launched_by_session_id;
        request.project_root = inputs.project_root;
        request.preset_name = preset.key;
        request.resume = inputs.resume;
        // What the session's executor runs on (Session's constructor builds
        // it from the same three, and a switch replaces the two policies).
        request.run_mode = run_mode;
        request.permission_policy = &preset.permission_mode;
        request.permission_models = &PermissionModelsFor(preset);
        request.permissions_narrowed =
            preset.permission_mode.operator_only != nullptr;
        if (registries_.tools != nullptr) {
            // Exactly what the request's tools array will carry
            // (RequestBuilder builds it from the same function).
            for (const auto& definition :
                 OfferedToolDefinitions(preset, *registries_.tools, inputs.withheld_tools)) {
                const std::string key(registries_.tools->PermissionKeyFor(definition.name));
                request.tool_keys.emplace_back(key);
                // A tool's write and read rules (bash_redirect, bash_read)
                // govern which files it may touch, so the brief describes
                // them beside the tool.
                if (const auto tool = registries_.tools->Find(definition.name)) {
                    if (const auto rule = tool->write_rule(); !rule.empty()) {
                        request.tool_keys.emplace_back(registries_.tools->SiblingKey(key, rule));
                    }
                    if (const auto rule = tool->read_rule(); !rule.empty()) {
                        request.tool_keys.emplace_back(registries_.tools->SiblingKey(key, rule));
                    }
                }
            }
        }
        // The tool-source groups the preset names (an MCP server's, an SDK
        // toolset's), by group prefix: their tools reach the request through
        // the live groups, not the list above, and may arrive after this
        // renders -- but the model governing them is bound now, and the
        // prefix is a key it claims, so its rules are described with the
        // rest. A group no bound model claims has nothing to describe.
        if (registries_.tool_sources != nullptr) {
            for (const auto& [source_name, members] : preset.tool_sources) {
                const auto source = registries_.tool_sources->Find(source_name);
                if (source == nullptr) continue;
                for (const auto& member : members) {
                    std::string group = source->GroupOf(member);
                    if (group.empty() ||
                        tools::FindClaimant(*request.permission_models, group) == nullptr) {
                        continue;
                    }
                    if (std::find(request.tool_keys.begin(), request.tool_keys.end(), group) !=
                        request.tool_keys.end()) {
                        continue;
                    }
                    request.tool_keys.push_back(std::move(group));
                }
            }
        }
        sections =
            registries_.context_contributors->RenderSections(request, preset.context_contributors,
                                                             &preset.plugin_states);
    }
    if (inputs.signal_section) sections.push_back(*inputs.signal_section);
    return JoinContextSections(std::move(sections));
}

ResumeSeed SessionRegistry::LoadResumeSeed(const std::string& session_id,
                                           std::optional<llm::Message>& pending_repair) {
    // RESUME: load the stored transcript as the loop's working history. Loaded,
    // not replayed -- everything below appends NEW messages at MAX(seq) + 1, so
    // the stored rows must not go through the store again or the transcript
    // would duplicate itself.
    //
    // Two load paths. A persisted compaction CHECKPOINT (the cached view the
    // live session left behind) means the working set is [summary + tail]:
    // reconstructing it costs no provider call and stays bounded by the KEPT
    // context rather than the transcript, which is the difference between
    // resuming a session that compacted four times over 3M tokens and trying
    // to summarize half of a 3M-token history through one model window. No
    // checkpoint (never compacted, or a pre-checkpoint session) falls back to
    // the full-transcript load.
    ResumeSeed seed;
    const auto checkpoint = db_.LoadCompactionCheckpoint(session_id);
    if (checkpoint) {
        seed.history.push_back(checkpoint->summary);
        for (auto& stored : history_reader_->LoadAfter(session_id, checkpoint->boundary_seq)) {
            if (!seed.first_persisted_seq) seed.first_persisted_seq = stored.seq;
            seed.history.push_back(std::move(stored.message));
        }
        seed.head_is_summary = true;
        // The loop drops the thinking of the messages the fold kept, as the
        // live fold did (AgentLoop::DropStaleThinking).
        seed.kept_through_seq = checkpoint->at_seq;
        if (!seed.first_persisted_seq) {
            // Empty tail: the boundary is still exactly where the persisted
            // portion will resume on the next append.
            seed.first_persisted_seq = checkpoint->boundary_seq + 1;
        }
        logger_.info("session {}: resuming from compaction checkpoint (covers seq <= {})",
                     session_id, checkpoint->boundary_seq);
    } else {
        for (auto& stored : history_reader_->LoadAll(session_id)) {
            if (!seed.first_persisted_seq) seed.first_persisted_seq = stored.seq;
            seed.history.push_back(std::move(stored.message));
        }
    }

    // A session cancelled mid-tool-execution -- or a process killed between
    // the assistant append and the tool-results append -- ends with an
    // unanswered tool_use, which no provider accepts. Synthesize the
    // missing error results as one REAL message (persisted like any other
    // append, but not from HERE -- see pending_repair's doc comment) rather
    // than refusing to resume: cancellation is ordinary, and the transcript
    // stays an exact, valid prefix either way. The repair appends at
    // MAX(seq)+1, so a checkpoint boundary (which only covers earlier seqs)
    // is unaffected by it.
    if (auto repair = synthesize_missing_tool_results(seed.history)) {
        logger_.info(
            "session {}: stored transcript ends mid tool call; appending synthesized "
            "error results before resuming",
            session_id);
        seed.history.push_back(*repair);
        pending_repair = std::move(repair);
    }
    return seed;
}

void SessionRegistry::ApplyConstructorWiring(SessionParams& params) {
    params.environment.presets = &presets_;
    params.environment.retention = retention_access_.get();
    params.environment.compaction_strategies = registries_.compaction_strategies;
    params.environment.compaction_strategy = &compaction_strategy_;
    params.environment.tool_sources = registries_.tool_sources;
    params.environment.provider_resolver = &resolver_;
    // Children get the whole command registry. Commands are a person's
    // control channel, never a model's, and a person in a child's tab runs
    // them as in any session: a child's role is its own preset anyway, so
    // an /agent there widens nothing its parent holds.
    params.environment.commands = registries_.commands;
    params.environment.project_commands = project_commands_;
    params.environment.reloadables = registries_.reloadables;
    params.launched_sessions = [this, id = params.session_id] { return LaunchedBy(id); };
}

std::vector<std::string> SessionRegistry::LaunchedBy(const std::string& launcher_id) const {
    std::vector<std::shared_ptr<Session>> launched;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [id, session] : sessions_) {
            if (!session->terminated() && session->info().launched_by_session_id == launcher_id) {
                launched.push_back(session);
            }
        }
    }
    // Names read outside the registry lock: info_snapshot takes the session's.
    std::vector<std::string> names;
    for (const auto& session : launched) {
        const SessionInfo info = session->info_snapshot();
        names.push_back(info.name.empty() ? info.session_id : info.name);
    }
    return names;
}

bool SessionRegistry::PublishSession(const std::string& session_id,
                                     const std::shared_ptr<Session>& session,
                                     SignalRouter* signal_router,
                                     const std::vector<std::string>& signal_selectors,
                                     bool signal_resume) {
    // Logged after the unlock, as ReapOnce does: the sink may block on I/O.
    std::vector<std::string> warnings;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return false;
        // Signal subscriptions register HERE, inside the same critical section
        // that makes the session findable in sessions_ -- not afterward from
        // the RPC layer. ApplySignals already validated every selector before
        // the DB row/Session existed, so Subscribe here cannot fail for a
        // reason a client could have avoided; a failure is logged, not
        // surfaced, exactly like the RPC-layer code this replaces. This closes
        // the TOCTOU window where an internal signal addressed to session_id,
        // sent the instant after CreateSession's response, found no subscriber
        // even though the request that minted the id had already declared one.
        if (signal_router != nullptr && !signal_selectors.empty()) {
            if (signal_resume) signal_router->Unsubscribe(session_id);
            for (const auto& selector : signal_selectors) {
                std::string error;
                if (!signal_router->Subscribe(session, selector, error)) {
                    warnings.push_back("subscribing '" + selector + "' failed: " + error);
                }
            }
        }
        // The RESERVATION made at the top of CreateResolved is what guarantees
        // exclusivity -- no other construction can be in flight for this id,
        // and no live session carries it. Inserting and releasing the claim in
        // the same critical section leaves no window between the two states.
        sessions_[session_id] = session;
        // In the same section: a watcher told of it finds it in sessions_. A
        // failure (allocation) costs the session its watchers, never its start.
        try {
            JoinStatusHub(*session);
        } catch (...) {
            warnings.emplace_back("the status hub could not take it");
        }
        reserved_.erase(session_id);
    }
    reservations_cv_.notify_all();
    for (const auto& warning : warnings) logger_.warn("session {}: {}", session_id, warning);
    return true;
}

std::shared_ptr<tools::GrantSet> SessionRegistry::GrantsForUnit(
    const std::string& root_session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = unit_grants_.find(root_session_id);
    return it == unit_grants_.end() ? nullptr : it->second.grants;
}

std::shared_ptr<tools::GrantSet> SessionRegistry::HoldUnitGrants(
    const std::string& root_session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    UnitGrants& unit = unit_grants_[root_session_id];
    if (unit.grants == nullptr) unit.grants = std::make_shared<tools::GrantSet>();
    ++unit.holders;
    return unit.grants;
}

void SessionRegistry::ReleaseUnitGrants(const std::string& root_session_id) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = unit_grants_.find(root_session_id);
    if (it == unit_grants_.end()) return;
    // The last session of the unit gone: so are its approvals. Bounded by
    // the units with a session open.
    if (--it->second.holders == 0) unit_grants_.erase(it);
}

std::shared_ptr<Session> SessionRegistry::Find(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = sessions_.find(session_id);
    return it == sessions_.end() ? nullptr : it->second;
}

std::vector<std::string> SessionRegistry::LiveSessionIds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> ids;
    ids.reserve(sessions_.size());
    for (const auto& [id, session] : sessions_) ids.push_back(id);
    return ids;
}

std::size_t SessionRegistry::ChildCount(const std::string& owner_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ChildCountLocked(owner_id);
}

std::vector<std::string> SessionRegistry::OwnedBy(const std::string& owner_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> owned;
    for (const auto& [id, session] : sessions_) {
        if (!session->terminated() && session->owned() &&
            session->owner_session_id() == owner_id) {
            owned.push_back(id);
        }
    }
    return owned;
}

std::size_t SessionRegistry::ChildCountLocked(const std::string& owner_id) const {
    // OWNED sessions only. Two states end that: the session terminated
    // (reaped or stream-closed), or its task's seeded turn finished (a
    // finished child stays in the map until its client's stream closes it,
    // and what a person runs in it then is not its owner's).
    std::size_t count = 0;
    for (const auto& [id, session] : sessions_) {
        if (session->terminated() || !session->owned()) continue;
        if (session->owner_session_id() != owner_id) continue;
        ++count;
    }
    return count;
}

void SessionRegistry::AnnounceToLaunchers(const SessionInfo& run, const SessionEvent& event) {
    if (run.launched_by_session_id.empty()) return;
    std::vector<std::string> above{run.launched_by_session_id};
    if (run.depth > 1) {
        try {
            above = db_.LauncherChain(run.session_id);
        } catch (const std::exception& e) {
            logger_.warn("session {}: reading its launch chain failed: {}", run.session_id,
                         e.what());
        }
        if (above.size() > static_cast<std::size_t>(run.depth)) {
            above.resize(static_cast<std::size_t>(run.depth));
        }
    }
    // A refusal is a launcher ending meanwhile (a cascade ends it first):
    // nobody is left on that stream to tell.
    for (const auto& id : above) {
        if (const auto session = Find(id)) (void)session->EmitEvent(event);
    }
}

void SessionRegistry::Terminate(const std::string& session_id) { TerminateIf(session_id, ""); }

void SessionRegistry::TerminateIf(const std::string& session_id, const std::string& owner_id) {
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(session_id);
        if (it == sessions_.end()) return;
        // Claimed under the lock it was found under: between the cascade's
        // snapshot and here the run may have finished its task, been given
        // one by another session, or been replaced under its id by a resume
        // -- none of which is the owner's to end any more.
        if (!owner_id.empty() &&
            (!it->second->owned() || it->second->owner_session_id() != owner_id)) {
            return;
        }
        session = it->second;
        sessions_.erase(it);
        // The session is leaving the registry for good: without this, its
        // quiescent_since_ entry would outlive it forever -- the map grows
        // once per explicitly terminated session and is only otherwise
        // pruned for sessions the reaper itself collects.
        quiescent_since_.erase(session_id);
        idle_marks_.erase(session_id);
        // Same reasoning for the signal router's subscription entry: absent
        // this, subs_ only ever shrank on a resume, so a session that
        // terminates normally leaked its entry for the life of the process.
        if (signal_router_ != nullptr) signal_router_->Unsubscribe(session_id);
        reserved_.insert(session_id);
    }
    // Terminate() joins the worker, so it runs OUTSIDE the lock: a worker
    // blocked on a permission prompt takes a moment to unwind, and holding the
    // registry lock through that would stall every other session's lookups.
    TerminateReserved(session);
}

void SessionRegistry::AfterTerminated(const Session& session, bool was_owned) {
    const SessionInfo& info = session.info();
    // The runs it owned, AFTER its own teardown: its worker is joined, so it
    // starts no more of them, and a blocking spawn it was waiting on has
    // already been ended by its own cancel. Each goes through Terminate, so
    // the cascade reaches theirs in turn; one that throws does not stop the
    // rest.
    for (const auto& owned : OwnedBy(info.session_id)) {
        logger_.info("session {}: ended with its owner {}", owned, info.session_id);
        try {
            TerminateIf(owned, info.session_id);
        } catch (const std::exception& e) {
            logger_.warn("session {}: ending it with its owner threw: {}", owned, e.what());
        }
    }
    // One end for the streams above it: the session's, Cancelled when it was
    // owned (a task pending or running, cut short; the task's own end skips
    // announcing once the session is terminating), else Unknown.
    // Its latest launch's end -- or, for one not launched in this server's
    // life (resumed, reopened), an end newer than any launch a client knows:
    // a 0 would read as old news.
    if (!info.launched_by_session_id.empty()) {
        const std::uint64_t generation = session.launch_generation() != 0
                                             ? session.launch_generation()
                                             : NextLaunchGeneration();
        AnnounceToLaunchers(info, SessionEvent{SessionLaunchEnded{
                                      info.session_id, info.launched_by_session_id,
                                      info.root_session_id,
                                      was_owned ? llm::StopReason::Cancelled
                                                : llm::StopReason::Unknown,
                                      /*session_ended=*/true, generation}});
    }
}

void SessionRegistry::TerminateReserved(const std::shared_ptr<Session>& session,
                                        bool keep_reserved) {
    // The reservation goes whatever Terminate() does: a throw (a failed
    // join) used to leave the id reserved forever, and TerminateAll's wait
    // for an empty reserved_ never returned.
    const auto release = [this, &session, keep_reserved] {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!keep_reserved) reserved_.erase(session->info().session_id);
        reservations_cv_.notify_all();
    };
    // A session leaving the registry may be the last thing keeping its
    // class-0 transcript (or a finished group's) from expiring -- whether or
    // not its teardown threw.
    const bool was_owned = session->owned();
    std::exception_ptr failure;
    try {
        session->Terminate();
    } catch (...) {
        failure = std::current_exception();
    }
    LeaveRegistry(*session);
    // Before the id is released: TerminateAll waits for every reservation,
    // so a cascade still running here never outlives the registry. Also
    // after a throwing teardown: the session is out of the registry either
    // way, and what it owned must not outlive it.
    try {
        AfterTerminated(*session, was_owned);
    } catch (const std::exception& e) {
        logger_.warn("session {}: ending what it owned failed: {}", session->info().session_id,
                     e.what());
    } catch (...) {
        logger_.warn("session {}: ending what it owned failed", session->info().session_id);
    }
    release();
    if (sweeper_ != nullptr) sweeper_->Wake();
    if (failure) std::rethrow_exception(failure);
}

bool SessionRegistry::ReleaseForResume(const std::string& session_id) {
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(session_id);
        // Not open, and not being opened or removed either: nothing to
        // close. Claimed by another resume or a removal, the id is not this
        // one's -- and a failed resume's CancelResumeHandoff must never drop
        // the other's handoff.
        if (it == sessions_.end()) {
            return reserved_.count(session_id) == 0 && resume_handoff_.count(session_id) == 0;
        }
        // The reaper's own rule, checked under the same lock it is checked
        // under there: a session someone is attached to, or one with work in
        // flight, is not this resume's to close.
        if (!DetachedQuiescentLocked(session_id, *it->second, LiveChildCountsLocked())) {
            return false;
        }
        session = it->second;
        sessions_.erase(it);
        quiescent_since_.erase(session_id);
        idle_marks_.erase(session_id);
        if (signal_router_ != nullptr) signal_router_->Unsubscribe(session_id);
        reserved_.insert(session_id);
    }
    logger_.info("session {}: detached and idle; closing it for resume", session_id);
    // Not TerminateReserved: the reservation is the resume's now (see the
    // header), and no sweep is woken for a session about to reopen.
    try {
        session->Terminate();
    } catch (...) {
        // The resume is off: the session ends as any other does -- what it
        // owned with it, its id released, a sweep woken.
        const auto failure = std::current_exception();
        try {
            TerminateReserved(session);
        } catch (...) {
            // Its second teardown's own throw; the first is the one reported.
        }
        std::rethrow_exception(failure);
    }
    // Ended until the resume rejoins it.
    LeaveRegistry(*session);
    // Handed over only now, the old session torn down: until here the id is
    // merely reserved, so a second resume racing this one is refused as
    // "already open" instead of taking the handoff and publishing a new
    // Session while the old one still unwinds on the same transcript.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resume_handoff_.insert(session_id);
    }
    return true;
}

void SessionRegistry::CancelResumeHandoff(const std::string& session_id) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (resume_handoff_.erase(session_id) == 0) return;
        reserved_.erase(session_id);
    }
    reservations_cv_.notify_all();
    if (sweeper_ != nullptr) sweeper_->Wake();
}

std::shared_ptr<Session> SessionRegistry::AwaitReopened(const std::string& session_id,
                                                        const Session* previous,
                                                        std::chrono::milliseconds limit,
                                                        std::chrono::milliseconds poll,
                                                        const std::function<bool()>& stop) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        if (const auto it = sessions_.find(session_id);
            it != sessions_.end() && it->second.get() != previous && !it->second->terminated()) {
            return it->second;
        }
        // Only a reservation can still turn into a session under this id;
        // with none the end was final.
        if (reserved_.count(session_id) == 0 && resume_handoff_.count(session_id) == 0) {
            return nullptr;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline || (stop && stop())) return nullptr;
        reservations_cv_.wait_for(lock, std::min<std::chrono::steady_clock::duration>(
                                            poll, deadline - now));
    }
}

void SessionRegistry::TerminateAll() {
    std::vector<std::shared_ptr<Session>> doomed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        for (auto& [id, session] : sessions_) {
            doomed.push_back(session);
            if (signal_router_ != nullptr) signal_router_->Unsubscribe(id);
        }
        sessions_.clear();
        quiescent_since_.clear();
        idle_marks_.clear();
    }
    // Each one whatever the one before did: a throwing teardown (a failed
    // join) must not leave the rest running, or watched as live.
    std::exception_ptr failure;
    for (auto& session : doomed) {
        try {
            session->Terminate();
        } catch (...) {
            if (!failure) failure = std::current_exception();
        }
        LeaveRegistry(*session);
    }
    if (failure) {
        logger_.warn("TerminateAll: a session's teardown threw; the rest were ended");
    }
    // A construction that reserved before the close is refused at its publish
    // and unwinds on its own thread (a spawning parent's worker has already
    // been joined above, so it is not one of them). Waiting it out is what
    // lets the caller tear down what that construction still touches.
    std::unique_lock<std::mutex> lock(mutex_);
    reservations_cv_.wait(lock, [this] { return reserved_.empty(); });
}

std::unordered_map<std::string, std::size_t> SessionRegistry::LiveChildCountsLocked() const {
    // One O(n) pass: ChildCountLocked rescans the whole map, and calling it
    // once per session made a sweep O(n^2) under the held mutex. A parent
    // absent from the result has zero live children.
    std::unordered_map<std::string, std::size_t> counts;
    for (const auto& [id, session] : sessions_) {
        if (session->terminated() || !session->owned()) continue;
        ++counts[session->owner_session_id()];
    }
    return counts;
}

// ALL of these must hold, and each one protects in-flight work that reaping
// would kill:
//   ever_attached -- the attach guard owns never-attached sessions; this rule
//     owns everyone else.
//   no subscribers -- an attached client IS the reason to keep the session;
//     detachment starts the clock.
//   settled -- no turn in flight, no queued work, and no wake owed from
//     outside the worker (a pending injection it would wake for, a steer
//     waiting on its flush). A worker parked on a permission prompt counts as
//     busy (it is mid-turn), so unattended prompts are never reaped.
//   no live background tasks -- reaping would killpg them.
//   no owned runs -- a reaped owner loses the run's completion injection.
bool SessionRegistry::DetachedQuiescentLocked(
    const std::string& session_id, const Session& session,
    const std::unordered_map<std::string, std::size_t>& live_child_counts) const {
    // No live task before settled: a task stages its result before it
    // reports its end, so one ending between the two reads has its result
    // queued for the later settled() to see -- the other order read
    // neither.
    return session.ever_attached() && !session.has_subscribers() &&
           session.background_tasks_live() == 0 && session.settled() &&
           live_child_counts.find(session_id) == live_child_counts.end();
}

bool SessionRegistry::SettledLocked(
    const std::string& session_id, const Session& session,
    const std::unordered_map<std::string, std::size_t>& live_child_counts) const {
    // The live count before settled(), as DetachedQuiescentLocked reads them.
    return !session.terminated() && session.background_tasks_live() == 0 && session.settled() &&
           live_child_counts.find(session_id) == live_child_counts.end();
}

bool SessionRegistry::AnySessionHolds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto live_child_counts = LiveChildCountsLocked();
    for (const auto& [id, session] : sessions_) {
        // A never-attached session is owned by its attach guard, and holds
        // the process until the guard reaps it.
        if (!session->ever_attached()) return true;
        if (!DetachedQuiescentLocked(id, *session, live_child_counts)) return true;
    }
    return false;
}

std::chrono::milliseconds SessionRegistry::ReapInterval() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A fraction of the guard keeps every deadline within one tick of its
    // target without a timer per session. Floored: a test or direct
    // construction that bypasses the settings parser must not turn this into
    // a 0ms wait that spins the thread under the registry mutex.
    return std::max(initial_attach_guard_ / kReapTicksPerAttachGuard, kMinReapInterval);
}

void SessionRegistry::ReapOnce() {
    std::vector<std::shared_ptr<Session>> doomed;
    std::vector<std::shared_ptr<Session>> settled;
    // Log lines are composed under the lock but emitted after it: the logger
    // sink can block on I/O, and every other registry operation would queue
    // behind the sweep.
    std::vector<std::string> logs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto live_child_counts = LiveChildCountsLocked();
        const auto now = std::chrono::steady_clock::now();
        const auto reap = [&](auto& it, std::string message) {
            logs.push_back(std::move(message));
            doomed.push_back(it->second);
            quiescent_since_.erase(it->first);
            idle_marks_.erase(it->first);
            if (signal_router_ != nullptr) signal_router_->Unsubscribe(it->first);
            reserved_.insert(it->first);
            it = sessions_.erase(it);
        };
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            const auto& session = it->second;
            // The attach guard exists for sessions a CLIENT owes a stream: one
            // that created a session and never opened it. An owned run is its
            // owner's, not a client's -- a blocking spawn waits on it with
            // nobody attached, and killing it mid-turn at the guard deadline
            // fails the owner's tool call or silently loses a non-blocking
            // run's result. A child is collected once its task has FINISHED
            // (its result is delivered by then).
            // Settled too, as the detached-idle rule below requires: work a
            // never-attached session runs (a fork's first instruction, a
            // wake) is finished, not killed mid-turn; the session is
            // collected at the first sweep after it settles -- or at once
            // when it already ended on its own.
            const bool is_child = session->info().depth > 0;
            if (!session->owned() && !session->ever_attached() &&
                (now - session->created_at()) > initial_attach_guard_ &&
                (session->terminated() || SettledLocked(it->first, *session, live_child_counts))) {
                reap(it, "session " + it->first +
                             (is_child ? ": finished child session was never attached; collecting"
                                       : ": no client attached within the guard period; "
                                         "terminating"));
                continue;
            }
            // SessionIdleEvent, for whoever is attached. Only attached
            // sessions: the mark resets on detach, so a client attaching
            // later hears the next settle rather than none.
            // The generation read on both sides of settled: a busy span
            // between the reads leaves its settle to the next sweep, instead
            // of this one announcing it under a generation it never saw.
            const auto generation = session->busy_generation();
            if (session->has_subscribers() &&
                SettledLocked(it->first, *session, live_child_counts)) {
                if (session->busy_generation() == generation) {
                    const auto [mark, first] = idle_marks_.try_emplace(it->first, generation);
                    if (first || mark->second != generation) {
                        mark->second = generation;
                        settled.push_back(session);
                    }
                }
            } else {
                idle_marks_.erase(it->first);
            }
            if (!DetachedQuiescentLocked(it->first, *session, live_child_counts)) {
                quiescent_since_.erase(it->first);
                ++it;
                continue;
            }
            const auto since = quiescent_since_.find(it->first);
            if (since == quiescent_since_.end()) {
                quiescent_since_.emplace(it->first, now);
                ++it;
                continue;
            }
            const auto quiet_for = now - since->second;
            // From the later of the two: a sweep that missed a brief attach
            // keeps the older quiescence stamp.
            const auto detached_for = now - session->detached_at();
            // A child whose task is over, once nobody shows it, is collected
            // as one never shown is -- after the same guard: the TTL keeps a
            // session a person may come back to, and a finished run is
            // resumed from its transcript like any stored one. Without this,
            // a child a client once showed stayed live for the whole TTL after
            // its siblings had ended. The guard gives a launcher's continue,
            // which finds the child and then starts its task, the window the
            // never-shown rule gives it. A paused child goes too: its pause,
            // what it owes and what arrived are all stored, and its reopen
            // is paused again.
            if (is_child && !session->owned() && quiet_for >= initial_attach_guard_ &&
                detached_for >= initial_attach_guard_) {
                reap(it, "session " + it->first +
                             ": finished child session was detached; collecting");
                continue;
            }
            // The TTL counts from the later of the two as well: a brief
            // attach between sweeps restarts it.
            if (reaper_config_.detached_idle_ttl.count() > 0 &&
                std::min(quiet_for, detached_for) >= reaper_config_.detached_idle_ttl) {
                reap(it, "session " + it->first + ": detached and quiescent for " +
                             std::to_string(reaper_config_.detached_idle_ttl.count()) +
                             "s; terminating");
            } else {
                ++it;
            }
        }
    }
    for (const auto& message : logs) logger_.warn("{}", message);
    // Each on its own: a teardown that throws (TerminateReserved releases
    // its id and rethrows) must not leave the rest reserved and running --
    // TerminateAll would wait on their reservations forever.
    for (auto& session : doomed) {
        try {
            TerminateReserved(session);
        } catch (const std::exception& e) {
            logger_.warn("session {}: reaping it threw: {}", session->info().session_id, e.what());
        } catch (...) {
            logger_.warn("session {}: reaping it threw", session->info().session_id);
        }
    }
    // Outside the lock like the rest; the sink never blocks, and refuses only
    // a session terminating meanwhile, which says so with its own event.
    for (auto& session : settled) session->EmitEvent(SessionEvent{SessionIdle{}});
}

std::size_t SessionRegistry::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.size();
}

}  // namespace minimal::agent
