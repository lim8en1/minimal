#pragma once

// Context compaction for the agent loop: WHEN to compact (MaybeCompact -- the
// trigger, the occupancy estimate, the two sanity guards), HOW (Compact -- resolve
// the summarizer, pick and snap the cut, elide or summarize, fold the working
// set, write the checkpoint, emit the event and hooks) and the record of a
// compaction that did not fold (the skipped notice). Owns the latches that stop a
// failing or ineffective compaction from re-running every tool round.
//
// Depends on the loop's working set, request builder, preset, config, store and
// provider by reference; the loop owns all of them and mutates the preset and
// provider in place, so the references see the current values. Worker-thread
// only.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/context_compactor.hpp"
#include "minimal/agent/context_meter.hpp"
#include "minimal/agent/loop_types.hpp"
#include "minimal/agent/request_builder.hpp"
#include "minimal/agent/working_history.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/session/history_store.hpp"

namespace minimal::agent {

class CompactionController {
public:
    CompactionController(const AgentPreset& preset, const LoopConfig& config,
                         const SessionContext& session, session::HistoryStore& store,
                         WorkingHistory& working, RequestBuilder& request,
                         const ContextMeter& meter,
                         const std::reference_wrapper<llm::LlmProvider>& provider,
                         Compactor compactor, const CompactionStrategyRegistry* strategies,
                         std::function<bool()> is_cancelled)
        : preset_(preset),
          config_(config),
          session_(session),
          store_(store),
          working_(working),
          request_(request),
          meter_(meter),
          provider_(provider),
          compactor_(std::move(compactor)),
          compaction_strategies_(strategies),
          is_cancelled_(std::move(is_cancelled)) {
        // compaction.compaction_model counts with its own counter: its window
        // and tokenizer are not the session model's.
        if (config_.compaction_model.has_value()) {
            summarizer_meter_.emplace(
                CountedModel{config_.compaction_model->backend, config_.compaction_model->connection,
                             config_.compaction_model->parameters,
                             config_.compaction_model->token_counter},
                config_, session_, working_, is_cancelled_);
        }
    }

    // A new turn: a compaction that failed during the previous one may be retried.
    void BeginTurn() { compaction_failed_this_turn_ = false; }

    // The occupancy-triggered entry point, called before each provider request.
    void MaybeCompact();

    // The shared body: every guard except the occupancy trigger, which is what
    // MaybeCompact adds and CompactNow deliberately skips. `trigger` names who
    // asked -- the pre/post_compact hook payloads carry it filterable, since
    // "auto compacted" and "the user ran /compact" are different events even
    // when the mechanics are identical. A non-empty `prompt_override` (/compact
    // <name>) replaces the preset's compression prompt for THIS invocation only;
    // auto-compact and bare /compact never pass one. Returns the number of
    // messages folded, or nullopt when nothing was compacted.
    std::optional<std::size_t> Compact(std::string_view trigger,
                                       std::string_view prompt_override = {});
    // Whether the last Compact elided tool results in place -- finding no
    // safe boundary, or eliding to fit before its summarizer ran (or, for an
    // overflow after a failure earlier in the turn, instead of running it). Read when Compact
    // returned nullopt: nothing folded, but the context shrank, so a request
    // refused for size is worth sending again. Also set beside a fold that
    // elided first, where it adds nothing.
    bool elided_instead() const { return elided_instead_; }

    // Drops ThinkingBlocks from messages [first, last) -- the ones a compaction
    // kept verbatim -- when the provider rejects replaying thinking whose prefix
    // changed (LlmProvider::BindsThinkingToPrefix). Public because a checkpoint
    // RESUME reproduces the same post-fold state and calls it from the loop.
    void DropStaleThinking(std::size_t first, std::size_t last);

    // The provider the turn started on while a fallback model serves it
    // (AgentLoop::StreamWithFallback), null otherwise. DropStaleThinking asks
    // it too: the history returns to it next turn, and thinking it binds to
    // the prefix would be refused after a fold the fallback's provider kept
    // it through.
    void SetFallbackBase(const llm::LlmProvider* base) { fallback_base_ = base; }

    // /compact: the TRIGGER is skipped -- the user asked, so occupancy,
    // auto_compact and the configured strategy are all beside the point.
    std::optional<std::size_t> CompactNow(std::string_view prompt_override = {});

    // Successful folds so far, any trigger. The one member read off the
    // worker: a /compact queued mid-turn records it on the reader, and is
    // skipped at its boundary if another compaction folded meanwhile.
    std::uint64_t folds() const { return folds_.load(std::memory_order_acquire); }

private:
    // Compact's phases, split out so each reads on its own.
    Compactor ResolveSummarizer();
    std::optional<std::size_t> ChooseCut(std::string_view trigger);
    // A compaction that did NOT fold (a guard stopped it): logged, sent to the
    // client as a skipped CompactionEvent, and recorded for scrollback.
    void EmitCompactionNotice(std::string_view trigger, std::string warning);
    // Elides the largest tool results in place until the context, as
    // `meter` counts it, fits `window` with the compaction headroom kept
    // free; how many it elided. After a provider overflow the count is taken
    // at kOverflowCountPercent. With nothing to count by, one after an
    // overflow, else none. One count of the request, then each elision
    // subtracts what the additive counter says it freed (counted again when
    // no additive counter answers, or another one than before). In memory
    // only, and never moves a message.
    std::size_t ElideToFit(const ContextMeter& meter, std::optional<std::int64_t> window,
                           bool overflowed);
    // The context the summarizer request carries, as `meter` sizes it: the
    // anchored figure alone (it starts from the last report already);
    // otherwise the larger of the count and the last report, the report
    // alone with no count, nullopt with neither. After an overflow the count
    // is taken at kOverflowCountPercent. `limit`: what the figure is compared
    // to, where a whole-request counter is asked (ContextMeter::Measure).
    std::optional<std::int64_t> SummarizerContext(
        const ContextMeter& meter, bool overflowed,
        std::optional<std::int64_t> limit = std::nullopt) const;
    // The meter that counts for whichever model serves the summarizer.
    const ContextMeter& SummarizerMeter() const;

    const AgentPreset& preset_;
    const LoopConfig& config_;
    const SessionContext& session_;
    session::HistoryStore& store_;
    WorkingHistory& working_;
    RequestBuilder& request_;
    const ContextMeter& meter_;
    // compaction.compaction_model's, when one is configured.
    std::optional<ContextMeter> summarizer_meter_;
    const std::reference_wrapper<llm::LlmProvider>& provider_;
    const llm::LlmProvider* fallback_base_ = nullptr;
    // The test/direct-API injection seam, and the registry presets resolve their
    // `compaction_strategy` name against at COMPACTION TIME (not construction time
    // -- a mid-session /agent switch must change the format the way it already
    // changes compression_prompt). Both may be null/empty: an injected compactor
    // wins outright (tests), and a null registry just skips the preset-name step.
    Compactor compactor_;
    const CompactionStrategyRegistry* compaction_strategies_ = nullptr;
    std::function<bool()> is_cancelled_;

    // Set when a compaction attempt fails, cleared at each turn: without it a
    // failing summarizer would be re-invoked on every tool cycle of the same
    // turn, resending half the context to the provider each time. The trigger
    // stays armed for the next turn, where the flag resets.
    bool compaction_failed_this_turn_ = false;
    bool elided_instead_ = false;  // see elided_instead()
    std::atomic<std::uint64_t> folds_{0};
    // Warn-once latches: MaybeCompact runs on every tool cycle, and each
    // situation is one actionable line per configuration, not noise per
    // cycle. Each holds what it warned about (the preset, model and window;
    // the strategy name), so a later /agent or /model into another
    // misconfiguration warns again.
    std::string compaction_trigger_warned_;   // window-relative trigger, no window
    std::string compaction_strategy_warned_;  // preset names an unusable strategy
    std::string compaction_floor_warned_;     // trigger at/below the irreducible context
    bool unknown_context_warned_ = false;     // no counter and no report: no trigger
    // Auto-compaction sanity guards. `auto_compacted_last_check_`: the previous
    // trigger check compacted, so a trigger firing again at the very next check
    // means the fold cannot get the context under the trigger -- auto-compaction
    // halts (`auto_compaction_halted_`) with a notice instead of re-summarizing
    // every tool round, until occupancy drops below the trigger again.
    bool auto_compacted_last_check_ = false;
    bool auto_compaction_halted_ = false;
};

}  // namespace minimal::agent
