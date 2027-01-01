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
#include "minimal/agent/provider_resolver.hpp"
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
      config_(std::move(config)),
      compaction_strategies_(compaction_strategies),
      session_(std::move(session)),
      is_cancelled_(std::move(is_cancelled)),
      is_paused_(std::move(is_paused)),
      event_sink_(std::move(event_sink)),
      working_(store, std::move(seed.history), seed.first_persisted_seq, seed.head_is_summary),
      meter_(CountedModel{preset_.provider_kind, preset_.provider, preset_.parameters,
                          preset_.token_counter}, config_,
             session_, working_, is_cancelled_),
      request_(preset_, std::move(project_context), registry_, config_, working_,
               working_.tokens(), meter_, is_cancelled_, session_.session_id,
               compaction_strategies),
      compaction_(preset_, config_, session_, store, working_, request_, meter_, provider_,
                  std::move(compactor), compaction_strategies, is_cancelled_),
      retry_(config_.retry_base_delay, config_.retry_max_delay, is_cancelled_),
      tool_round_(executor, registry, preset_, config_, session_, request_, is_cancelled_,
                  config_.max_parallel_tool_calls) {
    // The injection queue is shared with the session's channels block when
    // there is one (the producers are foreign threads and must see the same
    // queue the session's wake predicate and Terminate do). A plain test loop
    // gets a private one, which nothing else can observe anyway.
    injections_ =
        session_.injections ? session_.injections : std::make_shared<InjectionQueue>();
    // A resumed context has no backend usage behind it yet: the compaction
    // trigger reads the token counter's figure for it (ContextMeter) until
    // the first response reports one.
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

void AgentLoop::AppendAndPersist(llm::Message message, std::optional<int> output_tokens,
                                 std::string sent_by) {
    // Assistant rows carry who produced them: preset_ is the EFFECTIVE preset
    // for this turn (Session swaps in a per-turn borrow before RunTurn and
    // restores it after), so a one-turn override is recorded as exactly that.
    // A launcher's task carries who sent it.
    session::MessageAttribution attribution =
        message.role == llm::Role::Assistant ? AssistantAttribution()
                                             : session::MessageAttribution{};
    attribution.sent_by = std::move(sent_by);
    working_.Append(std::move(message), output_tokens, attribution);
}

// Unrelated to Session::QueueInjectedMessage despite the similar shape: that
// one guards on terminated_ and wakes the session's own worker via turn_cv_,
// neither of which AgentLoop has -- this is a bare push, used directly only
// by tests that construct a bare AgentLoop with no Session wrapper.
bool AgentLoop::PushInjectedMessage(llm::Message message) {
    return injections_->Push(std::move(message));
}

void AgentLoop::FlushInjectedMessages(FlushedArrivals& flushed) {
    // DrainAll runs the sink outside the queue's mutex; AppendAndPersist
    // touches the store and must not hold it.
    injections_->DrainAll([this, &flushed](llm::Message message, const InjectionGate* gate,
                                           bool steered) {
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
        // does: core.user_prompt_submit and the turn gates, on the worker,
        // where the hook's subprocess budget is allowed to block. Without
        // this, steering would
        // be the one input path that silently bypasses a guard hook -- and
        // "hooks can only narrow" would have a hole shaped exactly like the
        // feature. A veto drops the message before it is persisted; the gate
        // surfaces the reason on the wire itself.
        // A steered turn is one whatever its text opens with: a typed
        // prompt that starts like a notice tag still meets the gate.
        const bool user_text = steered || IsUserTextMessage(message);
        if (user_text && session_.steer_gate && !session_.steer_gate(message)) {
            return;
        }
        AppendAndPersist(std::move(message));
        flushed.any = true;
        flushed.user_text = flushed.user_text || user_text;
    });
}

// Request building lives in RequestBuilder; these keep the loop's own call sites
// (and the public BuildChatRequest / ContextTokens) unchanged.
llm::ChatRequest AgentLoop::BuildChatRequest() const { return request_.BuildChatRequest(); }
std::optional<std::int64_t> AgentLoop::ContextTokens() const { return request_.ContextTokens(); }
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

// What a working-set replacement owes afterwards: the token report described
// the old contents (the counter's figure stands in until the next one), and
// -- when a tail was DISCARDED (rewind, reseed) -- queued completions
// answered turns that no longer happened. A redo discards nothing, so it
// keeps them.
void AgentLoop::AfterWorkingSetReplaced(bool discarded_tail) {
    working_.tokens() = llm::TokenAccumulator{};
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

TurnResult AgentLoop::RunTurn(llm::Message seed_message, std::string sent_by) {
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
    AppendAndPersist(std::move(seed_message), std::nullopt, std::move(sent_by));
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
    // Every exit, the throwing ones too: a fallback lasts for its turn only.
    // Never throws out of the destructor.
    struct FallbackEnd {
        AgentLoop& loop;
        ~FallbackEnd() {
            try {
                loop.EndFallback();
            } catch (...) {
            }
        }
    } fallback_end{*this};
    try {
        RunTurnLoop(result, flush_first);
    } catch (...) {
        TurnResult billed;
        billed.turn = result.turn;
        billed.model = result.model;
        billed.provider = result.provider;
        billed.fallback_model = result.fallback_model;
        billed.provider_calls = result.provider_calls;
        billed.turn_usage = result.turn_usage;
        billed.turn_usage_fully_reported = false;
        // Each model's sum is a lower bound too: the request that failed may
        // have billed.
        billed.usage_by_model = result.usage_by_model;
        for (auto& slice : billed.usage_by_model) slice.fully_reported = false;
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

namespace {

// What "the same model" is to the fallback: the same providers.json entry,
// url and wire model. An effort variant of the failed model is the same
// backend, and the same outage.
std::string ModelIdentity(const AgentPreset& preset) {
    return preset.model_ref.provider + '\n' + preset.provider.base_url + '\n' +
           preset.provider.model_name;
}

// A failure another model can get past: the backend stayed down, overloaded
// or rate limited through every retry, or the model is not there to serve
// (gone, out of quota). Never a request any model would refuse, a response
// that did not parse, or an auth failure: those are this request's or this
// configuration's to fix.
bool FallsBack(const llm::LlmError& error) {
    return error.is_retryable() || error.category() == llm::LlmErrorCategory::ModelUnavailable;
}

std::string Joined(const std::vector<std::string>& items) {
    std::string joined;
    for (const auto& item : items) {
        if (!joined.empty()) joined += ", ";
        joined += item;
    }
    return joined;
}

}  // namespace

std::optional<llm::ChatResponse> AgentLoop::StreamWithRetry(
    llm::ChatRequest& chat_request, TurnResult& result, int round,
    const std::vector<RoundUsage>& turn_rounds) {
    try {
        return StreamOnModel(chat_request, result);
    } catch (const llm::LlmError& error) {
        if (!FallsBack(error) || !session_.resolve_fallback) throw;
        return StreamWithFallback(chat_request, result, round, turn_rounds, error);
    }
}

// The request as sent again after the preset or the history changed: rebuilt
// from the registry and the preset as they are now, but keeping the round's
// own shape -- its tool_choice (a tool-less yank stays tool-less) and the
// subset of tools it offered (a narrowed yank stays narrowed; RunTurnLoop).
llm::ChatRequest AgentLoop::RebuiltLike(const llm::ChatRequest& sent) const {
    llm::ChatRequest rebuilt = BuildChatRequest();
    std::erase_if(rebuilt.tools, [&](const llm::ToolDefinition& fresh) {
        return std::none_of(sent.tools.begin(), sent.tools.end(),
                            [&](const llm::ToolDefinition& offered) {
                                return offered.name == fresh.name;
                            });
    });
    rebuilt.tool_choice = sent.tool_choice;
    return rebuilt;
}

std::optional<llm::ChatResponse> AgentLoop::StreamWithFallback(
    llm::ChatRequest& chat_request, TurnResult& result, int round,
    const std::vector<RoundUsage>& turn_rounds, const llm::LlmError& failure) {
    if (!fallback_candidates_) {
        // Read once per turn, at its first fallback: the preset the turn
        // runs under (a borrowed --agent's included) names its own list or
        // none ([]), else the settings list as it is now.
        const AgentPreset& base = fallback_base_preset_ ? *fallback_base_preset_ : preset_;
        fallback_candidates_ = base.fallback_models  ? *base.fallback_models
                               : session_.fallback_models ? session_.fallback_models()
                                                          : std::vector<common::ModelRef>{};
        fallback_tried_.push_back(ModelIdentity(preset_));
    }
    const std::vector<common::ModelRef>& candidates = *fallback_candidates_;
    if (fallback_next_ >= candidates.size()) throw failure;  // none (left) to try

    // What ended the model the turn is on, for the notice: `failure` first,
    // then each fallback's own.
    std::string failed_model = preset_.model_ref.str();
    llm::LlmError why = failure;
    std::vector<std::string> tried;
    while (fallback_next_ < candidates.size()) {
        const std::size_t index = fallback_next_++;
        const common::ModelRef& ref = candidates[index];
        if (Cancelled()) {
            result.stop_reason = llm::StopReason::Cancelled;
            return std::nullopt;
        }
        const auto skip = [&](const std::string& reason) {
            session_.logger.warn("session {}: skipping fallback {}: {}", session_.session_id,
                                 ref.str(), reason);
        };
        // Resolved against the preset the turn started on, so the fallback
        // keeps its prompt, tools and policies and changes only the model.
        const AgentPreset& base = fallback_base_preset_ ? *fallback_base_preset_ : preset_;
        FallbackTarget target;
        try {
            target = session_.resolve_fallback(base, ref);
        } catch (const std::exception& error) {
            skip(error.what());
            continue;
        }
        if (target.provider == nullptr) {
            skip("no provider instance serves it");
            continue;
        }
        const std::string identity = ModelIdentity(target.preset);
        if (std::find(fallback_tried_.begin(), fallback_tried_.end(), identity) !=
            fallback_tried_.end()) {
            skip("the same model as one this turn already ran on");
            continue;
        }
        // Not compacted first: the summarizer request is the whole context
        // plus an instruction, so what does not fit the fallback cannot be
        // summarized by it either -- and the turn's own model is down.
        // An unknown size is no reason to skip: the fallback's own refusal
        // says whether it fits.
        const std::optional<std::int64_t> input_tokens = request_.NextRequestInputTokens();
        if (input_tokens && !FitsWindow(target.preset.context_window_tokens, *input_tokens)) {
            skip("the context (about " + std::to_string(*input_tokens) +
                 " tokens) does not fit its window of " +
                 std::to_string(target.preset.context_window_tokens.value_or(0)));
            continue;
        }
        // The round gates judge the request the fallback would send: a
        // budget prices it at the fallback's rate, and a dearer model must
        // not slip past it.
        AgentPreset previous = std::exchange(preset_, std::move(target.preset));
        std::optional<RoundGateRegistry::Refusal> refusal;
        try {
            refusal = CheckRoundGates(round, turn_rounds);
        } catch (...) {
            // Not yet stashed as the turn's base: EndFallback could not
            // restore it.
            preset_ = std::move(previous);
            throw;
        }
        if (refusal) {
            preset_ = std::move(previous);
            skip("refused by round gate '" + refusal->plugin + "': " + refusal->reason);
            continue;
        }
        if (!fallback_base_preset_) {
            fallback_base_preset_ = std::move(previous);
            fallback_base_provider_ = &provider_.get();
            compaction_.SetFallbackBase(fallback_base_provider_);
        }
        fallback_tried_.push_back(identity);
        fallback_provider_ = std::move(target.provider);
        provider_ = *fallback_provider_;
        request_.InvalidateSystemAndTools();
        result.model = preset_.provider.model_name;
        result.provider = RequestProviderOf(preset_);
        result.fallback_model = ref.str();
        tried.push_back(ref.str());
        session_.logger.warn("session {}: {} failed ({}); falling back to {} for this turn ({}/{})",
                             session_.session_id, failed_model, why.what(), ref.str(), index + 1,
                             candidates.size());
        // Before the request: whatever the failed attempt streamed is
        // superseded by this one.
        if (session_.fallback_sink) {
            session_.fallback_sink(ProviderFallback{
                why.category(), why.what(), why.http_status(), failed_model, ref.str(),
                fallback_base_preset_->model_ref.str(), static_cast<int>(index + 1),
                static_cast<int>(candidates.size())});
        }
        chat_request = RebuiltLike(chat_request);
        try {
            return StreamOnModel(chat_request, result);
        } catch (const llm::LlmError& error) {
            // Any failure on a fallback -- its key refused, a request it
            // rejects -- makes it unusable for the turn: the next one.
            session_.logger.warn("session {}: fallback {} failed: {}", session_.session_id,
                                 ref.str(), error.what());
            failed_model = ref.str();
            why = error;
        }
    }
    // The failure the turn started this fallback with, not the last
    // fallback's: its category decides the turn error's transience, as if
    // no fallback had run.
    std::string message = failure.what();
    if (!tried.empty()) {
        session_.logger.warn("session {}: all {} fallbacks failed; turn fails with {}'s error",
                             session_.session_id, tried.size(),
                             fallback_base_preset_ ? fallback_base_preset_->model_ref.str()
                                                   : preset_.model_ref.str());
        message += " (fallback models tried: " + Joined(tried) + ")";
    }
    throw llm::LlmError(failure.category(), message, failure.http_status(), failure.retry_after());
}

void AgentLoop::EndFallback() {
    if (fallback_base_preset_) {
        session_.logger.info("session {}: turn {} ran on fallback {}", session_.session_id, turn_,
                             preset_.model_ref.str());
        preset_ = std::move(*fallback_base_preset_);
        provider_ = *fallback_base_provider_;
        request_.InvalidateSystemAndTools();
        compaction_.SetFallbackBase(nullptr);
    }
    fallback_base_preset_.reset();
    fallback_base_provider_ = nullptr;
    fallback_provider_.reset();
    fallback_candidates_.reset();
    fallback_next_ = 0;
    fallback_tried_.clear();
}

namespace {

// The request as the builder makes it -- its system prompt, every tool, the
// whole working set -- so a report for it describes the next one. A round
// that offers fewer tools, or a request built before the registry changed,
// is not.
bool IsBuildersRequest(const llm::ChatRequest& request, const FixedPart& fixed) {
    if (request.system != fixed.system || request.tools.size() != fixed.tools.size()) return false;
    for (std::size_t i = 0; i < request.tools.size(); ++i) {
        const llm::ToolDefinition& sent = request.tools[i];
        const llm::ToolDefinition& built = fixed.tools[i];
        if (sent.name != built.name || sent.description != built.description ||
            sent.input_schema != built.input_schema) {
            return false;
        }
    }
    return true;
}

}  // namespace

// One provider request with the loop's retry policy: a context-overflow refusal
// compacts and resends once (without spending a retry); other retryable errors back
// off and retry up to max_retries; anything else rethrows. nullopt means the turn
// must stop WITHOUT a response -- today only a cancel landing inside the backoff
// sleep, which is reported as Cancelled rather than as a model failure.
std::optional<llm::ChatResponse> AgentLoop::StreamOnModel(llm::ChatRequest& chat_request,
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
                // A direct or test loop may run without a sink.
                if (stopped) {
                    return text == nullptr && thinking == nullptr &&
                           (!event_sink_ || event_sink_(event));
                }
                if (text != nullptr) {
                    stopped = guards.OnDelta(StreamChannel::kText, text->text);
                } else if (thinking != nullptr) {
                    stopped = guards.OnDelta(StreamChannel::kThinking, thinking->text);
                }
                if (stopped) return false;   // abort the request
                return !event_sink_ || event_sink_(event);
            };
            // Taken as it goes out (an overflow rescue rebuilt it): the
            // report describes this request. A round offering fewer tools is
            // not the builder's request, and its report would not describe
            // the next one.
            sent_.reset();
            if (const FixedPart fixed = request_.Fixed();
                IsBuildersRequest(chat_request, fixed) &&
                chat_request.messages.size() == working_.messages().size()) {
                sent_ = meter_.Snapshot(fixed);
            }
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
            // The figure that sized it was wrong: count it whole from here.
            if (RetryPolicy::IsContextOverflow(error)) meter_.DropAnchor();
            if (!overflow_recovered && config_.auto_compact && RetryPolicy::IsContextOverflow(error)) {
                overflow_recovered = true;
                session_.logger.warn(
                    "session {}: provider rejected the request as too large ({}); "
                    "compacting and retrying once",
                    session_.session_id, error.what());
                // An elision in place of a fold shrank the request too.
                if (Compact("overflow").has_value() || compaction_.elided_instead()) {
                    chat_request = RebuiltLike(chat_request);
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
        RequestProviderOf(preset_),
        round,
        turn_,
        turn_rounds,
        request_.NextRequestInputTokens(),
        request_.NextRequestOutputCap(),
        kNoOptions};
    return config_.round_gates->Check(request, session_.run_options);
}

void AgentLoop::AwaitTurnWork() {
    if (!session_.started_tasks) return;
    bool logged = false;
    // Polled in the cancel slice, like a retry's backoff: a finished task is
    // seen within one, and so is a cancel or a pause -- nothing here needs a
    // wake-up channel of its own, and nothing spends a token while it waits.
    while (!Cancelled() && !Paused()) {
        // Every task the turn started, from the log -- not the session's
        // running set, which holds earlier turns' work too. A task reports
        // its end only after staging its result, so one that has ended owes
        // the flush after this wait nothing more.
        const auto started = session_.started_tasks();
        const auto running = static_cast<std::size_t>(std::count_if(
            started.begin(), started.end(), [](const StartedTask& entry) { return !entry.ended; }));
        if (running == 0) break;
        if (!logged) {
            logged = true;
            session_.logger.info("session {}: the last round of the turn waits for {} background "
                                 "task(s) the turn started",
                                 session_.session_id, running);
        }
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
    // This turn's provider rounds, for the round gates: authoritative where
    // an observer's view of them may lag (round_gate.hpp).
    std::vector<RoundUsage> turn_rounds;
    // What already ran in the background when the turn began is an earlier
    // turn's work, which the wait before the last round leaves alone: the
    // started-task log is cleared here, so it holds only this turn's.
    if (session_.clear_started_tasks) session_.clear_started_tasks();
    while (true) {
        // The round ceiling: a spawn's bound (config_), else the preset's own
        // `steps` -- read per turn, so /agent and a per-turn preset borrow
        // bring theirs. A headless run is bounded like a subagent: a node
        // preset run by `minimal run` must not search until a wall clock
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
        if (!budget_grace && turns > 0 && turns + 1 == max_turns) {
            AwaitTurnWork();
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
        // The turn is over, so its stop reason is a turn's end, not the last
        // response's ToolUse: no call is pending, and a turn ended at its
        // ceiling by a reply already reports EndTurn beside hit_max_turns.
        if (max_turns > 0 && turns >= max_turns && !budget_grace) {
            result.hit_max_turns = true;
            result.final_text.clear();
            // A cut reply (MaxTokens) still says so.
            if (result.stop_reason == llm::StopReason::ToolUse) {
                result.stop_reason = llm::StopReason::EndTurn;
            }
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
        const bool last_round = max_turns > 0 && turns >= max_turns;
        // Read from the cached tools array the request is built from below.
        const std::string ending_tools =
            last_round ? TurnEndingToolsListed(request_.CachedSystemAndTools().tools, registry_)
                       : std::string();
        // The answer comes as a call: a tool-ending preset that is offered
        // a tool to make it with.
        const bool answers_by_call = ends_through_tool && !ending_tools.empty();
        // Tools offered but none callable: the yank of a preset that answers
        // in a reply.
        const bool tools_off = grace_round && !answers_by_call;
        // The nudge gets its notice even right after a turn-end reminder:
        // the reminder asked for a call, but only the notice says the budget
        // is spent and which calls still run. The yank gets none: it follows
        // the nudge's own answer, whose refusals already say why.
        const bool after_reminder = remind_turn_end;
        remind_turn_end = false;
        if (last_round && !grace_round) {
            AppendAndPersist(llm::MakeFinalRoundMessage(answers_by_call, ending_tools));
        }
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
        // Set before the call, not from the response: a turn that fails or is
        // cancelled before any response still reports the model it was aimed
        // at, and TurnSummary::model is populated on every exit path.
        result.model = chat_request.model;
        result.provider = RequestProviderOf(preset_);
        std::optional<llm::ChatResponse> streamed =
            StreamWithRetry(chat_request, result, turns, turn_rounds);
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
        // A round the backend reported nothing for is counted instead, when
        // a token counter can: flagged estimated, and it records nothing
        // here -- the count below, taken once the assistant message is in
        // hand, stands in for the report. With no counter an all-zero round
        // IS recorded: occupancy reads what the backend reported, zeros
        // included.
        result.usage_estimated = !llm::ReportedUsage(response.usage) && meter_.HasCounter();
        if (!result.usage_estimated) {
            working_.tokens().RecordTurn(response.usage);
            // The report anchors the count: the next request is this one plus
            // what is added since.
            if (sent_ && llm::ReportedUsage(response.usage)) {
                meter_.Anchor(*sent_, llm::request_context_tokens(response.usage));
            }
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
        // Keyed on what the backend reported, not on whether a count
        // replaced it: with no counter an all-zero round still billed
        // something unknown, and the turn's sum is a lower bound.
        if (result.usage_estimated || !llm::ReportedUsage(response.usage)) {
            result.turn_usage_fully_reported = false;
        }
        // The same sum per model: a turn a fallback took over is billed at
        // each model's own rate (TurnSummary::usage_by_model).
        {
            auto slice = std::find_if(result.usage_by_model.begin(), result.usage_by_model.end(),
                                      [&](const ModelUsage& entry) {
                                          return entry.model == result.model &&
                                                 entry.provider.name == result.provider.name &&
                                                 entry.provider.url == result.provider.url;
                                      });
            if (slice == result.usage_by_model.end()) {
                result.usage_by_model.push_back(ModelUsage{result.model, result.provider, {}, true});
                slice = std::prev(result.usage_by_model.end());
            }
            if (!result.usage_estimated) {
                slice->usage.input_tokens += response.usage.input_tokens;
                slice->usage.output_tokens += response.usage.output_tokens;
                slice->usage.cache_read_input_tokens += response.usage.cache_read_input_tokens;
                slice->usage.cache_creation_input_tokens +=
                    response.usage.cache_creation_input_tokens;
            }
            if (result.usage_estimated || !llm::ReportedUsage(response.usage)) {
                slice->fully_reported = false;
            }
        }
        // Mid-turn usage signal: fire per round, not per turn, so a live cost
        // readout moves while the turn (and any subagent it spawned) is still
        // working. Estimated rounds fire too, flagged -- the consumer keeps
        // the round's existence honest without pricing fabricated tokens.
        {
            RoundUsage round;
            round.model = result.model;
            round.provider = result.provider;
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
            // (working_.messages() plus this round's assistant message), so
            // the counter's figure for it describes the context honestly
            // enough to arm the trigger. The stale report goes -- the trigger
            // reads the count from here until the next report -- and the
            // figure is mirrored into last_usage so the status bar renders;
            // the wire flag and cost-tracker's unpriced rule keep it honest.
            working_.tokens().ForgetLast();
            std::optional<std::int64_t> counted = ContextTokens();
            // A tool round's assistant message is not in working_.messages()
            // yet. Only an additive counter counts it alone; without one the
            // working set's count stands, short of that one message.
            if (counted && tool_round) {
                if (const auto assistant_tokens = meter_.CountMessages(std::span(&assistant, 1))) {
                    *counted += *assistant_tokens;
                }
            }
            if (counted) {
                result.last_usage.input_tokens = static_cast<int>(std::min<std::int64_t>(
                    std::max<std::int64_t>(*counted, 0), std::numeric_limits<int>::max()));
            } else {
                // The counter could not count it after all: nothing stands
                // in, and occupancy reads the zeros. The round stays flagged
                // as observers were told; its figure is simply zero.
                working_.tokens().RecordTurn(response.usage);
            }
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
        if (!tool_round) break;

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
                    results, *room, [this](const llm::ToolResultBlock& block) {
                        return ResultSpill(session_.project_root, session_.session_id, block);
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
        // On the last round the ceiling flag is already set; the stop is the
        // reason the turn ended, as for a cancel or a guard on the response.
        if (stop_requested) {
            result.stop_reason = llm::StopReason::Cancelled;
            result.hit_max_turns = false;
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
            result.hit_max_turns = false;   // as a deny-and-stop, above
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
