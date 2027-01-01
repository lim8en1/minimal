#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <functional>

#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/context_compactor.hpp"
#include "minimal/agent/injection_queue.hpp"
#include "minimal/agent/retry_policy.hpp"
#include "minimal/agent/round_gate.hpp"
#include "minimal/agent/session_observer.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/chat.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/llm/stream_event.hpp"
#include "minimal/llm/token_accounting.hpp"
#include "minimal/session/history_store.hpp"
#include "minimal/session/history_window.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_pool.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/agent/loop_types.hpp"
#include "minimal/agent/compaction_controller.hpp"
#include "minimal/agent/context_meter.hpp"
#include "minimal/agent/request_builder.hpp"
#include "minimal/agent/tool_round.hpp"
#include "minimal/agent/working_history.hpp"

namespace minimal::agent {

// Runs on the session worker thread. Blocks freely -- permission waits, provider
// calls, tool subprocesses -- which is safe only because the gRPC reader thread
// is separate and keeps draining.
class AgentLoop {
public:
    AgentLoop(llm::LlmProvider& provider, tools::ToolExecutor& executor,
              tools::ToolRegistry& registry, session::HistoryStore& store, AgentPreset preset,
              LoopConfig config, SessionContext session, std::function<bool()> is_cancelled,
              // The pause probe (SetPausedEvent): checked ONLY at the loop top,
              // before each provider call. The tool round in flight when the
              // pause lands always completes and persists its real results --
              // the stop point is the tool-call return, never mid-round --
              // which is what keeps the transcript paired and the turn
              // resumable. Null in tests that never pause.
              std::function<bool()> is_paused,
              llm::StreamEventSink event_sink, Compactor compactor, ResumeSeed seed = {},
              // The rendered project-context section (AGENTS.md/CLAUDE.md),
              // loaded from project_root by the registry and carried on
              // SessionParams. Appended after the preset's system prompt on
              // every BuildChatRequest -- a SESSION property held here rather
              // than baked into the preset, so /agent re-resolving the preset
              // cannot silently drop the project's instructions.
              std::string project_context = {},
              // The strategy registry the settings-level and a preset's
              // `compaction_strategy:` names resolve against, at each
              // compaction attempt and each request's tools. Borrowed,
              // process-wide, read-only after plugin load; null (plain
              // tests) means the built-in strategy, which declares no tools.
              const CompactionStrategyRegistry* compaction_strategies = nullptr);

    // Appends `seed_message`, then runs to a natural stop. A subagent's task
    // is one call to this -- there is one loop implementation, not two.
    // Anything queued out-of-band while the session was idle is flushed BEFORE
    // the seed, so it precedes both the seed and the first provider call.
    // `sent_by`: the session whose model wrote the seed (a launcher's task),
    // stored on its row; empty: typed at this session.
    TurnResult RunTurn(llm::Message seed_message, std::string sent_by = {});

    // The seedless turn: the wake path. When an injection lands on an IDLE
    // session and settings enabled the wake, the worker runs a turn with no
    // seed of its own -- the injected messages ARE the user turn. The loop
    // body is shared with RunTurn(seed); only the seed differs.
    TurnResult RunTurn();

    // What a turn that THREW had already billed, handed over once (the next
    // call returns an empty result). RunTurn's own result dies in the unwind,
    // but every round it summed was a real, billed request -- dropping them
    // recorded a 4,000-round failed turn as $0. Only the billing fields
    // survive (model, provider_calls, turn_usage, the tools it ran); the rest
    // stays default, so a failed turn still reads as a failure
    // (StopReason::Unknown, no steering sweep). turn_usage_fully_reported is
    // false: the request that failed may have billed as well, so the sum is
    // a lower bound. An empty take (nothing captured, or taken already) is
    // zero usage, still flagged not fully reported. RunTurn clears an
    // untaken hand-over at entry: a caller must take it before the next turn.
    TurnResult TakeFailedTurn();

    // A bare push onto the injection queue, flushed at a turn boundary rather
    // than injected out-of-band: landing a user message between a tool_use
    // and its tool_result is a hard 400 on both wire formats. Unrelated to
    // Session::QueueInjectedMessage (no terminated_ guard, no worker wakeup)
    // despite the similar name -- production callers go through Session,
    // which every real AgentLoop is wrapped by; this exists for tests that
    // construct a bare AgentLoop.
    bool PushInjectedMessage(llm::Message message);

    // What a flush appended: anything, and whether any of it was a person's
    // text (a steered turn, or user text such as a delivered signal).
    struct FlushedArrivals {
        bool any = false;
        bool user_text = false;
    };
    // A paused session's flush-only item (Session's worker, between turns):
    // appends and persists what arrived -- a signal, a task's result, a
    // steered message -- through the gates a turn-start flush runs, with no
    // provider call. The model sees it at the continuation the resume runs.
    // Fills `flushed` as it appends, so a store failure part-way still says
    // what reached the transcript. Worker thread only.
    void FlushArrivals(FlushedArrivals& flushed) { FlushInjectedMessages(flushed); }

    const std::vector<llm::Message>& history() const { return working_.messages(); }

    // What the working history holds after the model's last word: a
    // real-time steering submission or a background result that the turn's
    // final flush appended after its last provider call (the model had
    // already finished). The session worker's wait predicate keys on this to
    // run the seedless continuation that answers it: keying on the injection
    // QUEUE instead is wrong, because that flush already drained the queue.
    // The durable record is the transcript; an unanswered tail is exactly
    // "the model owes a reply". Worker-thread-only (history_ mutates there).
    UnansweredTail HistoryUnanswered() const;

    // Whether the running turn has passed the point a mid-turn user
    // submission may steer from: its own user-visible content (the seed, or
    // the wake turn's top-of-loop flush) is in the history. Session's
    // SubmitTurn keys its steering routing on this -- before the seed lands,
    // a submission is a QUEUED turn, not steering: steering it would flush
    // ahead of the seed (RunTurn's turn-start flush precedes AppendAndPersist),
    // reversing the submission order the user typed. Atomic: the reader
    // thread's SubmitTurn polls it while the worker is inside RunTurn.
    bool OpenToSteering() const {
        return turn_open_to_steering_.load(std::memory_order_acquire);
    }
    llm::ChatRequest BuildChatRequest() const;

    // The context a request will actually carry, counted: the working
    // history PLUS the system prompt (preset body + project context) and the
    // tools array -- backend ground truth counts all of it. nullopt when no
    // token counter can count it (ContextMeter). Worker thread only
    // (BuildChatRequest is).
    std::optional<std::int64_t> ContextTokens() const;

    // --- /-command seams. WORKER THREAD ONLY -------------------------------
    //
    // Safe without a lock because a command that touches session state does
    // not run beside a turn (RunsBesideTurn()), so it is queued and run by the worker BETWEEN turns -- the
    // same thread that reads all of this while running one. That is also what
    // makes SetProvider safe: the worker is provably not inside a provider call
    // at the moment it swaps the reference.

    // /compact. Compacts regardless of occupancy -- the user asked -- but still
    // respects the per-turn failure cooldown, which exists so a broken
    // summarizer is not re-invoked repeatedly, and is just as true when the
    // repeated invocation is manual. An optional `prompt_override` (the
    // resolved TEXT of a prompts/<name>.md, resolved by the caller through
    // AgentPresetRegistry::ResolveCompressionPrompt) replaces the preset's
    // compression prompt for this one compaction; it is not sticky, and
    // auto-compaction never sees it.
    //
    // Returns how many messages were folded away, or nullopt if nothing was.
    std::optional<std::size_t> CompactNow(std::string_view prompt_override = {});

    // Successful compactions so far, any trigger. Safe from any thread.
    std::uint64_t CompactionCount() const { return compaction_.folds(); }

    // /clear. Drops the in-memory working set; the STORE keeps the full record,
    // the same rule compaction follows. Scrollback is unaffected.
    void ClearHistory();

    // --- Session traversal (rewind). WORKER THREAD ONLY, like every other
    // seam above. The Session orchestrates: it marks the durable tail
    // discarded (or restores it, for a redo) and then calls one of the two
    // methods below to bring the in-memory working set in line. A turn can
    // never run against a half-migrated state because both run between turns,
    // on this thread.

    // The seq bound the synthetic summary head covers, when there is one:
    // everything with seq <= this is summarized in history_[0]. The same
    // number a compaction checkpoint was written with, so the rewind path can
    // tell "the summary still describes kept turns" from "the summary
    // describes turns that did not happen". nullopt when history_ has no
    // summary head (never compacted, or the checkpoint was cleared).
    std::optional<std::int64_t> CheckpointBoundary() const { return working_.CheckpointBoundary(); }
    // Where the last /clear left the view (WorkingHistory::cleared_before).
    std::optional<std::int64_t> ClearedBefore() const { return working_.cleared_before(); }
    bool DiscardedPredateClear() const { return working_.discarded_predate_clear(); }

    // Drops the working set from `target_seq` onward -- the memory half of a
    // rewind whose cut landed ABOVE the checkpoint boundary, so the synthetic
    // summary (when present) still describes only kept turns and survives.
    // Re-seeds the occupancy estimate from the kept set -- a stale count
    // describing discarded turns would fire the compaction trigger early --
    // and drops pending subagent completions, which belong to the tail.
    void TruncateAfter(std::int64_t target_seq);

    // The memory half of a rewind whose cut landed AT OR BELOW the checkpoint
    // boundary. There the summary over-covers turns that did not happen, and
    // dropping it wholesale would lose the still-active turns BELOW the cut
    // that it also summarized -- so the working set is rebuilt from the
    // store's ACTIVE prefix, which the Session loads and hands in here. The
    // checkpoint is a cache of the discarded view and the Session clears it;
    // this method replaces history_ wholesale, resets the seq bookkeeping to
    // the loaded prefix, and re-seeds the occupancy estimate. The load is the
    // resume-shaped cost: bounded by the active prefix, paid only on a
    // user-invoked rewind under a compaction boundary.
    void ReseedFromStore(std::vector<llm::Message> rows, std::int64_t first_seq);

    // The memory half of a REDO: the store restored rows [first_seq, ...] and
    // they join the working set WITHOUT being re-appended -- resume's seed
    // shape, applied to a live loop. Fixes first_persisted_seq_ when the
    // working set was empty (rewound to the transcript's start, then redone),
    // and re-seeds the occupancy estimate over the whole set.
    void RestorePersisted(std::vector<llm::Message> rows, std::int64_t first_seq);

    // /agent, /model. The preset carries the model, so both go through here.
    void SetPreset(AgentPreset preset) {
        preset_ = std::move(preset);
        request_.InvalidateSystemAndTools();  // the cached system/tools came from the old one
    }
    const AgentPreset& preset() const { return preset_; }
    // The settings-level compaction strategy's name (/reload takes the one
    // /config set): the next compaction uses it, and the next request
    // declares its tools. WORKER THREAD ONLY, like SetPreset.
    void SetCompactionStrategy(std::string name) {
        config_.compaction_strategy = std::move(name);
        request_.InvalidateSystemAndTools();
    }
    // The name of the strategy this session compacts with (the preset's, else
    // the settings-level one); "" for the built-in. WORKER THREAD ONLY.
    std::string EffectiveCompactionStrategy() const {
        return config_.EffectiveStrategyName(preset_, compaction_strategies_);
    }
    // The session's prefix and context tail around the preset body
    // (RequestBuilder). WORKER THREAD ONLY, like SetPreset.
    void SetSystemPrefix(std::string prefix) { request_.SetSystemPrefix(std::move(prefix)); }
    void SetProjectContext(std::string project_context) {
        request_.SetProjectContext(std::move(project_context));
    }
    // The next request's system prompt and tools array, as built now (a
    // copy). WORKER THREAD ONLY.
    RequestBuilder::SystemAndTools SystemAndTools() const { return request_.BuildSystemAndTools(); }
    // The context tail the next request carries. WORKER THREAD ONLY.
    const std::string& project_context() const { return request_.project_context(); }

    // The allowed-AND-active tool groups, resolved by the session through the
    // tool sources at construction and at every /agent switch (a preset
    // change can re-scope them). A dead member's exclusion is exactly this
    // list: the model never sees tools for a group that is not in it.
    // WORKER THREAD ONLY, like SetPreset.
    void SetToolGroups(std::vector<std::string> groups) { request_.SetToolGroups(std::move(groups)); }

    // The current turn's cancellation token, minted by the session when it
    // pops the turn. Handed to every ToolContext so blocking tools can wait
    // on its cv instead of polling. May be null between turns (tools cannot
    // observe that: they only run inside a turn). WORKER THREAD ONLY.
    void SetCancelToken(tools::CancelTokenPtr token) { tool_round_.SetCancelToken(std::move(token)); }

    // /model across providers: the session builds the new provider and rebinds
    // it. A reference, not an owner -- the session owns the object.
    void SetProvider(llm::LlmProvider& provider) { provider_ = provider; }
    // A child's round bound for its next task (TaskSwitch): 0 = the
    // preset's `steps`, or none. Worker thread, between turns.
    void SetMaxTurns(int max_turns) { config_.max_turns = max_turns; }

private:
    void AppendAndPersist(llm::Message message, std::optional<int> output_tokens = std::nullopt,
                          std::string sent_by = {});
    // Who produced an assistant row: the EFFECTIVE preset and model for this turn.
    session::MessageAttribution AssistantAttribution() const;
    void MaybeCompact();
    // The byte ceiling for one tool result: the configured cap, tightened to
    // what a quarter of the model's window can hold (about 4 bytes a token), so
    // one result can never fill the context on its own. 0 = no ceiling.
    std::int64_t ToolResultByteCap() const;
    // The shared body: every guard except the occupancy trigger, which is what
    // MaybeCompact adds and CompactNow deliberately skips. `trigger` names who
    // asked -- the pre/post_compact hook payloads carry it filterable, since
    // "auto compacted" and "the user ran /compact" are different events even
    // when the mechanics are identical. A non-empty `prompt_override` (/compact
    // <name>) replaces the preset's compression prompt for THIS invocation only;
    // auto-compact and bare /compact never pass one.
    std::optional<std::size_t> Compact(std::string_view trigger,
                                       std::string_view prompt_override = {});
    // After a rewind / reseed / redo replaced the working set: forget the report
    // and, if a tail was discarded, drop queued completions that answered turns
    // that no longer happened.
    void AfterWorkingSetReplaced(bool discarded_tail);
    void FlushInjectedMessages() {
        FlushedArrivals ignored;
        FlushInjectedMessages(ignored);
    }
    void FlushInjectedMessages(FlushedArrivals& flushed);
    // The while(true) body both RunTurn overloads share. Takes `result` by
    // reference so the two entry points can differ only in seeding. The wake
    // path (no seed) does its initial injection flush here; the seeded path
    // flushed BEFORE appending the seed, which is the chronological order.
    void RunTurnLoop(TurnResult& result, bool flush_first);
    // The round gates' verdict on the turn's `round`-th request (1-based).
    std::optional<RoundGateRegistry::Refusal> CheckRoundGates(
        int round, const std::vector<RoundUsage>& turn_rounds);
    // One provider request with retry, backoff and context-overflow recovery,
    // and the per-turn model fallback when its model is unavailable past
    // them (StreamWithFallback). `round` and `turn_rounds` are the round
    // gates' inputs: a fallback is asked about again before it is sent.
    std::optional<llm::ChatResponse> StreamWithRetry(llm::ChatRequest& chat_request,
                                                     TurnResult& result, int round,
                                                     const std::vector<RoundUsage>& turn_rounds);
    // The same request on the model the loop is on now: retries, backoff and
    // the overflow recovery; throws once they are spent.
    std::optional<llm::ChatResponse> StreamOnModel(llm::ChatRequest& chat_request,
                                                   TurnResult& result);
    // THE PER-TURN MODEL FALLBACK. `failure` ended the model the turn is on
    // (a retryable error past its retries, or ModelUnavailable). Tries the
    // fallback list -- the preset's `fallback_models`, else the settings list
    // -- from where the turn left it, each entry with the full retry policy;
    // the first to answer serves the rest of the turn, and the next turn
    // starts on the session's own model again (EndFallback). An entry that
    // does not resolve, is the same model, cannot hold the context or is
    // refused by a round gate is skipped. When none answers, `failure` is
    // rethrown, naming the models tried.
    std::optional<llm::ChatResponse> StreamWithFallback(llm::ChatRequest& chat_request,
                                                        TurnResult& result, int round,
                                                        const std::vector<RoundUsage>& turn_rounds,
                                                        const llm::LlmError& failure);
    // `sent` rebuilt from the preset and history as they are now, keeping
    // its tool subset and tool_choice: after an overflow compaction, and
    // for a fallback model.
    llm::ChatRequest RebuiltLike(const llm::ChatRequest& sent) const;
    // Back on the turn's own preset and provider, at every turn's end (the
    // throwing ones included); a no-op when the turn never fell back.
    void EndFallback();
    bool Cancelled() const;
    // The pause probe. Same call-shape as Cancelled(): an injected predicate,
    // nullopt-safe. Checked at the loop top, and by AwaitTurnWork's wait.
    bool Paused() const;
    // Blocks until every background task this turn started (the started-task
    // log, SessionContext::started_tasks, cleared at the turn's start)
    // has ended (and so has staged its result), or the turn is cancelled or
    // paused. See THE TURN'S WORK in RunTurnLoop.
    void AwaitTurnWork();
    // Rebindable for /model across providers, hence the wrapper rather than a
    // plain reference member.
    std::reference_wrapper<llm::LlmProvider> provider_;
    tools::ToolExecutor& executor_;
    tools::ToolRegistry& registry_;
    session::HistoryStore& store_;
    AgentPreset preset_;
    // See OpenToSteering(). Raised once the turn's user-visible content is in
    // the history (after the seed append, or after the wake turn's top flush);
    // lowered when the turn loop exits. The reader thread's SubmitTurn polls
    // it mid-turn, hence the atomic.
    std::atomic<bool> turn_open_to_steering_{false};
    // TakeFailedTurn()'s hand-over slot. Worker-thread only, like RunTurn.
    TurnResult failed_turn_;
    // The running (or last) turn's identity, RoundUsage::turn: taken as each
    // turn starts. Worker-thread only.
    std::uint64_t turn_ = 0;
    // RunTurnLoop through the failed-turn capture: a throw stores `result`'s
    // billing fields in failed_turn_ and rethrows.
    void RunTurnLoopKeepingBilling(TurnResult& result, bool flush_first);
    LoopConfig config_;
    // See the constructor's `compaction_strategies`. Borrowed.
    const CompactionStrategyRegistry* compaction_strategies_;
    SessionContext session_;

    // --- the per-turn model fallback (StreamWithFallback). Worker-only. ----
    // The preset and provider the turn started on, stashed at its first
    // switch and restored by EndFallback, so a fallback never outlives its
    // turn. A per-turn borrow's preset is what is stashed: the borrow's own
    // restore runs after this one.
    std::optional<AgentPreset> fallback_base_preset_;
    llm::LlmProvider* fallback_base_provider_ = nullptr;
    // The instance serving the fallback, held for the turn.
    std::shared_ptr<llm::LlmProvider> fallback_provider_;
    // The turn's list, read at its first fallback, and the next entry to
    // try: a later round that fails on a fallback moves on down the list,
    // never back to the model that already failed.
    std::optional<std::vector<common::ModelRef>> fallback_candidates_;
    std::size_t fallback_next_ = 0;
    // The connections and wire models the turn has been on (ModelIdentity),
    // so no entry is tried twice and an effort variant of a failed model is
    // skipped: same backend, same outage.
    std::vector<std::string> fallback_tried_;
    std::function<bool()> is_cancelled_;
    std::function<bool()> is_paused_;
    llm::StreamEventSink event_sink_;

    // The in-memory conversation, its seq mapping into the store, and the token
    // accumulator -- see WorkingHistory. Declared BEFORE request_, which holds
    // references to its messages and tokens.
    WorkingHistory working_;
    // Counts the working set for the model in use (the preset's). Declared
    // before request_ and compaction_, which read it.
    ContextMeter meter_;
    // What the request in flight carried, for the meter to anchor its report
    // to; nullopt when it is not the builder's request (ContextMeter::Sent).
    std::optional<ContextMeter::Sent> sent_;
    // Shared with the session's channels block (see SessionContext::injections).
    // The one loop member foreign threads touch, and only through the queue's
    // own mutex.
    std::shared_ptr<InjectionQueue> injections_;
    RequestBuilder request_;
    CompactionController compaction_;
    RetryPolicy retry_;

    // Gate + run of each tool round (parallel dispatch; ARCHITECTURE.md "Tool
    // dispatch"). Owns the ToolPool.
    ToolRound tool_round_;


};

}  // namespace minimal::agent
