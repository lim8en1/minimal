#include "minimal/agent/session.hpp"

#include "minimal/sidecar/launch_context.hpp"
#include "minimal/agent/retention_access.hpp"

#include <algorithm>


#include "minimal/agent/provider_resolver.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "minimal/agent/mention_expansion.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/agent/session_naming.hpp"
#include "minimal/agent/session_sinks.hpp"
#include "minimal/agent/tool_source_activation.hpp"
#include "minimal/agent/turn_borrow.hpp"
#include "minimal/agent/transcript_rewinder.hpp"
#include "minimal/commands/session_selection.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/config/permission_codec.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/agent/policy.hpp"

namespace minimal::agent {
namespace {

// The client stream whose /-command runs on this thread (ExecuteCommand): a
// turn the command submits through SessionControl -- a commands-md
// expansion -- is that client's, not the server's. And the command's
// request id, which that turn's TurnQueuedEvent echoes: what lets the client
// tell its command's turn from another client's (`minimal run /cmd` on a
// session someone joined).
thread_local TurnSender t_command_sender = kNoSender;
thread_local std::string t_command_request_id;

// The stop reason as the run record stores it: stable lower-case words, so a
// reader of the column never depends on an enum's order.
const char* StopReasonName(llm::StopReason reason) {
    switch (reason) {
        case llm::StopReason::EndTurn: return "end_turn";
        case llm::StopReason::ToolUse: return "tool_use";
        case llm::StopReason::MaxTokens: return "max_tokens";
        case llm::StopReason::StopSequence: return "stop_sequence";
        case llm::StopReason::ContentFilter: return "content_filter";
        case llm::StopReason::Refusal: return "refusal";
        case llm::StopReason::Cancelled: return "cancelled";
        case llm::StopReason::Paused: return "paused";
        case llm::StopReason::Rejected: return "rejected";
        case llm::StopReason::Guarded: return "guarded";
        case llm::StopReason::Unknown: break;
    }
    return "error";
}

// Why a preset switch was refused, as its command answers it: never empty,
// since empty is "it took".
std::string RefusalOf(const std::exception& error) {
    std::string what = error.what();
    return what.empty() ? std::string("its provider could not be set up") : what;
}

// Fails construction loudly, before any member is built, rather than letting
// a missing wiring field surface later as a silently-dropped event. Every
// real session gets these from the registry's wiring step
// (SessionRegistry::CreateResolved); a test that constructs a Session
// directly must call rpc::FinishSessionWiring (or supply fakes) itself first.
// The events after which a session's status (its live state, its labels)
// may read differently: its turn edges, its queue, its metadata. A prompt
// opening or resolving is the transport's to tell (FinishSessionWiring).
bool ChangesStatus(const SessionEvent& event) {
    return std::holds_alternative<TurnStarted>(event) ||
           std::holds_alternative<TurnCompleted>(event) ||
           std::holds_alternative<TurnQueued>(event) ||
           std::holds_alternative<TurnCanceled>(event) ||
           std::holds_alternative<SessionMetadataChanged>(event);
}

SessionParams&& RequireWiring(SessionParams&& params) {
    if (!params.transport) {
        throw std::invalid_argument("SessionParams::transport is required");
    }
    if (!params.permission_checker) {
        throw std::invalid_argument("SessionParams::permission_checker is required");
    }
    if (!params.confirmation_broker) {
        throw std::invalid_argument("SessionParams::confirmation_broker is required");
    }
    return std::move(params);
}

}  // namespace

Session::Session(SessionParams params, AgentPreset preset,
                 std::shared_ptr<llm::LlmProvider> provider, std::unique_ptr<session::HistoryStore> store,
                 tools::ToolRegistry& registry, LoopConfig loop_config,
                 SessionObserverRegistry& observers, common::Logger& logger, ResumeSeed seed)
    : params_(RequireWiring(std::move(params))),
      preset_(std::move(preset)),
      logger_(logger),
      observers_(observers),
      provider_(std::move(provider)),
      store_(std::move(store)),
      // Track M: the registry injects the reader when the transcript is
      // SQLite-backed; plain tests on fake stores leave it null and tools see
      // ctx.history == nullptr. The window is built here, bound to THIS
      // session's id -- a subagent's window is bound to the child's id the
      // same way, which is what isolates the child's transcript from the
      // parent's (docs/EXTENSIBILITY.md §2.1).
      history_reader_(std::move(params_.history_reader)),
      history_window_(history_reader_
                          ? std::make_unique<session::HistoryWindow>(*history_reader_,
                                                                     params_.session_id)
                          : nullptr),
      // Domain-only cross-thread state (background task bookkeeping,
      // injections) -- always Session's own now that the transport half
      // (queue, pending) lives on the producer-supplied wiring instead.
      channels_(MakeSessionChannels()),
      // Every field below is producer-supplied -- see RequireWiring above and
      // rpc::FinishSessionWiring for who builds the wire defaults.
      checker_(std::move(params_.permission_checker)),
      confirmations_(std::move(params_.confirmation_broker)),
      prompt_broker_(std::move(params_.prompt_broker)),
      transport_(std::move(params_.transport)),
      // The status hub hears of the events that move a session's status
      // (ChangesStatus), after the event is on the wire: a watcher reading
      // the session then finds it changed. The worker's own idle edges
      // notify from WorkerMain.
      event_sink_([transport = transport_, changed = params_.status_changed](
                      const SessionEvent& event) {
          const bool accepted = transport->Publish(event);
          if (changed && ChangesStatus(event)) changed();
          return accepted;
      }),
      // The run mode the client asked for wins over the configured default: it
      // is a property of the CLIENT, not of the config. A headless run has no
      // human to answer a prompt, so it must be able to say so. apply_run_mode()
      // is applied downstream, once, by ToolExecutor. A child session's
      // override is its parent's run mode: the stance it inherits (its rules
      // are its own preset's).
      // The grants are its unit's (SessionParams::grants), so an approval
      // for the run covers every session in it.
      executor_(registry, *checker_, preset_.permission_mode, PermissionModelsFor(preset_),
                params_.run_mode_override.value_or(preset_.run_mode), loop_config.hooks,
                params_.grants),
      // The sticky record starts where the executor starts; every later
      // writer (SetRunMode, the borrow path) keeps the two in sync.
      // ApplyPreset deliberately is NOT a writer: a preset re-resolution is
      // a model/policy swap, not a posture change.
      desired_run_mode_(params_.run_mode_override.value_or(preset_.run_mode)) {
    // An advised checker was composed before this Session existed. The
    // producer shares the cancel HOLDER between the checker and these params;
    // the Session's only job is to keep it and move it on Cancel/Terminate
    // and at every pop. The probe the advisor polls is the holder's own -- it
    // captures nothing owned by this object -- because the advise thread is
    // DETACHED on budget expiry and keeps polling after this Session is
    // destroyed (see AdvisorCancelSource).
    advisor_cancel_source_ = params_.advisor_cancel_source;

    // Seeded from what the client asked for. THE REGISTRY already applied it to
    // the preset before construction, but applying is not the same as
    // remembering: /agent re-resolves the preset from disk, and without the
    // choice recorded HERE it would silently revert to the preset's own model.
    model_override_ = params_.model_override;

    info_.session_id = params_.session_id;
    info_.launched_by_session_id = params_.launched_by_session_id;
    info_.root_session_id = params_.root_session_id;
    info_.depth = params_.depth;
    // A child starts owned by its launcher: its task is submitted next. A
    // completion hook with nobody to own it (a test's) is a task, not an
    // ownership: the attach guard still applies to it.
    launch_generation_.store(params_.launch_generation, std::memory_order_relaxed);
    if (params_.on_turn_finished) {
        task_finished_ = std::move(params_.on_turn_finished);
        task_owner_ = !params_.owner_session_id.empty() ? params_.owner_session_id
                                                        : params_.launched_by_session_id;
        owned_.store(!task_owner_.empty(), std::memory_order_release);
    }
    info_.name = params_.name;
    info_.agent_preset = params_.agent_preset;
    info_.project_root = params_.project_root;
    info_.group_id = params_.group_id;

    SessionSinkDeps sink_deps{logger_,
                              params_.session_id,
                              params_.launched_by_session_id,
                              params_.depth,
                              params_.project_root,
                              channels_,
                              lifetime_,
                              event_sink_,
                              observers_,
                              loop_config.hooks,
                              loop_config.turn_gates,
                              history_window_.get(),
                              prompt_broker_.get(),
                              [this] { return IsCancelled(); },
                              [this] { WakeWorker(); },
                              [this] { return InfoSnapshot(); },
                              [this](const std::string& tool_name, const nlohmann::json& input) {
                                  return executor_.hook_labels(tool_name, input);
                              },
                              [this]() -> const AgentPreset& { return loop_->preset(); }};
    SessionSinks sinks = BuildSessionSinks(sink_deps);
    SessionContext& context = sinks.context;
    context.launched_by_session_id = params_.launched_by_session_id;
    context.root_session_id = params_.root_session_id;
    context.depth = params_.depth;
    context.run_options = params_.run_options;
    llm::StreamEventSink& stream_event_sink = sinks.stream_event_sink;
    channels_->SetWake(sink_deps.wake_worker);
    channels_->SetTaskObserver([this](const tools::BackgroundTaskEvent& event) {
        observers_.NotifyBackgroundTask(InfoSnapshot(), event);
    });

    // The real summarizer. Resolved by the loop PER COMPACTION ATTEMPT -- see
    // AgentLoop::Compact: a mid-session /agent switch must change the summary
    // format the way it already changes compression_prompt, and a preset can
    // pin the format with `compaction_strategy:` frontmatter (resolved against
    // the registry borrowed into params_.compaction_strategies). What is
    // passed here is the injected compactor (tests) or nullopt-equivalent;
    // everything else the loop resolves live.
    //
    // seed is non-default only on resume: the stored transcript becomes the
    // loop's working history WITHOUT being re-appended to the store it was
    // loaded from. See ResumeSeed for what its fields carry.
    //
    // on_provider_round: the loop's per-round usage signal routed to the
    // observer registry -- the same fire-and-forget dispatch every other
    // notification takes. InfoSnapshot() is read at CALL time (not captured),
    // so a round dispatched mid-turn reports the session's current name, the
    // same freshness OnTurnCompleted's snapshot has.
    loop_config.on_provider_round = [this](agent::RoundUsage round) {
        observers_.NotifyProviderRound(InfoSnapshot(), std::move(round));
    };
    // THE PER-TURN MODEL FALLBACK (AgentLoop::StreamWithFallback). The
    // settings list is the registry's, read when a turn falls back so a
    // /config edit reaches this session; a fallback model resolves the way a
    // per-turn --model does (TurnBorrow), against the preset the turn runs
    // under, and its instance comes from the shared cache.
    context.fallback_models = [this]() -> std::vector<common::ModelRef> {
        return presets_ != nullptr ? presets_->FallbackModels() : std::vector<common::ModelRef>{};
    };
    context.resolve_fallback = [this](const AgentPreset& base, const common::ModelRef& model) {
        if (provider_resolver_ == nullptr) {
            throw std::runtime_error("no provider resolver wired");
        }
        FallbackTarget target;
        target.preset = provider_resolver_->ResolveModel(base, model);
        target.provider = provider_resolver_->Acquire(target.preset);
        return target;
    };
    loop_config.on_billed_call = [this](agent::BilledCall call) {
        observers_.NotifyBilledCall(InfoSnapshot(), std::move(call));
    };
    loop_ = std::make_unique<AgentLoop>(
        *provider_, executor_, registry, *store_, preset_, loop_config, std::move(context),
        [this] { return IsCancelled(); }, [this] { return paused(); },
        std::move(stream_event_sink), Compactor{}, std::move(seed),
        std::move(params_.project_context), params_.environment.compaction_strategies);

    if (params_.system_prefix && !params_.system_prefix->empty()) {
        loop_->SetSystemPrefix(std::move(*params_.system_prefix));
    }
    params_.system_prefix.reset();
    render_context_ = std::move(params_.render_context);
    launched_sessions_ = std::move(params_.launched_sessions);

    // Borrowed process-wide wiring; see SessionParams.
    presets_ = params_.environment.presets;
    commands_ = params_.environment.commands;
    project_commands_ = params_.environment.project_commands;
    provider_resolver_ = params_.environment.provider_resolver;
    // Phase 5 step 8: the same copy executor_'s init list above already used,
    // kept here for kUserPromptSubmit -- one field, not a second
    // SessionParams::hooks in sync with LoopConfig::hooks by convention.
    hooks_ = loop_config.hooks;
    turn_gates_ = loop_config.turn_gates;
    last_turn_preset_ = params_.last_turn_preset;
    // A reopen starts from the pause its row stored. The shadow is the row's
    // own value, so a stored "owed, not paused" (restored as paused with a
    // continuation owed) is written back as what the session now holds.
    pause_.Restore(params_.stored_pause_state);
    pause_saved_ = params_.stored_pause_state;

    observers_.NotifySessionCreated(InfoSnapshot());
    try {
        // A tool's prompt on a cancelled turn is refused at registration,
        // under the lock CancelPending takes: Cancel moves cancel_gen_ first,
        // so a Cancel landing after a caller's own cancel check is never
        // missed. The transport reads this only until ShutdownPending, which
        // Terminate (and so the destructor) runs first. Bound last, with the
        // worker: no prompt can register before the worker runs, and a
        // constructor that throws runs neither.
        transport_->BindTurnCancelled([this] { return IsCancelled(); });
        worker_ = std::thread([this] { WorkerMain(); });
    } catch (...) {
        // The session never runs (out of threads): the transport lets go of
        // the predicate borrowing this Session, and observers told of its
        // creation hear its end. Each guarded: the construction error is
        // the one to report.
        try {
            transport_->ShutdownPending();
        } catch (...) {
        }
        try {
            observers_.NotifySessionEnded(InfoSnapshot());
        } catch (...) {
        }
        throw;
    }
}

void Session::RefreshToolSources() {
    // See ActivateToolSources for the parallel-with-deadline contract.
    auto activation = ActivateToolSources(preset_.tool_sources, params_.environment.tool_sources,
                                          kToolSourceStartupBudget);
    for (const auto& failure : activation.failures) {
        // Surfaced, not swallowed: an error on the outbound stream is the
        // same channel a failed turn uses, so the client sees WHY the
        // member's tools never appeared.
        EmitEvent(SessionEvent{SessionError{failure.message}});
        logger_.warn("session {}: tool source '{}' member '{}' unavailable: {}",
                     params_.session_id, failure.source_name, failure.member, failure.message);
    }
    loop_->SetToolGroups(std::move(activation.groups));
}

Session::~Session() { Terminate(); }

bool Session::IsCancelled() const {
    // A turn is cancelled iff the cancel generation moved past the base recorded
    // when this turn was popped, or the session is terminating. See the member
    // comment for why this is a generation rather than a flag.
    return cancel_gen_.load(std::memory_order_acquire) !=
               turn_cancel_base_.load(std::memory_order_relaxed) ||
           terminated_.load(std::memory_order_acquire);
}

bool Session::SubmitTurn(std::string text) {
    QueuedTurn turn;
    turn.text = std::move(text);
    turn.sender = t_command_sender;   // a /-command's prompt is its client's
    turn.request_id = t_command_request_id;
    return SubmitTurnWithOverrides(std::move(turn));
}

bool Session::SubmitSeededTurn(std::string text, std::string sent_by,
                               std::shared_ptr<const TaskSwitch> task_switch) {
    QueuedTurn turn;
    turn.text = std::move(text);
    turn.seeded = true;
    turn.sent_by = std::move(sent_by);
    turn.task_switch = std::move(task_switch);
    return SubmitTurnWithOverrides(std::move(turn));
}

std::string Session::owner_session_id() const {
    std::lock_guard<std::mutex> lock(task_mu_);
    return owned_.load(std::memory_order_acquire) ? task_owner_ : std::string();
}

bool Session::BeginTask(std::string owner, std::function<void(const TurnResult&)> on_finished,
                        std::uint64_t launch_generation) {
    if (!on_finished) return false;  // a task is what reports its end
    std::lock_guard<std::mutex> lock(task_mu_);
    if (terminated() || task_finished_) return false;
    launch_generation_.store(launch_generation, std::memory_order_release);
    task_owner_ = std::move(owner);
    task_finished_ = std::move(on_finished);
    owned_.store(!task_owner_.empty(), std::memory_order_release);
    return true;
}

void Session::ApplyTaskSwitch(const TaskSwitch& task_switch) {
    // The preset first: one that cannot be applied (its provider will not
    // come up) leaves the session as it was, the model choice included -- the
    // task then runs on what the child had, under that preset's own bound,
    // never on half a switch. Both persist, as /agent and /model do: the
    // child is the new preset's now, for its next task and its next resume.
    if (!ApplyPreset(task_switch.preset).empty()) {
        loop_->SetMaxTurns(0);
        return;
    }
    const auto ref_of = [](const std::optional<common::ModelRef>& ref) {
        return ref ? ref->str() : std::string();
    };
    if (ref_of(task_switch.model) != ref_of(model_override_)) {
        set_model_override(task_switch.model);
    }
    loop_->SetMaxTurns(task_switch.max_turns);
}

bool Session::SubmitTurnWithOverrides(std::string text, const std::optional<common::ModelRef>& model,
                                      const std::string& agent_preset) {
    QueuedTurn turn;
    turn.text = std::move(text);
    if (model) turn.model = model->str();
    turn.agent_preset = agent_preset;
    turn.sender = t_command_sender;
    turn.request_id = t_command_request_id;
    return SubmitTurnWithOverrides(std::move(turn));
}

bool Session::SubmitTurnWithOverrides(QueuedTurn turn) {
    // Set => the session refuses this turn outright (terminated, or the
    // backlog check below); emitted as a SessionError once the lock is
    // released. Every refusal reason must go through this, not a bare
    // `return false` under the lock: SubmitTurn's contract (session.hpp) is
    // that false always comes with a visible error on the wire, so a client
    // is never left waiting on a turn that was silently dropped.
    std::optional<std::string> refusal;
    bool steered = false;
    bool auto_resumed = false;
    // Until TurnQueued is out (announce_mutex_): the worker may pop the turn
    // as soon as mutex_ is released below.
    std::lock_guard<std::mutex> announcing(announce_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) {
            refusal = "session already terminated";
        } else {
            // A child whose task has finished still takes a person's turns:
            // its result went to its parent once (on_turn_finished), and what
            // is typed into its tab afterwards is that person's, as in any
            // session.
            //
            // AUTO-RESUME: a user message while paused IS the intent to continue,
            // unless the operator opted out. Cleared under the same lock as the
            // routing below, so the mid-turn case (steering) lets the running
            // turn continue past the pause check and answer the message within
            // itself, and the idle case queues a normal turn -- but only once
            // the message is accepted: a refused one resumes nothing. The
            // metadata event -- what every attached status bar refreshes from
            // -- goes out after the lock.
            const bool resume = pause_.paused() && params_.pause_auto_resume_on_submit;
            // REAL-TIME STEERING: a plain text turn arriving while the AGENT is
            // mid-turn (worker_activity_ == kRunningTurn, not just "the worker is
            // busy" -- a command running is not a turn to ride) does not queue
            // behind the turn; it is staged onto the injection queue and
            // appended at the next tool-result boundary, so
            // the very next provider request carries
            // [..., assistant(tool_use), user(tool_results), user(steering)].
            // Overrides opt OUT: a mid-turn model/preset switch is a re-resolution
            // the running loop cannot absorb, so those ride the work queue as
            // today; so does a seeded turn, which is a task of its own, not a
            // word into the running one, and an own_turn submission, whose
            // client reports that turn's own outcome. The steering gate
            // (core.user_prompt_submit) fires at flush time on the worker.
            //
            // OpenToSteering() closes the window between the turn's POP and its
            // seed landing in the history: a submission there is ahead of the
            // seed on the clock but behind it in submission order, and steering
            // it would flush it BEFORE the seed (RunTurn's turn-start flush
            // precedes AppendAndPersist) -- reversing on the durable transcript
            // the order the user actually typed. Such a submission queues on the
            // work queue and runs its own turn. (Out-of-band injections --
            // subagent completions, background results -- keep the turn-start
            // flush's before-the-seed position: they are not user submissions
            // and their chronology genuinely precedes the seed's turn.)
            if (worker_activity_ == WorkerActivity::kRunningTurn && loop_->OpenToSteering() &&
                turn.model.empty() && turn.agent_preset.empty() && !turn.seeded &&
                !turn.own_turn) {
                // The id tags the staged message: CancelQueuedTurn withdraws it
                // until the boundary flush takes it, exactly like a queued turn
                // until its pop.
                turn.turn_id = next_turn_id_++;
                steered = channels_->injections.PushSteered(
                    turn.turn_id, turn.sender, llm::Message{llm::Role::User, {llm::TextBlock{turn.text}}});
                if (!steered) refusal = "session backlog is full; turn refused";
            } else if (work_.full()) {
                refusal = "session backlog is full; turn refused";
            } else {
                turn.turn_id = next_turn_id_++;
                work_.TryPush(turn);  // copied: turn_id and text are announced below
            }
            if (resume && !refusal) {
                pause_.ClearPaused();
                ++pause_epoch_;
                auto_resumed = true;
            }
        }
    }
    if (auto_resumed) EmitMetadataChanged();
    if (refusal && !steered) {
        // Answer the refusal rather than dropping it: the client sent a turn and
        // must learn it was not accepted. The sink never blocks (this runs on
        // the reader, which must never block even on its own error path), and
        // it only refuses a closed broadcaster.
        EmitOrWarn(SessionEvent{SessionError{*refusal, {}, {}, turn.request_id}},
                   "turn refusal");
        return false;
    }
    // Announce the acceptance with its id: a mid-turn submit is QUEUED (it
    // runs only after the current turn ends, and its seed user row persists
    // only at pop), so without this the submitting client has nothing to
    // address a per-message cancel at -- and no confirmation that the
    // message is held at all. A STEERED message carries steered=true: it
    // waits on the injection queue, not the work queue -- still cancellable
    // by id until the boundary flush lands it, which is also when its
    // transcript row appears.
    if (SessionEvent evt{TurnQueued{turn.turn_id, turn.text, steered, turn.request_id}};
        !EmitEvent(evt)) {
        // Non-fatal: the turn is queued and will run regardless; only the
        // cancel affordance is degraded on this client.
        logger_.warn("session {}: turn_queued event dropped by the queue",
                     params_.session_id);
    }
    turn_cv_.notify_one();
    return true;
}

tools::SubjectVerdict Session::CheckPermission(
    tools::SubjectCheck check) {
    if (g_in_tool_execution) {
        return {false, "a permission check cannot run from inside a tool call"};
    }
    if (OnWorker()) return RunGateCheck(check);
    auto job = std::make_shared<GateJob>();
    job->check = std::move(check);
    auto answer = job->answer.get_future();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) return {false, "session terminated"};
        if (!work_.TryPush(QueuedGateCheck{job})) return {false, "session backlog is full"};
    }
    turn_cv_.notify_one();
    try {
        return answer.get();
    } catch (const std::future_error&) {
        return {false, "the session ended before the check ran"};
    }
}

tools::SubjectVerdict Session::RunGateCheck(
    const tools::SubjectCheck& check) {
    tools::ToolContext ctx{logger_};
    ctx.session_id = params_.session_id;
    ctx.project_root = params_.project_root;
    try {
        return executor_.CheckSubject(check, ctx);
    } catch (const std::exception& e) {
        return {false, std::string("permission check failed: ") + e.what()};
    } catch (...) {
        return {false, "permission check failed"};
    }
}

bool Session::SubmitCommand(QueuedCommand command) {
    // Every refusal branch below must reject through RejectCommand, not a
    // bare `return false`: a client waiting on this request_id's
    // CommandResult must not hang because the command was silently dropped
    // (the terminated_ branch used to do exactly that).
    std::optional<std::string> refusal;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) {
            refusal = "session already terminated";
        } else if (work_.full()) {
            // The SAME queue as turns, deliberately (see WorkQueue).
            refusal = "session backlog is full";
        } else {
            work_.TryPush(std::move(command));
        }
    }
    if (refusal) {
        // Same contract as SubmitTurn, plus the request_id: a client waiting on
        // a CommandResult must not hang because its command was not accepted.
        RejectCommand(QueuedCommand{std::move(command)}, *refusal);
        return false;
    }
    turn_cv_.notify_one();
    return true;
}

bool Session::SubmitFenced(QueuedCommand command, bool compaction) {
    std::optional<std::string> refusal;
    bool raised = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) {
            refusal = "session already terminated";
        } else if (compaction && compaction_pending_) {
            refusal = "/" + command.name + " is already scheduled";
        } else if (work_.full()) {
            refusal = "session backlog is full";
        } else {
            if (compaction) {
                compaction_pending_ = true;
                command.compactions_at_submit = loop_->CompactionCount();
            }
            // Only a busy session is paused: an idle one runs the command
            // next anyway, and has no turn to stop.
            const bool busy = !work_.empty() || worker_activity_ != WorkerActivity::kIdle;
            // Pause and push in ONE critical section: the worker cannot pop
            // a held turn between the two and run it ahead of the command.
            if (busy) raised = pause_.SetPaused(true);
            if (raised) {
                // A fresh pause: no other fenced command holds one.
                command.resume_if_pause_epoch = pause_epoch_;
                fence_holders_ = 1;
            } else if (fence_holders_ > 0 && fence_epoch_ == pause_epoch_) {
                // The pause an earlier fenced command raised, still its own:
                // this one holds it too, so the earlier one's lift does not
                // let queued turns run ahead of this command.
                command.resume_if_pause_epoch = pause_epoch_;
                ++fence_holders_;
            }
            if (raised) fence_epoch_ = pause_epoch_;
            work_.TryPush(std::move(command));
        }
    }
    if (refusal) {
        RejectCommand(QueuedCommand{std::move(command)}, *refusal);
        return false;
    }
    if (raised) EmitMetadataChanged();
    turn_cv_.notify_all();
    return true;
}

void Session::EmitOrWarn(const SessionEvent& event, std::string_view what) {
    if (!EmitEvent(event)) {
        logger_.warn("session {}: {} dropped (queue full or closed); the client will not see it",
                     params_.session_id, what);
    }
}

bool Session::SubmitSelection(QueuedSelection selection) {
    // SubmitCommand's contract: every refusal is answered under the
    // request_id, never dropped.
    std::optional<std::string> refusal;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) {
            refusal = "session already terminated";
        } else if (work_.full()) {
            refusal = "session backlog is full";   // the same queue as turns and commands
        } else {
            work_.TryPush(std::move(selection));
        }
    }
    if (refusal) {
        EmitSelectionResult(selection, commands::CommandResult::Error(*refusal));
        return false;
    }
    turn_cv_.notify_one();
    return true;
}

void Session::RefreshModel() {
    if (presets_ == nullptr || terminated_.load(std::memory_order_acquire)) return;
    // Decided off the worker on a copy, so a refresh that changes nothing
    // for this session never makes it busy; the worker decides again on its
    // own preset when the item runs.
    if (!RefreshedPreset(preset_snapshot())) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire) || model_refresh_queued_) return;
        if (!work_.TryPushFront(QueuedModelRefresh{})) {
            logger_.debug("session {}: backlog full; the model's new limits wait for the next "
                          "catalog change", params_.session_id);
            return;
        }
        model_refresh_queued_ = true;
    }
    turn_cv_.notify_one();
}

std::optional<AgentPreset> Session::RefreshedPreset(const AgentPreset& current) const {
    if (presets_ == nullptr || current.model_ref.provider.empty()) return std::nullopt;
    std::shared_ptr<const config::ResolvedModel> model;
    try {
        model = presets_->providers().ResolveCached(current.model_ref);
    } catch (const std::exception& error) {
        logger_.debug("session {}: re-resolving {} failed: {}", params_.session_id,
                      current.model_ref.str(), error.what());
        return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
    // Provisional: the cache does not speak for the model (a listing that
    // no longer names it) -- no answer, not an answer of "nothing".
    if (model == nullptr || model->provisional) return std::nullopt;
    AgentPreset next = current;
    ApplyModel(next, *model);
    // A refresh fills and changes limits, never takes one away: an answer
    // withdrawn (a catalog or listing that dropped the model) leaves the
    // session on what it ran with, rather than without a window to compact
    // against.
    if (!next.context_window_tokens) next.context_window_tokens = current.context_window_tokens;
    if (!next.max_tokens) next.max_tokens = current.max_tokens;
    if (next.model_listing == nullptr) next.model_listing = current.model_listing;
    if (current.parameters.is_object() && next.parameters.is_object()) {
        for (const auto& [key, value] : current.parameters.items()) {
            if (!next.parameters.contains(key)) next.parameters[key] = value;
        }
    }
    if (!ProviderResolver::SameConnection(next, current) ||
        next.provider.model_name != current.provider.model_name) {
        return std::nullopt;
    }
    const bool same_listing =
        next.model_listing == current.model_listing ||
        (next.model_listing != nullptr && current.model_listing != nullptr &&
         *next.model_listing == *current.model_listing);
    if (next.context_window_tokens == current.context_window_tokens &&
        next.max_tokens == current.max_tokens && next.parameters == current.parameters &&
        next.token_counter == current.token_counter && same_listing) {
        return std::nullopt;
    }
    return next;
}

void Session::RunModelRefresh() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        model_refresh_queued_ = false;
    }
    // Worker thread, between turns: preset_ is this thread's to read, and
    // no turn is building a request from it.
    auto next = RefreshedPreset(preset_);
    if (!next) return;
    const std::optional<std::int64_t> window_was = preset_.context_window_tokens;
    const std::optional<int> cap_was = preset_.max_tokens;
    {
        // preset_snapshot() reads it off the worker. Checked with the write,
        // under the lock Terminate takes: an ended session is not changed
        // or announced.
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) return;
        preset_ = std::move(*next);
    }
    // Only what a model gives a preset changed: the same connection, tools,
    // policies and prompt -- so not ApplyPreset, whose provider swap and
    // tool-source activation a refresh has no use for.
    loop_->SetPreset(preset_);
    const auto shown = [](const auto& value) {
        return value ? std::to_string(*value) : std::string("unknown");
    };
    logger_.info("session {}: model {} refreshed from the catalog (window {} -> {}, output cap "
                 "{} -> {})",
                 params_.session_id, preset_.model_ref.str(), shown(window_was),
                 shown(preset_.context_window_tokens), shown(cap_was), shown(preset_.max_tokens));
    EmitMetadataChanged();
}

void Session::RunOneSelection(const QueuedSelection& selection) {
    // Answered on every path, a throw included (the worker's catch-all would
    // swallow it and leave the request_id owed forever).
    try {
        RunSelection(selection);
    } catch (const std::exception& e) {
        EmitSelectionResult(selection, commands::CommandResult::Error(
                                           std::string("the switch failed: ") + e.what()));
    } catch (...) {
        EmitSelectionResult(selection, commands::CommandResult::Error("the switch failed"));
    }
}

void Session::RunSelection(const QueuedSelection& selection) {
    // Worker thread, between turns: core's switch mutates the preset the next
    // request is built from (SessionControl's worker-only rule).
    if (presets_ == nullptr) {
        EmitSelectionResult(selection,
                            commands::CommandResult::Error(
                                "the agent preset and model cannot be switched in this session"));
        return;
    }
    if (selection.target == QueuedSelection::Target::kAgentPreset) {
        EmitSelectionResult(selection,
                            commands::SelectAgentPreset(*this, *presets_, selection.value));
        return;
    }
    std::optional<common::ModelRef> ref;
    if (!selection.value.empty()) {
        // Split here, like a turn's override: a malformed ref is answered by
        // name rather than dropped on the reader.
        ref = common::SplitModelRef(selection.value);
        if (!ref) {
            EmitSelectionResult(selection, commands::CommandResult::Error(
                                               "'" + selection.value +
                                               "' must be <provider>/<model>"));
            return;
        }
    }
    EmitSelectionResult(selection, commands::SelectModel(*this, *presets_, ref));
}

void Session::EmitSelectionResult(const QueuedSelection& selection,
                                  commands::CommandResult result) {
    MarkItemEndTold();
    EmitOrWarn(SessionEvent{SessionCommandResult{selection.request_id, std::move(result)}},
               "selection result");
}

std::vector<TurnQueued> Session::QueuedTurns() const {
    std::vector<TurnQueued> turns;
    // Both under mutex_: a cancel (WithdrawAllQueuedLocked, under mutex_)
    // moves another client's steered turns into the work queue, and read
    // apart one could be listed twice. mutex_ then the injection queue's own
    // lock is the order WithdrawAllQueuedLocked already takes.
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [turn_id, text] : channels_->injections.SteeredTurns()) {
        turns.push_back(TurnQueued{turn_id, std::move(text), /*steered=*/true});
    }
    work_.ForEachTurn([&turns](const QueuedTurn& turn) {
        turns.push_back(TurnQueued{turn.turn_id, turn.text, /*steered=*/false});
    });
    return turns;
}

void Session::RejectCommand(const QueuedCommand& command, const std::string& reason) {
    // Refusals surface on the notice line like any other error --
    // CommandResult::Error's default display (kStatus) is already what the
    // wire wants here.
    EmitOrWarn(SessionEvent{SessionCommandResult{command.request_id,
                                                 commands::CommandResult::Error(reason)}},
               "command refusal");
}

AgentPreset Session::preset_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return preset_;
}

void Session::RunCommandNow(const QueuedCommand& command) {
    // Read-only only, and the caller guarantees that. Runs on the RPC layer's
    // bounded command pool -- never the reader, which must not block, and never
    // the worker, which must not be preempted mid-turn. A process the command
    // starts (a commands-md source) is this session's, like one the worker
    // starts.
    const sidecar::ScopedLaunchContext launch_scope({params_.session_id, params_.group_id});
    ExecuteCommand(command, /*busy=*/false);
}

std::string Session::ApplyPreset(AgentPreset preset) {
    // THE PROVIDER MAY HAVE CHANGED, and commands must not have to think about
    // it: /agent to a preset on another backend or entry, or /model across
    // providers, both land here.
    const bool provider_changed = !ProviderResolver::SameConnection(preset, preset_);

    // THE PROVIDER IS ACQUIRED FIRST, before anything below commits: preset_,
    // loop_'s preset and EmitMetadataChanged all describe the NEW preset, so a
    // failed acquisition must return having changed nothing. The previous
    // instance needs no teardown -- the resolver's cache still holds it for
    // any other session using it.
    std::shared_ptr<llm::LlmProvider> rebuilt;
    if (provider_changed) {
        if (provider_resolver_ == nullptr) {
            const std::string reason = "this session cannot switch provider";
            logger_.warn("session {}: {}; keeping the previous preset", params_.session_id,
                         reason);
            return reason;
        }
        try {
            rebuilt = provider_resolver_->Acquire(preset);
        } catch (const std::exception& error) {
            logger_.warn("session {}: {}; keeping the previous preset", params_.session_id,
                         error.what());
            return RefusalOf(error);
        }
    }

    // The context tail follows the preset: its sections describe the
    // preset's tools and rules (the permissions brief) and the project's
    // files as they are now. Rendered before anything commits; a contributor
    // that throws is skipped, as at creation.
    std::optional<std::string> tail;
    if (render_context_) tail = render_context_(preset, run_mode());

    // Worker thread, between turns: the loop is provably not inside a provider
    // call, so the swap is safe. It takes mutex_ because preset_snapshot() and
    // ProviderSnapshot() read these off the worker (command pool, titler).
    bool renamed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        preset_ = std::move(preset);
        if (rebuilt) provider_ = std::move(rebuilt);
        // The preset KEY is external-callers' data (SessionInfo): the
        // metadata event, the row a resume reopens and a child's default
        // preset read it from info_ -- never the frontmatter display name,
        // which need not resolve.
        if (!preset_.key.empty() && preset_.key != info_.agent_preset) {
            info_.agent_preset = preset_.key;
            renamed = true;
        }
    }
    // Durable like /model's choice: a resume reopens on the preset the session
    // last ran, not the one it was created with. Only commands reach here (a
    // per-turn borrow never does), so this is always the user's switch.
    // Best-effort, like set_model_override: a failed write costs a resume the
    // choice, never this session.
    if (renamed) {
        try {
            store_->PersistAgentPreset(preset_.key);
        } catch (const std::exception& e) {
            logger_.warn("session {}: persisting agent preset failed: {}", params_.session_id,
                         e.what());
        }
    }
    // The run mode is left alone: it is the user's durable choice, not the
    // preset's (no preset declares one; the registry stamps the global default
    // on every resolve), and SetRunMode may be writing it from the reader right
    // now. The policies DO follow the preset, or /agent would change the
    // prompt and tools while the old preset's gates stayed in force.
    ApplyEffective(preset_, *provider_);
    if (tail) loop_->SetProjectContext(std::move(*tail));
    // The new preset may allow different tool-source members. Runs on the
    // worker at a turn boundary (the same blocking contract as a preset
    // swap): a dead member in the new list is surfaced here, never
    // discovered mid-turn.
    RefreshToolSources();

    // Announce the full metadata set so every attached client's status bar
    // ({model} {agent} {permission_mode} {tokens}-max) refreshes NOW instead
    // of only at its next attach.
    EmitMetadataChanged();
    return {};
}

void Session::ApplyEffective(const AgentPreset& preset, llm::LlmProvider& provider) {
    loop_->SetPreset(preset);
    loop_->SetProvider(provider);
    executor_.SetPolicies(preset.permission_mode, PermissionModelsFor(preset));
}

void Session::ApplyRunMode(std::optional<tools::PermissionRunMode> ceiling) {
    std::lock_guard<std::mutex> lock(mutex_);
    executor_.SetRunMode(ceiling ? tools::clamp_run_mode(desired_run_mode_, *ceiling)
                                 : desired_run_mode_);
}

namespace {

// commands::RunReporter over the session's event stream: each run is a
// ToolLifecycleEvent pair plus ToolOutputDelta chunks, stamped with the
// invocation's request_id so a client keeps the rows apart from the turn's.
// Straight to EmitEvent, never the loop's tool_lifecycle_sink: these are not
// tool calls, so no SessionObserver hears of them.
class SessionRunReporter final : public commands::RunReporter {
public:
    SessionRunReporter(std::string request_id, std::function<bool(const SessionEvent&)> emit)
        : request_id_(std::move(request_id)), emit_(std::move(emit)) {}

    void Started(std::string_view run_id, std::string_view label,
                 std::string_view summary) override {
        ToolLifecycleEvent event;
        event.tool_use_id = IdOf(run_id);
        event.tool_name = std::string(label);
        event.summary = std::string(summary);
        event.input = nlohmann::json::object();
        event.started = true;
        event.started_at_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
        event.command_request_id = request_id_;
        {
            std::lock_guard lock(mutex_);
            runs_[std::string(run_id)] = Run{std::chrono::steady_clock::now(),
                                             event.started_at_unix_ms, event.tool_name, {}};
        }
        emit_(SessionEvent{event});
    }

    void Output(std::string_view run_id, std::string_view chunk) override {
        // A process's reads split anywhere, also inside a multi-byte
        // character: the incomplete tail waits for the next chunk so the
        // sink's UTF-8 scrub does not turn it into U+FFFD (tool_round.cpp's
        // emit_output does the same for tools).
        std::string text;
        {
            std::lock_guard lock(mutex_);
            auto it = runs_.find(std::string(run_id));
            if (it == runs_.end()) return;
            text = std::move(it->second.carry);
            it->second.carry.clear();
            text.append(chunk);
            const std::size_t tail = common::IncompleteUtf8Tail(text);
            it->second.carry.assign(text, text.size() - tail, tail);
            text.resize(text.size() - tail);
        }
        if (!text.empty()) {
            emit_(SessionEvent{ToolOutputDelta{IdOf(run_id), common::ScrubUtf8(text)}});
        }
    }

    void Finished(std::string_view run_id, bool is_error) override {
        Run run;
        {
            std::lock_guard lock(mutex_);
            auto it = runs_.find(std::string(run_id));
            if (it == runs_.end()) return;
            run = std::move(it->second);
            runs_.erase(it);
        }
        ToolLifecycleEvent event;
        event.tool_use_id = IdOf(run_id);
        event.tool_name = run.label;
        event.input = nlohmann::json::object();
        event.started = false;
        event.is_error = is_error;
        event.started_at_unix_ms = run.started_at_unix_ms;
        event.duration = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - run.started);
        event.command_request_id = request_id_;
        emit_(SessionEvent{event});
    }

private:
    struct Run {
        std::chrono::steady_clock::time_point started;
        std::int64_t started_at_unix_ms = 0;
        std::string label;
        std::string carry;   // an incomplete UTF-8 tail held for the next chunk
    };

    // Unique across the session's stream: the request id is per invocation.
    std::string IdOf(std::string_view run_id) const {
        return "cmd:" + request_id_ + ":" + std::string(run_id);
    }

    const std::string request_id_;
    const std::function<bool(const SessionEvent&)> emit_;
    std::mutex mutex_;
    std::map<std::string, Run> runs_;
};

// The session's broker, stamping every question with the request id of the
// command that asks: a client answers only its own command's -- a headless
// run on a shared session must not answer what a TUI's command put.
class CommandConfirmations final : public commands::ConfirmationBroker {
public:
    CommandConfirmations(commands::ConfirmationBroker& broker, std::string request_id)
        : broker_(broker), request_id_(std::move(request_id)) {}

    commands::ConfirmationResponse RequestConfirmation(
        const commands::ConfirmationRequest& request) override {
        commands::ConfirmationRequest asked = request;
        asked.command_request_id = request_id_;
        return broker_.RequestConfirmation(asked);
    }

private:
    commands::ConfirmationBroker& broker_;
    std::string request_id_;
};

}  // namespace

void Session::ExecuteCommand(const QueuedCommand& command, bool busy) {
    if (commands_ == nullptr || presets_ == nullptr) {
        // No registry wired: answer rather than drop, or a client waiting on a
        // CommandResult hangs on a request nobody will ever handle.
        EmitCommandResult(
            commands::CommandResult::Error("the /-command subsystem is not available in this session"),
            command);
        return;
    }

    // Resolved fresh per command rather than cached on the session: For()'s
    // own cache makes a second call for the same root free, and a session's
    // project_root never changes after creation anyway -- there is nothing
    // to invalidate.
    // Held for the whole dispatch: a rebuild (an edited command file) may
    // replace the root's registry while this command still executes.
    const std::shared_ptr<const commands::CommandRegistry> project_holder =
        project_commands_ != nullptr ? project_commands_->For(info_.project_root) : nullptr;
    const commands::CommandRegistry* project_registry = project_holder.get();
    CommandConfirmations confirmations(*confirmations_, command.request_id);
    commands::CommandContext context(this, *presets_, confirmations, logger_, project_registry);
    SessionRunReporter runs(command.request_id,
                            [this](const SessionEvent& event) { return EmitEvent(event); });
    struct CommandSenderScope {
        CommandSenderScope(TurnSender sender, const std::string& request_id) {
            t_command_sender = sender;
            t_command_request_id = request_id;
        }
        ~CommandSenderScope() {
            t_command_sender = kNoSender;
            t_command_request_id.clear();
        }
        CommandSenderScope(const CommandSenderScope&) = delete;
        CommandSenderScope& operator=(const CommandSenderScope&) = delete;
    } sender_scope(command.sender, command.request_id);
    context.set_run_reporter(&runs);
    auto outcome =
        commands::Dispatch(*commands_, command.name, command.args, context, busy, project_registry);
    EmitCommandResult(std::move(outcome), command);
}

void Session::EmitCommandResult(commands::CommandResult result, const QueuedCommand& command) {
    // The sink never blocks: ExecuteCommand runs on the worker AND on the RPC
    // layer's command pool. A refusal means the broadcaster is closed
    // (termination); capacity never refuses -- a stalled subscriber drops its
    // own oldest instead.
    MarkItemEndTold();
    EmitOrWarn(SessionEvent{SessionCommandResult{command.request_id, std::move(result)}},
               "command result");
}

void Session::MarkItemEndTold() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::this_thread::get_id() == worker_thread_) item_end_told_ = true;
}

void Session::AwaitToldItemEnd() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (std::this_thread::get_id() == worker_thread_) return;
    // The worker clears the flag as its item ends; a Terminate lets go at
    // once, whatever the bookkeeping is still doing.
    told_end_cv_.wait(lock, [this] {
        return !item_end_told_ || terminated_.load(std::memory_order_acquire);
    });
}

void Session::RunOneCommand(const QueuedCommand& command) {
    // Reached only from the worker, and only between turns -- so `busy` is
    // false by construction here too. The parameter exists for the reader-side
    // refusal path, which checks before queueing.
    //
    // The exclusivity latch is released on EVERY exit, a throw included --
    // a stuck one would refuse /compact for the rest of the session.
    struct CompactionLatch {
        Session* session;
        bool held;
        ~CompactionLatch() {
            if (!held) return;
            std::lock_guard<std::mutex> lock(session->mutex_);
            session->compaction_pending_ = false;
        }
    } latch{this, command.compactions_at_submit.has_value()};
    // Lift the pause SubmitFenced raised, whatever the command's
    // outcome -- a throw included, or the turns behind it stay paused with
    // no fenced command left to lift it -- but only while it is still the
    // compaction's pause: once anyone paused (even redundantly), resumed or
    // cancelled, the epoch moved and the pause is theirs to keep or already
    // gone. No explicit kick: the turn that ended paused left
    // continuation_pending set, and the worker's wake predicate turns that
    // into the continuation once the queue drains (WorkerShouldProceed's
    // last line). The last fenced command holding the pause lifts it.
    const auto release_fence = [this, &command] {
        if (!command.resume_if_pause_epoch) return;
        bool lifted = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Only a holder of the current fence counts down: one from an
            // older pause (the epoch moved since) holds nothing any more.
            if (fence_holders_ > 0 && *command.resume_if_pause_epoch == fence_epoch_) {
                --fence_holders_;
            }
            if (terminated_.load(std::memory_order_acquire)) return;
            if (pause_epoch_ != *command.resume_if_pause_epoch || fence_holders_ > 0) return;
            lifted = pause_.SetPaused(false);
        }
        if (!lifted) return;
        EmitMetadataChanged();
        turn_cv_.notify_all();
    };
    try {
        if (command.compactions_at_submit &&
            loop_->CompactionCount() != *command.compactions_at_submit) {
            // Another compaction folded the history while this one waited for
            // its boundary (an auto-compaction already in progress when it was
            // typed, an overflow recovery): a second summarization of the fresh
            // summary would only spend tokens.
            EmitCommandResult(
                commands::CommandResult::Ok(
                    "/" + command.name +
                    " skipped: the context was already compacted while it waited"),
                command);
        } else {
            ExecuteCommand(command, /*busy=*/false);
        }
    } catch (...) {
        try {
            release_fence();
        } catch (...) {
            // The command's own throw is the one to report.
        }
        throw;
    }
    release_fence();
}

bool Session::SubmitRewind(QueuedRewind request) {
    // Malformed before queued: neither action named. The queue would only
    // defer the same answer, and nothing about it depends on the worker.
    if (!request.redo && !request.step && request.target_seq < 0) {
        EmitOrWarn(SessionEvent{SessionError{
                       "rewind request names no target seq, redo, or step"}},
                   "malformed rewind refusal");
        return false;
    }
    std::optional<std::string> refusal;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) {
            refusal = "session already terminated";
        } else if (work_.full()) {
            // The SAME queue as turns and commands, deliberately: a rewind runs
            // at a turn boundary, and a turn queued behind it forks the
            // rewound branch -- queue order IS the semantics.
            refusal = "session backlog is full; rewind refused";
        } else {
            work_.TryPush(std::move(request));
        }
    }
    if (refusal) {
        // Same contract as SubmitTurn: refusal answered on the wire, never
        // dropped. The sink never blocks on the reader thread.
        EmitOrWarn(SessionEvent{SessionError{*refusal}}, "rewind refusal");
        return false;
    }
    turn_cv_.notify_one();
    return true;
}

bool Session::SetRunMode(tools::PermissionRunMode mode) {
    // THE READER-THREAD control event, like SetPaused: the mode must be able
    // to land MID-TURN (a shift+tab pressed while the agent sits on a gated
    // tool call is exactly the operator's "let it through"), and queueing it
    // for the worker would apply it only at the turn boundary -- precisely
    // the delay the switch exists to avoid. Safe because the executor's run
    // mode is a single atomic enum: every read (ResolveMode's apply_run_mode,
    // a child session's start, metadata emission) is a lock-free load, so the
    // cross-thread store adds no race the reads did not already cover. This
    // used to be a queued work item on the theory that SetRunMode was
    // worker-thread-only; the queue bought a turn-boundary delay and no
    // safety.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) return false;
        desired_run_mode_ = mode;
        // The executor's own atomic, set under the same lock as the sticky
        // record (and as ApplyRunMode, the borrow's restore), so the two
        // never end up disagreeing. A permission Ask already on the wire is
        // NOT retroactively answered by this -- the operator still answers
        // that prompt, and every LATER gate (the same turn's next tool call
        // included) sees the new mode.
        executor_.SetRunMode(mode);
    }
    // What every attached client's {permission_mode} refreshes from. The sink
    // never blocks -- the same contract SetPaused's reader-side emission
    // already relies on.
    EmitMetadataChanged();
    return true;
}

tools::PermissionRunMode Session::desired_run_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return desired_run_mode_;
}

void Session::RunOneRewind(const QueuedRewind& request) {
    // The traversal machinery lives behind the SQLite-backed store and reader.
    // A plain test session on a fake store has neither, and refuses with the
    // reason rather than pretending.
    if (!store_->SupportsRewind() || history_reader_ == nullptr) {
        EmitRewindRefusal("rewind requires the SQLite-backed session store");
        return;
    }
    try {
        TranscriptRewinder rewinder(params_.session_id, *store_, *history_reader_, *loop_, logger_);
        const RewindOutcome outcome = request.redo   ? rewinder.Redo()
                                      : request.step ? rewinder.StepBack()
                                                     : rewinder.Rewind(request.target_seq);
        if (outcome.refusal) {
            EmitRewindRefusal(*outcome.refusal);
            return;
        }
        // A step back leaves the prompt it cut after unanswered at the
        // history's end. That is the user's chosen position, not a steer that
        // missed its turn: the steering sweep must not answer it with a
        // provider call nobody asked for (the next prompt does that).
        last_turn_natural_ = false;
        transient_failures_in_a_row_ = 0;
        // Nor does a paused turn the rewind moved past stay owed: an unpause
        // must not continue it on the rewound history.
        paused_borrow_.reset();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pause_.ClearContinuation();
            // A resume kick queued before the rewind (and held by a pause
            // since) is that turn's continuation too.
            (void)work_.RemoveResume();
        }
        observers_.NotifySessionRewound(InfoSnapshot(), outcome.truncated_to_seq);
        EmitSessionRewound(outcome.truncated_to_seq, outcome.active_last_seq);
    } catch (const std::exception& e) {
        logger_.warn("session {}: rewind failed: {}", params_.session_id, e.what());
        EmitRewindRefusal(e.what());
    }
}

void Session::EmitMetadataChanged() {
    // One locked read for the labels and the window, not info_ directly:
    // SetName() (the titler's observer thread) writes info_.name under
    // mutex_, and this runs on the worker -- a bare read here races that
    // write (TSan-visible; a torn std::string read is a real crash, not just
    // a stale value) -- and a key, display name, model and window read under
    // one hold always belong to the same preset (a second hold for the window
    // could pair it with another preset's labels, and copied the whole preset
    // to read one field).
    SessionLabels labels;
    std::int64_t window = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        labels = SessionLabels{info_.name, info_.agent_preset, preset_.name,
                               preset_.model_ref.str()};
        window = preset_.context_window_tokens.value_or(0);
    }
    SessionMetadataChanged metadata;
    metadata.name = labels.name;
    metadata.agent_preset = labels.agent_preset;
    metadata.agent_preset_name = labels.agent_preset_name;
    metadata.model = labels.model;
    metadata.permission_mode = config::ToString(executor_.run_mode());
    metadata.context_window_tokens = window;
    metadata.paused = paused();
    EmitOrWarn(SessionEvent{std::move(metadata)}, "metadata event");
}

void Session::EmitRewindRefusal(const std::string& reason) {
    // Worker path. The sink never refuses for capacity, so a refusal the
    // subscriber needs can only be lost by termination itself.
    MarkItemEndTold();
    EmitEvent(SessionEvent{SessionError{reason}});
}

void Session::EmitSessionRewound(std::int64_t truncated_to_seq, std::int64_t active_last_seq) {
    MarkItemEndTold();
    EmitEvent(SessionEvent{SessionRewound{truncated_to_seq, active_last_seq}});
}

bool Session::QueueInjectedMessage(llm::Message message, std::optional<InjectionGate> gate) {
    if (terminated_.load(std::memory_order_acquire)) return false;
    // The wake decision is the worker's, not ours: its wait predicate sees the
    // pending message (WorkerShouldProceed) and runs a seedless turn when
    // params_.wake_on_injection says so. But a predicate change WAKES NOBODY
    // by itself -- the parked worker must be notified, or it sleeps with its
    // predicate already true until some unrelated event lands. The empty
    // critical section closes the lost-wakeup window: a worker either saw
    // (work empty, injections pending) before parking, or was not yet parked
    // and cannot miss the notify because it must acquire mutex_ to park.
    const bool staged = channels_->injections.Push(std::move(message), std::move(gate));
    if (staged) {
        WakeWorker();
    }
    return staged;
}

void Session::BackgroundTools() {
    // The turn's token carries the request to every call of the round; each
    // backgroundable tool notices on its next poll slice (or cv wake).
    cancel_source_.BackgroundAll();
}

void Session::Cancel() {
    bool was_paused = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        was_paused = InterruptRunningLocked();
    }
    // Clients show "paused" from the metadata event, and the worker may be
    // parked on a predicate that held queued turns behind the pause.
    if (was_paused) EmitMetadataChanged();
    // Either way: a cleared continuation is a pause state for the worker to
    // store (WakeInputs::pause_unsaved).
    turn_cv_.notify_all();
}

void Session::CancelTurn(std::uint64_t turn_id, bool include_queued, TurnSender sender) {
    std::vector<std::uint64_t> withdrawn;
    bool was_paused = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_turn_id_ == turn_id) {
            // Withdrawn BEFORE the interrupt, as the untargeted cancel does:
            // the unwinding worker would otherwise pop the next queued turn,
            // or flush a steered message into the history, in between.
            if (include_queued) withdrawn = WithdrawAllQueuedLocked(sender);
            was_paused = InterruptRunningLocked();
        } else if (work_.RemoveTurn(turn_id) || channels_->injections.RemoveSteered(turn_id)) {
            // Not started yet: the cancel takes it back, as a per-message
            // cancel would. The rest of the queue is not this turn's.
            withdrawn.push_back(turn_id);
        }
        // Otherwise the turn ended (or was never this session's): the cancel
        // was for it, and whatever runs now is not.
    }
    for (const auto id : withdrawn) {
        EmitOrWarn(SessionEvent{TurnCanceled{id, true}}, "turn_canceled event");
    }
    if (was_paused) EmitMetadataChanged();
    turn_cv_.notify_all();   // as Cancel: the pause state may have moved
}

bool Session::InterruptRunningLocked() {
    // The advisor's abandoned thread: a slow Advise polling past this cancel
    // observes it and returns per its contract, instead of polling a stale
    // "never cancelled" forever. The pop takes the generation and begins the
    // advisor's turn under mutex_, which this holds: a cancel lands wholly
    // before a pop or wholly after it, never on a turn that starts after.
    if (advisor_cancel_source_) advisor_cancel_source_->Cancel();
    // Bump the generation: every turn popped BEFORE this point observes a
    // cancelled() that is now true; a turn popped after records the new
    // generation as its base and runs uncancelled. One mechanism, no
    // clear-timing race in either direction.
    cancel_gen_.fetch_add(1, std::memory_order_acq_rel);
    // Fire the turn's token: a tool parked on its cv (MCP call) wakes now,
    // not on its next poll slice. Everything a live token's waiters do from
    // here is the same path a deadline takes -- a cancelled tool call. Under
    // mutex_, where the pop mints the next turn's token: that one is never
    // among those fired here.
    cancel_source_.CancelAll();
    // (No queue unwedge any more: the sink is drop-oldest and never blocks, so
    // no producer can be parked on a full subscriber queue for a cancel to
    // reach. The old AbortWaitingProducers existed for exactly that park.)
    // Wakes a worker parked on a permission prompt. Without this, cancelling
    // during an Ask would set a flag nobody is in a position to read. Under
    // mutex_ too: the next turn's prompts cannot open before its pop. The
    // transport's lock is a leaf below mutex_ (nothing under it calls back
    // into the session).
    //
    // CancelAll, not Shutdown: this ends the TURN. The distinction is
    // load-bearing -- a permanent cancel here leaves every later permission
    // prompt in the session answering "no answer" instantly, which
    // WirePermissionChecker turns into Deny, so one CancelTurn would silently
    // deny-lock a session that reports itself alive and keeps accepting turns.
    transport_->CancelPending();
    // CANCEL BEATS PAUSE. Cancel is "stop now" -- the operator escalating past
    // a pause they just set (or forgot about). Leaving the paused component
    // set would fence the very next turn behind a state the operator just
    // overrode. Not once the session is ending: there is no next turn, and
    // Terminate may already have stored the pause it closes with.
    if (terminated_.load(std::memory_order_acquire)) return false;
    const bool was_paused = pause_.paused();
    pause_.ClearPaused();
    // And what the pause left owed: a paused turn's continuation, run by the
    // worker once the pause is gone, is exactly the work the cancel halts --
    // owed still, or already queued as the unpause's resume kick.
    pause_.ClearContinuation();
    (void)work_.RemoveResume();
    ++pause_epoch_;
    return was_paused;
}

void Session::SetPaused(bool paused) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (terminated_.load(std::memory_order_acquire)) return;
        // Before the no-op return: a redundant pause is still the user's
        // say, and a pending /compact must not lift it (RunOneCommand).
        ++pause_epoch_;
        if (!pause_.SetPaused(paused)) return;
        // EXPLICIT RESUME KICK. Only when the unpause has something to
        // continue into: the last turn actually ended paused
        // (a continuation is pending) -- not one that ended EndTurn on its own
        // while the flag was set -- and nothing else is queued or running. A
        // queued turn (auto-resume ran) or the worker still finishing the
        // final round makes the kick redundant; a turn that continues past an
        // unpauses' mid-flight clears the flag at its own end. The kick is
        // the seedless wake turn: the model continues from the persisted tool
        // results, answering any steered message that flushed after them.
        if (!paused && worker_activity_ == WorkerActivity::kIdle &&
            pause_.continuation_pending() && work_.empty()) {
            if (work_.TryPush(QueuedResume{})) pause_.ClearContinuation();
            // Over the bound: drop the kick silently -- the session was
            // idle (the checks above), so the bound cannot be hit here;
            // the guard is structural, not operational.
        }
    }
    EmitMetadataChanged();
    // The worker may be parked on a predicate this change flips in either
    // direction (hold a turn it was about to pop; release held turns; run the
    // resume kick). The empty critical section above closed the lost-wakeup
    // window -- the same shape QueueInjectedMessage and Terminate guard.
    turn_cv_.notify_all();
}

void Session::CancelQueuedTurn(std::uint64_t turn_id) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A steered turn waits on the injection queue instead; same id space.
        removed = work_.RemoveTurn(turn_id) || channels_->injections.RemoveSteered(turn_id);
    }
    // Always answered: the caller must learn removed=false (already popped or
    // flushed -- the model has it, and the pending echo stays) just as surely
    // as removed=true.
    EmitOrWarn(SessionEvent{TurnCanceled{turn_id, removed}}, "turn_canceled event");
}

void Session::CancelAllQueuedTurns(TurnSender sender) {
    std::vector<std::uint64_t> dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dropped = WithdrawAllQueuedLocked(sender);
    }
    for (const auto turn_id : dropped) {
        EmitOrWarn(SessionEvent{TurnCanceled{turn_id, true}}, "turn_canceled event");
    }
    // A steered message re-queued as its own turn: an idle worker runs it.
    turn_cv_.notify_one();
}

std::vector<std::uint64_t> Session::WithdrawAllQueuedLocked(TurnSender sender) {
    auto dropped = work_.RemoveAllTurns(sender);
    // Steered turns not yet flushed are as unsent as queued ones.
    const auto steered = channels_->injections.RemoveAllSteered(sender);
    dropped.insert(dropped.end(), steered.begin(), steered.end());
    // Another client's steered messages stay that client's -- but left
    // staged, the cancelled turn's unwinding loop would drain them into its
    // history, where nothing answers them (a cancelled turn is no natural
    // stop, so the unanswered-tail wake stays off) and nothing announces
    // them. Each runs as a turn of its own instead, first in the queue: it
    // was meant for the turn running now. Beyond the queue's room one keeps
    // the old fate.
    auto others = channels_->injections.TakeSteered(work_.room());
    for (auto it = others.rbegin(); it != others.rend(); ++it) {
        QueuedTurn turn;
        turn.text = std::move(it->text);
        turn.turn_id = it->turn_id;
        turn.sender = it->sender;
        work_.TryPushFront(std::move(turn));
    }
    return dropped;
}

void Session::JoinWorkerOnce() {
    std::call_once(join_once_, [this] {
        if (worker_.joinable()) worker_.join();
    });
}

void Session::FireOnTurnFinishedOnce(const TurnResult& result, std::string_view context) {
    std::function<void(const TurnResult&)> finished;
    {
        // Taken and cleared in one step: whichever of the worker and a
        // terminate gets here first fires it, the other finds none.
        std::lock_guard<std::mutex> lock(task_mu_);
        if (!task_finished_) return;
        finished = std::move(task_finished_);
        task_finished_ = nullptr;
        task_owner_.clear();
        owned_.store(false, std::memory_order_release);
    }
    try {
        finished(result);
    } catch (...) {
        logger_.warn("session {}: on_turn_finished threw{}", params_.session_id, context);
    }
}

void Session::Terminate() {
    // Every teardown step below is guarded on its own: terminated_ is set
    // first, so a throw escaping any of them would make every later
    // Terminate return early with the join, SessionEnded, the transport's
    // close and the task hook all skipped for good -- and ~Session is
    // noexcept. A step that throws costs only its own work.
    const auto step = [this](const char* what, const auto& run) {
        try {
            run();
        } catch (...) {
            logger_.warn("session {}: {} threw during teardown", params_.session_id, what);
        }
    };
    // Same fire the advisor's Cancel gets: an Advise still running at teardown
    // must see the session is going away, and a DETACHED advise thread polling
    // after this function returns must read live state, not a destroyed
    // Session.
    step("cancelling the advisor", [this] {
        if (advisor_cancel_source_) advisor_cancel_source_->Cancel();
    });
    if (terminated_.exchange(true, std::memory_order_acq_rel)) {
        // Already terminating. Wait out the first caller's teardown and
        // join, so that a second caller does not return while the first is
        // still using this object or the worker is alive -- the destructor
        // relies on it. A first Terminate that ran on the worker could not
        // drop the staged injections (see below); with the worker joined,
        // this one does. The worker itself never waits: a first caller on
        // another thread may be joining it.
        if (!OnWorker()) {
            AwaitTeardown();
            JoinWorkerOnce();
            step("dropping the staged injections", [this] { channels_->injections.Clear(); });
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(teardown_mu_);
        terminator_ = std::this_thread::get_id();
    }

    // NOT a cancel-generation bump: Terminate ends the SESSION, and IsCancelled
    // already folds terminated_ in. It DOES fire the cancel tokens, though --
    // a tool blocked on a token cv must wake to unwind. Shutting pending
    // requests is the other half of the same wakeup: it releases a worker
    // parked on a gate mid-teardown -- including one parked in
    // WirePermissionChecker::check on a question the client will never answer.
    step("firing the cancel tokens", [this] { cancel_source_.CancelAll(); });
    step("shutting the pending prompts", [this] { transport_->ShutdownPending(); });
    // Refuses future out-of-band pushes: a background task finishing mid-
    // teardown learns "session gone" from its schedule_injection returning
    // false, exactly like a subagent's completion hook. Already-staged
    // messages stay drainable but nobody will drain them -- the worker is
    // exiting, and a session nobody is attached to loses its in-flight
    // injections by design.
    step("closing the injection queue", [this] { channels_->injections.Close(); });
    // Before this object goes away: see SessionChannels::Wake.
    step("clearing the wake", [this] { channels_->ClearWake(); });
    // Likewise, and before NotifySessionEnded below: no OnBackgroundTask can
    // be dispatched after it (SessionChannels::SetTaskObserver).
    step("clearing the task observer", [this] { channels_->ClearTaskObserver(); });
    // Expires every tool's session_lifetime: background bash and the python
    // interpreter see "session gone" and kill their processes.
    step("expiring the tools' lifetime", [this] { lifetime_.reset(); });
    // Empty locked section before the notify: the worker's wait predicate
    // reads terminated_ under mutex_ (WorkerMain), and every write to the
    // predicate above this point (terminated_.exchange, the two lines above)
    // happened without that lock. Without this, the worker can evaluate the
    // predicate (seeing terminated_ == false) strictly between the exchange
    // and this notify, park on the condition variable having already missed
    // it, and never wake -- the same lost-wakeup shape QueueInjectedMessage
    // already guards against with an identical empty critical section.
    // A delete waiting out a told item's bookkeeping (AwaitToldItemEnd) is
    // let go too, behind the same empty section.
    step("waking the worker", [this] {
        WakeWorker();
        told_end_cv_.notify_all();
    });

    // Before the terminal event: whatever a client queued that will now never
    // run is answered, so no caller waits on a reply that cannot come.
    // Guarded like the steps below: a throw out of an answer (an emit into a
    // broken sink) must not leave Terminate.
    try {
        AnswerUnrunWork();
    } catch (...) {
        logger_.warn("session {}: answering unrun work threw during teardown",
                     params_.session_id);
    }

    // THE TERMINAL WIRE EVENT, published to every subscriber before closing
    // the transport so each writer drains it. A session terminated under
    // attached streams -- a child whose blocking spawn was cancelled, a
    // reaper eviction -- used to go silent: the attached handler looped on a
    // queue that would never produce again and the client could not
    // distinguish "killed" from "finished quietly". The sink never blocks and
    // cannot refuse for capacity; the only refusal is a broadcaster that is
    // already closed.
    //
    // GUARDED, individually, the same way RunOneTurn guards each of its
    // post-turn stages separately rather than under one enclosing try: an
    // exception leaving Terminate() is UB or worse everywhere it is called
    // from (~Session() is implicitly noexcept, the reaper thread and
    // TerminateAll() have no handler either -- an uncaught throw here is
    // std::terminate on an ordinary session-lifetime path, not an exotic
    // one). A single try wrapping everything below would trade that hazard
    // for a different correctness bug: JoinWorkerOnce() below MUST run even
    // if EmitEvent or transport_->Close() throws, or the worker thread is never
    // joined and this object is unsafe to destroy. Guarding each step lets an
    // earlier failure skip only its own work, never the later steps'.
    try {
        EmitOrWarn(SessionEvent{SessionEnded{}}, "SessionEnded");
    } catch (...) {
        logger_.warn("session {}: emitting SessionEnded threw during teardown",
                     params_.session_id);
    }

    // Close the transport AFTER the join above would be too late: every
    // subscriber queue closes drain-first, so each attached writer delivers
    // what it holds (the SessionEnded event among it) and then unwinds, and
    // the worker cannot be parked on a full queue any more (the sink never
    // blocks), so the join below cannot deadlock the way the old
    // blocking-Push design feared.
    try {
        transport_->Close();
    } catch (...) {
        logger_.warn("session {}: closing the transport threw during teardown", params_.session_id);
    }

    if (!OnWorker()) {
        JoinWorkerOnce();
        // The worker is gone, and nothing else drains: what is still staged
        // is freed now, not when the last holder of the channels block (a
        // background watcher) lets go. Never from the worker itself, which
        // may still flush as it unwinds.
        step("dropping the staged injections", [this] { channels_->injections.Clear(); });
    }
    // The pause as the session ends it, once no turn can move it any more
    // (joined, or this is the worker itself): a /pause that landed while a
    // long tool ran, with the session closed before the round ended, is
    // stored only here. Terminate never touches the gate -- only a resume
    // or a cancel clears it -- so an idle exit, a SIGTERM, the reaper and a
    // client's close all keep what the person chose.
    step("storing the pause state", [this] {
        PauseGate::State state{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state = pause_.state();
            if (state == pause_saved_ && !pause_save_failed_) return;
        }
        SavePauseState(state);
    });

    // The subagent completion hook fires on EVERY exit path -- including a
    // terminate that lands before the seeded turn ever ran (the initial-attach
    // reaper, or a terminate racing SubmitTurn). Without this, a blocking parent
    // waits on a promise that nothing will ever set.
    TurnResult cancelled;
    cancelled.stop_reason = llm::StopReason::Cancelled;
    FireOnTurnFinishedOnce(cancelled, " during teardown");

    try {
        observers_.NotifySessionEnded(InfoSnapshot());
    } catch (...) {
        logger_.warn("session {}: notifying session-ended observers threw during teardown",
                     params_.session_id);
    }

    // Notified under the lock: a waiting destructor may free this object the
    // moment it sees the flag, so nothing here may touch a member after the
    // unlock.
    std::lock_guard<std::mutex> lock(teardown_mu_);
    teardown_done_ = true;
    teardown_cv_.notify_all();
}

void Session::AwaitTeardown() {
    std::unique_lock<std::mutex> lock(teardown_mu_);
    if (terminator_ == std::this_thread::get_id()) return;
    ++teardown_waiters_;
    teardown_cv_.wait(lock, [this] { return teardown_done_; });
    --teardown_waiters_;
}

void Session::AnswerUnrunWork() {
    std::vector<WorkItem> unrun;
    std::vector<std::uint64_t> unsent_steers;
    {
        // The worker re-checks terminated_ under this lock before every pop,
        // and terminated_ is already set: nothing taken here can also run.
        std::lock_guard<std::mutex> lock(mutex_);
        unrun = work_.TakeAll();
        // Steered text no flush took is as unsent as a queued turn.
        unsent_steers = channels_->injections.RemoveAllSteered(kNoSender);
    }
    // Each answer on its own: one that throws (an emit into a broken sink)
    // must not cost the rest theirs.
    const auto answer = [this](const auto& emit) {
        try {
            emit();
        } catch (...) {
            logger_.warn("session {}: answering unrun work threw during teardown",
                         params_.session_id);
        }
    };
    for (const auto turn_id : unsent_steers) {
        answer([&] {
            EmitOrWarn(SessionEvent{TurnCanceled{turn_id, true}}, "turn_canceled event");
        });
    }
    for (auto& item : unrun) {
        if (const auto* command = std::get_if<QueuedCommand>(&item)) {
            answer([&] {
                EmitCommandResult(
                    commands::CommandResult::Error("/" + command->name +
                                                   " did not run: the session ended first"),
                    *command);
            });
        } else if (const auto* turn = std::get_if<QueuedTurn>(&item)) {
            answer([&] {
                EmitOrWarn(SessionEvent{TurnCanceled{turn->turn_id, true}},
                           "turn_canceled event");
            });
        } else if (const auto* selection = std::get_if<QueuedSelection>(&item)) {
            answer([&] {
                EmitSelectionResult(*selection, commands::CommandResult::Error(
                                                    "the switch did not run: the session "
                                                    "ended first"));
            });
        } else if (std::holds_alternative<QueuedRewind>(item)) {
            answer([&] {
                EmitOrWarn(
                    SessionEvent{SessionError{"the rewind did not run: the session ended first"}},
                    "unrun rewind");
            });
        } else if (auto* gate = std::get_if<QueuedGateCheck>(&item)) {
            // Answered, not left to break: the waiter in CheckPermission
            // holds the job too, so dropping this copy destroys no promise
            // and its get() would never return.
            answer([&] {
                gate->job->answer.set_value({false, "the session ended before the check ran"});
            });
        }
        // The resume kick and a model refresh owe nobody an answer.
    }
}

SessionInfo Session::InfoSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return info_;
}

SessionLabels Session::StatusLabels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return SessionLabels{info_.name, info_.agent_preset, preset_.name, preset_.model_ref.str()};
}

namespace {

std::optional<std::string> RefString(const std::optional<common::ModelRef>& ref) {
    return ref ? std::optional<std::string>(ref->str()) : std::nullopt;
}

}  // namespace

// The in-memory override is what this session runs on; the store's record is
// what a later resume reads. Persisting is best-effort: a failed write only
// costs a resume the choice.
void Session::set_model_override(std::optional<common::ModelRef> ref) {
    model_override_ = std::move(ref);
    try {
        store_->PersistModelOverride(RefString(model_override_));
    } catch (const std::exception& e) {
        logger_.warn("session {}: persisting model override failed: {}", params_.session_id,
                     e.what());
    }
}

bool Session::RenameSession(const std::string& name) {
    if (name.empty()) return false;
    try {
        return RenameWith([&] { return store_->Rename(name); }, name);
    } catch (const std::exception& e) {
        logger_.warn("session {}: renaming failed: {}", params_.session_id, e.what());
        return false;
    }
}

bool Session::RenameWith(const std::function<bool()>& persist, std::string name) {
    std::lock_guard<std::mutex> lock(rename_mu_);
    if (!persist()) return false;
    // Terminated since the caller found it: the row is the record, and an
    // ended session publishes nothing more.
    if (!terminated()) SetName(std::move(name));
    return true;
}

std::optional<commands::SessionControl::RetentionInfo> Session::Retention() const {
    if (params_.environment.retention == nullptr) return std::nullopt;
    try {
        return params_.environment.retention->Info(params_.session_id);
    } catch (const std::exception& e) {
        logger_.warn("session {}: reading its retention failed: {}", params_.session_id, e.what());
        return std::nullopt;
    }
}

bool Session::SetRetention(const std::string& retention_class, std::string* error) {
    if (params_.environment.retention == nullptr) {
        if (error != nullptr) *error = "retention is not available here";
        return false;
    }
    try {
        // Set() announces to the root and every live session under it.
        return params_.environment.retention->Set(params_.session_id, retention_class, error);
    } catch (const std::exception& e) {
        logger_.warn("session {}: setting its retention failed: {}", params_.session_id, e.what());
        if (error != nullptr) *error = "the change could not be stored";
        return false;
    }
}

void Session::AnnounceRetention() {
    // Partial, like a rename: the status bar's {retention} reads it.
    const auto info = Retention();
    SessionMetadataChanged metadata;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        metadata.name = info_.name;
    }
    metadata.paused = paused();
    metadata.partial = true;
    if (info) {
        metadata.retention = SessionMetadataChanged::Retention{info->retention_class, info->source,
                                                               info->seconds, info->unknown};
    }
    EmitOrWarn(SessionEvent{std::move(metadata)}, "retention metadata");
}

void Session::SetName(std::string name) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        info_.name = name;
    }
    // The sink never blocks (the titler runs on a detached thread); after
    // Terminate the event is simply lost -- the session is gone, so there is
    // nobody to refresh.
    SessionMetadataChanged metadata;
    metadata.name = std::move(name);
    metadata.partial = true;
    // Partial emissions carry the pause state too: a bool has no "absent"
    // wire encoding, so a client applying metadata unconditionally would
    // read a name-only event's default (false) as "unpaused" and clear its
    // indicator on every rename. Carrying the live value makes every
    // metadata event authoritative for paused.
    metadata.paused = paused();
    EmitEvent(SessionEvent{std::move(metadata)});
}

void Session::WorkerMain() {
    // First, so every OnWorker() this thread asks is already true.
    worker_id_.store(std::this_thread::get_id(), std::memory_order_release);
    // Every process this worker starts -- tool calls, commands, hooks it
    // emits -- is this session's (sidecar/launch_context.hpp).
    const sidecar::ScopedLaunchContext launch_scope({params_.session_id, params_.group_id});
    // Tool-source activation (MCP connect + tools/list) runs HERE, before the
    // first queued item, not in the constructor: Create/Resume RPCs have a
    // short client deadline and an unreachable server must never fail them.
    // Work submitted meanwhile simply waits in the queue, so the loop still
    // carries its final group set before the first provider request.
    RefreshToolSources();
    {
        // Startup is over: the loop now carries its final tool-group set.
        // WaitForIdleForTesting reads this so "idle" cannot mean "the worker has
        // not started yet" -- a test reading loop state off-thread would race the
        // startup's writes to it.
        std::lock_guard<std::mutex> lock(mutex_);
        worker_started_ = true;
        worker_thread_ = std::this_thread::get_id();
    }
    turn_cv_.notify_all();
    bool item_done = false;
    while (true) {
        WorkItem item;
        bool wake_turn = false;
        // Paused, with something staged: write it down, run nothing.
        bool arrivals_flush = false;
        // The cancel generation the flush-only item was chosen under.
        std::uint64_t arrivals_cancel_base = 0;
        // The seedless turn below continues a paused one (the resume kick, or
        // the wake a pending continuation owes): it runs under that turn's
        // borrow.
        bool continuing = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (std::exchange(item_done, false)) {
                // Idle and the next wake check under ONE hold of the lock:
                // released between them, the reaper (or a resume) could read
                // the session idle in the instant before a wake it owes (an
                // unanswered notice, a steer that missed its flush) bumps
                // busy_generation_, and close it with that answer unrun.
                worker_activity_ = WorkerActivity::kIdle;
                running_turn_id_.reset();
                turn_cv_.notify_all();
                if (std::exchange(item_end_told_, false)) told_end_cv_.notify_all();
                // idle() just flipped: the status a watcher reads with it.
                // The hub's lock is a leaf, so notifying under mutex_ is safe.
                if (params_.status_changed) params_.status_changed();
            }
            turn_cv_.wait(lock, [this] { return WorkerShouldProceed(WakeSnapshot()); });
            if (terminated_.load(std::memory_order_acquire)) return;
            // The pause first, outside the lock (the store may block; the
            // reader takes mutex_), then the wait again: a write is no item,
            // so a held turn stays held and nothing wakes for it.
            if (const PauseGate::State state = pause_.state(); state != pause_saved_) {
                lock.unlock();
                SavePauseState(state);
                continue;
            }
            // Record the cancel generation THIS turn must be measured against,
            // under the same lock as the pop. A Cancel before this point
            // belongs to the turn that already ended (the worker is between
            // turns); one after it targets the turn about to run. See the
            // member comment for why the generation exists at all.
            turn_cancel_base_.store(cancel_gen_.load(std::memory_order_acquire),
                                    std::memory_order_relaxed);
            // The advisor's cancel is TURN-SCOPED like the generation above:
            // a cancel that landed during a previous turn must not make every
            // later Advise abstain. Each check's probe keeps the turn base it
            // began with, so an advise thread a cancel abandoned stays
            // cancelled past this. After the snapshot above: a Cancel landing
            // between the two can only be missed by the advisor (the
            // registration guard still refuses the prompt), never invented.
            if (advisor_cancel_source_) advisor_cancel_source_->BeginTurn();
            // The turn's cancellation token: the loop hands it to every
            // ToolContext, so a tool blocked on a condition variable (MCP)
            // wakes the moment Cancel or Terminate fires. Minted AFTER the
            // generation snapshot, exactly like the base above: a token from
            // the previous turn stays fired for its own stragglers, and this
            // turn starts clean.
            loop_->SetCancelToken(cancel_source_.Mint());
            if (work_.HasRunnable(pause_.paused())) {
                // While paused the runnable item is the first non-turn one;
                // held turns stay in place.
                auto popped = work_.PopRunnable(pause_.paused());
                if (!popped) continue;
                item = std::move(*popped);
                // A real turn (seeded or the resume kick) starting means the
                // "last turn ended paused" record is consumed: leaving it set
                // would let a LATER unpause spuriously re-run a continuation
                // for a session that has moved on.
                if (std::holds_alternative<QueuedTurn>(item) ||
                    std::holds_alternative<QueuedResume>(item)) {
                    continuing = std::holds_alternative<QueuedResume>(item);
                    pause_.ClearContinuation();
                }
            } else if (pause_.paused()) {
                // Paused with nothing runnable: the predicate woke for what
                // arrived (injections), which is written down, not answered.
                arrivals_flush = true;
                arrivals_cancel_base = cancel_gen_.load(std::memory_order_acquire);
            } else {
                // Only reachable when a wake condition fired: an out-of-band
                // message (WorkerShouldProceed, with the wake setting on)
                // -- or a steering message that missed its flush, or a resume
                // kick whose enqueue lost its race -- needs a SEEDLESS turn
                // whose user content is the injected messages / the persisted
                // history itself.
                wake_turn = true;
                continuing = pause_.continuation_pending();
                pause_.ClearContinuation();
            }
            // The turn a targeted CancelTurn now finds running: named under the
            // hold that took the generation base above, so a cancel either
            // finds this turn queued (and withdraws it) or running (and its
            // bump counts against this base) -- never the one before it.
            if (wake_turn || std::holds_alternative<QueuedResume>(item)) {
                running_turn_id_ = 0;
            } else if (const auto* turn = std::get_if<QueuedTurn>(&item)) {
                running_turn_id_ = turn->turn_id;
            }
            // kRunningOther for now; RunOneTurn itself upgrades to kRunningTurn
            // for turn-shaped items (the QueuedTurn/QueuedResume branches
            // below) once it actually starts. Commands and rewinds stay
            // kRunningOther for their whole span.
            worker_activity_ = WorkerActivity::kRunningOther;
            ++busy_generation_;
            // Busy now, a wake turn included (it was queued by no event).
            if (params_.status_changed) params_.status_changed();
        }

        // The turn-boundary guarantee, and it is structural rather than checked:
        // this pops one item at a time and RunOneTurn is atomic from here, so a
        // command can only ever land BETWEEN turns -- never between a tool_use
        // and its tool_result.
        //
        // Every popped item runs, a finished child's included: what a person
        // queued behind a child's task (a command, a turn, a rewind) runs once
        // the task has ended, never dropped. Only Terminate ends the queue,
        // and it answers what it takes (AnswerUnrunWork).
        //
        // Catch-all, not just std::exception: a plugin command throwing a
        // non-standard exception out of RunOneCommand must not terminate the
        // worker thread -- every other queue drain in the process contains,
        // and this one is the heart of the session.
        try {
            // A continuation keeps the paused turn's borrow (paused_borrow_):
            // the task it continues ran under a per-turn --agent or --model,
            // and the rest of it must too.
            const QueuedTurn* continued =
                continuing && paused_borrow_ ? &*paused_borrow_ : nullptr;
            if (arrivals_flush) {
                RunArrivalsFlush(arrivals_cancel_base);
            } else if (wake_turn) {
                RunOneTurn(std::nullopt, continued);
            } else if (auto* turn = std::get_if<QueuedTurn>(&item)) {
                RunOneTurn(std::move(turn->text), turn);
            } else if (std::holds_alternative<QueuedResume>(item)) {
                // The explicit-resume kick (SetPausedEvent{false}): the
                // seedless wake turn, continuing from the persisted tool
                // results the paused turn left behind.
                RunOneTurn(std::nullopt, continued);
            } else if (auto* rewind = std::get_if<QueuedRewind>(&item)) {
                RunOneRewind(*rewind);
            } else if (auto* gate = std::get_if<QueuedGateCheck>(&item)) {
                gate->job->answer.set_value(RunGateCheck(gate->job->check));
            } else if (auto* selection = std::get_if<QueuedSelection>(&item)) {
                RunOneSelection(*selection);
            } else if (std::holds_alternative<QueuedModelRefresh>(item)) {
                RunModelRefresh();
            } else {
                RunOneCommand(std::get<QueuedCommand>(item));
            }
        } catch (const std::exception& e) {
            logger_.error("session {}: worker item threw: {}", params_.session_id, e.what());
        } catch (...) {
            logger_.error("session {}: worker item threw a non-standard exception",
                          params_.session_id);
        }

        item_done = true;   // idle is set at the top, under the wait's lock
    }
}

void Session::SavePauseState(PauseGate::State state) {
    bool failed = false;
    try {
        store_->PersistPauseState(state);
    } catch (const std::exception& e) {
        failed = true;
        logger_.warn("session {}: storing the pause state failed: {}", params_.session_id,
                     e.what());
    } catch (...) {
        failed = true;
        logger_.warn("session {}: storing the pause state failed", params_.session_id);
    }
    {
        // Taken even when the write failed: retrying a broken store on every
        // wake would spin the worker. The next change tries again, and so
        // does Terminate.
        std::lock_guard<std::mutex> lock(mutex_);
        pause_saved_ = state;
        pause_save_failed_ = failed;
    }
    turn_cv_.notify_all();   // WaitForIdleForTesting waits for the write
}

void Session::RunArrivalsFlush(std::uint64_t cancel_base) {
    // Written down while paused, so nothing the session holds is in memory
    // only: the server may exit, the reaper collect it, and the reopen still
    // finds it -- and answers it at the resume. The flush runs the gates a
    // turn-start flush runs; the model sees nothing until the continuation.
    //
    // Owed what the session would have woken for unpaused: a person's text
    // (a delivered signal, a steered message), or any arrival with the wake
    // setting on. A result the setting leaves for the next turn waits for it
    // here too. Marked even when a resume landed meanwhile (owed-not-paused
    // is what runs the continuation then) and when the session is closing
    // (Terminate stores it once the worker is done). Not after a cancel that
    // landed during the flush and cleared the pause: it halted what was owed
    // (InterruptRunningLocked). One that left the pause held -- it raced the
    // close, which keeps the gate -- halted nothing here. Marked for what was
    // appended before a store failure too -- that much is in the transcript.
    AgentLoop::FlushedArrivals flushed;
    const auto mark_owed = [&] {
        if (!flushed.user_text && !(params_.wake_on_injection && flushed.any)) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancel_gen_.load(std::memory_order_acquire) == cancel_base || pause_.paused()) {
            pause_.MarkContinuationPending();
        }
    };
    try {
        loop_->FlushArrivals(flushed);
    } catch (...) {
        mark_owed();
        throw;
    }
    mark_owed();
}

WakeInputs Session::WakeSnapshot() const {
    // Called from the wait predicate, under mutex_. Lock order is one-way:
    // mutex_ -> the queue's own mutex; producers (subagent completion hooks,
    // background watchers) hold only the queue's mutex, so no cycle exists.
    WakeInputs in;
    in.terminated = terminated_.load(std::memory_order_acquire);
    in.paused = pause_.paused();
    in.queue_empty = work_.empty();
    in.queue_has_runnable = work_.HasRunnable(in.paused);
    in.wake_on_injection = params_.wake_on_injection;
    in.worker_idle = worker_activity_ == WorkerActivity::kIdle;
    in.injections_pending = !channels_->injections.empty();
    in.injections_have_user_text = channels_->injections.HasUserText();
    const bool rewake_owed = transient_failures_in_a_row_ > 0 &&
                             transient_failures_in_a_row_ <= kMaxFailedTurnRewakes;
    const UnansweredTail tail =
        last_turn_natural_ || rewake_owed ? HistoryUnanswered() : UnansweredTail::kNone;
    in.unanswered_after_natural_turn = last_turn_natural_ && tail == UnansweredTail::kUserText;
    in.notice_unanswered_after_natural_turn =
        last_turn_natural_ && tail == UnansweredTail::kNotice;
    in.notice_unanswered_after_failed_turn = rewake_owed && tail == UnansweredTail::kNotice;
    in.continuation_pending = pause_.continuation_pending();
    in.pause_unsaved = pause_.state() != pause_saved_;
    return in;
}

UnansweredTail Session::HistoryUnanswered() const {
    // Worker-only: the working history mutates on the worker, and both
    // callers (the wait predicate, the wake branch) run there.
    return loop_->HistoryUnanswered();
}

void Session::RunOneTurn(std::optional<std::string> text, const QueuedTurn* overrides) {
    const auto started = std::chrono::steady_clock::now();

    // THE AGENT IS NOW MID-TURN. worker_activity_ == kRunningTurn is what
    // SubmitTurn's real-time steering routing keys on, and it must hold for
    // exactly the span of the turn -- not of a command (kRunningOther serves
    // that coarser role). RAII, not a post-call clear: an exception out of
    // RunTurn's catchable surface is contained below, but the worker's own
    // catch-all is the backstop, and a stuck kRunningTurn would silently
    // divert every future submission onto the steering path. Drops back to
    // kRunningOther, not kIdle -- WorkerMain still owns the transition to
    // kIdle once this whole work item (not just the in-turn span) is done.
    struct InTurnGuard {
        Session* session;
        ~InTurnGuard() {
            std::lock_guard<std::mutex> lock(session->mutex_);
            session->worker_activity_ = WorkerActivity::kRunningOther;
        }
    } in_turn_guard{this};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        worker_activity_ = WorkerActivity::kRunningTurn;
    }
    // Another session's model wrote this turn's text (SubmitSeededTurn): the
    // user-prompt seams below skip it. They key on who wrote the text, never
    // on the session having a parent: a person typing into a child's tab is
    // a user prompt like any other. (What lands mid-turn is the steering
    // gate's, which asks the same question of each message.)
    const bool seeded = overrides != nullptr && overrides->seeded;
    // Every turn announces its start, paired with the TurnCompleted the
    // bottom block always emits: a client attached mid-turn, or one watching
    // a wake turn's long prefill, reads "in flight" from this rather than
    // waiting for a first delta. A queued submission's id also moves its
    // submitter's echo off "queued"; a wake/resume turn has none (0).
    // After the submitter's TurnQueued (announce_mutex_), which it publishes
    // once mutex_ is released -- the pop may have come first.
    { std::lock_guard<std::mutex> announced(announce_mutex_); }
    EmitOrWarn(SessionEvent{TurnStarted{overrides != nullptr ? overrides->turn_id : 0}},
               "turn_started event");

    // Computed from the RAW text, before @-mention expansion below may move
    // out of `text` -- a tab label reflects what the user typed, not inlined
    // @file contents. Empty for a seedless wake turn (no candidate) and
    // harmless to compute even for a vetoed or failed turn: the post-turn
    // write is guarded by "still unnamed" either way. The EMIT below is
    // veto-gated though: a prompt the user_prompt_submit hook rejected must
    // never name the session, even one that is still unnamed with prior
    // content -- the rejected text was never persisted.
    const std::string default_name_candidate = text ? DefaultSessionName(*text) : std::string();

    // --- core.user_prompt_submit: the prompt veto seam -------------------------
    //
    // On the WORKER, deliberately, not in SubmitTurn: SubmitTurn runs on the
    // gRPC reader, which must never block, and a hook action is a subprocess
    // with a budget. The observable semantics are unchanged -- nothing is
    // persisted, and the client gets an error -- but the wedge risk lands
    // on the thread that is allowed to block.
    //
    // USER PROMPTS ONLY: a seeded turn (a child's task) is another session's
    // model's own formulation, not a user prompt, and that session already
    // decided to send it. Blocking it here would strand a starter waiting on
    // a completion the child is forbidden to produce. A seedless wake turn
    // (nullopt) is not a user prompt either -- its content is injected
    // messages the model itself asked for, so it passes unvetted the same way.
    //
    // A veto sets the flag and FALLS THROUGH to the bottom block; it does not
    // return early. The bottom block is the every-exit-path obligation (wire
    // TurnCompleted, observer notification, the subagent completion hook) --
    // an early return skipped all of it once, leaking per-turn observer state
    // on every vetoed prompt. `result` stays default-constructed apart from
    // its stop reason: Rejected for a prompt veto, Unknown for a failed
    // per-turn override; empty usage, hit_max_turns false.
    bool vetoed = false;
    // A veto of the PROMPT (hook or turn gate) completes as Rejected; a
    // failure to apply the per-turn override is an error, not a rejection,
    // and keeps the default Unknown.
    llm::StopReason veto_stop_reason = llm::StopReason::Unknown;
    if (hooks_ != nullptr && !seeded && text) {
        // launched_by_session_id and depth: a hook can tell a person's text in
        // a child's tab (depth > 0) from any other.
        nlohmann::json payload{{"session_id", params_.session_id},
                               {"launched_by_session_id", params_.launched_by_session_id},
                               {"depth", params_.depth},
                               {"project_root", params_.project_root.string()},
                               {"prompt", *text}};
        if (auto blocked = hooks_->Emit(hooks::kUserPromptSubmit, std::move(payload),
                                        [this] { return IsCancelled(); })) {
            logger_.warn("session {}: user_prompt_submit hook blocked the prompt: {}",
                         params_.session_id, *blocked);
            EmitEvent(SessionEvent{SessionError{"prompt rejected by hook: " + *blocked}});
            vetoed = true;
            veto_stop_reason = llm::StopReason::Rejected;
        }
    }

    // A continued task's preset and model: sticky, applied before the borrow
    // below would take the session's choices as its base.
    // Contained: a throw here must not skip FinishTurn, which ends the task
    // its owner waits on.
    if (overrides != nullptr && overrides->task_switch) {
        try {
            ApplyTaskSwitch(*overrides->task_switch);
        } catch (const std::exception& e) {
            logger_.warn("session {}: switching to the task's preset threw: {}",
                         params_.session_id, e.what());
        }
    }

    // --- per-turn model/agent overrides ---------------------------------------
    // The turn borrows; the session keeps (see TurnBorrow). Restored by the
    // destructor on EVERY exit path.
    TurnBorrow borrow(TurnBorrowDeps{
        preset_, provider_, presets_, provider_resolver_, params_.project_root, model_override_,
        [this](const AgentPreset& preset, llm::LlmProvider& provider) {
            ApplyEffective(preset, provider);
        },
        [this](std::optional<tools::PermissionRunMode> ceiling) { ApplyRunMode(ceiling); }});
    if (overrides != nullptr) {
        // A resolution failure fails the TURN with a named error -- nothing
        // persisted, the session keeps its sticky choices -- the same
        // fall-through shape the prompt veto uses.
        if (auto error = borrow.Begin(overrides)) {
            logger_.warn("session {}: per-turn override failed: {}", params_.session_id, *error);
            EmitEvent(SessionEvent{SessionError{"per-turn override failed: " + *error}});
            vetoed = true;
        }
    }

    // --- turn gates: the plugin prompt veto (turn_gate.hpp) -------------------
    // AFTER the borrow, so the gate sees the preset this turn actually runs
    // under. Same scope and fall-through shape as the hook veto above.
    // A prompt a gate replaced is the gate's text, not the person's: it
    // runs as written, without @-mention expansion.
    bool expand_mentions = !seeded;
    if (!vetoed && turn_gates_ != nullptr && !seeded && text) {
        // A continuation: this preset already ran the session's last turn and
        // left a history (a resume of a run, a follow-up). A different
        // preset -- a per-turn --agent, an /agent switch -- starts a task.
        const bool continues_session =
            !loop_->history().empty() && loop_->preset().key == last_turn_preset_;
        TurnGateVerdict verdict = turn_gates_->Check(TurnGateRequest{
            params_.session_id, loop_->preset(), *text, continues_session, nullptr});
        if (verdict.rejection) {
            logger_.warn("session {}: turn gate rejected the prompt: {}", params_.session_id,
                         *verdict.rejection);
            EmitEvent(SessionEvent{SessionError{"prompt rejected: " + *verdict.rejection}});
            vetoed = true;
            veto_stop_reason = llm::StopReason::Rejected;
        } else if (verdict.prompt) {
            text = std::move(verdict.prompt);
            expand_mentions = false;
        }
    }

    std::int64_t first_seq = 0;
    TurnResult result;
    if (vetoed) result.stop_reason = veto_stop_reason;
    if (!vetoed) {
        // Before the borrow ends: a per-turn --agent ran this turn.
        last_turn_preset_ = loop_->preset().key;
        result = ExecuteTurn(std::move(text), expand_mentions,
                             overrides != nullptr ? overrides->sent_by : std::string(), first_seq);
    }
    // A borrowed turn that ends paused is not over: its continuation runs
    // under the same borrow (WorkerMain), not under the session's own preset
    // and permissions, which the borrow's destructor restores meanwhile.
    // Copied before FinishTurn, and replaced by every turn's end, so only
    // the latest paused turn's borrow is ever continued.
    std::optional<QueuedTurn> borrow_to_continue;
    if (!vetoed && result.stop_reason == llm::StopReason::Paused && overrides != nullptr &&
        (!overrides->model.empty() || !overrides->agent_preset.empty())) {
        borrow_to_continue.emplace();
        borrow_to_continue->model = overrides->model;
        borrow_to_continue->agent_preset = overrides->agent_preset;
    }
    FinishTurn(std::move(result), vetoed, seeded, first_seq, default_name_candidate, started);
    paused_borrow_ = std::move(borrow_to_continue);
}

TurnResult Session::ExecuteTurn(std::optional<std::string> text, bool expand_mentions,
                                std::string sent_by, std::int64_t& first_seq) {
    TurnResult result;
    std::optional<SessionEvent> failure;
    try {
        first_seq = store_->last_appended_seq() + 1;
        if (text) {
            // @-mention expansion is for a PERSON's typed turns, a child's tab
            // included: a seeded task arrives from a model, and expanding '@'
            // in model-generated prose would misfire on emails and ordinary
            // sentences; a prompt a turn gate replaced is the gate's text.
            // No mentions -> a message byte-identical to the plain
            // wrap (mention_expansion.hpp), so the unconditional-looking
            // ternary changes nothing for anyone else.
            llm::Message seed = expand_mentions
                                    ? ExpandMentions(*text, params_.project_root, logger_)
                                    : llm::Message{llm::Role::User, {llm::TextBlock{std::move(*text)}}};
            result = loop_->RunTurn(std::move(seed), std::move(sent_by));
        } else {
            // The wake path: no seed. The turn's user content is whatever the
            // loop flushes at turn start -- the injected messages themselves.
            result = loop_->RunTurn();
        }
    } catch (const llm::LlmError& error) {
        // The loop rethrows once retries are exhausted. The session survives:
        // one failed turn is not a reason to tear down a conversation the user
        // can retry. What the turn billed before it failed is reported, not
        // dropped (TakeFailedTurn); every catch below does the same.
        result = loop_->TakeFailedTurn();
        result.error = TurnError{error.what(), error.is_retryable()};
        failure.emplace(SessionEvent{error});
        logger_.warn("session {}: turn failed: {}", params_.session_id, error.what());
    } catch (const std::exception& e) {
        result = loop_->TakeFailedTurn();
        result.error = TurnError{e.what(), false};
        failure.emplace(SessionEvent{SessionError{e.what()}});
        logger_.warn("session {}: turn threw: {}", params_.session_id, e.what());
    } catch (...) {
        // Neither an LlmError nor a std::exception. The catches above existed to
        // keep one failed turn from taking down the worker -- and with it the
        // process -- but anything else escaping here would still have reached
        // std::terminate through WorkerMain. Same treatment: one degraded turn,
        // a live session.
        result = loop_->TakeFailedTurn();
        result.error = TurnError{"the turn threw an unrecognized exception", false};
        failure.emplace(SessionEvent{SessionError{result.error->message}});
        logger_.warn("session {}: turn threw a non-standard exception", params_.session_id);
    }
    // Emitted OUTSIDE the catches and guarded, as FinishTurn guards its own
    // emits: the sink is arbitrary code, and a throw from a catch block would
    // skip FinishTurn -- the turn's terminator, its observers and the billing
    // just taken from the loop.
    if (failure) {
        try {
            EmitOrWarn(*failure, "turn failure");
        } catch (...) {
            logger_.warn("session {}: emitting the turn failure failed", params_.session_id);
        }
    }
    return result;
}

void Session::FinishTurn(TurnResult result, bool vetoed, bool seeded, std::int64_t first_seq,
                         const std::string& default_name_candidate,
                         std::chrono::steady_clock::time_point started) {
    // THE STEERING SWEEP'S GATE, recorded where `result` is final. True only
    // for a NATURAL model stop -- the model received the conversation and
    // finished replying, so user text appearing AFTER it (the final flush's
    // steering delivery) is a fresh human prompt the model owes a reply to.
    // Every other ending suppresses the sweep: a failed turn's own seed is
    // unanswered user text at the history's end, and so is a turn cancelled
    // before its first response -- answering either automatically would fire
    // a provider call against a dead backend or resurrect a turn the user
    // just halted (and, on a permanently failing provider, spin forever).
    // Vetoed turns fall out with Unknown -- a refused prompt must not be
    // answered by the back door either.
    last_turn_natural_ = result.stop_reason == llm::StopReason::EndTurn ||
                         result.stop_reason == llm::StopReason::MaxTokens ||
                         result.stop_reason == llm::StopReason::StopSequence ||
                         result.stop_reason == llm::StopReason::ContentFilter ||
                         result.stop_reason == llm::StopReason::Refusal;
    // THE FAILED-TURN REWAKE'S GATE, recorded beside it. A turn that failed
    // on a transient error may have flushed task results into the history
    // (the wake turn's own content, or a tool round's boundary flush) that
    // no reply ever answered. A lead waiting on its tasks would otherwise
    // settle with them unread, and a `minimal run` exit on them. Only transient
    // failures: a refused request fails the same way when resent. Counted,
    // because a dead backend fails every rewake too (kMaxFailedTurnRewakes).
    transient_failures_in_a_row_ =
        result.error && result.error->transient ? transient_failures_in_a_row_ + 1 : 0;
    // BOTH endings run through here, and that is the point. A failed turn's
    // `result` is default-constructed but for its billing fields
    // (AgentLoop::TakeFailedTurn): StopReason::Unknown, as a failure should
    // report, yet the rounds it billed still reach the cost observers.
    //
    // The wire event is emitted on every exit path because a client that learns
    // a turn ended only by seeing it succeed hangs on every error. The observer
    // notification is the same obligation on the in-process side: an observer
    // holding per-turn state has no other signal that the turn is over, so
    // returning early from a catch block leaked it once per failure. Same
    // argument as emitting tool-finish even when the tool errored.
    //
    // Each stage is guarded SEPARATELY: the bookkeeping after the turn is as
    // fallible as the turn itself (the seq read touches SQLite, observers are
    // plugin code), and one stage throwing must not skip the later ones -- a
    // blocking subagent waiting on on_turn_finished must unblock even if the
    // observer notify above it just failed.
    // The name refresh runs BEFORE EmitTurnCompleted, deliberately:
    // TurnCompletedEvent is the END-OF-TURN signal -- "the only thing that
    // tells a client the server is done talking for now" (proto comment) -- and
    // a client may half-close the moment it sees it. Anything pushed after it
    // is then an undrained message on a stream the client has stopped reading,
    // which wedges the client's Finish() (the drain-before-Finish deadlock § A
    // records, from the server side). Bookkeeping events ride BEFORE the
    // terminator, never after.
    // The stop reason alone reads as a failure with no reason: say what
    // happened, ahead of the terminator like every other bookkeeping event.
    try {
        if (result.stop_reason == llm::StopReason::Guarded) {
            // A stream guard cut a response off, or a round gate refused the
            // next request; either way "'<plugin>': <reason>".
            EmitOrWarn(SessionEvent{SessionError{
                           "the turn was stopped by plugin " +
                               result.guard_stop.value_or(std::string("(no reason given)")),
                           result.guard_plugin, result.guard_code}},
                       "plugin stop notice");
        }
    } catch (...) {
        logger_.warn("session {}: emitting the plugin stop notice failed", params_.session_id);
    }
    try {
        if (!vetoed) EmitDefaultNameIfComputed(default_name_candidate);
    } catch (...) {
        logger_.warn("session {}: setting the default name failed", params_.session_id);
    }
    // Serialized once, for the run record and the terminator. dump()'s
    // default handler throws on a tool result holding invalid UTF-8, which
    // would drop the turn's terminator: replace instead.
    std::string result_json;
    try {
        if (result.turn_result) {
            result_json =
                result.turn_result->dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }
    } catch (const std::exception& e) {
        logger_.warn("session {}: serializing the turn result failed: {}", params_.session_id,
                     e.what());
    }
    // Record that an explicit unpause has something to continue into. Marked
    // unconditionally on a Paused result -- including when the pause was
    // already cleared (an unpause racing the final round: SetPaused(false)
    // found the worker still busy and skipped enqueueing the kick), because
    // the worker's wait predicate is what turns this into the seedless
    // continuation in exactly that race (kContinuationPending, the
    // not-paused-but-owed case). Staleness is handled at pop: any real turn
    // or kick clears it, so a later unpause can never re-run a continuation
    // for a session that has moved on.
    // Not for a turn cancelled meanwhile: a Cancel landing between the pause
    // check and here already cleared what it owed (InterruptRunningLocked),
    // and the mark would bring it back.
    // Before the run record, which stores the pause in the same write: a
    // turn that ended paused is on the row as paused and owed, or not at all.
    PauseGate::State pause_state{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (result.stop_reason == llm::StopReason::Paused && !IsCancelled()) {
            pause_.MarkContinuationPending();
        }
        pause_state = pause_.state();
    }
    try {
        // The run record, BEFORE the terminator: a headless client that
        // finishes its group the moment the turn completes must find the
        // outcome already stored (a group's "K failed" reads it).
        if (!vetoed) {
            std::string failure_text = result.turn_failure.value_or(std::string());
            if (failure_text.empty() && result.error) failure_text = result.error->message;
            store_->RecordOutcome(StopReasonName(result.stop_reason), failure_text, result_json,
                                  pause_state);
            std::lock_guard<std::mutex> lock(mutex_);
            pause_saved_ = pause_state;
            pause_save_failed_ = false;
        }
    } catch (const std::exception& e) {
        logger_.warn("session {}: recording the turn outcome failed: {}", params_.session_id,
                     e.what());
    }
    try {
        // last_usage is the last round's OCCUPANCY snapshot, and a failed
        // turn has none: it reports zero here. What a failed turn billed
        // travels to observers only (TurnSummary::turn_usage, below) -- the
        // wire usage was never a billing figure.
        EmitTurnCompleted(result.stop_reason, result.last_usage, result.hit_max_turns,
                          result.usage_estimated, std::move(result_json),
                          result.turn_failure.value_or(std::string()),
                          result.stop_reason == llm::StopReason::Guarded ? result.guard_plugin
                                                                         : std::string(),
                          result.stop_reason == llm::StopReason::Guarded ? result.guard_code
                                                                         : std::string(),
                          result.fallback_model);
    } catch (...) {
        logger_.warn("session {}: emitting TurnCompletedEvent failed", params_.session_id);
    }
    try {
        TurnSummary summary;
        summary.first_seq = first_seq;
        summary.last_seq = store_->last_appended_seq();
        if (vetoed) {
            // Nothing was appended, but first_seq kept its 0 initializer while
            // last_seq tracks the real transcript end -- reporting [0, last]
            // claims a turn over rows it never wrote. Report the empty shape a
            // failed turn reports: first past last.
            summary.first_seq = summary.last_seq + 1;
        }
        summary.stop_reason = result.stop_reason;
        summary.usage = result.last_usage;
        summary.usage_estimated = result.usage_estimated;
        // The turn's whole billing shape, not the last round's occupancy
        // snapshot: observers that price usage need the ACROSS-rounds sum and
        // the fully-reported flag to apply the unpriced rule honestly.
        summary.turn_usage = result.turn_usage;
        summary.turn_usage_fully_reported = result.turn_usage_fully_reported;
        // Specified by ARCHITECTURE.md since track I and shipped permanently
        // empty, because the loop collected it nowhere and this never set it.
        // COPIES: `result` still goes to on_turn_finished below, and a failed
        // turn's waiter is promised these billing fields too.
        summary.tool_names_invoked = result.tool_names_invoked;
        summary.model = result.model;
        summary.provider = result.provider;
        summary.usage_by_model = result.usage_by_model;
        summary.turn_result = result.turn_result;
        summary.turn = result.turn;
        summary.duration = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        observers_.NotifyTurnCompleted(InfoSnapshot(), std::move(summary));
    } catch (...) {
        logger_.warn("session {}: notifying turn observers failed", params_.session_id);
    }
    // Last, after every wire event and observer notification: a blocking
    // parent waiting on this result may proceed the instant the callback
    // returns, and must not observe a session that still has bookkeeping in
    // flight. Fired on EVERY exit path -- after a failed turn `result` is
    // default-constructed but for its billing fields (StopReason::Unknown,
    // no text), which is exactly what a waiter needs to unblock with an error.
    // EXCHANGE, not store. Terminate() guards the same hook with an exchange
    // (see FireOnTurnFinishedOnce) -- exactly-once holds whatever the
    // ordering between the two, not because either one joins the other's
    // thread first.
    // The task's turn only: a person's turn that ran in the child before
    // the seed was submitted (its tab opens at the announcement) is not the
    // parent's result.
    if (seeded) FireOnTurnFinishedOnce(result, "");
}

void Session::EmitTurnCompleted(llm::StopReason stop_reason, const llm::Usage& usage,
                                bool hit_max_turns, bool usage_estimated,
                                std::string result_json, std::string result_failure,
                                std::string stop_plugin, std::string stop_code,
                                std::string fallback_model) {
    // This is the turn's exit signal, and a headless client detects the end
    // of a turn by it alone. The sink never blocks and never refuses for
    // capacity -- a full subscriber drops its oldest to make room -- so the
    // terminator always lands on every attached stream unless the
    // broadcaster is already closed.
    //
    // Over from here: a cancel naming this turn is stale, and must not clear
    // a pause it ended on (which would run the continuation) or reach the
    // turn's own bookkeeping after it.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_turn_id_.reset();
    }
    MarkItemEndTold();
    EmitEvent(SessionEvent{TurnCompleted{stop_reason, usage, hit_max_turns, usage_estimated,
                                         std::move(result_json), std::move(result_failure),
                                         std::move(stop_plugin), std::move(stop_code),
                                         std::move(fallback_model)}});
}

void Session::EmitDefaultNameIfComputed(const std::string& candidate) {
    if (candidate.empty()) return;
    // Two exit conditions before the write: already named (the ordinary case --
    // a chosen name, a resumed session, or this method having run once), or
    // nothing appended yet (a turn that failed before its first message; there
    // is no name to set and the next turn will try again).
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!info_.name.empty()) return;
    }
    if (store_->last_appended_seq() < 0) return;

    // Held through the emission: a rename between the name set below and
    // the event would leave the generated name as the client's last word.
    std::lock_guard<std::mutex> rename_lock(rename_mu_);
    if (!store_->SetDefaultNameIfUnset(candidate)) return;

    {
        // A rename that landed since the check above stored and set its own
        // name after this one's write: it stands, and is already announced.
        std::lock_guard<std::mutex> lock(mutex_);
        if (!info_.name.empty()) return;
        info_.name = candidate;
    }
    SessionMetadataChanged metadata;
    metadata.name = candidate;
    metadata.partial = true;
    metadata.paused = paused();  // see SetName -- every emission is authoritative
    EmitEvent(SessionEvent{std::move(metadata)});
}

bool Session::idle() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return work_.empty() && worker_activity_ == WorkerActivity::kIdle;
}

bool Session::settled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!work_.empty() || worker_activity_ != WorkerActivity::kIdle) return false;
    // A paused session runs nothing more on its own (WorkerShouldProceed
    // holds every wake while paused), and everything it holds is stored --
    // its pause, what it owes, and what arrived, which the worker writes
    // down as it comes (RunArrivalsFlush). So it may let the server exit
    // once nothing is staged. A turn queued behind the pause (auto-resume
    // off) is in memory only, and holds it (the work_ check above).
    // Stored means stored: a pause or an owed continuation the worker has
    // not written yet holds too (WakeInputs::pause_unsaved), and so does one
    // the store refused -- this live session is then its only copy, and
    // Terminate's retry the only other chance.
    if (pause_.paused()) {
        return channels_->injections.empty() && pause_.state() == pause_saved_ &&
               !pause_save_failed_;
    }
    // The wake paths of WorkerShouldProceed that come from outside the worker.
    // The history-based ones are worker-only reads and only ever hold for the
    // instant between a turn's end and the worker's next wait.
    // A finished task's result is staged before its end is reported
    // (ToolContext::schedule_injection), so with its task gone from the live
    // count it is queued here, or already taken by the worker.
    if (params_.wake_on_injection && !channels_->injections.empty()) return false;
    return !channels_->injections.HasUserText() && !pause_.continuation_pending();
}

std::uint64_t Session::busy_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return busy_generation_;
}

bool Session::WaitForIdleForTesting(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return turn_cv_.wait_for(lock, timeout, [this] {
        // The pause stored too: the worker writes it while reading idle.
        return (worker_started_ && work_.empty() && worker_activity_ == WorkerActivity::kIdle &&
                pause_.state() == pause_saved_) ||
               terminated_.load(std::memory_order_acquire);
    });
}

}  // namespace minimal::agent
