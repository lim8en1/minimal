#pragma once

// One open session: the agent loop, its tools, its provider, its transcript, and
// the worker thread all of that runs on.
//
// THREE THREADS PER SESSION, and the split is the reason this class exists
// rather than the loop being driven from the RPC handler (ARCHITECTURE.md
// "Concurrency model"):
//
//   Reader  -- the gRPC handler thread. Never blocks on anything but Read().
//              Calls SubmitTurn / Cancel / resolves a pending permission or
//              confirmation request through the transport and returns.
//   Worker  -- owned here. Blocks freely: permission waits, provider calls,
//              bash subprocesses.
//   Writer  -- owned by the transport, drains its subscriber queue via
//              Pop(handle) and is the sole Write() caller for its stream.
//
// Running the loop on the reader thread would deadlock on the first gated tool
// call: check() would block the very thread that has to deliver the answer.
//
// TERMINATION REUSES THE CANCELLATION PATH -- atomic flag, then the bool stream
// sink aborts the provider request, then tools observe is_cancelled -- and adds
// no second mechanism. See "Session lifetime".

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#include "minimal/agent/agent_loop.hpp"
#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/injection_queue.hpp"
#include "minimal/agent/pause_gate.hpp"
#include "minimal/agent/session_channels.hpp"
#include "minimal/agent/turn_sender.hpp"
#include "minimal/agent/work_queue.hpp"
#include "minimal/agent/wake_policy.hpp"
#include "minimal/agent/session_event.hpp"
#include "minimal/agent/session_transport.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/agent/session_status_hub.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/commands/command_dispatcher.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/project_command_source.hpp"
#include "minimal/commands/confirmation_broker.hpp"
#include "minimal/tools/prompt.hpp"
#include "minimal/common/live_value.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/session/history_store.hpp"
#include "minimal/session/history_window.hpp"
#include "minimal/session/session_reader.hpp"
#include "minimal/tools/permission_advisor.hpp"
#include "minimal/tools/permission_checker.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/tools/tool_source.hpp"

namespace minimal::agent {

class RetentionAccess;

class ProviderResolver;       // borrowed via SessionParams::provider_resolver
class ReloadRegistry;         // borrowed via SessionEnvironment::reloadables
class SignalRouter;           // borrowed via SessionParams::signal_router

// The process-wide services every session borrows. SessionRegistry fills one
// per session (SessionRegistry::ApplyConstructorWiring); all are owned elsewhere and
// outlive every session. Null members are simply not offered -- tests leave
// what they do not exercise unset.
struct SessionEnvironment {
    const AgentPresetRegistry* presets = nullptr;
    // Retention for /retention (SessionControl::Retention). Null: the
    // command says retention is not available.
    const RetentionAccess* retention = nullptr;
    // Wired for every session, subagents included: a person in a child's tab
    // runs every command, as in any session.
    const commands::CommandRegistry* commands = nullptr;
    // Wired alongside `commands` (a child gets both or neither); null also
    // degrades cleanly for tests that never exercise a project command.
    // Owned by the registry/main, process-wide, like `presets`.
    const commands::ProjectCommandSource* project_commands = nullptr;
    // How /model, /agent and per-turn overrides reach a provider instance.
    // Null: those switches are refused when they need a different provider.
    ProviderResolver* provider_resolver = nullptr;
    // Borrowed, process-wide, read-only after plugin load; wired by
    // the registry alongside provider_resolver. The loop resolves
    // a preset's `compaction_strategy:` frontmatter against it at COMPACTION
    // TIME -- not construction time -- so a mid-session /agent switch changes
    // the summary format the way it already changes compression_prompt. Null
    // (tests) skips the preset-name step of the resolution; the settings-level
    // strategy and the built-in remain.
    const agent::CompactionStrategyRegistry* compaction_strategies = nullptr;
    // The settings-level compaction strategy's name as /config last set it
    // (SessionRegistry's). The session starts with the name it held then and
    // takes a changed one at its /reload only. Null: /reload keeps the
    // session's.
    const common::LiveValue<std::string>* compaction_strategy = nullptr;
    // The dynamic tool sources a preset's members come from (MCP servers are
    // the first). Borrowed, process-wide, read-only after plugin load. Null:
    // a preset naming any source gets an error event per member instead of
    // its tools.
    const tools::ToolSourceRegistry* tool_sources = nullptr;
    // The reloadable caches /reload refreshes (reload_registry.hpp). Null:
    // /reload rebuilds the session's own state only.
    const ReloadRegistry* reloadables = nullptr;
};

// QueuedTurn::task_switch: what a continued task runs under. `preset` is
// resolved for the session's project, its model applied (the session keeps
// its own system prefix); `model` is the explicit choice the session keeps
// (nullopt: the preset's own, the override cleared); `max_turns` the task's
// round bound (0: the preset's `steps`, or none), as a start bounds one.
struct TaskSwitch {
    AgentPreset preset;
    std::optional<common::ModelRef> model;
    int max_turns = 0;
};

struct SessionParams {
    std::string session_id;
    // The session that launched this one (its row's launch link): its process
    // or its model. Empty when nothing did.
    std::string launched_by_session_id;
    // The run group (session_groups.hpp) the session's processes are told
    // about (MINIMAL_GROUP_ID). A child session carries its launcher's.
    std::string group_id;
    std::string name;
    std::string agent_preset;
    std::filesystem::path project_root;
    // The permission decision source for this session. Required: the
    // constructor throws on null. rpc::FinishSessionWiring (called from
    // SessionRegistry::CreateResolved) sets the wire checker -- prompts
    // round-trip to the client -- or AdvisedPermissionChecker(wire) when an
    // advisor is configured; a test injects any fake. ToolExecutor sees one
    // checker either way.
    std::unique_ptr<tools::PermissionChecker> permission_checker;
    // Set only when permission_checker is an AdvisedPermissionChecker composed
    // around this shared holder: Session moves it on Cancel/Terminate and at
    // every turn's pop. Null otherwise.
    std::shared_ptr<tools::AdvisorCancelSource> advisor_cancel_source;
    // Where every SessionEvent Session emits goes, and how Cancel/Terminate
    // reach outstanding client prompts. rpc::EventTranslator in production
    // (built by the registry's wiring step); a test injects any fake.
    // Required -- Session's constructor throws if this is unset, rather than
    // silently dropping every event, since nothing about a missing transport
    // is otherwise observable until a client notices events never arrive.
    std::shared_ptr<SessionTransport> transport;
    // Always the wire default (rpc::WireConfirmationBroker) in production --
    // unlike permission_checker, there is no advisor for confirmations to
    // decorate. A test injects any fake. Required, same reasoning as
    // transport.
    std::unique_ptr<commands::ConfirmationBroker> confirmation_broker;
    // Always the wire default (rpc::WirePluginPromptBroker) in production.
    // OPTIONAL, unlike confirmation_broker: a session without it simply
    // exposes no plugin prompts -- ToolContext::prompt_user stays null and a
    // prompting tool reports "unavailable". Null keeps test fixtures that
    // care nothing about prompts from having to build one.
    std::unique_ptr<tools::PromptBroker> prompt_broker;
    // Set when the client asked for a specific mode (the headless client asks
    // for AllowOnly); unset means the preset's configured mode stands. For a
    // child session it is the parent's run mode: the user's stance governs
    // the whole run.
    std::optional<tools::PermissionRunMode> run_mode_override;
    // Set when the user named a model explicitly (--model, later /model). Wins
    // over whatever the preset resolves to, and is re-applied after a preset
    // switch -- the preset is where a default comes from, not a decision.
    std::optional<config::ModelRef> model_override;
    // Persisted through the session's HistoryStore (PersistModelOverride) when
    // changed at runtime, and so are an /agent switch (PersistAgentPreset) and
    // a /rename (HistoryStore::Rename).
    // The rendered project-context section (AGENTS.md/CLAUDE.md), loaded by the
    // registry from project_root -- a SESSION property, not a preset one, so a
    // mid-session /agent switch cannot drop the project's instructions. The
    // loop appends it after the preset's system prompt on every request. Empty
    // when nothing was found (the normal state) or the feature is disabled.
    std::string project_context;
    // Re-renders that tail for a preset and the session's run mode -- the
    // same contributors and the signal section the registry rendered it
    // from -- so a preset switch describes the new preset's tools and rules,
    // not the old one's. Set by the registry's funnel; empty (a session built
    // outside it) keeps the tail as created.
    std::function<std::string(const AgentPreset&, tools::PermissionRunMode)> render_context;
    // The live sessions this one launched, by name: what /reload leaves
    // alone and says so. Set by the registry's funnel; empty: none known.
    std::function<std::vector<std::string>()> launched_sessions;
    // A child's prefix (ChildSpec::system_prefix_prompt): the bare name of a
    // prompt under the config dir's prompts/ that its system prompt starts
    // with, kept on its row so a resume keeps it. "" none.
    std::string system_prefix_prompt;
    // That prompt's text, when the starter has read it already; nullopt: the
    // registry's funnel reads it.
    std::optional<std::string> system_prefix;
    // Pre-rendered signal-channel context (each subscribed channel's
    // instructions), composed by the session service from the router and
    // APPENDED to project_context by the registry's create funnel. Empty for
    // sessions with no declared subscriptions -- every subagent among them
    // (a spawn declares none). Travels alongside signal_router and
    // signal_selectors below as one group: all three are populated together
    // by ApplySignals and consumed together by CreateResolved.
    std::string signal_context;
    // Borrowed; outlives every session. Set by ApplySignals only when the request
    // declared selectors and a router is configured; null otherwise.
    // CreateResolved adds the router's default subscriptions on top
    // (SignalService::AddDefaultSubscription) -- not for a child session,
    // whose starter wires what it hears (SignalService::Subscribe).
    // CreateResolved uses this to register the session's subscriptions
    // atomically with making it findable (inside the same registry-mutex
    // critical section as the sessions_ insertion), closing the window
    // where an internal signal addressed to this session_id would find no
    // subscriber even though the CreateSessionRequest that created it had
    // already declared one.
    SignalRouter* signal_router = nullptr;
    // The raw selector strings from CreateSessionRequest.signals, already
    // validated by ApplySignals/CheckSelector. Consumed by CreateResolved
    // to call SignalRouter::Subscribe once per selector; empty whenever
    // signal_router is null.
    std::vector<std::string> signal_selectors;
    // A ceiling on tool rounds per turn that replaces the preset's `steps`
    // (CreateSessionRequest.max_steps); unset = the preset's. Never persisted.
    std::optional<int> max_steps;
    // The run's plugin options (CreateSessionRequest.plugin_options, validated
    // at launch): plugin name -> JSON object, handed to that plugin's round
    // gates. Never persisted; a subagent inherits its parent's.
    nlohmann::json run_options = nlohmann::json::object();
    // The top of the unit a child session runs in, and its depth under it
    // (its row's root_session_id/depth); empty and 0 for a session that tops
    // its own unit.
    std::string root_session_id;
    int depth = 0;
    // The grants its unit shares (SessionRegistry::GrantsForUnit), set by the
    // registry's funnel for every session it builds: what a person allowed
    // "for this run" in any session of the unit answers the same ask in every
    // other. Null (a session built outside the registry) is a set of its own.
    std::shared_ptr<tools::GrantSet> grants;
    // True when this Session reopens a STORED session: the registry loads the
    // stored transcript as the loop's seeded history (without re-appending it)
    // before construction. The session row must already exist either way --
    // the database mints ids -- but a fresh session's transcript is empty.
    bool resume = false;
    // A resume: the preset the stored session last ran under (its row's,
    // before this resume's --agent replaced it). Empty for a fresh session.
    // Seeds the continuation test turn gates get
    // (TurnGateRequest::continues_session).
    std::string last_turn_preset;
    // A resume: the pause its row stored (sessions.pause_state), which the
    // session's PauseGate starts from (PauseGate::Restore: owed-but-not-paused
    // comes back paused). Set by the registry's funnel from the row; not
    // paused for a fresh session. The per-turn borrow a paused turn ran under
    // is not stored: its continuation runs under the session's own preset
    // and model.
    session::PauseState stored_pause_state = session::PauseState::kNotPaused;

    // When an out-of-band message (a non-blocking subagent completion, a
    // background task's result) lands on an IDLE session, run a turn for it
    // immediately instead of waiting for the next user turn to flush it --
    // the injected messages ARE that turn's user content. Off by default: a
    // wake is a real provider call the user did not ask for, so it is a
    // settings.json decision (`background_wake`), never a default. Children
    // take the default: their task is one seeded turn.
    bool wake_on_injection = false;

    // Whether a user turn submitted while the session is PAUSED auto-resumes
    // it (clears the flag before queueing). On by default: a message IS the
    // user's intent to continue, and requiring an explicit unpause first is
    // friction. Off, a paused session holds submissions until SetPaused(false)
    // or /resume. Real-time steering (a mid-turn submission) auto-resumes
    // under the same key: clearing the flag lets the in-flight turn continue
    // past the pause check and answer the steered message within itself.
    // (settings.json's top-level `pause_auto_resume_on_submit`.)
    bool pause_auto_resume_on_submit = true;

    // The read side of the session's durable transcript, injected by the
    // registry (which owns the database). Session owns it and builds the
    // HistoryWindow that reaches tools as ToolContext::history
    // (docs/EXTENSIBILITY.md §2.1, track M). Null when a session's store is
    // not SQLite-backed -- plain test Sessions on fake stores -- which makes
    // ctx.history null: the natural "unavailable" case, not an error path.
    std::shared_ptr<const session::SessionReader> history_reader;

    // --- Child sessions (empty/unset for a top-level session) ----------------
    // Filled by ChildSessions::Start (child_sessions.hpp), the one producer. A
    // child inherits its parent's STANCE (run_mode_override above: the run
    // mode the user picked, bypass included; the operator's config is every
    // preset's anyway) and never its ROLE: its rules are its own preset's.
    // It shares its unit's grants (`grants` above), as every session there.
    //
    // Tools this session is never offered and may not run, whatever its preset
    // (or a later /agent) lists: their declared names (ToolRegistry::
    // OriginalNameFor), so an alias withholds the tool too. Copied into the
    // loop's config (LoopConfig::withheld_tools). A child's are what its
    // starter asks (ChildSpec::withheld_tools), never its parent's.
    std::vector<std::string> withheld_tools;
    // Child sessions only: fired ONCE on the worker when the session's seeded
    // turn (its task) ends -- every exit path, success or failure, since a
    // waiter must unblock on failure too -- or from Terminate when the task
    // never ran. Turns a person runs in the child, before the task or after
    // it, never fire it. Set, it makes the session start OWNED by
    // owner_session_id, else launched_by_session_id (its launcher), until
    // then; a later task re-arms both (Session::BeginTask).
    std::function<void(const TurnResult&)> on_turn_finished;
    std::string owner_session_id;
    // A launched run's: the generation its launch is announced with
    // (Session::launch_generation). 0 for a session nothing launched.
    std::uint64_t launch_generation = 0;


    // S5.3: sessions.unattended_prompt_timeout_seconds, set by the registry
    // funnel (SessionRegistry::Options::prompt_timeout, mirroring
    // Options::project_context). Zero -- the default -- means wait forever, the
    // behaviour every prompt had before detach existed. Applied by
    // rpc::FinishSessionWiring to the wire checker and brokers it builds; a
    // producer that supplies its own permission_checker owns its own timeout
    // policy.
    std::chrono::milliseconds unattended_prompt_timeout{0};

    // --- Advisor selection (Phase 5 step 3) -----------------------------------
    // A composition call site (SessionServiceImpl::ApplyAdvisor,
    // ChildSessions' advisor-inheritance path) sets these to record WHICH
    // advisor applies, if any -- pure selection, no wiring. Null means no
    // advisor. rpc::FinishSessionWiring, called from the one funnel every
    // session passes through, is what actually BUILDS the composed checker
    // from these, after unattended_prompt_timeout above has resolved.
    std::shared_ptr<tools::PermissionAdvisor> selected_advisor;
    std::chrono::milliseconds advisor_timeout{0};
    // The registry's count of advise threads, which the composed checker
    // joins (PermissionAdvisorRegistry::advisor_threads).
    std::shared_ptr<common::InFlight> advisor_threads;

    // Process-wide services, filled by SessionRegistry for every session.
    SessionEnvironment environment;

    // Tells the registry's status hub (session_status_hub.hpp) the session's
    // status may have moved: Session calls it on its turn edges, its queue
    // and its metadata, and rpc::FinishSessionWiring hands it to the prompt
    // rendezvous for prompts opening and resolving. Set by the registry
    // before the wiring step; empty (tests building a Session directly)
    // tells nobody. Must not block: it is called under the session's locks.
    std::function<void()> status_changed;
};

class Session : public commands::SessionControl {
public:
    // `provider` is owned because a session outlives any one turn and the
    // provider is stateless by contract; `registry` and `observers` are
    // process-wide and outlive every session.
    // `provider` and `store` are owned; `registry` and `observers` are
    // process-wide. The store is injected rather than constructed here so a
    // session does not have to know whether its transcript is durable -- and so
    // tests can drive one without a database file.
    // `seed` is the RESUME path: see ResumeSeed (agent_loop.hpp).
    // Default-constructed for a new session.
    Session(SessionParams params, AgentPreset preset, std::shared_ptr<llm::LlmProvider> provider,
            std::unique_ptr<session::HistoryStore> store, tools::ToolRegistry& registry,
            LoopConfig loop_config, SessionObserverRegistry& observers, common::Logger& logger,
            ResumeSeed seed = {});

    // Terminates and joins. A Session is never destroyed with its worker running.
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Reader thread. Queues a turn and wakes the worker; never blocks. False
    // means the turn was REFUSED -- terminated, or the work queue is full --
    // and an error event answering the refusal has been pushed onto the
    // outbound queue, so a client is never left waiting on a turn that was
    // silently dropped.
    //
    // Also commands::SessionControl::SubmitTurn -- the one sanctioned path for
    // a prompt-shorthand command's content to reach the model (EXTENSIBILITY
    // 4.4). A shorthand runs on the worker, so its SubmitTurn queues behind
    // itself and runs at the next loop iteration.
    bool SubmitTurn(std::string text) override;

    // A turn whose text another session's MODEL wrote (a child's task): not a
    // user prompt, so the turn skips what exists for one -- the
    // core.user_prompt_submit hook, the turn gates and @-mention expansion.
    // Text a person steers into it still meets the steering hook: that text
    // is theirs. Same refusals and event as SubmitTurn. `task_switch` (a
    // continued task's preset and model) is applied on the worker first.
    // `sent_by`: the session whose model wrote it (the task's launcher),
    // stored on the message so a reader can tell it from a person's.
    bool SubmitSeededTurn(std::string text, std::string sent_by,
                          std::shared_ptr<const TaskSwitch> task_switch = nullptr);

    // OWNERSHIP. A child session is owned while its task runs: by its
    // launcher for the task it starts with (SessionParams::owner_session_id),
    // and by whoever continues it for a later one (BeginTask). Owned, it is
    // exempt from the initial-attach guard, holds its owner busy and takes a
    // place in its owner's count; the task's end (on_finished, fired once --
    // every exit path, Terminate included) ends it. Runtime only: nothing of
    // it is stored. Any thread.
    bool owned() const { return owned_.load(std::memory_order_acquire); }
    std::string owner_session_id() const;
    // The generation of its latest launch (a start, or a continue's task):
    // what the end said of a session leaving carries. Any thread.
    std::uint64_t launch_generation() const {
        return launch_generation_.load(std::memory_order_acquire);
    }
    // A new owned task: false (and nothing changed) when a task is pending
    // already (owned or not) or the session is terminated. An empty owner arms the task without
    // ownership (nothing counts it as anyone's). The caller submits the
    // task's seeded turn next; until it runs, a terminate still fires
    // `on_finished` -- so a caller whose seed is refused (a full backlog)
    // terminates the session, which is what reports the task's end.
    // `launch_generation` becomes the session's in the same step, so a
    // teardown racing the start announces this task's end, never the one
    // before.
    bool BeginTask(std::string owner, std::function<void(const TurnResult&)> on_finished,
                   std::uint64_t launch_generation);

    // SessionControl: SubmitTurn carrying PER-TURN overrides. The model is
    // re-rendered to its raw "<provider>/<model>" form and everything is
    // split/resolved at pop, on the worker; the session's sticky choices are
    // untouched. Refusal contract identical to SubmitTurn.
    bool SubmitTurnWithOverrides(std::string text, const std::optional<common::ModelRef>& model,
                                 const std::string& agent_preset) override;

    // The queue-level form the wire and the control path both converge on:
    // raw ref strings, resolution entirely at pop. Exposed for tests.
    bool SubmitTurnWithOverrides(QueuedTurn turn);

    // Reader thread. Queues a MUTATING command for the worker, which runs it at
    // a turn boundary -- never between a tool_use and its tool_result, because
    // the worker only pops between RunTurn calls. Commands that run beside a
    // turn (Command::RunsBesideTurnFor) do not come through here; they run on the RPC layer's command pool instead (see
    // RunCommandNow). False means refused, with the same error-event guarantee
    // as SubmitTurn.
    bool SubmitCommand(QueuedCommand command);

    // Reader thread. SubmitCommand for a command that FENCES the turn
    // (Command::FencesTurn: /compact, /reload). Typed mid-turn, it pauses the
    // session first, so the turn in flight stops at its next tool-call
    // return -- BEFORE the loop's own auto-compaction check -- and the
    // command runs at that boundary against the session as it stands. A
    // pause this call raised is lifted once the command has run (the paused
    // turn continues) unless someone paused, resumed or cancelled meanwhile;
    // a pause the user already held is left alone. A steering message
    // auto-resumes the pause like any other (the user's intent): the turn
    // then runs on, and the command waits for the next boundary the worker
    // reaches.
    //
    // A `compaction` (an LLMCommand) is also EXCLUSIVE: while one is queued
    // or running a second is refused, and one whose turn boundary arrives
    // after another compaction (auto, overflow) already folded the history
    // is answered without running.
    bool SubmitFenced(QueuedCommand command, bool compaction);

    // Answers a command with an error CommandResult without running it. Used
    // when the command pool is saturated -- the caller holds a request_id a
    // client is waiting on, so refusal must still produce an answer.
    void RejectCommand(const QueuedCommand& command, const std::string& reason);

    // Runs a command immediately on the CALLING thread. For commands that run
    // beside a turn only, dispatched by the RPC layer onto its bounded command
    // pool -- never inline on the reader, which must not block.
    void RunCommandNow(const QueuedCommand& command);

    // Reader thread. Queues a rewind/redo for the worker, which runs it at a
    // turn boundary -- the same structural guarantee a mutating command has:
    // never between a tool_use and its tool_result. False means refused
    // (terminated, a malformed request, or the work queue is full), and an
    // error event answering the refusal has been pushed
    // where the queue can still carry one -- a client is never left waiting
    // on a rewind that was silently dropped.
    bool SubmitRewind(QueuedRewind request);

    // Reader thread. Queues a client's agent-preset or model pick (the wire's
    // SetAgentPreset / SetModel) for the worker, which runs core's switch at
    // a turn boundary, in order with the turns around it. Always answered by
    // a CommandResult under the request_id -- the switch's outcome, or the
    // refusal (terminated, backlog full). False means refused.
    bool SubmitSelection(QueuedSelection selection);

    // The model catalog may answer this session's model differently now: a
    // refresh landed (rpc::CatalogWatch). Any thread; never blocks on the
    // worker. When what the catalog answers for the model -- its window,
    // output cap, request parameters (an effort rung's), listing row --
    // differs from what the session runs with, the worker takes it at its
    // next turn boundary (at once when idle): a turn in flight keeps the
    // limits its requests were sized against, and the next request is built
    // with the new ones. Applying it announces the full metadata
    // (SessionMetadataEvent), so a status bar's window shows what is in
    // force, never what is only coming. A model the catalog no longer
    // answers for, or now answers through another connection or wire id, is
    // left as it is, and a limit the new answer lacks keeps its old value: a
    // refresh never breaks or moves a running session. Coalesced: one is
    // queued at a time; a full backlog skips it until the catalog changes
    // again.
    void RefreshModel();

    // Reader thread. Applies a permission run-mode change (shift+tab)
    // IMMEDIATELY, like SetPaused flips the pause state: the executor's run
    // mode is a single atomic enum whose every read (tool dispatch, a child
    // session's start, metadata) is lock-free, so the write is as safe from the reader
    // as from the worker -- and unlike a queued work item, the new posture
    // gates the VERY NEXT tool call of an in-flight turn. A permission Ask
    // already on the wire is not retroactively answered; the operator still
    // answers that prompt, and every later gate of the turn sees the new mode.
    // False means refused (terminated); nothing is emitted on refusal -- the
    // session is gone and there is no client stream worth answering on.
    bool SetRunMode(tools::PermissionRunMode mode);
    // The durable record of the user's run-mode choice, kept in sync with the
    // executor by every writer (SetRunMode, the per-turn borrow; ApplyPreset
    // deliberately never writes it -- a preset re-resolution is a model/
    // policy swap, not a posture change). What a /agent re-resolution and a
    // borrow's restore read -- neither params_ (a session-creation default)
    // nor preset_.run_mode (the global default, stamped on every resolve)
    // tracks a runtime shift+tab. mutex_-guarded: written by the reader
    // (SetRunMode) and read by the worker (preset paths).
    tools::PermissionRunMode desired_run_mode() const;
    // Cross-session splice point: a non-blocking subagent's worker queues its
    // completion here when it finishes; the session's own worker flushes it at
    // a turn boundary. False means the session is already terminating (or
    // its queue is full) and the message was NOT queued -- the caller (the
    // spawner) logs the loss rather than reporting a completion nobody will
    // ever see. True means staged, not delivered: a Terminate racing it drops
    // what is staged by design, this message with it.
    bool QueueInjectedMessage(llm::Message message,
                              std::optional<InjectionGate> gate = std::nullopt);

    // Gates a plugin's non-tool subject for this session
    // (ToolExecutor::CheckSubject: the plugin's model, run mode, grants, the
    // human prompt). Runs ON THE
    // WORKER: inline when called there, otherwise queued as non-turn work and
    // waited for -- so from another thread it answers between turns (a
    // running turn finishes first). Refused from inside a tool call (the
    // worker is waiting for that tool), when the backlog is full, or when the
    // session ends before it runs. Any thread.
    tools::SubjectVerdict CheckPermission(tools::SubjectCheck check);

    // Reader thread. Interrupts the in-flight turn, leaving the session alive
    // and able to accept the next one.
    void Cancel();

    // Reader thread. Cancels the turn `turn_id` names (its TurnQueued /
    // TurnStarted id; 0 = whichever turn the server started itself runs --
    // no client's) and no other: running, it is cancelled as Cancel does,
    // after include_queued's flush of the queue (`sender`'s turns only, as
    // CancelAllQueuedTurns); still queued or steered, it
    // is withdrawn as CancelQueuedTurn does (answered removed=true) -- but
    // never another session's task (a queued seeded turn), which stands
    // unanswered; ended, or never this session's, nothing happens. Decided under the lock the worker pops
    // under, so a cancel racing its turn's end can never reach the turn
    // popped after it -- another client's, on a shared session.
    void CancelTurn(std::uint64_t turn_id, bool include_queued, TurnSender sender);

    // Reader thread. BackgroundToolCalls (alt+b): asks the running turn's
    // backgroundable tool calls to move to the background. Unlike Cancel it
    // ends nothing -- the turn continues with each call's acknowledgment --
    // and a session with no such call running ignores it.
    void BackgroundTools();

    // Reader thread. Sets the pause state (SetPausedEvent / alt+p). Pause is
    // a FENCE on new work, not an interruption: the turn in flight runs to
    // its next tool-call-return boundary and ends STOP_REASON_PAUSED with its
    // real results persisted; the worker then holds turns and wake-turns
    // (commands and rewinds still run). Unpausing notifies the worker and --
    // iff the last turn actually ended paused and nothing else is queued --
    // enqueues a seedless continuation turn. See ARCHITECTURE.md "Pause".
    void SetPaused(bool paused);
    bool paused() const { return pause_.paused(); }

    // The turns accepted and not yet started, oldest first: steered ones
    // waiting for the running turn's next boundary, then the work queue's --
    // what a resync snapshot lists. Any thread.
    std::vector<TurnQueued> QueuedTurns() const;
    // The active transcript's newest seq (-1: empty). Any thread.
    std::int64_t TranscriptLastSeq() const { return store_->last_appended_seq(); }

    // Reader thread. Removes the queued (not yet popped) turn with this id
    // -- the id TurnQueuedEvent announced at submit time. Always answered by
    // a TurnCanceledEvent: removed=false means the turn had already been
    // popped and must run.
    void CancelQueuedTurn(std::uint64_t turn_id);

    // Reader thread. Drops every queued or steered turn `sender` -- the
    // client stream the cancel came on -- sent, and every one no client sent
    // (CancelTurn{include_queued=true}'s flush; FlushTakes). Another client's
    // stay: on a shared session they are that client's to take back. Each
    // removal is announced by a TurnCanceledEvent; the in-flight turn is
    // untouched.
    void CancelAllQueuedTurns(TurnSender sender);

    // Stops the worker and closes the outbound queue. Idempotent, and safe to
    // call with a turn in flight -- that is its main use. Every terminate path
    // runs through here, which is what makes the terminal wire event
    // (`SessionEndedEvent`, queued just before the close) fire exactly once on
    // every way a session can die.
    void Terminate();

    // Publishes a SessionEvent through the sink every producer inside this
    // class already uses internally; the one entry point external callers
    // (ChildSessions, announcing a started child on the PARENT's stream) get
    // too, so nothing outside Session ever needs to reach the transport
    // directly. Returns what the sink returned -- see SessionEventSink's
    // comment for what the bool means.
    bool EmitEvent(const SessionEvent& event) { return event_sink_(event); }
    // EmitEvent, logging (rather than ignoring) a refusal. `what` names the
    // event in the warning. For the reader/worker paths that have nobody to
    // report a failed emit to.
    void EmitOrWarn(const SessionEvent& event, std::string_view what);
    // One permission gate check (CheckPermission), on the worker: the
    // executor's verdict, a throw contained as a denial.
    tools::SubjectVerdict RunGateCheck(const tools::SubjectCheck& check);

    // Wakes a worker parked on turn_cv_ after a state change its predicate
    // reads. The empty critical section closes the lost-wakeup window: the
    // worker either saw the change before parking, or has not parked yet and
    // must take mutex_ to do so.
    void WakeWorker() {
        { std::lock_guard<std::mutex> lock(mutex_); }
        turn_cv_.notify_all();
    }

    // This session's transport, for the layer that owns it (the RPC service
    // reaches its subscribers through the concrete type). Never null once
    // construction succeeds.
    const std::shared_ptr<SessionTransport>& transport() const { return transport_; }

    const SessionInfo& info() const { return info_; }
    // Locked copy of info(), for any reader OFF the session worker that needs
    // a field SetName or ApplyPreset can mutate (name, agent_preset) -- an
    // unlocked info() read of those fields races the writer's std::string
    // assignment. info() itself remains valid for the truly immutable fields
    // (session_id, launched_by_session_id, project_root) and for worker-side
    // callers that already synchronize with the writers.
    SessionInfo info_snapshot() const { return InfoSnapshot(); }
    // Fixed at construction, so safe from any thread.
    const std::string& group_id() const { return params_.group_id; }
    // What its status rows are labelled with now: its name, its preset's key
    // and display name, its model. One locked read; any thread.
    SessionLabels StatusLabels() const;

    // The titler path (a SessionObserver plugin, reached through
    // SessionSupportService::RenameSession): updates the in-memory name and
    // Publishes a SessionMetadataEvent so an attached client refreshes its tab
    // label. The DATABASE write belongs to the caller -- the service does
    // rename-then-notify, keeping Session free of store concerns it does not
    // otherwise have. Publish never blocks (the titler runs on a detached
    // thread); after Terminate the event is simply lost -- a dropped metadata
    // refresh is display-only, the persisted name is the authoritative record.
    //
    // Safe from any thread. This is the ONLY mutation of info_.name after
    // construction, and it synchronizes on mutex_; ApplyPreset similarly
    // updates info_.agent_preset under that same mutex. Unlocked readers must
    // use info_snapshot(); info() stays a plain const-ref for the truly
    // immutable fields (session_id, launched_by_session_id, project_root).
    void SetName(std::string name);

    // A rename's store write and its SetName as one step: `persist` runs
    // the write, and only its true is published. Serialized per session, so
    // two renames racing (a user's /rename and the titler's) leave the live
    // name and the store agreeing on the same winner. Safe from any thread;
    // `persist` may throw, and then nothing is published.
    bool RenameWith(const std::function<bool()>& persist, std::string name);

    // The provider this session is currently running, shared (instances are
    // stateless by contract). The ONLY writer is ApplyPreset on the worker
    // between turns, and that swap now takes mutex_ too, so a titler thread can
    // snapshot it safely. Null only in plain test sessions that never had one.
    std::shared_ptr<llm::LlmProvider> ProviderSnapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return provider_;
    }
    // The provider and the model name it serves, under one hold: ApplyPreset
    // swaps both under mutex_, so two separate reads could pair an old
    // provider with a new preset's model.
    std::pair<std::shared_ptr<llm::LlmProvider>, std::string> ProviderAndModelSnapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {provider_, preset_.provider.model_name};
    }

    // The session's transcript read side. Bound at construction and never
    // mutated, so the shared_ptr copy is safe from any thread. Null when the
    // session is not SQLite-backed (plain tests).
    std::shared_ptr<const session::SessionReader> history_reader() const {
        return history_reader_;
    }

    // --- commands::SessionControl ------------------------------------------
    // Worker-thread only, which is what makes the mutating half lock-free: a
    // command that touches this is not RunsBesideTurn(), so it runs on the worker
    // between turns -- the same thread that reads it while running one.
    const std::string& session_id() const override { return params_.session_id; }
    // What a subagent spawned from this session inherits (SessionParams).
    std::string root_session_id() const {
        return params_.root_session_id.empty() ? params_.session_id : params_.root_session_id;
    }
    const nlohmann::json& run_options() const { return params_.run_options; }
    // Immutable for the session's lifetime (SessionParams::project_root): no
    // lock, and safe from any thread.
    std::filesystem::path project_root() const override { return params_.project_root; }
    std::optional<std::size_t> CompactNow(std::string_view prompt_override = {}) override {
        return loop_->CompactNow(prompt_override);
    }
    std::size_t ClearHistory() override {
        const std::size_t dropped = loop_->history().size();
        loop_->ClearHistory();
        return dropped;
    }
    tools::PermissionInspector& permissions() override { return executor_; }
    // Core's own handle on the loop (subagent spawning, tests); not part of
    // SessionControl, so commands cannot reach it.
    AgentLoop& loop() { return *loop_; }
    // WORKER-THREAD ONLY: a reference into state the worker rewrites in
    // ApplyPreset. A command that runs beside a turn is on the RPC layer's pool, not the
    // worker, and must use preset_snapshot() instead.
    const AgentPreset& preset() const override { return preset_; }
    // Safe from any thread: a copy taken under the session lock. This is what
    // commands running beside a turn (off the worker) read.
    AgentPreset preset_snapshot() const override;
    std::string ApplyPreset(AgentPreset preset) override;

    // Session-start and /agent activation of the preset's tool_sources: every
    // member is Activate()d through its source; a failure is surfaced as an
    // ErrorEvent and the session proceeds with that member's group empty
    // until the member comes up. Sets the loop's active group list. Runs where blocking is
    // allowed -- session construction and the worker at a preset-switch
    // boundary -- never the RPC reader.
    void RefreshToolSources();
    const std::optional<common::ModelRef>& model_override() const override {
        return model_override_;
    }
    void set_model_override(std::optional<common::ModelRef> ref) override;
    // /reload (session_reload.cpp). Worker thread, between turns.
    commands::PromptReload ReloadPrompt() override;
    // /rename: persist first (rename-then-notify -- the stored row is the
    // authoritative record), then SetName for the partial metadata event.
    // Unconditional, unlike the titler's seam: the user's choice wins.
    // Thread-safe: SetName takes mutex_; a command running beside a turn may
    // call this from the RPC pool.
    bool RenameSession(const std::string& name) override;
    std::optional<RetentionInfo> Retention() const override;
    bool SetRetention(const std::string& retention_class, std::string* error) override;
    // Emits the root's current class on this session's stream (a partial
    // SessionMetadataEvent). Any thread.
    void AnnounceRetention();
    // The cancel generation as of NOW, not the last popped turn's base: a
    // Cancel that ended an earlier turn must not read as cancelling this
    // command. `this` outlives the probe -- it is used only inside the
    // command's own Execute.
    std::function<bool()> CancelProbe() const override {
        const std::uint64_t base = cancel_gen_.load(std::memory_order_acquire);
        return [this, base] {
            return cancel_gen_.load(std::memory_order_acquire) != base ||
                   terminated_.load(std::memory_order_acquire);
        };
    }



    // The registry the /agent command re-resolves against. Borrowed; it
    // outlives every session. Constructor-injected from SessionParams --
    // see that struct's "constructor-injected wiring" section.
    const AgentPresetRegistry* presets() const { return presets_; }
    // The prompt a child's system prompt starts with (SessionParams::
    // system_prefix_prompt); "" none. Immutable, any thread.
    const std::string& system_prefix_prompt() const { return params_.system_prefix_prompt; }
    // The rules this session enforces now (a preset switch replaces them).
    const tools::PermissionPolicy& policy() const { return executor_.policy(); }
    const tools::PermissionModels& permission_models() const {
        return executor_.permission_models();
    }
    // The run mode now: the stance a child session started from here inherits.
    tools::PermissionRunMode run_mode() const { return executor_.run_mode(); }

    // The initial-attach guard reads these. A session that has never been
    // attached is reaped after a short grace period -- purely a safety net
    // against a non-conforming client, since attaching is a client protocol
    // obligation (see ARCHITECTURE.md "Session lifetime").
    //
    // S5: N STREAMS MAY ATTACH, not one. SessionServiceImpl owns the actual
    // Subscribe/Unsubscribe against the transport (via transport()) now that
    // Session no longer names rpc::EventBroadcaster -- these two calls are
    // its obligation to Session in exchange: bracket every subscribe/
    // unsubscribe so ever_attached()/has_subscribers() keep meaning what they
    // always meant. The reaper's detached-idle rule reads has_subscribers();
    // it deliberately replaced the old single-stream `attached_` flag, which
    // existed only because one queue had one consumer.
    void NotifyAttached() {
        ever_attached_.store(true, std::memory_order_release);
        subscriber_count_.fetch_add(1, std::memory_order_acq_rel);
    }
    void NotifyDetached() {
        detached_at_.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                           std::memory_order_release);
        subscriber_count_.fetch_sub(1, std::memory_order_acq_rel);
    }
    bool has_subscribers() const {
        return subscriber_count_.load(std::memory_order_acquire) > 0;
    }

    // Live background tasks (background bash whose STARTED event has not yet
    // been followed by a terminal one). The reaper's quiescence rule reads
    // this: reaping a session with running background work would kill that
    // work. Conservative failure mode -- a watcher that dies without emitting
    // a terminal event leaks the count UPWARD, i.e. toward "never reap".
    // The counter itself lives on the channels block (SessionChannels), which
    // is the object the maintaining sink outlives.
    std::size_t background_tasks_live() const {
        return channels_->background_tasks_live.load(std::memory_order_acquire);
    }

    bool ever_attached() const { return ever_attached_.load(std::memory_order_acquire); }
    // When a stream last let go of it (the epoch until one has): the
    // reaper's finished-child grace runs from here, so a brief attach
    // between two sweeps restarts it.
    std::chrono::steady_clock::time_point detached_at() const {
        return std::chrono::steady_clock::time_point(
            std::chrono::steady_clock::duration(detached_at_.load(std::memory_order_acquire)));
    }
    std::chrono::steady_clock::time_point created_at() const { return created_at_; }

    bool terminated() const { return terminated_.load(std::memory_order_acquire); }
    bool idle() const;
    // idle(), and nothing staged that the worker will wake for on its own: no
    // background result while wake-on-injection is on, no steering text, no
    // pending continuation. Paused: nothing staged at all, and the pause and
    // what it owes stored (the worker writes down what arrives; see
    // RunArrivalsFlush).
    // What a SessionIdleEvent means, minus the live tasks and children the
    // registry checks (it owns the child map).
    bool settled() const;
    // Counts the worker's busy spans: bumped each time it leaves idle for a
    // work item or a wake turn. The registry's idle announcement compares it
    // across sweeps, so a busy span no sweep happened to observe still re-arms
    // the next SessionIdleEvent.
    std::uint64_t busy_generation() const;
    // Returns once the worker is past an item whose end it already told the
    // clients -- a turn's TurnCompletedEvent, the result of a command or
    // selection it ran, a rewind's outcome -- or the session is ending. The
    // worker still has that item's bookkeeping to do after telling, and a
    // client acting on the end (a `minimal run` deleting the empty session
    // its refused prompt left) otherwise found the session "still working"
    // in that moment. Waits for nothing else, and promises nothing more: the
    // next item may already run, and an ending session returns at once --
    // the caller's own check decides. Blocks for as long as the bookkeeping
    // takes (core code; observers are dispatched off the worker). Never
    // called by the worker itself.
    void AwaitToldItemEnd();

    // Testing seam: blocks until the turn queue is empty and the worker is idle.
    // Production code never waits on a session -- the client is driven by the
    // event stream, not by turn completion.
    bool WaitForIdleForTesting(std::chrono::milliseconds timeout);

    // Testing seam: pins the background-task count the way a live background
    // bash would (a STARTED with no terminal event yet), without running one.
    // The reaper's quiescence rule and the relaxed process idle exit both read
    // this counter; production never sets it directly.
    void SetBackgroundTasksForTesting(std::size_t live) {
        channels_->background_tasks_live.store(live, std::memory_order_release);
    }

    // Testing seam: how many items wait on the work queue (turns, commands,
    // gate checks), so a test can act once its item is queued.
    std::size_t QueuedWorkForTesting() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return work_.size();
    }

    // Testing seam: how many later Terminate callers wait for the first
    // one's teardown to finish, so a test can hold that teardown until the
    // second caller is provably waiting on it.
    std::size_t TeardownWaitersForTesting() const {
        std::lock_guard<std::mutex> lock(teardown_mu_);
        return teardown_waiters_;
    }

private:
    void WorkerMain();
    // info_ copied under mutex_ -- the snapshot the Notify* call sites take, so
    // a concurrent SetName can never race a payload copy.
    SessionInfo InfoSnapshot() const;
    // nullopt = the wake path: a turn whose user content is the injected
    // messages themselves (see SessionParams::wake_on_injection).
    void RunOneTurn(std::optional<std::string> text, const QueuedTurn* overrides = nullptr);
    // Runs the loop for one turn and contains every way it can fail: a failed
    // turn is an event on the wire plus a default-constructed result, never an
    // exception out of the worker. `expand_mentions`: a person typed `text`
    // (false for a seeded turn, another session's model's text, and for a
    // prompt a turn gate replaced). `first_seq` is the transcript seq the
    // turn would start at.
    // `sent_by`: a seeded turn's launcher (QueuedTurn::sent_by); empty: typed.
    TurnResult ExecuteTurn(std::optional<std::string> text, bool expand_mentions,
                           std::string sent_by, std::int64_t& first_seq);
    // The every-exit-path obligations after a turn (vetoed, failed or complete):
    // name refresh, the wire terminator, the observer summary, the subagent
    // completion hook, the continuation record -- in that order, each guarded
    // separately so one failing stage cannot skip the later ones.
    // `seeded`: the turn was the task (SubmitSeededTurn), the only one that
    // fires the completion hook.
    void FinishTurn(TurnResult result, bool vetoed, bool seeded, std::int64_t first_seq,
                    const std::string& default_name_candidate,
                    std::chrono::steady_clock::time_point started);
    // Fires the owned task's on_finished EXACTLY ONCE across every exit path
    // (a completed turn in RunOneTurn, a terminate that lands before the
    // task's turn ever ran) and ends the ownership -- a blocking parent waits
    // on a promise this sets, and setting it twice throws. No-op when no task
    // is owned. `context` names the caller in the warn log on a throwing
    // hook, e.g. " during teardown".
    void FireOnTurnFinishedOnce(const TurnResult& result, std::string_view context);
    // A seeded task's switch, on the worker before its turn: the preset
    // (persisted like /agent), then -- only if it took -- the model and the
    // task's round bound.
    void ApplyTaskSwitch(const TaskSwitch& task_switch);
    // Terminate's answer to the work it takes off the queue: a CommandResult
    // error per command and selection, TurnCanceled per turn (queued, or steered and not
    // yet flushed), an error per rewind -- a
    // client waiting on any of them hears that it will not run.
    void AnswerUnrunWork();
    void RunOneCommand(const QueuedCommand& command);
    void RunOneRewind(const QueuedRewind& request);
    void RunOneSelection(const QueuedSelection& selection);
    void RunSelection(const QueuedSelection& selection);   // RunOneSelection's body
    // A paused session's flush-only item: appends and persists what arrived
    // (AgentLoop::FlushArrivals) and marks a continuation owed when it is
    // something the session would have woken for, unless a cancel moved the
    // generation past `cancel_base` meanwhile. No provider call.
    void RunArrivalsFlush(std::uint64_t cancel_base);
    // RefreshModel's worker half: re-resolves and applies, at a boundary.
    void RunModelRefresh();
    // `current` with the catalog's present answer for its model applied
    // (ResolveCached: never a fetch), when that changes what a model gives
    // a preset; nullopt when it changes nothing, the catalog has no answer,
    // or the answer would move the session to another connection or wire id.
    std::optional<AgentPreset> RefreshedPreset(const AgentPreset& current) const;
    // Answers a selection's request_id with `result` (CommandResult on the
    // wire, as a command's answer).
    void EmitSelectionResult(const QueuedSelection& selection, commands::CommandResult result);
    // The full E-additions metadata set (name, preset, model, run mode,
    // context window) as one SessionMetadataEvent. Called after anything
    // mutates what it carries -- ApplyPreset, a run-mode switch -- so every
    // attached client's status bar refreshes without a re-attach. Worker
    // thread and the command pool are both safe: EmitEvent's sink never
    // blocks.
    void EmitMetadataChanged();
    // The one place the loop and executor learn which preset and provider
    // govern the next turn: preset commits, per-turn borrows and the borrow's
    // restore all go through here so the copies can never diverge. The run
    // mode is ApplyRunMode's.
    void ApplyEffective(const AgentPreset& preset, llm::LlmProvider& provider);
    // Sets the executor to the user's current run mode, narrowed to `ceiling`
    // when set (a borrowed preset's). Under mutex_, like SetRunMode, so a
    // switch landing during a borrow's restore is never undone by the
    // restore's older read.
    void ApplyRunMode(std::optional<tools::PermissionRunMode> ceiling);
    // Answers a rewind with an ErrorEvent. Publish never blocks on any path;
    // the only refusal is a broadcaster closed by termination.
    void EmitRewindRefusal(const std::string& reason);
    // The success event: what the active transcript now ends at, so the client
    // can trim its scrollback and clear streaming state.
    void EmitSessionRewound(std::int64_t truncated_to_seq, std::int64_t active_last_seq);
    // Builds the context and dispatches. Shared by the worker path and the
    // beside-turn pool path so the two cannot diverge on what a command may reach.
    void ExecuteCommand(const QueuedCommand& command, bool busy);
    // Publishes a CommandResult. The sink never blocks, so the RPC pool and
    // the worker are equally safe callers.
    void EmitCommandResult(commands::CommandResult result, const QueuedCommand& command);
    // The turn terminator. Emitted on EVERY exit path, including failures --
    // a client that learns a turn ended only by seeing it succeed hangs on
    // every error.
    void EmitTurnCompleted(llm::StopReason stop_reason, const llm::Usage& usage,
                           bool hit_max_turns, bool usage_estimated = false,
                           std::string result_json = {}, std::string result_failure = {},
                           std::string stop_plugin = {}, std::string stop_code = {},
                           std::string fallback_model = {});
    // A brand-new session is unnamed until its first user turn's text names it:
    // `candidate` (agent::DefaultSessionName of the turn's raw text, computed
    // by RunOneTurn before the turn runs) is stored via
    // HistoryStore::SetDefaultNameIfUnset -- the domain rule (WHICH text
    // counts, how it is shaped) lives here, not in SessionDatabase; the store
    // only guards "still unnamed" and persists. Only when the store confirms
    // this call is the one that set it does info_ update and a
    // SessionMetadataEvent go out -- the wire source the TUI's tab label
    // refreshes from. Worker thread only.
    void EmitDefaultNameIfComputed(const std::string& candidate);
    bool IsCancelled() const;
    // Cancel's whole interrupt of the running turn, under mutex_: held
    // across it, the worker cannot pop the next turn in between, so nothing
    // here (the generation, the turn's tokens, its open prompts, the advisor)
    // reaches a turn that starts after. True when it cleared a pause.
    bool InterruptRunningLocked();
    // Every queued and steered user turn a flush by `sender` takes
    // withdrawn, under mutex_; their ids, for the TurnCanceled announcements
    // made after the lock. The steered turns it leaves (another client's)
    // move to the work queue's front, to run as turns of their own.
    std::vector<std::uint64_t> WithdrawAllQueuedLocked(TurnSender sender);
    // The state the worker's wait predicate decides on (see WorkerShouldProceed).
    // Called under mutex_.
    WakeInputs WakeSnapshot() const;
    // Worker-only (the working history mutates on the worker): what does the
    // history hold after the model's last word? Forwarded to the loop;
    // combined with last_turn_natural_ it distinguishes "steering or a
    // background result flushed after the model finished" (answer it) from
    // "a seeded turn failed before its first response" (the seed IS the
    // unanswered text -- the user retries, no automatic provider call fires).
    UnansweredTail HistoryUnanswered() const;
    // The only call to worker_.join(), reached from both branches of
    // Terminate(). std::call_once makes a second, concurrent caller BLOCK
    // here rather than also calling join() -- concurrent join() on one
    // std::thread is UB. The self-join check stays at each call site (not
    // folded in here): a self-terminating worker must still be able to run
    // this without blocking on itself, and only an external caller's call
    // should ever perform or wait on the real join.
    void JoinWorkerOnce();
    // Is the caller the worker thread? Reads worker_id_, never worker_:
    // std::thread::get_id() races the join another caller may be running.
    bool OnWorker() const {
        return worker_id_.load(std::memory_order_acquire) == std::this_thread::get_id();
    }
    // A later Terminate caller's wait for the first one's whole teardown
    // (teardown_done_). Returns at once on the first caller's own thread.
    void AwaitTeardown();

    SessionParams params_;
    SessionInfo info_;
    AgentPreset preset_;
    common::Logger& logger_;
    SessionObserverRegistry& observers_;

    // shared_ptr, not unique_ptr: with ProviderInstanceCache the instance is
    // SHARED across sessions, so the session holds a reference rather than
    // ownership. Stateless-by-contract providers are freely shareable.
    std::shared_ptr<llm::LlmProvider> provider_;
    std::unique_ptr<session::HistoryStore> store_;

    // Track M: the read side of the durable transcript and the tool-facing
    // window over it (docs/EXTENSIBILITY.md §2.1). Declared BEFORE loop_ so
    // destruction order is safe: loop_ is destroyed first, and it is what
    // borrows history_window_ -- the borrowed pointer never outlives the
    // window. Null pair when the store is not SQLite-backed (plain tests).
    std::shared_ptr<const session::SessionReader> history_reader_;
    std::unique_ptr<session::HistoryWindow> history_window_;

    // Domain-only cross-thread state; always Session's own (nothing external
    // ever needs to share it since the transport half split out).
    std::shared_ptr<SessionChannels> channels_;
    // ToolContext::session_lifetime's only strong owner; reset in Terminate.
    std::shared_ptr<const void> lifetime_ = std::make_shared<char>(0);
    // The permission decision source: always producer-supplied now (the wire
    // default, an advised checker, or a test fake) -- see
    // SessionParams::permission_checker.
    std::unique_ptr<tools::PermissionChecker> checker_;
    std::unique_ptr<commands::ConfirmationBroker> confirmations_;
    // May be null (see SessionParams::prompt_broker).
    std::unique_ptr<tools::PromptBroker> prompt_broker_;
    // See SessionParams::transport.
    std::shared_ptr<SessionTransport> transport_;
    // transport_->Publish as a copyable callable: what the loop's and tools'
    // sinks capture, keeping the transport alive past this Session.
    SessionEventSink event_sink_;
    // Mirrors the transport's own subscriber count (Session cannot query it
    // directly any more) so has_subscribers()/ever_attached() keep working off
    // NotifyAttached()/NotifyDetached() calls from whoever owns Subscribe/
    // Unsubscribe now (SessionServiceImpl).
    std::atomic<std::size_t> subscriber_count_{0};

    tools::ToolExecutor executor_;
    std::unique_ptr<AgentLoop> loop_;

    // The command surface. Borrowed: both outlive every session.
    const commands::CommandRegistry* commands_ = nullptr;
    const commands::ProjectCommandSource* project_commands_ = nullptr;
    const AgentPresetRegistry* presets_ = nullptr;
    // A QueuedModelRefresh is in the queue (RefreshModel coalesces). Under
    // mutex_.
    bool model_refresh_queued_ = false;
    ProviderResolver* provider_resolver_ = nullptr;
    // The process-wide hook dispatcher (track O), read from loop_config.hooks
    // in the constructor -- one field, not two (Phase 5 step 8):
    // LoopConfig::hooks already drives AgentLoop's compaction emissions, so
    // Session reads the same copy for kUserPromptSubmit and the ToolExecutor
    // it builds, instead of also taking its own SessionParams::hooks.
    const hooks::HookDispatcher* hooks_ = nullptr;
    const TurnGateRegistry* turn_gates_ = nullptr;
    // The preset the last turn ran under (a per-turn borrow included); on a
    // resume, seeded with the stored row's (SessionParams::last_turn_preset).
    // What TurnGateRequest::continues_session compares against. Worker-only.
    std::string last_turn_preset_;
    // SessionParams::render_context; worker thread (ApplyPreset).
    std::function<std::string(const AgentPreset&, tools::PermissionRunMode)> render_context_;
    // SessionParams::launched_sessions; worker thread (ReloadPrompt).
    std::function<std::vector<std::string>()> launched_sessions_;
    // The per-turn borrow (model, agent preset) of the last turn when it
    // ended paused, for its continuation; nullopt after any other end.
    // Worker-only.
    std::optional<QueuedTurn> paused_borrow_;
    // The user's explicit model choice. Outranks the preset's, and survives
    // /agent re-resolving it.
    std::optional<common::ModelRef> model_override_;

    // Two signals, because they mean different things: cancel ends the CURRENT
    // turn and is inert for the next one; terminated ends the session.
    //
    // Cancel is a GENERATION, not a flag, because a flag cannot express "this
    // turn, not the next one" without a race in either clearing direction:
    // clearing after the pop loses a Cancel that landed in the pop-to-clear
    // window; clearing before the pop loses one that landed before the worker
    // got there, which then runs a full turn the user cancelled. Instead the
    // worker records the generation at pop time (turn_cancel_base_) and a turn
    // is cancelled iff the generation has moved since. A Cancel for a turn that
    // has already finished lands on the NEXT turn only if the user cancels
    // again -- which is exactly what "cancel ends the current turn" means.
    std::atomic<std::uint64_t> cancel_gen_{0};
    // Written by the worker when it pops a turn; read by IsCancelled on the
    // worker's own call stack (loop, sink, tools, compactor).
    std::atomic<std::uint64_t> turn_cancel_base_{0};
    // The event-driven face of the same mechanism: the worker mints a token
    // per turn (recorded in the agent loop, handed to every ToolContext), and
    // Cancel/Terminate fire every live one, so a tool blocked on a condition
    // variable wakes immediately instead of polling. See tools/cancel_token.hpp.
    tools::CancelSource cancel_source_;
    // The advisor cancel holder, when an advisor is composed for this session:
    // Cancel/Terminate move it, every pop begins a turn on it, and a DETACHED
    // advise thread polls its own probe of the shared state after this
    // Session is destroyed. Null without an advisor. See AdvisorCancelSource.
    std::shared_ptr<tools::AdvisorCancelSource> advisor_cancel_source_;
    std::atomic<bool> terminated_{false};
    // Pause + "a continuation is owed" (see PauseGate). Reads are lock-free
    // (paused() from any thread, AgentLoop's mid-turn probe on the worker);
    // every WRITE happens under mutex_.
    PauseGate pause_;
    // The gate state the store last took (sessions.pause_state): the worker
    // writes the gate down whenever it differs -- with a turn's outcome, or
    // on its own between items (WakeInputs::pause_unsaved) -- and Terminate
    // writes what is left. Never the reader, which must not block on the
    // store. Guarded by mutex_.
    PauseGate::State pause_saved_ = PauseGate::State::kNotPaused;
    // The last pause write failed: pause_saved_ names what was tried, so the
    // worker does not spin on a broken store, and Terminate tries it once
    // more. Guarded by mutex_.
    bool pause_save_failed_ = false;
    // Stores `state` (best effort: a failure is logged) and records it as
    // saved. Worker thread, or Terminate once the worker is done; never
    // under mutex_.
    void SavePauseState(PauseGate::State state);
    // The user's runtime run-mode choice (shift+tab), mirrored from the
    // executor's atomic at every write. The executor's value IS the live one;
    // this is the sticky record PresetRestore and /agent re-resolutions need
    // -- neither params_.run_mode_override nor preset_.run_mode tracks a
    // runtime switch. Guarded by mutex_: the reader writes it in SetRunMode,
    // the worker in ApplyPreset and the borrow path.
    tools::PermissionRunMode desired_run_mode_;
    // Worker-only, recorded where RunOneTurn's `result` is final: did the
    // last turn end with a NATURAL model stop? What gates the steering
    // sweep -- a failed turn's seed, a turn cancelled before its first
    // response, and a vetoed prompt all leave unanswered user text at the
    // history's end too, and answering any of them automatically would
    // retry a dead backend, resurrect a halted turn, or bypass a hook.
    bool last_turn_natural_ = false;
    // Worker-only, recorded beside last_turn_natural_: how many turns in a
    // row have FAILED on a transient error (TurnError::transient). While it
    // is between 1 and kMaxFailedTurnRewakes, task results and notices the
    // failed turn left unanswered wake the worker again; past it they wait
    // for the next turn something else starts. Any other ending resets it.
    int transient_failures_in_a_row_ = 0;
    // Set (under mutex_) once WorkerMain finished its startup, before the first
    // queued item; read by WaitForIdleForTesting.
    bool worker_started_ = false;
    // The task (BeginTask, or SessionParams at construction): who owns it and
    // what its end calls, under task_mu_ -- a pending task is a set
    // task_finished_. owned_ mirrors "a pending task with an owner" for
    // lock-free readers (the registry's sweeps). Cleared by
    // FireOnTurnFinishedOnce, so a later turn a person runs in the child is
    // not its owner's business.
    mutable std::mutex task_mu_;
    std::string task_owner_;
    std::function<void(const TurnResult&)> task_finished_;
    std::atomic<bool> owned_{false};
    std::atomic<std::uint64_t> launch_generation_{0};
    std::atomic<bool> ever_attached_{false};
    std::atomic<std::chrono::steady_clock::rep> detached_at_{0};   // see detached_at()
    std::chrono::steady_clock::time_point created_at_ = std::chrono::steady_clock::now();

    mutable std::mutex mutex_;
    // Held by a submitter from queueing a turn until its TurnQueued is
    // published, and passed through (empty section) by the worker before it
    // publishes a TurnStarted: the worker may pop the turn the moment mutex_
    // is released, and the wire must still say "queued" before "started".
    // Taken before mutex_, never under it.
    std::mutex announce_mutex_;
    std::condition_variable turn_cv_;
    WorkQueue work_;  // guarded by mutex_
    // Replaces what used to be two independent mutex_-guarded bools:
    // running_turn_ (set for every work item, including commands/rewinds)
    // and in_turn_ (true only while the worker is literally inside
    // RunOneTurn -- what SubmitTurn's real-time steering routing keys on,
    // narrower than "the worker is busy at all"). in_turn_ ⟹ running_turn_
    // held only by convention before; kRunningTurn vs. kRunningOther makes
    // that a property of the value set instead. mutex_-guarded, like both
    // fields it replaces.
    enum class WorkerActivity : std::uint8_t {
        kIdle,
        kRunningTurn,   // inside RunOneTurn: a real turn is executing
        kRunningOther,  // worker busy but not literally inside RunOneTurn
                        // (a command/rewind, or RunOneTurn's own entry/exit
                        // windows before/after its in-turn span)
    };
    WorkerActivity worker_activity_ = WorkerActivity::kIdle;
    // See busy_generation(). Guarded by mutex_ with worker_activity_.
    std::uint64_t busy_generation_ = 0;
    // The turn the worker popped and has not finished: its TurnStarted id
    // (0 for a wake or resume turn). Empty between turns and while a command
    // or rewind runs. Set at the pop, under the same hold as the cancel
    // generation's base, so CancelTurn reads "this turn runs" exactly when a
    // generation bump reaches it; cleared as its TurnCompleted goes out.
    // Guarded by mutex_.
    std::optional<std::uint64_t> running_turn_id_;
    // The worker's item told the clients it is over (AwaitToldItemEnd) and
    // only its bookkeeping is left. Set before the telling event goes out,
    // cleared once the item is done (WorkerMain's flip to kIdle, before it
    // pops another); told_end_cv_ wakes the waiters.
    // Guarded by mutex_, with worker_thread_: the worker's id, recorded as it
    // starts -- a command answered on the RPC pool ends no worker item.
    bool item_end_told_ = false;
    std::thread::id worker_thread_;
    std::condition_variable told_end_cv_;
    // Called by the item's ending event, before it goes out; a no-op off the
    // worker. Takes mutex_.
    void MarkItemEndTold();
    // Per-session monotonic id handed to each queued user turn (QueuedTurn),
    // announced by TurnQueuedEvent at submit time and addressed by
    // CancelQueuedTurn / TurnCanceledEvent. Guarded by mutex_ with the queue.
    std::uint64_t next_turn_id_ = 1;
    // A SubmitFenced compaction is queued or running: the next one is
    // refused until RunOneCommand clears this. Guarded by mutex_.
    bool compaction_pending_ = false;
    // Bumped by every pause change made by anyone but SubmitFenced
    // (SetPaused, even a no-op one; the submit auto-resume; Cancel). A
    // queued /compact lifts the pause it raised only while this is unchanged.
    // Guarded by mutex_.
    std::uint64_t pause_epoch_ = 0;
    // The fenced commands still to run that share the pause one of them
    // raised at fence_epoch_: only the last one to finish lifts it.
    // Guarded by mutex_.
    std::size_t fence_holders_ = 0;
    std::uint64_t fence_epoch_ = 0;

    // Serializes RenameWith and the default name: each one's store write
    // and its publish.
    std::mutex rename_mu_;

    std::thread worker_;
    // The worker's id, stored by the worker itself as it starts (see
    // OnWorker); a default id until then, which no caller's thread has.
    std::atomic<std::thread::id> worker_id_{};
    std::once_flag join_once_;
    // The first Terminate's teardown, for every later caller to wait out: a
    // second caller (the destructor, most dangerously) must not return while
    // the first is still emitting SessionEnded, closing the transport or
    // firing the task hook through this object. terminator_ is the first
    // caller's thread, so a Terminate re-entered from its own teardown (a
    // hook that ends the session) returns instead of waiting on itself.
    mutable std::mutex teardown_mu_;
    std::condition_variable teardown_cv_;
    bool teardown_done_ = false;
    std::thread::id terminator_;
    std::size_t teardown_waiters_ = 0;
};

}  // namespace minimal::agent
