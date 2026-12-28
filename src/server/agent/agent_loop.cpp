#include "minimal/agent/agent_loop.hpp"
#include "minimal/agent/stop_code.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <variant>

#include "minimal/agent/compaction_boundary.hpp"
#include "minimal/agent/compaction_trigger.hpp"
#include "minimal/agent/transcript_repair.hpp"
#include "minimal/agent/compaction_controller.hpp"
#include "minimal/agent/request_builder.hpp"
#include "minimal/agent/tool_round.hpp"
#include "minimal/agent/working_history.hpp"
#include "minimal/agent/retry_policy.hpp"
#include "minimal/agent/round_guard.hpp"
#include "minimal/agent/stream_guard.hpp"
#include "minimal/agent/round_gate.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "tool_result_caps.hpp"
#include "minimal/common/utf8.hpp"

namespace minimal::agent {
namespace {

// A response a stream guard cut off: it ends the turn as Guarded, and the
// guard's trim rewrites the block it tripped in -- the newest block of that
// channel, since the request was aborted the moment it tripped. The trim is
// plugin code under the same fail-open contract as OnDelta: it edits a copy,
// and a throw keeps the block as streamed (still Guarded).
void ApplyStreamStop(llm::ChatResponse& response, const StreamGuardSet::Stop& stop,
                     const common::Logger& logger, const std::string& session_id) {
    response.stop_reason = llm::StopReason::Guarded;
    if (!stop.stop.trim) return;
    const auto trimmed = [&](std::string& text) {
        std::string copy = text;
        try {
            stop.stop.trim(copy);
        } catch (const std::exception& error) {
            logger.warn("session {}: stream guard '{}' trim threw: {}; keeping the block as "
                        "streamed",
                        session_id, stop.plugin, error.what());
            return false;
        } catch (...) {
            logger.warn("session {}: stream guard '{}' trim threw; keeping the block as streamed",
                        session_id, stop.plugin);
            return false;
        }
        if (copy == text) return false;
        text = std::move(copy);
        return true;
    };
    for (auto it = response.content.rbegin(); it != response.content.rend(); ++it) {
        if (stop.channel == StreamChannel::kText) {
            if (auto* text = std::get_if<llm::TextBlock>(&*it)) {
                trimmed(text->text);
                return;
            }
        } else if (auto* thinking = std::get_if<llm::ThinkingBlock>(&*it)) {
            // An edited block is not its model's reasoning any more, so both
            // things a provider replays it by go: the producer, and the
            // platform's record of the reasoning as written (provider_data --
            // a signature over the streamed text, say), which beside the
            // edited text would be refused, or vouch for words never written.
            if (trimmed(thinking->text)) {
                thinking->producer.clear();
                thinking->provider_data.reset();
            }
            return;
        }
    }
}

}  // namespace

AgentLoop::AgentLoop(llm::LlmProvider& provider, tools::ToolExecutor& executor,
                      tools::ToolRegistry& registry, session::HistoryStore& store, AgentPreset preset,
                      LoopConfig config, SessionContext session,
                      std::function<bool()> is_cancelled, std::function<bool()> is_paused,
                      llm::StreamEventSink event_sink,
                      Compactor compactor, ResumeSeed seed, std::string project_context,
                      const CompactionStrategyRegistry* compaction_strategies)
    : provider_(provider),
      executor_(executor),
      registry_(registry),
      store_(store),
      preset_(std::move(preset)),
      config_(config),
      session_(std::move(session)),
      is_cancelled_(std::move(is_cancelled)),
      is_paused_(std::move(is_paused)),
      event_sink_(std::move(event_sink)),
      working_(store, std::move(seed.history), seed.first_persisted_seq, seed.head_is_summary),
      request_(preset_, std::move(project_context), registry_, config_, working_,
               working_.tokens(), is_cancelled_, session_.session_id),
      compaction_(preset_, config_, session_, store, working_, request_, provider_,
                  std::move(compactor), compaction_strategies, is_cancelled_),
      retry_(config.retry_base_delay, config.retry_max_delay, is_cancelled_),
      tool_round_(executor, registry, preset_, config_, session_, request_, is_cancelled_,
                  config.max_parallel_tool_calls) {
    // The injection queue is shared with the session's channels block when
    // there is one (the producers are foreign threads and must see the same
    // queue the session's wake predicate and Terminate do). A plain test loop
    // gets a private one, which nothing else can observe anyway.
    injections_ =
        session_.injections ? session_.injections : std::make_shared<InjectionQueue>();
    if (!working_.messages().empty()) {
        // A resumed context has no backend usage behind it yet, so give the
        // compaction trigger an estimate to work with. Deliberately the same
        // bytes/4 roughness the compactor's fallback uses -- there is no
        // tokenizer in this codebase, and the first real response replaces the
        // estimate with ground truth anyway. Covers the whole request context
        // (system prompt, project context, tools array), not just the history:
        // those ride every request and backend ground truth counts them, so
        // excluding them under-triggered compaction on exactly the sessions
        // this seed exists for.
        working_.tokens().SeedOccupancy(EstimateContextTokens());
    }
    // A checkpoint resume reproduces the live post-fold working set, which
    // had the kept messages' thinking dropped (see Compact()).
    if (working_.head_is_summary() && working_.first_persisted_seq().has_value() && seed.kept_through_seq >= 0) {
        const std::int64_t kept = seed.kept_through_seq - *working_.first_persisted_seq() + 1;
        if (kept > 0) {
            compaction_.DropStaleThinking(1, std::min(working_.messages().size(), static_cast<std::size_t>(kept) + 1));
        }
    }
}

bool AgentLoop::Cancelled() const { return is_cancelled_ && is_cancelled_(); }

bool AgentLoop::Paused() const { return is_paused_ && is_paused_(); }

UnansweredTail AgentLoop::HistoryUnanswered() const { return working_.Unanswered(); }

session::MessageAttribution AgentLoop::AssistantAttribution() const {
    session::MessageAttribution attribution;
    attribution.agent_preset = preset_.key;
    // str() of an unset ref is "/", which would persist as a bogus model
    // rather than as unknown.
    if (!preset_.model_ref.provider.empty() && !preset_.model_ref.model.empty()) {
        attribution.model = preset_.model_ref.str();
    }
    return attribution;
}

void AgentLoop::AppendAndPersist(llm::Message message, std::optional<int> output_tokens) {
    // Assistant rows carry who produced them: preset_ is the EFFECTIVE preset
    // for this turn (Session swaps in a per-turn borrow before RunTurn and
    // restores it after), so a one-turn override is recorded as exactly that.
    const session::MessageAttribution attribution =
        message.role == llm::Role::Assistant ? AssistantAttribution()
                                             : session::MessageAttribution{};
    working_.Append(std::move(message), output_tokens, attribution);
}

// Unrelated to Session::QueueInjectedMessage despite the similar shape: that
// one guards on terminated_ and wakes the session's own worker via turn_cv_,
// neither of which AgentLoop has -- this is a bare push, used directly only
// by tests that construct a bare AgentLoop with no Session wrapper.
bool AgentLoop::PushInjectedMessage(llm::Message message) {
    return injections_->Push(std::move(message));
}

void AgentLoop::FlushInjectedMessages() {
    // DrainAll runs the sink outside the queue's mutex; AppendAndPersist
    // touches the store and must not hold it.
    injections_->DrainAll([this](llm::Message message, const InjectionGate* gate) {
        // A gated message (an external signal) passes its owner's permission
        // model for THIS session first; the subscription already consented, so
        // a model with no rule lets it through.
        if (gate != nullptr) {
            tools::ToolContext ctx{session_.logger};
            ctx.session_id = session_.session_id;
            ctx.project_root = session_.project_root;
            const auto verdict = executor_.CheckSubject(
                {gate->owner, gate->subject, gate->summary, tools::PermissionMode::AlwaysAllow},
                ctx);
            if (!verdict.allowed) {
                session_.logger.info("session {}: {} not delivered: {}", session_.session_id,
                                     gate->summary, verdict.why);
                return;
            }
        }
        // REAL-TIME STEERING VETO. A user-text injection is a human prompt
        // arriving mid-turn, so it crosses the same seam a turn-pop prompt
        // does: core.user_prompt_submit, on the worker, where the hook's
        // subprocess budget is allowed to block. Without this, steering would
        // be the one input path that silently bypasses a guard hook -- and
        // "hooks can only narrow" would have a hole shaped exactly like the
        // feature. A veto drops the message before it is persisted; the gate
        // surfaces the reason on the wire itself.
        if (IsUserTextMessage(message) && session_.steer_gate && !session_.steer_gate(message)) {
            return;
        }
        AppendAndPersist(std::move(message));
    });
}

// Request building lives in RequestBuilder; these keep the loop's own call sites
// (and the public BuildChatRequest / EstimateContextTokens) unchanged.
llm::ChatRequest AgentLoop::BuildChatRequest() const { return request_.BuildChatRequest(); }
std::int64_t AgentLoop::EstimateContextTokens() const { return request_.EstimateContextTokens(); }
std::int64_t AgentLoop::ToolResultByteCap() const { return request_.ToolResultByteCap(); }

// Compaction lives in CompactionController; these keep the loop's call sites and
// public CompactNow unchanged.
void AgentLoop::MaybeCompact() { compaction_.MaybeCompact(); }
std::optional<std::size_t> AgentLoop::CompactNow(std::string_view prompt_override) {
    return compaction_.CompactNow(prompt_override);
}
std::optional<std::size_t> AgentLoop::Compact(std::string_view trigger,
                                              std::string_view prompt_override) {
    return compaction_.Compact(trigger, prompt_override);
}

void AgentLoop::ClearHistory() {
    working_.Clear();
    // The queue is concurrency-safe by construction (its own mutex), and the
    // two sides are genuinely concurrent: /clear runs on THIS session's worker,
    // while QueueInjectedMessage runs on a NON-BLOCKING SUBAGENT's worker from
    // its completion hook -- or on a background task's watcher. A background
    // child finishing while the user types /clear is a data race on a
    // vector<Message> -- the kind that corrupts rather than crashes.
    injections_->Clear();
    // /clear drops the VIEW, and the checkpoint IS a view: leaving it would
    // make a resume load [summary + tail] of a conversation the user wiped
    // from context, when clear's contract is that only the transcript survives
    // -- so resume goes back to the full-transcript load. Best-effort, like
    // the save: a failed delete degrades to a resume that restores the last
    // summary, not to a lost transcript.
    try {
        store_.ClearCompactionCheckpoint();
    } catch (const std::exception& error) {
        session_.logger.warn("session {}: failed to clear compaction checkpoint: {}",
                             session_.session_id, error.what());
    }
}

// What a working-set replacement owes afterwards: the token estimate described
// the old contents, and -- when a tail was DISCARDED (rewind, reseed) -- queued
// completions answered turns that no longer happened. A redo discards nothing,
// so it keeps them.
void AgentLoop::AfterWorkingSetReplaced(bool discarded_tail) {
    working_.tokens() = llm::TokenAccumulator{};
    if (!working_.messages().empty()) {
        working_.tokens().SeedOccupancy(EstimateContextTokens());
    }
    if (discarded_tail) {
        // Same queue ClearHistory clears (its own mutex, so no lock needed here):
        // a background subagent's worker can be queueing a completion while the
        // user rewinds.
        injections_->Clear();
    }
}

void AgentLoop::TruncateAfter(std::int64_t target_seq) {
    switch (working_.TruncateAfter(target_seq)) {
        case WorkingHistory::TruncateResult::kNothingToTruncate:
            return;
        case WorkingHistory::TruncateResult::kUnmapped:
            // Defensive -- the Session validates the target against the store
            // before calling, and every path that fills the working set also
            // establishes the mapping -- but silent corruption would be worse
            // than an early return.
            session_.logger.warn("session {}: rewind ignored: no persisted portion to map onto",
                                 session_.session_id);
            return;
        case WorkingHistory::TruncateResult::kTruncated:
            break;
    }
    AfterWorkingSetReplaced(/*discarded_tail=*/true);
    session_.logger.info(
        "session {}: rewound to seq {}; {} messages remain in the working set",
        session_.session_id, target_seq, working_.messages().size());
}

void AgentLoop::ReseedFromStore(std::vector<llm::Message> rows, std::int64_t first_seq) {
    working_.Reseed(std::move(rows), first_seq);
    AfterWorkingSetReplaced(/*discarded_tail=*/true);
    session_.logger.info(
        "session {}: rewound under the compaction boundary to seq {}; working set rebuilt "
        "with {} messages",
        session_.session_id, first_seq, working_.messages().size());
}

void AgentLoop::RestorePersisted(std::vector<llm::Message> rows, std::int64_t first_seq) {
    if (!working_.Restore(std::move(rows), first_seq)) return;
    AfterWorkingSetReplaced(/*discarded_tail=*/false);
    session_.logger.info("session {}: redo restored {} messages from seq {}",
                         session_.session_id, working_.messages().size(), first_seq);
}

namespace {
// Closes steering eligibility on EVERY exit from a turn, the throwing ones
// included: after an LlmError the worker is still "running a turn" for the
// post-turn bookkeeping, and a submission steered into that window would be
// answered by nobody.
struct SteeringCloser {
    std::atomic<bool>& flag;
    ~SteeringCloser() { flag.store(false, std::memory_order_release); }
};

// A round's calls paired with their results for the round guards. `results`
// holds one ToolResultBlock per tool_use, in block order (ToolRound::Outcome).
// A result of one text block -- nearly all of them -- is viewed in place; only
// a multi-block one is joined into `joined`, which must outlive the views.
std::vector<RoundCall> RoundCallsOf(const std::vector<const llm::ToolUseBlock*>& tool_uses,
                                    const std::vector<llm::ContentBlock>& results,
                                    std::vector<std::string>& joined) {
    std::vector<RoundCall> calls;
    joined.resize(tool_uses.size());
    calls.reserve(tool_uses.size());
    for (std::size_t i = 0; i < tool_uses.size() && i < results.size(); ++i) {
        const auto& result = std::get<llm::ToolResultBlock>(results[i]);
        std::string_view text;
        if (result.content.size() == 1) {
            text = std::get<llm::TextBlock>(result.content.front()).text;
        } else {
            for (const auto& block : result.content) {
                joined[i] += std::get<llm::TextBlock>(block).text;
            }
            text = joined[i];
        }
        calls.push_back(RoundCall{tool_uses[i]->id, tool_uses[i]->name, tool_uses[i]->input,
                                  result.is_error, text});
    }
    return calls;
}

// Whether `name` (a surface name) is a tool that can end the turn.
bool EndsTurn(const tools::ToolRegistry& registry, const std::string& name) {
    const auto tool = registry.Find(name);
    return tool != nullptr && tool->ends_turn();
}

// The offered tools that can end the turn (Tool::ends_turn), as "`a` or `b`"
// under the surface names the model calls; empty when none is offered.
std::string TurnEndingToolsListed(const std::vector<llm::ToolDefinition>& offered,
                                  const tools::ToolRegistry& registry) {
    std::vector<std::string> names;
    for (const auto& definition : offered) {
        if (EndsTurn(registry, definition.name)) names.push_back("`" + definition.name + "`");
    }
    std::string listed;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i > 0) listed += i + 1 == names.size() ? " or " : ", ";
        listed += names[i];
    }
    return listed;
}

}  // namespace

TurnResult AgentLoop::RunTurn(llm::Message seed_message) {
    TurnResult result;
    failed_turn_ = TurnResult{};  // an untaken one is a previous turn's, not this one's
    SteeringCloser steering_closer{turn_open_to_steering_};
    compaction_.BeginTurn();
    // A stale open flag from a turn that exited via exception (RunTurnLoop's
    // rethrows skip the trailing lower) must not outlive it: steering
    // eligibility is re-derived for THIS turn.
    turn_open_to_steering_.store(false, std::memory_order_release);
    // TURN START, before the seed and the first BuildChatRequest: anything
    // queued out-of-band while the session was idle -- a non-blocking
    // subagent's completion, a background task's result -- enters the history
    // here. Without this flush an injection that landed on an idle session
    // would MISS the very turn that should have carried it: the loop would
    // build its request, call the provider, and only then append the message.
    // The ordering is also chronological -- the injection happened before the
    // user typed the seed.
    FlushInjectedMessages();
    AppendAndPersist(std::move(seed_message));
    // THE STEERING BOUNDARY. Only past this point may Session route a
    // mid-turn submission onto the injection queue: before the seed is in the
    // history, the turn-start flush above would splice the submission in
    // FRONT of the seed it was submitted after -- reversing the user's
    // submission order on the durable transcript. A submission landing in
    // that window queues on the work queue instead (Session's SubmitTurn
    // polls OpenToSteering), and runs its own turn.
    turn_open_to_steering_.store(true, std::memory_order_release);
    RunTurnLoopKeepingBilling(result, /*flush_first=*/false);
    turn_open_to_steering_.store(false, std::memory_order_release);
    return result;
}

TurnResult AgentLoop::RunTurn() {
    TurnResult result;
    failed_turn_ = TurnResult{};
    SteeringCloser steering_closer{turn_open_to_steering_};
    compaction_.BeginTurn();
    turn_open_to_steering_.store(false, std::memory_order_release);
    // The wake path: no seed of its own -- the injected messages ARE the user
    // turn, flushed at the top of the loop body. Steering opens only after
    // that flush (RunTurnLoop), so a submission can never precede the content
    // this turn exists to answer.
    RunTurnLoopKeepingBilling(result, /*flush_first=*/true);
    turn_open_to_steering_.store(false, std::memory_order_release);
    return result;
}

void AgentLoop::RunTurnLoopKeepingBilling(TurnResult& result, bool flush_first) {
    // Process-wide, not per loop: a session resumed in the same process gets
    // a new loop, and its first turn must not take the number its previous
    // loop's turn may still be known by to a lagging observer.
    static std::atomic<std::uint64_t> next_turn{0};
    turn_ = next_turn.fetch_add(1, std::memory_order_relaxed) + 1;
    result.turn = turn_;
    try {
        RunTurnLoop(result, flush_first);
    } catch (...) {
        TurnResult billed;
        billed.turn = result.turn;
        billed.model = result.model;
        billed.provider_calls = result.provider_calls;
        billed.turn_usage = result.turn_usage;
        billed.turn_usage_fully_reported = false;
        billed.tool_names_invoked = std::move(result.tool_names_invoked);
        failed_turn_ = std::move(billed);
        throw;
    }
}

TurnResult AgentLoop::TakeFailedTurn() {
    TurnResult taken = std::exchange(failed_turn_, TurnResult{});
    // Even an empty take is a FAILED turn's result: never "fully reported".
    taken.turn_usage_fully_reported = false;
    return taken;
}

// One provider request with the loop's retry policy: a context-overflow refusal
// compacts and resends once (without spending a retry); other retryable errors back
// off and retry up to max_retries; anything else rethrows. nullopt means the turn
// must stop WITHOUT a response -- today only a cancel landing inside the backoff
// sleep, which is reported as Cancelled rather than as a model failure.
std::optional<llm::ChatResponse> AgentLoop::StreamWithRetry(llm::ChatRequest& chat_request,
                                                            TurnResult& result) {
    llm::ChatResponse response;
    bool got_response = false;
    bool cancelled_in_backoff = false;
    bool overflow_recovered = false;
    for (int attempt = 0; attempt <= config_.max_retries; ++attempt) {
        try {
            // A fresh set per attempt: a retry is a fresh response.
            StreamGuardSet guards =
                config_.stream_guards != nullptr
                    ? config_.stream_guards->Begin({session_.session_id, chat_request.model})
                    : StreamGuardSet{};
            std::optional<StreamGuardSet::Stop> stopped;
            const auto guarded = [&](const llm::StreamEvent& event) {
                const auto* text = std::get_if<llm::TextDeltaEvent>(&event);
                const auto* thinking = std::get_if<llm::ThinkingDeltaEvent>(&event);
                // Cut off: the provider still closes the open blocks so the
                // client's view stays consistent, but no more text.
                if (stopped) return text == nullptr && thinking == nullptr && event_sink_(event);
                if (text != nullptr) {
                    stopped = guards.OnDelta(StreamChannel::kText, text->text);
                } else if (thinking != nullptr) {
                    stopped = guards.OnDelta(StreamChannel::kThinking, thinking->text);
                }
                if (stopped) return false;   // abort the request
                return event_sink_(event);
            };
            response = guards.empty() ? provider_.get().StreamComplete(chat_request, event_sink_)
                                      : provider_.get().StreamComplete(chat_request, guarded);
            got_response = true;
            if (stopped) {
                // Not a retry: the same request goes wrong the same way.
                ApplyStreamStop(response, *stopped, session_.logger, session_.session_id);
                result.guard_stop = "'" + stopped->plugin + "': " + stopped->stop.reason;
                result.guard_plugin = stopped->plugin;
                result.guard_code =
                    CheckedStopCode(stopped->plugin, stopped->stop.code, session_.logger);
                session_.logger.warn("session {}: response cut off by stream guard {}",
                                     session_.session_id, *result.guard_stop);
            }
            break;
        } catch (const llm::LlmError& error) {
            // The request did not fit the window (the estimate undercounted,
            // or the window is smaller than declared): compact once and
            // resend, instead of failing this turn and every later one.
            if (!overflow_recovered && config_.auto_compact && RetryPolicy::IsContextOverflow(error)) {
                overflow_recovered = true;
                session_.logger.warn(
                    "session {}: provider rejected the request as too large ({}); "
                    "compacting and retrying once",
                    session_.session_id, error.what());
                if (Compact("overflow").has_value()) {
                    // Rebuilt from the registry as it is now, but the round
                    // keeps its own shape: its tool_choice (a tool-less yank
                    // stays tool-less) and the subset of tools it offered (a
                    // narrowed yank stays narrowed; RunTurnLoop).
                    llm::ChatRequest rebuilt = BuildChatRequest();
                    std::erase_if(rebuilt.tools, [&](const llm::ToolDefinition& fresh) {
                        return std::none_of(chat_request.tools.begin(), chat_request.tools.end(),
                                            [&](const llm::ToolDefinition& sent) {
                                                return sent.name == fresh.name;
                                            });
                    });
                    rebuilt.tool_choice = chat_request.tool_choice;
                    rebuilt.response_schema = std::move(chat_request.response_schema);
                    chat_request = std::move(rebuilt);
                    --attempt;  // the recovery does not spend a retry
                    continue;
                }
            }
            // Retry policy lives here, not in the provider: only the loop
            // knows whether another attempt is still wanted.
            if (!error.is_retryable() || attempt == config_.max_retries) {
                throw;
            }
            // Backoff, not a bare retry. Without it the attempts land
            // inside a few milliseconds, which turns a 429 into four 429s
            // and is worse for the backend than not retrying at all.
            const std::chrono::milliseconds delay =
                retry_.BackoffDelay(attempt, error.retry_after());
            session_.logger.warn("session {}: provider request failed ({}); retry {}/{} in {}ms",
                                 session_.session_id, error.what(), attempt + 1,
                                 config_.max_retries, delay.count());
            // Announced before the wait: a stalled turn says why, and a
            // client that streamed the failed attempt's output knows the next
            // attempt supersedes it.
            if (session_.retry_sink) {
                session_.retry_sink(ProviderRetry{error.category(), error.what(),
                                                  error.http_status(), attempt + 1,
                                                  config_.max_retries, delay});
            }
            if (!retry_.Wait(delay)) {
                // CancelTurn landed inside the backoff sleep. That is a
                // cancellation, not a mysterious failure: report it as the
                // Cancelled it is rather than letting the turn fall out with
                // StopReason::Unknown -- the headless exit code derives from
                // this value, and exit 3 ("model error") for a user cancel
                // is simply the wrong answer.
                cancelled_in_backoff = true;
                break;
            }
        }
    }
    if (!got_response) {
        if (cancelled_in_backoff) result.stop_reason = llm::StopReason::Cancelled;
        return std::nullopt;
    }
    return response;
}

bool AgentLoop::AcceptFinalText(TurnResult& result) const {
    ResponseVerdict verdict;
    // Plugin code: a throw fails the result, never the turn's bookkeeping.
    try {
        verdict = preset_.response_format->accept(result.final_text);
    } catch (const std::exception& error) {
        verdict = ResponseVerdict{std::nullopt,
                                  std::string("the reply could not be checked: ") + error.what(),
                                  false};
    } catch (...) {
        verdict =
            ResponseVerdict{std::nullopt, std::string("the reply could not be checked"), false};
    }
    if (verdict.result) {
        result.turn_result = std::move(verdict.result);
        return false;
    }
    result.turn_failure =
        verdict.failure && !verdict.failure->empty() ? std::move(*verdict.failure)
                                                     : std::string("the reply is not a result");
    session_.logger.info("session {}: the reply that ended the turn carries no result: {}",
                         session_.session_id, *result.turn_failure);
    return !verdict.reported;
}

std::optional<RoundGateRegistry::Refusal> AgentLoop::CheckRoundGates(
    int round, const std::vector<RoundUsage>& turn_rounds) {
    if (config_.round_gates == nullptr) return std::nullopt;
    // The registry hands each gate its own plugin's options.
    static const nlohmann::json kNoOptions;
    const RoundGateRequest request{
        session_.session_id,
        session_.launched_by_session_id,
        session_.root_session_id.empty() ? session_.session_id : session_.root_session_id,
        session_.depth,
        preset_.provider.model_name,
        round,
        turn_,
        turn_rounds,
        request_.NextRequestInputTokens(),
        request_.NextRequestOutputCap(),
        kNoOptions};
    return config_.round_gates->Check(request, session_.run_options);
}

AgentLoop::TaskKeys AgentLoop::RunningTaskKeys() const {
    TaskKeys keys;
    if (!session_.running_tasks) return keys;
    for (const auto& task : session_.running_tasks()) keys.emplace(task.tool_name, task.task_id);
    return keys;
}

void AgentLoop::AwaitTurnWork(const TaskKeys& before) {
    if (!session_.running_tasks) return;
    using Clock = std::chrono::steady_clock;
    struct Awaited {
        std::string tool_use_id;
        std::optional<Clock::time_point> ended;  // when this wait first saw it gone
    };
    std::map<TaskKeys::value_type, Awaited> awaited;
    bool logged = false;
    // Polled in the cancel slice, like a retry's backoff: a finished task is
    // seen within one, and so is a cancel or a pause -- nothing here needs a
    // wake-up channel of its own, and nothing spends a token while it waits.
    while (!Cancelled() && !Paused()) {
        const auto now = Clock::now();
        TaskKeys running;
        for (auto& task : session_.running_tasks()) {
            TaskKeys::value_type key{task.tool_name, task.task_id};
            if (before.contains(key)) continue;
            awaited.try_emplace(key, Awaited{std::move(task.tool_use_id), std::nullopt});
            running.insert(std::move(key));
        }
        if (!running.empty() && !logged) {
            logged = true;
            session_.logger.info("session {}: the last round of the turn waits for {} background "
                                 "task(s) the turn started",
                                 session_.session_id, running.size());
        }
        bool settled = true;
        for (auto& [key, task] : awaited) {
            if (running.contains(key)) {
                settled = false;
                continue;
            }
            // Ended: its producer stages the result right after reporting
            // the end, so it is held for until it is here, within the grace.
            if (!task.ended) task.ended = now;
            if (!injections_->HasTaskResult(task.tool_use_id) &&
                now < *task.ended + kTurnWorkResultGrace) {
                settled = false;
            }
        }
        if (settled) break;
        std::this_thread::sleep_for(common::kCancelPollSlice);
    }
}

void AgentLoop::RunTurnLoop(TurnResult& result, bool flush_first) {
    if (flush_first) {
        FlushInjectedMessages();
        turn_open_to_steering_.store(true, std::memory_order_release);
    }
    int turns = 0;
    // One set for the whole turn: a round guard's judgment spans rounds.
    RoundGuardSet round_guards = config_.round_guards != nullptr
                                     ? config_.round_guards->Begin({session_.session_id})
                                     : RoundGuardSet{};
    // Set by a round of a tool_choice final or required preset that the
    // model ended without a call: the next request carries the reminder's
    // demand for one (see below).
    bool remind_turn_end = false;
    // Set by a last round (the nudge) that did not end the turn: one more
    // request past the ceiling, the yank (see THE LAST ROUND REPORTS).
    bool budget_grace = false;
    // Set by a reply that ended the turn under a response format its request
    // did not carry (a provider that takes none beside callable tools) and
    // that is not a result: one tool-less request with the form follows, past
    // the ceiling like the grace request (THE REPLY'S FORM, below).
    bool result_round_due = false;
    // This turn's provider rounds, for the round gates: authoritative where
    // an observer's view of them may lag (round_gate.hpp).
    std::vector<RoundUsage> turn_rounds;
    // What already ran in the background when the turn began: an earlier
    // turn's work, which the wait before the last round leaves alone.
    const TaskKeys work_before = RunningTaskKeys();
    while (true) {
        // The round ceiling: a spawn's bound (config_), else the preset's own
        // `steps` -- read per turn, so /agent and a per-turn preset borrow
        // bring theirs. A headless run is bounded like a subagent: a node
        // preset run by `minimal -p` must not search until a wall clock
        // kills it with nothing to show.
        const int max_turns =
            config_.max_turns > 0 ? config_.max_turns : std::max(0, preset_.steps.value_or(0));

        // THE TURN'S WORK, BEFORE ITS LAST ROUND. The limit most often lands
        // mid-work: a build or a test suite this turn started still running
        // in the background (a long command moves there on its own). The
        // last round must answer from that work, and the turn's end would
        // strand it -- a node's or a subagent's session ends with its result
        // and kills it unseen; a headless run exits. So before the last
        // round the loop waits for every task this turn started, without
        // stopping any: waiting spends no token, each task's own caps (its
        // timeout, tools.max_runtime_s, a child's own limits) bound it, and a
        // cancel or a pause ends it. The results then join the history the
        // usual way -- task-result messages appended at this boundary, so
        // the cached prefix holds -- and the last round runs as it always
        // does. Once per turn (the round before the last ran; no round after
        // it starts new work), never for a turn of one round (no round ran
        // before it). Flushed whether or not anything was waited for: a
        // result staged since the last boundary belongs in front of the
        // last round too.
        if (!budget_grace && !result_round_due && turns > 0 && turns + 1 == max_turns) {
            AwaitTurnWork(work_before);
            FlushInjectedMessages();
        }

        if (Cancelled()) {
            result.stop_reason = llm::StopReason::Cancelled;
            break;
        }

        // THE PAUSE CHECK -- the only one that ends the turn (the wait above
        // only stops waiting on one). The tool round in flight when the pause
        // lands always runs to completion and persists its real results (the
        // previous iteration's Phase 2 finished before control returned
        // here); this break therefore lands exactly on the tool-call-return
        // boundary, and the turn ends with the transcript
        // ending in a paired [tool_use, tool_result]. No further provider
        // call happens, so the model sees those results only when the session
        // resumes -- a steering message or /resume's seedless continuation.
        // Paused, not Cancelled: nothing in flight was harmed, and every
        // consumer of the stop reason (headless exit code, core.stop hook, a
        // subagent's parent) can tell "suspended, will continue" from
        // "halted".
        if (Paused()) {
            result.stop_reason = llm::StopReason::Paused;
            break;
        }

        // Reached only after a yank that ran tools (see below). Text that
        // rode those calls was narration ("let me check one more thing"), not
        // the answer the notice asked for -- the same rule as a tool-less
        // yank's refused call -- so it is not reported as one.
        if (max_turns > 0 && turns >= max_turns && !budget_grace && !result_round_due) {
            result.hit_max_turns = true;
            result.final_text.clear();
            break;
        }
        // THE ROUND GATES, before anything this round would spend or write --
        // the final-round notice, a compaction (itself a provider call), the
        // request. A refusal ends the turn here, on a clean boundary.
        if (const auto refusal = CheckRoundGates(turns + 1, turn_rounds)) {
            result.stop_reason = llm::StopReason::Guarded;
            result.guard_stop = "'" + refusal->plugin + "': " + refusal->reason;
            result.guard_plugin = refusal->plugin;
            result.guard_code = refusal->code;
            session_.logger.warn("session {}: request refused by round gate {}",
                                 session_.session_id, *result.guard_stop);
            break;
        }
        ++turns;
        // THE LAST ROUND REPORTS. A bounded loop (`steps`) that stopped after
        // its last tool round would end on tool results with no answer --
        // everything it had found, lost, and its caller told only that the
        // limit was hit. So its last round asks for the answer from what the
        // loop already has, in two tiers: a cache-safe nudge first, the hard
        // yank only when the nudge did not end the turn.
        //  1. THE NUDGE: the last round within the budget. Its request is
        //     exactly a normal round's -- the same tools array, tool_choice,
        //     thinking and parameters: they lead the prefix every backend
        //     caches, and changing any of them re-sends the whole context
        //     uncached (a llama-server reprocesses all of it) on exactly the
        //     runs that are longest. Only the appended notice differs, and
        //     what runs: a call to a tool that does not end the turn
        //     (Tool::ends_turn) is answered unrun. Notice and refusals only
        //     append to the history: the cache holds. A preset that answers
        //     through a tool (tool_choice required or final: a node's
        //     submit_result) is asked for that call; any other for its
        //     answer as a reply, which ends the turn as always.
        //  2. THE YANK: one grace request past the ceiling, only when the
        //     nudge did not end the turn (its calls were refused, an ending
        //     call failed, or a tool-ending preset replied in prose). The one
        //     request that may change: a preset that answers through a tool
        //     gets just the ending tools, with a call demanded; any other,
        //     tools off. It costs one cache miss, paid rarely. A backend that
        //     ignores it ends the turn at the ceiling. (An overflow on it
        //     pays a second miss: the summarizer reuses the whole array.)
        const bool ends_through_tool = preset_.tool_choice != PresetToolChoice::Auto;
        const bool grace_round = std::exchange(budget_grace, false);
        // A result round answers the reply before it, not the budget: no
        // last-round notice, no last-round tiers.
        const bool result_round = std::exchange(result_round_due, false);
        const bool last_round = !result_round && max_turns > 0 && turns >= max_turns;
        // Read from the cached tools array the request is built from below.
        const std::string ending_tools =
            last_round ? TurnEndingToolsListed(request_.CachedSystemAndTools().tools, registry_)
                       : std::string();
        // The answer comes as a call: a tool-ending preset that is offered
        // a tool to make it with.
        const bool answers_by_call = ends_through_tool && !ending_tools.empty();
        // Tools offered but none callable: the yank of a preset that answers
        // in a reply, or a result round.
        const bool tools_off = (grace_round && !answers_by_call) || result_round;
        // The nudge gets its notice even right after a turn-end reminder:
        // the reminder asked for a call, but only the notice says the budget
        // is spent and which calls still run. The yank gets none: it follows
        // the nudge's own answer, whose refusals already say why.
        const bool after_reminder = remind_turn_end;
        remind_turn_end = false;
        if (last_round && !grace_round) {
            AppendAndPersist(llm::MakeFinalRoundMessage(
                answers_by_call, ending_tools,
                /*set_form=*/!answers_by_call && preset_.response_format.has_value()));
        }
        if (result_round) AppendAndPersist(llm::MakeResultRoundMessage());
        // This request demands a call: a tool_choice final preset's request
        // after a turn-end reminder, or its yank. Never the nudge, after a
        // reminder or not: its request stays a normal round's. (Under
        // required, every request with a callable tool demands one, the
        // nudge too -- as every round of it does; its tools-off yank none.)
        const bool forced_call = preset_.tool_choice == PresetToolChoice::Final &&
                                 ((after_reminder && !last_round) ||
                                  (grace_round && answers_by_call));

        MaybeCompact();

        // Built ONCE per tool round, not per attempt: the request is identical
        // across retries (nothing this loop does mutates preset or registry),
        // and rebuilding it re-serialized the whole history on every retry.
        llm::ChatRequest chat_request = BuildChatRequest();
        if (tools_off) chat_request.tool_choice.kind = llm::ToolChoiceKind::None;
        if (grace_round && answers_by_call) {
            std::erase_if(chat_request.tools, [this](const llm::ToolDefinition& definition) {
                return !EndsTurn(registry_, definition.name);
            });
        }
        // Either tier answers a call that cannot end the turn unrun.
        const std::optional<std::string> refuse_unless_ends_turn =
            !last_round ? std::nullopt
            : answers_by_call
                ? std::optional<std::string>("Not run: this turn's tool-round budget is spent. "
                                             "Finish now with " + ending_tools + ".")
                : std::optional<std::string>("Not run: this turn's tool-round budget is spent. "
                                             "Answer now from what you have.");
        if (forced_call && !tools_off && !chat_request.tools.empty()) {
            chat_request.tool_choice.kind = llm::ToolChoiceKind::Required;
        }
        // THE REPLY'S FORM, on every request the provider can enforce it on:
        // beside callable tools, or -- a backend that refuses the pair
        // (llama.cpp) -- only where none is callable: the tool-less yank past
        // a `steps` budget's last round, or a result round. A request with no callable
        // tool carries the format's tool-less form when it has one, which
        // folds in the exits the tools would have offered. A reply sent
        // without any is still held to the form when it ends the turn; if it
        // fails there, the result round asks again under it (below).
        if (preset_.response_format) {
            const auto support = provider_.get().response_schema_support();
            const bool callable_tools = !chat_request.tools.empty() && !tools_off;
            if (support == llm::ResponseSchemaSupport::kWithTools ||
                (support == llm::ResponseSchemaSupport::kWithoutTools && !callable_tools)) {
                const auto& format = *preset_.response_format;
                chat_request.response_schema =
                    !callable_tools && format.tool_less ? *format.tool_less : format.schema;
            }
        }
        // Set before the call, not from the response: a turn that fails or is
        // cancelled before any response still reports the model it was aimed
        // at, and TurnSummary::model is populated on every exit path.
        result.model = chat_request.model;
        std::optional<llm::ChatResponse> streamed = StreamWithRetry(chat_request, result);
        if (!streamed) break;
        llm::ChatResponse response = std::move(*streamed);
        // Flagged once the last round has answered: a last round that was
        // cancelled, failed or cut off by a stream guard ends for THAT
        // reason, not "hit the ceiling" (a headless cancel exited 2,
        // truncated, instead of 4). The last round of a preset that answers
        // through a tool counts too: the notice asked it to submit what it
        // has, so a result submitted here may be partial, and its caller must
        // be able to tell it from one submitted with budget to spare.
        if (last_round && response.stop_reason != llm::StopReason::Cancelled &&
            response.stop_reason != llm::StopReason::Guarded) {
            result.hit_max_turns = true;
        }

        ++result.provider_calls;
        result.last_usage = response.usage;
        result.usage_estimated = config_.estimate_zero_usage && !llm::ReportedUsage(response.usage);
        // An estimated (zero-usage) round records nothing here; the
        // occupancy seed below replaces last_turn_ once the assistant
        // message is actually in working_.messages() and the estimate can
        // cover it. With estimate_zero_usage off an all-zero round IS
        // recorded: the operator opted out of estimates, so occupancy reads
        // what the backend reported, zeros included.
        if (!result.usage_estimated) {
            working_.tokens().RecordTurn(response.usage);
            // Turn-cost accounting sums ACROSS rounds -- each round is a
            // separately-billed request, unlike context occupancy where
            // summing would double-count the history (token_accounting.hpp).
            // Estimated rounds contribute nothing; they only clear the
            // fully-reported flag below.
            result.turn_usage.input_tokens += response.usage.input_tokens;
            result.turn_usage.output_tokens += response.usage.output_tokens;
            result.turn_usage.cache_read_input_tokens +=
                response.usage.cache_read_input_tokens;
            result.turn_usage.cache_creation_input_tokens +=
                response.usage.cache_creation_input_tokens;
        }
        // Keyed on what the backend reported, not on whether an estimate
        // replaced it: with estimate_zero_usage off an all-zero round still
        // billed something unknown, and the turn's sum is a lower bound.
        if (result.usage_estimated || !llm::ReportedUsage(response.usage)) {
            result.turn_usage_fully_reported = false;
        }
        // Mid-turn usage signal: fire per round, not per turn, so a live cost
        // readout moves while the turn (and any subagent it spawned) is still
        // working. Estimated rounds fire too, flagged -- the consumer keeps
        // the round's existence honest without pricing fabricated tokens.
        {
            RoundUsage round;
            round.model = result.model;
            round.usage = response.usage;
            round.usage_estimated = result.usage_estimated;
            round.turn = result.turn;
            turn_rounds.push_back(round);
            if (config_.on_provider_round) config_.on_provider_round(std::move(round));
        }
        result.stop_reason = response.stop_reason;

        // MOVED, not copied. `response` is loop-local and dead after this point
        // -- the next iteration reassigns it -- and content can be the whole
        // assistant turn, so this was a full duplicate of every block and string
        // on the hottest path there is. The tool_uses pointers below stay valid
        // across the later move into working_.messages(): a vector move relocates the
        // heap buffer's ownership, not the elements.
        llm::Message assistant{llm::Role::Assistant, std::move(response.content)};
        result.final_text = llm::TextOf(assistant);
        const auto tool_uses = ToolUsesOf(assistant);
        // THE ROUND IS ONE UNIT. A tool round's assistant message is NOT
        // appended here: it is held until every call is answered and then
        // persisted TOGETHER with the results (AppendRound, one transaction),
        // so working_.messages() and the store can never hold a tool_use without its
        // results -- not across a cancel, a throw, a store fault or a crash --
        // and nothing (a steer, a rewind, a resume) can ever land between them.
        // There is nothing to repair afterwards because nothing is ever torn.
        //
        // A response cut by its output limit while writing a call is a tool
        // round too: the provider kept the cut call, marked (ToolUseBlock::
        // malformed_input), and answering it is how the model learns to send
        // smaller arguments -- dropped, it would only see its call vanish.
        const bool output_limit_cut_call =
            response.stop_reason == llm::StopReason::MaxTokens &&
            std::any_of(tool_uses.begin(), tool_uses.end(),
                        [](const llm::ToolUseBlock* use) {
                            return use->malformed_input.has_value() || use->input_too_deep;
                        });
        const bool tool_round =
            !tools_off &&
            (response.stop_reason == llm::StopReason::ToolUse || output_limit_cut_call) &&
            !tool_uses.empty();
        // A backend that ignored the disabled tools still gets no call run --
        // and the text around that call is narration ("let me check one more
        // thing"), not the answer the notice asked for, so it is not reported
        // as one.
        if (tools_off && !tool_uses.empty()) result.final_text.clear();
        // The only per-message token count that exists: this response's output.
        const std::optional<int> assistant_output_tokens = response.usage.output_tokens;
        if (!tool_round) {
            // The turn ends on this message, so tool_use blocks it carries (a
            // cancel or MaxTokens cut mid-stream, a refusal) are calls that
            // never ran: dropped rather than persisted as an unanswerable
            // orphan. An assistant message left empty by that is not stored.
            std::erase_if(assistant.content, [](const llm::ContentBlock& block) {
                return std::holds_alternative<llm::ToolUseBlock>(block);
            });
            if (!assistant.content.empty()) {
                AppendAndPersist(std::move(assistant), assistant_output_tokens);
            }
        }

        if (result.usage_estimated) {
            // Zero-usage proxy gap: the request is fully assembled now
            // (working_.messages() plus this round's assistant message), so the same
            // bytes/4 estimate resume and the compactor use describes the
            // context honestly enough to arm the trigger. SeedOccupancy
            // deliberately touches no cumulative totals, and the estimate is
            // mirrored into last_usage so the status bar renders -- the wire
            // flag and cost-tracker's unpriced rule keep it honest.
            //
            // The zero-arg form reads the same cached system/tools this
            // round's BuildChatRequest was built from (O(1), no tools-array
            // walk) -- this runs on every round against any
            // OpenAI-compatible proxy that does not report usage.
            std::int64_t estimate = EstimateContextTokens();
            // A tool round's assistant message is not in working_.messages() yet.
            if (tool_round) estimate += estimate_tokens(std::span(&assistant, 1));
            working_.tokens().SeedOccupancy(estimate);
            result.last_usage.input_tokens =
                static_cast<int>(std::min<std::int64_t>(std::max<std::int64_t>(estimate, 0),
                                                        std::numeric_limits<int>::max()));
        }

        // A turn that must end through a tool call (tool_choice final or
        // required) and that the model ended without one -- in prose, or in
        // thinking alone: one reminder and one request that demands the call
        // follow. Only a clean EndTurn (a cut, a refusal or a cancel ends as
        // itself), never right after a reminder -- a backend that ignores
        // tool_choice ends the turn here rather than looping -- and never on
        // the last round: no round of the budget is left to answer it there,
        // and the yank (below) is what follows it.
        if (!tool_round && ends_through_tool && !after_reminder && !last_round &&
            response.stop_reason == llm::StopReason::EndTurn && tool_uses.empty() &&
            !chat_request.tools.empty()) {
            AppendAndPersist(llm::MakeTurnEndReminderMessage());
            remind_turn_end = true;
            continue;
        }
        // The nudge (see THE LAST ROUND REPORTS) did not end the turn: the
        // yank follows, once. A preset that answers through a call and
        // replied with none gets the same reminder ahead of it -- also after
        // an earlier reminder: the nudge added no demand of its own (under
        // final none at all), so the yank is the first request at the limit
        // that narrows to the call. Any other preset's reply ends
        // the turn as always. The ceiling flag set above waits for the
        // yank's own answer: a cancel or a guard stop there ends the turn as
        // itself, not as "hit the ceiling".
        const bool second_tier_due = last_round && !grace_round;
        if (!tool_round && second_tier_due && answers_by_call &&
            response.stop_reason == llm::StopReason::EndTurn && tool_uses.empty()) {
            AppendAndPersist(llm::MakeTurnEndReminderMessage());
            result.hit_max_turns = false;
            budget_grace = true;
            continue;
        }

        // Anything but a tool round ends the turn. MaxTokens in particular is
        // reported as itself rather than collapsed into EndTurn -- otherwise
        // output is truncated mid-sentence and the turn looks successful.
        if (!tool_round) {
            // A preset whose reply has a set form: the reply that ended the
            // turn cleanly IS its result, or its failure -- and so is any
            // reply of a tool-less round, a call there (which no tool runs)
            // included: its text was cleared above, and it is no result. A
            // cut, a refusal, a cancel or a guard stop ends as itself.
            const bool judged = response.stop_reason == llm::StopReason::EndTurn ||
                                (tools_off && !tool_uses.empty() &&
                                 response.stop_reason == llm::StopReason::ToolUse);
            if (preset_.response_format && judged) {
                // Decoded freely (its provider takes no form beside callable
                // tools) and not a result: one tool-less round asks for the
                // result again under the form -- once, never from a round that
                // already carried it, and never over a failure the reply
                // reported itself.
                const bool can_ask_again =
                    !chat_request.response_schema && !result_round &&
                    provider_.get().response_schema_support() != llm::ResponseSchemaSupport::kNone;
                if (AcceptFinalText(result) && can_ask_again) {
                    result.turn_failure.reset();
                    result_round_due = true;
                    continue;
                }
            }
            break;
        }

        // Gate every call, then run them (parallel-safe ones on the pool). The commit
        // below stays here: it needs the held assistant message and the store.
        ToolRound::Outcome round = tool_round_.Run(
            tool_uses, result.tool_names_invoked,
            response.stop_reason == llm::StopReason::MaxTokens, refuse_unless_ends_turn);
        std::vector<llm::ContentBlock>& results = round.results;
        const bool stop_requested = round.stop_requested;

        // Judged before the fit below (see RoundCall::result) and before the
        // commit moves the results; acted on after it, so the round that
        // tripped is answered and persisted like any other. A round that ends
        // the turn anyway ends it for its own reason.
        std::optional<RoundGuardSet::Stop> round_stop;
        if (!round_guards.empty() && !stop_requested && !round.turn_result &&
            !round.turn_failure) {
            std::vector<std::string> joined;   // what multi-block result views point into
            round_stop = round_guards.OnRound(RoundCallsOf(tool_uses, results, joined));
        }

        // THE ROOM LEFT IN THE WINDOW. Each result is already under its own
        // ceiling, but a round lands on whatever context there is: past the
        // window minus the compaction headroom, the next request -- and the
        // compaction that should rescue it, which re-sends the whole history
        // -- would not fit, leaving a session that can neither continue nor
        // compact. The round's results share what room is left instead.
        if (const auto room = request_.ToolRoundRoomBytes()) {
            if (const std::size_t cut = FitRoundResults(
                    results, *room, [this](const std::string& tool_use_id) {
                        return tools::ToolOutputSpill(
                            session_.project_root, session_.session_id,
                            tool_use_id.empty() ? std::string() : tool_use_id + ".result.txt");
                    })) {
                session_.logger.warn(
                    "session {}: {} tool result(s) cut to fit the {} bytes left in the context "
                    "window (the compaction headroom is kept free)",
                    session_.session_id, cut, *room);
            }
        }

        // The round commits as one unit: the held assistant message and every
        // result, in a single store transaction (see tool_round above). A store
        // failure throws with NOTHING written and working_.messages() untouched, so the
        // session survives to its next turn.
        {
            llm::Message results_message{llm::Role::User, std::move(results)};
            store_.AppendRound(assistant, assistant_output_tokens, AssistantAttribution(),
                               results_message);
            if (!working_.first_persisted_seq().has_value()) {
                // The pair is two rows; the first of them opens the suffix.
                working_.first_persisted_seq() = store_.last_appended_seq() - 1;
            }
            working_.CommitRound(std::move(assistant), std::move(results_message));
        }

        // "Deny and stop": the round is answered and persisted; no provider
        // call follows. Cancelled is what the operator did -- halted the turn
        // -- and every consumer already reads it that way (the headless exit
        // code, the stop hook, a subagent's parent).
        if (stop_requested) {
            result.stop_reason = llm::StopReason::Cancelled;
            break;
        }

        // A tool finished the turn with a structured result or a reported
        // failure: the round is answered and persisted above, and that IS the
        // turn's outcome -- no provider call follows. EndTurn, because the
        // model ended it.
        if (round.turn_result || round.turn_failure) {
            result.stop_reason = llm::StopReason::EndTurn;
            result.turn_result = std::move(round.turn_result);
            result.turn_failure = std::move(round.turn_failure);
            break;
        }

        // A round guard judged the turn stuck: no provider call follows, the
        // same way a stream guard's cut is not retried.
        if (round_stop) {
            result.stop_reason = llm::StopReason::Guarded;
            result.guard_stop = "'" + round_stop->plugin + "': " + round_stop->stop.reason;
            result.guard_plugin = round_stop->plugin;
            result.guard_code =
                CheckedStopCode(round_stop->plugin, round_stop->stop.code, session_.logger);
            session_.logger.warn("session {}: turn stopped by round guard {}",
                                 session_.session_id, *result.guard_stop);
            break;
        }

        // A nudge whose calls did not end the turn -- refused, or an ending
        // call that failed (a submission its schema rejected) -- opens the
        // yank; the results already say why.
        if (second_tier_due) {
            result.hit_max_turns = false;
            budget_grace = true;
        }

        // Turn boundary: safe to splice in anything a background subagent
        // finished while this turn was running.
        FlushInjectedMessages();
    }

    // The turn is finished and its answer persisted: what arrived during its
    // last round is spliced in for the next one. A store failure here must not
    // turn that finished turn into a failed one with its answer dropped.
    try {
        FlushInjectedMessages();
    } catch (const std::exception& error) {
        session_.logger.warn("session {}: messages injected during the turn were not stored: {}",
                             session_.session_id, error.what());
    } catch (...) {
        session_.logger.warn("session {}: messages injected during the turn were not stored",
                             session_.session_id);
    }
}

}  // namespace minimal::agent
