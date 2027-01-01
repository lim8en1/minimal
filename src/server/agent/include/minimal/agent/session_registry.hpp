#pragma once

// Owns every live session, and runs the lifetime rules: the initial-attach
// guard, the detached-idle reaper, and the process idle exit.
//
// THE GUARD IS A SAFETY NET, NOT A DESIGNED FLOW. Attaching to a session --
// including an owned run announced by SessionLaunchedEvent -- is a client
// protocol obligation. The rule is not "unattached => terminate", because a
// subagent emits events before its tab attaches; it is "never-yet-attached =>
// terminate after a short grace period", which only fires against a client that
// failed its obligation. Once a session has been attached, stream drop is what
// DETACHES it (S5): the session outlives its clients and is collected by the
// detached-idle reaper only after it has been fully quiescent for
// sessions.detached_idle_ttl_seconds. See ARCHITECTURE.md "Session lifetime".

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/context_contributor.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/agent/provider_resolver.hpp"
#include "minimal/agent/retention_access.hpp"
#include "minimal/agent/retention_sweeper.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/agent/session_status_hub.hpp"
#include "minimal/common/live_value.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/periodic_task.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/agent/host_registries.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/session/session_reader.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/config/policy.hpp"

namespace minimal::agent {

// Thrown by Create/CreateResolved when params.session_id names a session that
// is already open -- or is being constructed RIGHT NOW by a concurrent call.
// The registry reserves the id under its mutex before any construction work
// runs, so the loser fails BEFORE the transcript load, the torn-tail repair
// append, or any other side effect. The RPC layer maps this to ALREADY_EXISTS
// (a duplicate resume is the client's doing) rather than FAILED_PRECONDITION
// (which it reserves for configuration errors).
class SessionAlreadyOpen : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class SessionRegistry {
public:
    // S5 lifetime policy, fixed at construction (Options::reaper). Every
    // duration here is a settings.json value (SessionSettings /
    // ServerSettings) with a documented default; nothing at the use site is
    // hardcoded.
    struct ReaperConfig {
        // The never-attach guard (sessions.initial_attach_guard_seconds).
        std::chrono::milliseconds initial_attach_guard = config::kDefaultInitialAttachGuard;
        // A fully quiescent detached session (no subscribers, no turn in
        // flight, no live background tasks, no subagent children) is
        // terminated after being quiescent this long. Collecting a quiescent
        // session is lossless: the transcript stays in SQLite, and re-attach
        // becomes resume. 0 = never reap detached sessions -- except a
        // quiescent subagent's session whose task has finished (paused or
        // not: the pause is stored), which goes initial_attach_guard after
        // the last client let it go, whatever this says.
        std::chrono::seconds detached_idle_ttl = config::kDefaultDetachedIdleTtl;
    };

    // Fills a session's transport-facing SessionParams -- transport, permission
    // checker (advisor-composed when one was selected), confirmation and ask
    // brokers -- once per session, after unattended_prompt_timeout resolved.
    // Production passes rpc::FinishSessionWiring; agent/ never names rpc/.
    using SessionWiring = std::function<void(SessionParams&)>;

    // Everything the process wires once at startup, injected at construction so a
    // registry is complete (and its configuration immutable) from the moment it
    // exists -- these used to be six post-construction setters that main called
    // one by one, in an order nothing enforced, while tests flipped them mid-life.
    struct Options {
        // S5 lifetime policy (sessions.* / server.* settings; nothing at the use
        // site is hardcoded).
        ReaperConfig reaper;
        // The project-scoped half of the command catalog. Optional: unset means
        // every session's project_commands is null, and Dispatch never sees a
        // project registry -- global commands work exactly as before.
        const commands::ProjectCommandSource* project_commands = nullptr;
        // The process-wide signal router, so every path that removes a session
        // from the map -- Terminate, TerminateAll, the reaper's sweeps -- can also
        // erase its subscription entry (otherwise a normally-terminated session
        // left its entry behind for the life of the process), and every session
        // created gets the router's default subscriptions. Optional: unset
        // (tests) means no signal cleanup runs and no defaults apply.
        SignalRouter* signal_router = nullptr;
        // compaction.compaction_model (settings.json): a <provider>/<model> reference resolved
        // ONCE against providers.json and the shared provider cache and stamped
        // into the loop config, so every session compacts on it. Empty or
        // unresolvable = compact on each session's own model (a failure is a
        // warning, never fatal: losing the cheap summarizer is a cost regression,
        // not a broken harness).
        std::string compaction_model;
        // sessions.unattended_prompt_timeout_seconds, applied through the same
        // CreateResolved funnel. Zero means every prompt waits forever.
        std::chrono::milliseconds prompt_timeout{0};
        // settings sessions.retention_*: when set, the registry runs the
        // RetentionSweeper (startup, every session leaving, periodically).
        // Unset (tests that do not exercise retention): no sweeper.
        std::optional<config::RetentionSettings> retention;
        std::chrono::milliseconds retention_sweep_interval = kRetentionSweepInterval;
        // core.pending_tasks: each retention pass is pending while it runs.
        // Optional: unset, a pass holds nothing up.
        lifetime::PendingTaskService* pending_tasks = nullptr;
        // The status hub's bounds (agent/policy.hpp); tests shrink them to
        // reach a watcher's overflow.
        StatusHubLimits status_limits;
    };

    static Options GuardOnly(std::chrono::milliseconds initial_attach_guard) {
        Options options;
        options.reaper.initial_attach_guard = initial_attach_guard;
        return options;
    }

    // `registries`: tools, providers and observers are required (throws
    // std::invalid_argument when null). commands, compaction_strategies,
    // context_contributors and hooks are optional: null means sessions get no
    // command surface, only the built-in compaction, no contributed context
    // sections, and no hook dispatch. `wire_session` is required.
    SessionRegistry(const AgentPresetRegistry& presets, SessionWiring wire_session,
                    const plugins::HostRegistries& registries, session::SessionDatabase& db,
                    LoopConfig loop_config, common::Logger& logger, Options options);
    // Default options (a nested type's default member initializers cannot appear
    // in a default argument of its enclosing class's constructor).
    SessionRegistry(const AgentPresetRegistry& presets, SessionWiring wire_session,
                    const plugins::HostRegistries& registries, session::SessionDatabase& db,
                    LoopConfig loop_config, common::Logger& logger)
        : SessionRegistry(presets, std::move(wire_session), registries, db,
                          std::move(loop_config), logger, Options{}) {}
    // For callers that vary only the never-attach guard (tests mostly).
    SessionRegistry(const AgentPresetRegistry& presets, SessionWiring wire_session,
                    const plugins::HostRegistries& registries, session::SessionDatabase& db,
                    LoopConfig loop_config, common::Logger& logger,
                    std::chrono::milliseconds initial_attach_guard)
        : SessionRegistry(presets, std::move(wire_session), registries, db,
                          std::move(loop_config), logger, GuardOnly(initial_attach_guard)) {}
    ~SessionRegistry();

    SessionRegistry(const SessionRegistry&) = delete;
    SessionRegistry& operator=(const SessionRegistry&) = delete;

    // The session row must already exist in the database -- params.session_id
    // names it -- because the database is what mints session ids. See
    // SessionServiceImpl::CreateSession, which owns that ordering.
    //
    // Throws std::runtime_error naming the problem: an unknown preset, or a
    // providers.json entry whose `provider` kind no loaded plugin registered.
    // Both are configuration errors the caller must be able to report back as
    // such, not conditions to paper over with a null provider.
    std::shared_ptr<Session> Create(SessionParams params);

    // SESSION FORK: creates a new top-level session whose store was seeded by
    // SessionDatabase::ForkSession (the caller or this method owns that call
    // ordering -- here the fork transaction runs first, then the session is
    // created through Create with resume=true, so the existing resume machinery
    // seeds the working set: [summary + tail] via a copied compaction
    // checkpoint, occupancy reseeding, and the pre-first-call compact).
    //
    // The fork point is the source's active transcript as it stands
    // (SessionDatabase::ForkSession). A non-empty instruction is submitted as
    // the fork's first user turn.
    //
    // agent_preset / model / run_mode override the SOURCE's values when set;
    // unset means the fork runs exactly what the source was running. Refuses a
    // subagent source (the store does, atomically). Throws the same error
    // families as Create; on a throw AFTER the fork transaction committed, the
    // minted child row is deleted so a failed fork leaves nothing behind.
    std::shared_ptr<Session> ForkSession(const std::string& source_session_id,
                                         const std::string& name, const std::string& instruction,
                                         const std::optional<config::ModelRef>& model,
                                         const std::optional<std::string>& agent_preset,
                                         std::optional<tools::PermissionRunMode> run_mode);

    // Same as Create(), but the caller supplies the ALREADY RESOLVED preset
    // instead of having it looked up by params.agent_preset. Starting a child
    // session is the consumer (ChildSessions::Start): it adapts the resolved
    // preset first (the starter's prompt prefix, the start's round bound), and
    // no name-based lookup could express that. A resume is the other
    // (session_launch): it builds from the preset its preflight resolved.
    // params.agent_preset still names the preset for the database row and for
    // SessionInfo.
    //
    // max_turns_override bounds the child's tool rounds (a child's whole life
    // is one RunTurn); nullopt keeps the registry-wide LoopConfig value, which
    // is 0 -- unbounded -- unless the starter says otherwise.
    std::shared_ptr<Session> CreateResolved(SessionParams params, AgentPreset preset,
                                            std::optional<int> max_turns_override = std::nullopt);

    std::shared_ptr<Session> Find(const std::string& session_id) const;
    // Every session open in this process, subagents included, in no order.
    std::vector<std::string> LiveSessionIds() const;

    // The model -> provider path every session uses. Borrowed by
    // SessionSupportService so a plugin-configured model lands on the same
    // shared instances. The registry outlives every session and service call.
    ProviderResolver& resolver() { return resolver_; }
    const AgentPresetRegistry& presets() const { return presets_; }

    // settings.json compaction.compaction_strategy, saved from /config: every
    // session created from now on -- a new tab, a resume, a child -- starts
    // with it, and a running one takes it at its /reload. The caller checked
    // that it names a registered strategy. Any thread.
    void SetCompactionStrategy(std::string name) { compaction_strategy_.Set(std::move(name)); }
    std::string compaction_strategy() const { return *compaction_strategy_.Get(); }

    // The live sessions `owner_id` OWNS now (Session::owned): their task is
    // running for it -- the ones that keep it from being idle. A child whose
    // task has finished, its tab still open, is no longer owned.
    std::size_t ChildCount(const std::string& owner_id) const;
    std::vector<std::string> OwnedBy(const std::string& owner_id) const;
    // The live sessions `launcher_id` launched -- owned or not -- by name
    // (their id when unnamed).
    std::vector<std::string> LaunchedBy(const std::string& launcher_id) const;

    // Terminates and forgets, and then -- a CASCADE -- every live session it
    // owns, and theirs: an owned task has nobody to report to once its owner
    // is gone. A run it launched but does not own (a `minimal run` its bash
    // started, a child whose task has finished) is left alone. Safe for an
    // id that is already gone.
    void Terminate(const std::string& session_id);

    // `event` (SessionLaunched / SessionLaunchEnded about `run`) on the
    // stream of every live session above `run` in its unit: its launcher,
    // that one's, up to the unit's root (`run.depth` of them). A run outside
    // any unit (depth 0) reaches its launcher only. Store failures are
    // logged; the event is a notification, never load-bearing. Any thread
    // but under no session's lock.
    void AnnounceToLaunchers(const SessionInfo& run, const SessionEvent& event);

    // A new launch's generation: increasing over the server's launches --
    // a continue is a launch too -- and past a restart's (seeded from the
    // clock). Its start and end events carry it, so a client that hears them
    // on several streams, in any interleaving, keeps the newest. Any thread.
    std::uint64_t NextLaunchGeneration() {
        return launch_generations_.fetch_add(1, std::memory_order_relaxed);
    }

    // Frees `session_id` for a resume. A session that is open but detached
    // and quiescent (the reaper's rule: no subscribers, idle, no live
    // background task or subagent child) holds nothing a resume would lose --
    // its transcript is in the store -- so it is terminated now instead of at
    // the reaper's TTL; otherwise a finished headless run could not be resumed
    // until the reaper or the idle exit got to it. Returns true when the id is
    // free (it was not open, or has been closed); false when the session is
    // attached or busy and stays open, or the id is claimed by another
    // resume or a removal. A teardown that throws ends the session as
    // TerminateReserved does and rethrows.
    //
    // A closed session's id STAYS RESERVED, handed over to the resume's
    // Create: released here, the retention sweeper could purge the session in
    // the gap before the resume re-reserves it. The caller either creates the
    // session (which claims the handoff) or calls CancelResumeHandoff. The
    // handoff is made once the old session's teardown is over: until then a
    // concurrent resume finds the id reserved and is refused as already open.
    bool ReleaseForResume(const std::string& session_id);
    // Releases a ReleaseForResume handoff the resume did not use (it failed
    // before creating the session). A no-op when there is none.
    void CancelResumeHandoff(const std::string& session_id);

    // The instance that reopened `session_id` after `previous` ended: what an
    // observer's stream follows when a resume elsewhere released the session
    // it watched. Waits while the id is still reserved -- a resume's handoff
    // or construction, or the ended session's own teardown -- for at most
    // `limit`, waking every `poll` to ask `stop` (the stream is closing).
    // Null when nothing reopened it: the session simply ended, the resume
    // failed, the wait ran out, or `stop` said so. `stop` runs under the
    // registry's lock, so it must be a cheap check that never calls back
    // into the registry (the stream's: two atomic loads).
    std::shared_ptr<Session> AwaitReopened(const std::string& session_id, const Session* previous,
                                           std::chrono::milliseconds limit,
                                           std::chrono::milliseconds poll,
                                           const std::function<bool()>& stop);

    // Terminates every live session and CLOSES the registry: a creation
    // already in flight is refused at its publish, a later one at its
    // reservation, and this returns only once no construction is in flight.
    // Without the close, a worker mid-spawn published a child into the
    // just-cleared map, alive past the exit cascade's plugin teardown.
    void TerminateAll();

    // Stops the reaper thread and the retention sweeper, exactly as the
    // destructor does; neither starts again. Idempotent --
    // safe to call twice, and the destructor stays safe after an explicit
    // stop. Lets an exit cascade stop reaping (and so session termination
    // from the reaper) before it starts tearing down what sessions use.
    void StopReaper();

    // Whether any session still keeps the process up: a never-attached one
    // (its attach guard owns it) or one that is attached or busy (a turn in
    // flight, a live background task, subagent children). Every
    // detached-quiescent session is exit-transparent. What the server's idle
    // exit (rpc::ServerHousekeeping) asks.
    bool AnySessionHolds() const;

    std::size_t size() const;

    // Claims every id for a removal (a purge, a delete) -- all or none: false
    // when any is live or already claimed. A claimed id refuses resume and
    // fork ("being pruned") until ReleaseRemoval; this is what closes the
    // race between a delete's liveness check and a concurrent resume.
    bool TryReserveForRemoval(const std::vector<std::string>& ids);
    // The same for a delete, which also takes an id that is open but
    // detached and quiescent (the reaper's rule, as ReleaseForResume's): its
    // transcript is in the store and nobody is reading or running it -- a
    // finished `minimal run` stays open until the reaper's TTL, and deleting
    // it, or its group, used to be refused as "open" meanwhile. Such a
    // session is closed under the claim, which it keeps (no resume or sweep
    // gets between the close and the delete). False, closing nothing, when
    // any id is attached, busy, never attached yet (its attach guard's), or
    // already claimed, or the registry is closed. Busy does not include the
    // bookkeeping after a work item the clients were told has ended: the call
    // blocks until that is done (Session::AwaitToldItemEnd). A teardown that throws
    // releases the whole claim and rethrows.
    bool TryReserveForDelete(const std::vector<std::string>& ids);
    void ReleaseRemoval(const std::vector<std::string>& ids);

    // These sessions' stored records are gone for good (deleted, or purged by
    // retention): tells the plugins (SessionObserver::OnSessionDeleted).
    void NotifySessionsDeleted(std::vector<std::string> session_ids);

    // Re-announces `session_id`'s retention class (SessionMetadataEvent) on
    // its stream, when it is live.
    void AnnounceRetention(const std::string& session_id);

    // The retention sweeper, or null when Options.retention was unset.
    RetentionSweeper* retention_sweeper() { return sweeper_.get(); }

    // The grants the unit topped by `root_session_id` holds now
    // (tools/grant_set.hpp), or null when none of its sessions is open (nor
    // being built). Every session of a unit shares one set -- the funnel
    // (CreateResolved) hands each its unit's -- from the first session of
    // the unit to open until the last leaves the registry: what a person
    // allowed for a run ends with the run, and never reaches another unit.
    std::shared_ptr<tools::GrantSet> GrantsForUnit(const std::string& root_session_id) const;

    // Where WatchSessions reads from (session_status_hub.hpp): every session
    // joins it when it becomes findable and leaves it when it leaves the
    // registry; each one's status_changed notifies it.
    SessionStatusHub& status_hub() { return *status_hub_; }

private:
    static std::uint64_t FirstLaunchGeneration();
    std::atomic<std::uint64_t> launch_generations_{FirstLaunchGeneration()};

    // One reaper sweep: the never-attach guard, then the detached-idle TTL.
    void ReapOnce();
    std::chrono::milliseconds ReapInterval() const;
    std::unordered_map<std::string, std::size_t> LiveChildCountsLocked() const;
    bool DetachedQuiescentLocked(
        const std::string& session_id, const Session& session,
        const std::unordered_map<std::string, std::size_t>& live_child_counts) const;
    // The lock-already-held twin of ChildCount(), for callers that already
    // hold mutex_: ChildCount() would relock a non-recursive mutex on the
    // same thread and deadlock.
    std::size_t ChildCountLocked(const std::string& owner_id) const;
    // Stops a session already moved out of sessions_ into reserved_ (under
    // mutex_), then releases the id (unless `keep_reserved`: a delete's
    // claim, which ReleaseRemoval ends) and runs AfterTerminated. Called
    // without the lock: Terminate() joins the worker.
    void TerminateReserved(const std::shared_ptr<Session>& session, bool keep_reserved = false);
    // A session left for good: the cascade over what it owned, and its end
    // announced to the sessions above it (a launched run's). `was_owned`: a
    // task was running in it when it was terminated.
    void AfterTerminated(const Session& session, bool was_owned);
    // Terminate, when `owner_id` is empty; otherwise only while the session
    // is still owned by `owner_id` (checked under the registry lock).
    void TerminateIf(const std::string& session_id, const std::string& owner_id);

    // --- CreateResolved's builder steps (Phase 5 step 5) ----------------------
    // Split out of one ~250-line function; CreateResolved is now the sequence
    // that calls these. Each keeps the exact behavior (and
    // most of the comments) the inline block it replaced had -- this is a
    // structural split, not a behavior change.
    // One notice to a new top-level session whose project's own agents, skills
    // and commands are being ignored for want of /trust-directory.
    void AnnounceIgnoredProjectContent(Session& session) const;
    // Runs every registered reloadable cache's refresh for a session rooted
    // at `project_root`, logging what each found.
    void RefreshReloadables(const std::filesystem::path& project_root) const;
    void AssembleContext(SessionParams& params, const AgentPreset& preset) const;
    // What a session's context tail is rendered from besides its preset and
    // run mode: fixed for the session.
    struct ContextTailInputs {
        std::string session_id;
        std::string launched_by_session_id;
        std::filesystem::path project_root;
        bool resume = false;
        std::vector<std::string> withheld_tools;
        std::optional<RenderedContextSection> signal_section;
    };
    std::string RenderContextTail(const ContextTailInputs& inputs, const AgentPreset& preset,
                                  tools::PermissionRunMode run_mode) const;
    // `pending_repair`, when set on return, is a synthesized tool-result
    // repair message already folded into the returned seed's history but NOT
    // yet persisted -- the caller appends it through the session's store
    // after the session those results belong to has been fully constructed
    // and BEFORE PublishSession, so nothing can persist ahead of it.
    // Persisting it here, before construction can
    // still fail, left an orphaned repair message in the transcript of a
    // session that was never actually created on a resume that threw.
    ResumeSeed LoadResumeSeed(const std::string& session_id,
                             std::optional<llm::Message>& pending_repair);
    // Phase 5 step 3: presets/commands/provider factories/instance cache used
    // to be set on the live Session AFTER construction (WireSession, set_*
    // calls) -- a window during which the worker thread already existed but
    // these were still null. Now constructor-injected: this fills the
    // SessionParams fields Session's ctor reads, before Session exists.
    void ApplyConstructorWiring(SessionParams& params);
    // The locked "findable" section: signal subscriptions, then the sessions_
    // insertion, in the same critical section (see the call site for why).
    // False, with nothing published, once TerminateAll has run.
    bool PublishSession(const std::string& session_id, const std::shared_ptr<Session>& session,
                        SignalRouter* signal_router, const std::vector<std::string>& signal_selectors,
                        bool signal_resume);

    const AgentPresetRegistry& presets_;
    SessionWiring wire_session_;
    // Process-wide, borrowed; see the constructor for which may be null.
    plugins::HostRegistries registries_;
    const commands::ProjectCommandSource* project_commands_ = nullptr;
    SignalRouter* signal_router_ = nullptr;
    // What the router's session lookup (SignalRouter::SetSessionLookup)
    // holds: the registry, under a lock each lookup holds shared for the
    // whole Find. The destructor clears it first thing, under the lock held
    // exclusively -- so it waits out a lookup already in Find, and every
    // later one answers "no session".
    struct LookupGate {
        std::shared_mutex mu;
        SessionRegistry* registry = nullptr;  // under mu
    };
    std::shared_ptr<LookupGate> lookup_gate_ = std::make_shared<LookupGate>();
    tools::ToolRegistry& tools_;
    ProviderResolver resolver_;
    SessionObserverRegistry& observers_;
    session::SessionDatabase& db_;
    // Track M: the one SessionReader every session (top-level, resume, and
    // child sessions alike) reads its transcript through --
    // stateless (holds only db_, every method takes session_id), so one
    // registry-lifetime instance suffices where CreateResolved used to build
    // a fresh one per session plus a second stack-local one for resume.
    std::shared_ptr<session::SessionReader> history_reader_;
    LoopConfig loop_config_;
    // The settings-level compaction strategy name, replaced by
    // SetCompactionStrategy; each session copies it at creation over
    // loop_config_'s, and borrows it (SessionEnvironment) for /reload.
    common::LiveValue<std::string> compaction_strategy_;
    std::chrono::milliseconds prompt_timeout_{0};
    common::Logger& logger_;
    std::chrono::milliseconds initial_attach_guard_;
    ReaperConfig reaper_config_;
    void ApplyCompactionModel(const std::string& provider_model);
    // When each session was FIRST observed detached-and-quiescent (the
    // reaper-local half of the idle-TTL rule; the session itself carries no
    // timestamps for it). Erased whenever a session is active or attached.
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> quiescent_since_;
    // Attached sessions whose settle (SettledLocked) a sweep announced with
    // SessionIdleEvent, by the busy_generation() it announced. One sweep is
    // enough: a finished task stages its result before its live count drops
    // (ToolContext::schedule_injection), so no settled read falls between
    // the two. Erased as soon as a sweep finds the session busy again, which
    // re-arms the event -- and re-armed as well when the generation moved
    // since: a turn shorter than a sweep interval is never seen busy, and
    // without the generation its settle went unannounced.
    std::unordered_map<std::string, std::uint64_t> idle_marks_;
    // Settled, with no live background task or subagent child: what
    // SessionIdleEvent announces.
    bool SettledLocked(const std::string& session_id, const Session& session,
                       const std::unordered_map<std::string, std::size_t>& live_child_counts) const;

    // Shared: each session's notifier and every open watch hold it too.
    std::shared_ptr<SessionStatusHub> status_hub_;
    // The hub's record of a session that just became findable, and of one
    // that just left (its last labels kept for watchers that list it after).
    void JoinStatusHub(const Session& session);
    void LeaveStatusHub(const Session& session) noexcept;
    // Everything a session leaving the registry lets go of that it took on
    // joining: its place in the status hub, its hold on its unit's grants.
    void LeaveRegistry(const Session& session) noexcept;

    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<Session>> sessions_;
    // Ids claimed by an in-flight Create/CreateResolved, before any
    // construction work has run. The old guard was a check at the END of
    // construction -- after the resume transcript load, the torn-tail repair
    // append, and the worker start -- so two concurrent resumes both did the
    // full work before the loser was refused. A reservation under the same
    // mutex makes the refusal the FIRST thing that happens. A session leaving
    // the map (Terminate, the reaper, ReleaseForResume) holds its id here too
    // until its worker is joined: the old Session may still append to the
    // transcript while it unwinds, so a resume must not build a second one.
    std::unordered_set<std::string> reserved_;
    // The subset of reserved_ claimed by TryReserveForRemoval: a resume of one
    // is told it is being removed, not that it is "already open".
    std::unordered_set<std::string> removing_;
    // The subset of reserved_ that ReleaseForResume handed to a resume's
    // CreateResolved (see there).
    std::unordered_set<std::string> resume_handoff_;
    // Each unit's grants, by its top's id (GrantsForUnit), and how many of
    // its sessions hold them: open, or being built. Counted rather than
    // weak: a Session object can outlive its leaving the registry (a caller
    // still holding it), and a run's approvals end when its last session
    // leaves, not when the last reference to one goes.
    struct UnitGrants {
        std::shared_ptr<tools::GrantSet> grants;
        std::size_t holders = 0;
    };
    std::unordered_map<std::string, UnitGrants> unit_grants_;
    // A session of the unit starts being built: its set (made for the first),
    // held until ReleaseUnitGrants -- its leaving the registry, or its
    // construction failing.
    std::shared_ptr<tools::GrantSet> HoldUnitGrants(const std::string& root_session_id);
    void ReleaseUnitGrants(const std::string& root_session_id) noexcept;
    // Set by TerminateAll, never cleared: the registry admits no new session.
    bool closed_ = false;
    // Signalled whenever reserved_ shrinks; TerminateAll waits on it.
    std::condition_variable reservations_cv_;
    // Declared last so they are destroyed first: their threads read
    // everything above.
    std::unique_ptr<RetentionAccess> retention_access_;
    std::unique_ptr<RetentionSweeper> sweeper_;
    std::unique_ptr<common::PeriodicTask> reaper_;
};

}  // namespace minimal::agent
