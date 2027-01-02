#include "minimal/agent/compaction_controller.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <string>
#include <utility>

#include "minimal/agent/compaction_boundary.hpp"
#include "minimal/agent/compaction_trigger.hpp"
#include "minimal/agent/context_compactor.hpp"
#include "minimal/agent/transcript_repair.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/units.hpp"
#include "tool_result_caps.hpp"

namespace minimal::agent {

namespace {

// True the first time `key` is seen in a row: what a warn-once latch warns on.
bool FirstFor(std::string& latch, std::string key) {
    if (latch == key) return false;
    latch = std::move(key);
    return true;
}

// What the trigger and floor warnings are about: the preset and the model's
// window.
std::string WindowKey(const AgentPreset& preset) {
    return preset.key + "|" + preset.model_ref.str() + "|" +
           std::to_string(preset.context_window_tokens.value_or(0));
}

}  // namespace

void CompactionController::DropStaleThinking(std::size_t first, std::size_t last) {
    const bool binds = provider_.get().BindsThinkingToPrefix() ||
                       (fallback_base_ != nullptr && fallback_base_->BindsThinkingToPrefix());
    if (!binds) return;
    working_.DropThinking(first, last);
}

void CompactionController::MaybeCompact() {
    if (!config_.auto_compact) return;

    // The strategy is config; the THRESHOLD is per-session, because a
    // window-relative strategy resolves against the window of the model this
    // session is currently using -- and /agent or /model can change that
    // mid-session.
    const std::int64_t trigger =
        resolve_compaction_trigger(config_.compaction_trigger, preset_.context_window_tokens);
    if (trigger <= 0) {
        using Kind = config::CompactionTriggerSettings::Kind;
        const bool window_relative = config_.compaction_trigger.kind == Kind::PercentOfWindow ||
                                     config_.compaction_trigger.kind == Kind::WindowBuffer;
        if (window_relative && FirstFor(compaction_trigger_warned_, WindowKey(preset_))) {
            if (!preset_.context_window_tokens) {
                // Not an error state -- a local backend may genuinely not know its
                // window -- but compaction is now off for this session, and silence
                // is how that used to go unnoticed.
                session_.logger.warn(
                    "session {}: compaction trigger is window-relative but model {} declares no "
                    "context_window_tokens; auto-compaction is disabled for this session",
                    session_.session_id, preset_.model_ref.str());
            } else if (config_.compaction_trigger.kind == Kind::WindowBuffer) {
                session_.logger.warn(
                    "session {}: compaction buffer_tokens ({}) is not smaller than model {}'s "
                    "context_window_tokens ({}); auto-compaction is disabled for this session",
                    session_.session_id, config_.compaction_trigger.buffer_tokens,
                    preset_.model_ref.str(), *preset_.context_window_tokens);
            } else {
                // A percent can land here too, when it truncates to zero against a
                // very small window. Rare, but naming buffer_tokens for it -- as
                // this once did -- sends the reader to a setting they never set.
                session_.logger.warn(
                    "session {}: compaction trigger resolves to 0 against model {}'s "
                    "context_window_tokens ({}); auto-compaction is disabled for this session",
                    session_.session_id, preset_.model_ref.str(),
                    *preset_.context_window_tokens);
            }
        }
        return;
    }
    // The larger of the backend's last report and a fresh count. The report
    // lags a round: it describes the PREVIOUS request, so a tool result (or
    // mention) appended since is invisible to it, and one huge result would
    // sail past the trigger straight into a window overflow.
    const std::optional<std::int64_t> counted = request_.NextRequestInputTokens(trigger);
    if (!counted) {
        // No counter and no report yet (a resume, a rewind, a fold, a backend
        // that reports nothing): nothing to trigger on until a report comes.
        // The provider's overflow rescue is the backstop.
        if (!unknown_context_warned_) {
            unknown_context_warned_ = true;
            session_.logger.info(
                "session {}: the context size is unknown (no token counter, and no usage "
                "reported since the working set changed); auto-compaction waits for the "
                "backend's next report",
                session_.session_id);
        }
        return;
    }
    const std::int64_t occupancy = *counted;
    if (occupancy < trigger) {
        // Back under the trigger: the "right after a compaction" window is
        // over, and a halted auto-compaction re-arms.
        auto_compacted_last_check_ = false;
        auto_compaction_halted_ = false;
        return;
    }
    if (auto_compaction_halted_) return;

    // GUARD 1: the trigger must sit above the part of the context no
    // compaction can remove -- system prompt, project context, tool
    // definitions. At or below it, every fold leaves the context over the
    // trigger and the next check fires again.
    // Skipped when no additive counter can size the fixed part.
    const std::optional<std::int64_t> fixed_tokens = request_.FixedContextTokens();
    if (fixed_tokens && trigger <= *fixed_tokens) {
        if (FirstFor(compaction_floor_warned_, WindowKey(preset_))) {
            EmitCompactionNotice(
                "auto", "auto-compaction disabled: the trigger (" + std::to_string(trigger) +
                            " tokens) is not above the fixed context (system prompt, project "
                            "context, tools: ~" +
                            std::to_string(*fixed_tokens) +
                            " tokens), which no compaction can remove; raise "
                            "compaction.context_compaction_trigger");
        }
        return;
    }

    // GUARD 2: over the trigger again at the very next check after an auto
    // compaction -- the fold did not get the context under the trigger (or
    // one round refilled it). Compacting again would summarize every tool
    // round for little gain; halt with a notice until occupancy drops below
    // the trigger (a manual /compact or /clear, or a smaller next response).
    if (auto_compacted_last_check_) {
        auto_compaction_halted_ = true;
        EmitCompactionNotice(
            "auto", "auto-compaction stopped: the context (~" +
                        std::to_string(occupancy) +
                        " tokens) is still over the trigger (" + std::to_string(trigger) +
                        " tokens) right after the previous compaction; run /compact, raise the "
                        "trigger, or raise compaction.compaction_replace_percent");
        return;
    }
    auto_compacted_last_check_ = Compact("auto").has_value();
}

void CompactionController::EmitCompactionNotice(std::string_view trigger, std::string warning) {
    session_.logger.warn("session {}: {}", session_.session_id, warning);
    CompactionEvent event;
    event.trigger = std::string(trigger);
    event.skipped = true;
    event.warning = std::move(warning);
    // The count, like a compaction that ran (Compact's tokens_before): one
    // column, one basis -- a skipped row used to store the reported
    // occupancy beside successful rows' counts. 0: unknown.
    // Counted whole on both sides of the fold, the anchor left out: the
    // fold drops the anchor, and the two figures must compare.
    event.tokens_before = meter_.CountWhole(request_.Fixed()).value_or(0);
    event.tokens_after = event.tokens_before;
    event.reported_tokens_before = working_.tokens().last_reported_context();
    event.created_at_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
    if (working_.first_persisted_seq().has_value()) {
        event.at_seq = store_.last_appended_seq();
        try {
            // A notice record: boundary -1, never the checkpoint (skipped rows
            // are stored inactive), but scrollback renders it where it happened.
            const auto stamp = store_.SaveCompactionCheckpoint(
                -1, llm::Message{llm::Role::User, {}},
                session::CompactionMeta{0, event.tokens_before, event.tokens_after, event.trigger,
                                        event.warning, true, event.reported_tokens_before});
            // The record's own stamp: the client merges this event with the
            // paged record by (at_seq, created_at), so a clock read of ours
            // that lands a millisecond off renders the notice twice.
            event.at_seq = stamp.at_seq;
            event.created_at_unix_ms = stamp.created_at_unix_ms;
        } catch (const std::exception& error) {
            session_.logger.warn("session {}: failed to record compaction notice: {}",
                                 session_.session_id, error.what());
        }
    }
    if (session_.compaction_sink) {
        try {
            session_.compaction_sink(event);
        } catch (const std::exception& error) {
            session_.logger.warn("session {}: compaction notice dropped: {}",
                                 session_.session_id, error.what());
        }
    }
}

std::optional<std::size_t> CompactionController::CompactNow(std::string_view prompt_override) {
    // The TRIGGER is skipped -- the user asked, so occupancy, auto_compact and
    // the configured strategy are all beside the point. Everything Compact()
    // checks is not: an empty history, a missing compactor and a summarizer that
    // already failed this turn are just as true when the request is manual.
    return Compact("manual", prompt_override);
}

// Resolved at each attempt, not at construction (see below). nullopt-equivalent
// (an empty Compactor) when no summarizer is available.
Compactor CompactionController::ResolveSummarizer() {
    // Resolve the summarizer NOW, not at construction: an injected compactor
    // (tests, direct-API users) wins outright; otherwise the preset's
    // `compaction_strategy` frontmatter names the strategy -- resolved against
    // the registry at each attempt, so a mid-session /agent switch changes the
    // summary format the way it already changes compression_prompt -- and the
    // settings-level strategy is the fallback. See EffectiveCompactor's
    // precedence doc; the unknown-preset-name warn lives there.
    Compactor summarizer = compactor_;
    if (!summarizer) {
        summarizer = config_.EffectiveCompactor(preset_, compaction_strategies_);
        if (summarizer && !preset_.compaction_strategy.empty() && compaction_strategies_ != nullptr) {
            // The preset named a kind nothing registered -- EffectiveCompactor
            // falls through to the settings-level strategy or the built-in,
            // and that deserves an operator-visible signal: a silent fallback
            // here is indistinguishable from the preset's choice actually
            // taking effect. (A registered strategy always has both halves.)
            if (compaction_strategies_->Find(preset_.compaction_strategy) == nullptr) {
                // Warn ONCE per name, not per attempt -- a failing summarizer
                // already has a per-turn cooldown, but the name is a config
                // typo, not a transient condition, so per-attempt repetition
                // is log spam.
                if (FirstFor(compaction_strategy_warned_,
                             preset_.key + "|" + preset_.compaction_strategy)) {
                    session_.logger.warn(
                        "session {}: agent preset '{}' names compaction strategy '{}' which is "
                        "not registered; using the settings-level strategy or the built-in",
                        session_.session_id, preset_.name, preset_.compaction_strategy);
                }
            }
        }
    }
    return summarizer;
}

// Picks where to fold: the strategy's (or the default token-budget) candidate,
// snapped back to a complete tool-call cycle. nullopt means nothing is to be
// compacted this time -- each such exit has already logged and emitted its
// post-compact hook (or elided an oversized tool result in place as the
// no-safe-boundary fallback).
std::optional<std::size_t> CompactionController::ChooseCut(std::string_view trigger) {
    // compaction_replace_percent is expressed to the selector as the
    // keep-recent budget it already understands: (100 - percent)% of the
    // working history's token count stays verbatim. An explicit
    // keep_recent_tokens wins; with neither, the cut is by message count.
    // With no additive counter the history's size is unknown: any budget
    // does, since no message can be counted against it -- the selector then
    // keeps the trailing turn.
    std::int64_t keep_recent_tokens = config_.compaction_keep_recent_tokens;
    if (keep_recent_tokens <= 0 && config_.compaction_replace_percent > 0) {
        const std::int64_t total = request_.HistoryTokens().value_or(0);
        keep_recent_tokens =
            std::max<std::int64_t>(1, total - common::PercentOf(total, config_.compaction_replace_percent));
    }
    const MessageTokenCount count = [this](std::size_t index) { return meter_.MessageTokens(index); };
    // The same strategy ResolveSummarizer picks (the preset's, else the
    // settings-level one): a preset's strategy cuts where it summarizes.
    const CutSelector& selector =
        config_.EffectiveStrategy(preset_, compaction_strategies_).cut_selector;
    // Strategy code is plugin code: a throwing selector or summarizer fails
    // the COMPACTION (flagged by failure_guard, the turn continues
    // uncompacted), not every turn that crosses the trigger.
    std::size_t candidate = 0;
    const auto selector_failed = [&](const std::string& reason) {
        session_.logger.warn("session {}: compaction cut selector threw: {}", session_.session_id,
                             reason);
        if (config_.hooks != nullptr) {
            config_.hooks->EmitAsync(
                hooks::kPostCompact,
                nlohmann::json{{"session_id", session_.session_id},
                              {"project_root", session_.project_root.string()},
                              {"trigger", trigger},
                              {"error", "compaction cut selector threw"}});
        }
    };
    try {
        candidate = selector ? selector(working_.messages(), keep_recent_tokens, count)
                             : ProposeSummarizeCut(working_.messages(), keep_recent_tokens, count);
    } catch (const std::exception& error) {
        selector_failed(error.what());
        return std::nullopt;
    } catch (...) {
        selector_failed("a non-standard exception");
        return std::nullopt;
    }

    // The STRATEGY declining to cut anything is a DIFFERENT situation from
    // "no safe structural cut exists" below, and must not be handled by the
    // same fallback. If compaction_keep_recent_tokens is set at or above the
    // resolved trigger, the cut selector's own token-budget walk covers the
    // whole working set and returns 0 here -- BEFORE the boundary snap even
    // runs, so this has nothing to do with tool-call pairing. Falling
    // through to the boundary-safety branch used to run the elision
    // fallback on every turn (silently truncating a tool result) and log
    // "no safe compaction boundary" for a misconfiguration that has no
    // boundary problem at all.
    // A plugin selector may decline for reasons of its own, so the message
    // names the keep-recent budget only as the likely cause.
    if (candidate == 0) {
        session_.logger.info(
            "session {}: the cut selector proposed no cut in {} messages (with the built-in "
            "selector, compaction_keep_recent_tokens covers the whole working set); nothing to "
            "compact",
            session_.session_id, working_.messages().size());
        if (config_.hooks != nullptr) {
            config_.hooks->EmitAsync(
                hooks::kPostCompact,
                nlohmann::json{{"session_id", session_.session_id},
                              {"project_root", session_.project_root.string()},
                              {"trigger", trigger},
                              {"skipped", "the cut selector proposed no cut; nothing to compact"}});
        }
        return std::nullopt;
    }

    // Snapping backward to a complete tool-call cycle is mandatory: cutting
    // between an assistant ToolUseBlock and its ToolResultBlock orphans the call,
    // which is a hard 400 on both OpenAI and Anthropic rather than a soft
    // degradation. This runs UNCONDITIONALLY regardless of where `candidate`
    // came from -- a strategy's proposed cut is a starting point, never a
    // guarantee, and that invariant is therefore not a contract a strategy
    // author has to remember or can get wrong.
    const std::size_t cut = snap_compaction_boundary(working_.messages(), candidate);
    if (cut == 0 || cut >= working_.messages().size()) {
        // No safe structural cut. Rather than accept unbounded growth, try to
        // shrink the context directly: elide the largest tool result in
        // place (see ElideLargestToolResult) -- this never disturbs message
        // boundaries, so it cannot make the pairing problem worse, and it
        // addresses the actual harm (context SIZE) even though it does not
        // fold any messages together.
        if (working_.MutateInPlace(
                [](std::vector<llm::Message>& messages) { return ElideLargestToolResult(messages); })) {
            elided_instead_ = true;
            // The report described the context before the elision.
            working_.tokens().ForgetLast();
            session_.logger.warn(
                "session {}: no safe compaction boundary in {} messages; elided the largest "
                "tool result instead",
                session_.session_id, working_.messages().size());
            if (config_.hooks != nullptr) {
                config_.hooks->EmitAsync(
                    hooks::kPostCompact,
                    nlohmann::json{{"session_id", session_.session_id},
                                  {"project_root", session_.project_root.string()},
                                  {"trigger", trigger},
                                  {"error", "no safe compaction boundary; elided largest tool result"}});
            }
            return std::nullopt;
        }

        // The genuine last resort: no safe boundary AND nothing left worth
        // eliding (every tool result is already small). Not a no-op worth
        // staying quiet about -- context grows until the provider rejects the
        // request on length, and a 400 from the backend is the only other
        // symptom. Cooled down so this says it once per turn rather than once
        // per tool cycle.
        session_.logger.warn(
            "session {}: cannot compact -- no safe boundary in {} messages; context will keep "
            "growing",
            session_.session_id, working_.messages().size());
        if (config_.hooks != nullptr) {
            config_.hooks->EmitAsync(hooks::kPostCompact,
                                     nlohmann::json{{"session_id", session_.session_id},
                                                    {"project_root", session_.project_root.string()},
                                                    {"trigger", trigger},
                                                    {"error", "no safe compaction boundary"}});
        }
        return std::nullopt;
    }
    return cut;
}

const ContextMeter& CompactionController::SummarizerMeter() const {
    // Alternate by configuration, as the window is chosen below: a
    // compaction_model on the session's own provider entry shares its
    // instance, and its counter is still its own.
    const bool alternate =
        config_.compaction_model.has_value() && config_.compaction_model->provider != nullptr;
    return alternate && summarizer_meter_ ? *summarizer_meter_ : meter_;
}

std::optional<std::int64_t> CompactionController::SummarizerContext(
    const ContextMeter& meter, bool overflowed, std::optional<std::int64_t> limit) const {
    const auto measured = meter.Measure(request_.Fixed(), limit);
    // Anchored, the figure starts from the last report already: the
    // occupancy would add that request's output back (NextRequestInputTokens).
    if (measured.known && measured.calibrated && !overflowed) return measured.tokens;
    std::optional<std::int64_t> counted;
    if (measured.known) counted = measured.tokens;
    if (counted && overflowed) counted = common::PercentOf(*counted, kOverflowCountPercent);
    const std::int64_t reported = working_.tokens().last_occupancy();
    if (counted) return std::max(*counted, reported);
    if (reported > 0) return reported;
    return std::nullopt;
}

std::size_t CompactionController::ElideToFit(const ContextMeter& meter,
                                              std::optional<std::int64_t> window, bool overflowed) {
    if (!window || *window <= 0) return 0;
    const std::int64_t limit = *window - RequestBuilder::CompactionHeadroomTokens(*window);
    std::size_t elided = 0;
    // Refused for its length with nothing to count it by: the last report
    // predates what overflowed, so it cannot say how much must go. The
    // largest result goes; a summarizer that still overflows fails, and the
    // next rescue elides the next one.
    if (overflowed && !meter.RequestTokens(request_.Fixed())) {
        if (working_.MutateInPlace([](std::vector<llm::Message>& messages) {
                return ElideLargestToolResult(messages);
            })) {
            working_.tokens().ForgetLast();
            elided = 1;
        }
        return elided;
    }
    // One count, at the decision's limit (a whole-request counter is asked
    // here); each elision then takes off what the additive counter says it
    // freed, instead of counting the rewritten request again.
    auto tokens = SummarizerContext(meter, overflowed, limit);
    while (tokens && *tokens > limit) {
        const auto before = meter.HistoryTokens();
        const std::string before_by = meter.HistoryCounter();
        if (!working_.MutateInPlace([](std::vector<llm::Message>& messages) {
                return ElideLargestToolResult(messages);
            })) {
            break;
        }
        ++elided;
        // The report described the context before this elision.
        working_.tokens().ForgetLast();
        const auto after = meter.HistoryTokens();
        // Both readings by one counter (one backed off in between makes them
        // two tokenizers' totals, which do not subtract).
        if (before && after && meter.HistoryCounter() == before_by) {
            // The additive counter's measure of what went, taken off a figure
            // that may be a whole-request counter's: a guess of the
            // difference, as the design accepts.
            const std::int64_t freed = std::max<std::int64_t>(*before - *after, 0);
            *tokens -= overflowed ? common::PercentOf(freed, kOverflowCountPercent) : freed;
        } else {
            tokens = SummarizerContext(meter, overflowed, limit);
        }
    }
    return elided;
}

std::optional<std::size_t> CompactionController::Compact(std::string_view trigger,
                                              std::string_view prompt_override) {
    elided_instead_ = false;
    Compactor summarizer = ResolveSummarizer();
    if (!summarizer) return std::nullopt;
    if (working_.messages().size() < 2) return std::nullopt;
    if (compaction_failed_this_turn_) {
        // The summarizer failed earlier this turn: not again. A provider
        // overflow still gets the elision, though -- the request is refused
        // as it stands, and shrinking an oversized tool result may be all it
        // needs. The count says it fits (or the window is unknown) when the
        // provider says otherwise, so the largest result goes regardless.
        if (trigger == "overflow") {
            std::size_t elided =
                ElideToFit(meter_, preset_.context_window_tokens, /*overflowed=*/true);
            if (elided == 0 && working_.MutateInPlace([](std::vector<llm::Message>& messages) {
                    return ElideLargestToolResult(messages);
                })) {
                working_.tokens().ForgetLast();
                elided = 1;
            }
            if (elided > 0) {
                elided_instead_ = true;
                session_.logger.warn(
                    "session {}: compaction already failed this turn; elided {} tool result(s) "
                    "so the refused request can be resent (the transcript keeps the text)",
                    session_.session_id, elided);
            }
        }
        return std::nullopt;
    }

    // Every exit from here on defaults to "failed this turn" -- only the
    // success return at the bottom clears it, replacing what used to be a
    // separate `compaction_failed_this_turn_ = true;` at each of the four
    // failure exits below (easy to forget on a future one).
    struct FailureGuard {
        bool& flag;
        bool succeeded = false;
        ~FailureGuard() {
            if (!succeeded) flag = true;
        }
    } failure_guard{compaction_failed_this_turn_};

    // Keep the tail verbatim; summarize everything older. The candidate cut
    // comes from the configured strategy's cut selector (S4) when one is
    // set, else the summarize token-budget walk from the tail; the boundary
    // snap below is what makes ANY candidate safe.
    //
    // An elision in place of a fold is not a failure: the context shrank, and
    // latching here would also skip the overflow rescue for the rest of the
    // turn, failing it on the provider's length error with more to elide.
    const std::optional<std::size_t> chosen_cut = ChooseCut(trigger);
    if (!chosen_cut) {
        if (elided_instead_) failure_guard.succeeded = true;
        return std::nullopt;
    }
    const std::size_t cut = *chosen_cut;

    // What the backend counted in the last request -- the status bar's basis,
    // reported beside the counts so a reader can line the report up with the
    // bar. Read HERE, before the elision below or the fold forgets it
    // (last_reported_context then reports 0).
    const std::int64_t reported_tokens_before = working_.tokens().last_reported_context();

    // THE SUMMARIZER MUST FIT. It re-sends the whole history, so a context
    // already past the window (one oversized tool result is enough) makes
    // the rescue fail exactly like the request it was meant to rescue, and
    // the session can neither continue nor compact. Elide the largest tool
    // results in place until the request fits with the headroom kept free --
    // in memory only: the persisted transcript keeps the text as it was, and
    // eliding never moves a message, so `cut` stays valid. After a provider
    // overflow the context's size is unknown but known to be too big: the
    // count is taken at kOverflowCountPercent there, since dense output is
    // what undercounts. Counted for whichever model serves the summarizer.
    {
        const bool alternate = config_.compaction_model.has_value() &&
                               config_.compaction_model->provider != nullptr;
        const std::optional<std::int64_t> window =
            alternate ? config_.compaction_model->context_window_tokens
                      : preset_.context_window_tokens;
        const std::size_t elided = ElideToFit(SummarizerMeter(), window, trigger == "overflow");
        if (elided > 0) {
            // A summarizer that fails after this still leaves a smaller
            // context: the overflow rescue resends it (elided_instead()).
            elided_instead_ = true;
            session_.logger.warn(
                "session {}: elided {} tool result(s) so the compaction request fits the "
                "{}-token window (the transcript keeps the text as it was)",
                session_.session_id, elided, *window);
        }
    }

    // The summarizer reads the WHOLE working history; only [0, cut) is
    // replaced by its summary. A summary written knowing the recent messages
    // describes the current state rather than the state at the cut, and the
    // request -- the session's own system/tools/history plus one appended
    // instruction -- is a prefix-cache hit on everything the last request
    // sent. A SPAN, not a copy: the compactor only reads, and nothing mutates
    // working_.messages() while it runs -- compaction is sequential with the turn that
    // triggered it, on this same worker thread.
    const std::span<const llm::Message> to_compact(working_.messages());
    CompactionRequest params;
    params.model_name = preset_.provider.model_name;
    // A non-empty override (/compact <name>) wins for THIS invocation only --
    // auto-compact and bare /compact keep the preset's prompt.
    params.compression_prompt =
        prompt_override.empty() ? preset_.compression_prompt : prompt_override;
    params.custom_prompt = !prompt_override.empty() || preset_.custom_compression_prompt;
    {
        RequestBuilder::SystemAndTools system_and_tools = request_.BuildSystemAndTools();
        params.system = std::move(system_and_tools.system);
        params.tools = std::move(system_and_tools.tools);
    }
    params.parameters = preset_.parameters;
    params.max_tokens = preset_.max_tokens;
    // The summarizer call sticks to the same routing key as the conversation
    // it summarizes -- see CompactionRequest::session_id.
    params.session_id = session_.session_id;
    // The whole context, counted for the model that serves the summarizer,
    // or the last report's occupancy when that is larger (unknown with
    // neither): not the uncached input alone -- with prompt caching that is a
    // small fraction of the context, which is how a 700k context used to log
    // as a few thousand tokens.
    params.context_tokens = SummarizerContext(SummarizerMeter(), /*overflowed=*/false);
    // The session's logger, not DefaultLogger: compaction lines belong beside
    // this loop's own compaction diagnostics, session id and all.
    params.logger = &session_.logger;
    params.session_label = session_.session_id;
    params.is_cancelled = is_cancelled_;
    // The strategy's own plugin's state for this preset, as a tool or a
    // context contributor gets its plugin's.
    if (compaction_strategies_ != nullptr) {
        const std::string strategy = config_.EffectiveStrategyName(preset_, compaction_strategies_);
        if (const std::string* owner = compaction_strategies_->OwnerOf(strategy)) {
            params.preset_state = config::PresetStateOf(preset_.plugin_states, *owner);
        }
    }
    // Billed whatever becomes of the summary. model_name and billed_by are
    // final below (compaction.compaction_model's when one serves), so the hook
    // reads them at call time.
    RequestProvider billed_by = RequestProviderOf(preset_);
    if (config_.on_billed_call) {
        params.on_usage = [this, &params, &billed_by](const llm::Usage& usage) {
            config_.on_billed_call(BilledCall{std::string(params.model_name), usage,
                                              !llm::ReportedUsage(usage), "compaction",
                                              billed_by});
        };
    }

    // compaction.compaction_model, when configured: the summarizer ALONE runs on
    // the alternate provider -- its model name, parameters and cap; the
    // session's own model still answers every turn. A POINTER, not a
    // reference: re-seating a reference is impossible, and an assignment
    // through one would run the compaction model's provider's copy-assignment
    // against the session's own provider -- corrupting it for every later
    // turn -- rather than switching which provider the summarizer call uses. Named summarizer_provider to stay
    // distinct from the summarizer std::function above.
    llm::LlmProvider* summarizer_provider = &provider_.get();
    if (config_.compaction_model.has_value() && config_.compaction_model->provider != nullptr) {
        summarizer_provider = config_.compaction_model->provider.get();
        params.model_name = config_.compaction_model->model_name;
        billed_by = config_.compaction_model->billed_provider;
        params.parameters = config_.compaction_model->parameters;
        params.max_tokens = config_.compaction_model->max_tokens;
    }
    // The summarizer request carries the whole history too, so the same
    // input + max_tokens <= window rule applies -- against the window of
    // whichever model serves it.
    // Alternate by configuration, as the elision above decides it, not by
    // instance: a compaction_model on the session's own provider entry shares
    // its instance, and its window is still its own.
    {
        const bool alternate = config_.compaction_model.has_value() &&
                               config_.compaction_model->provider != nullptr;
        const std::optional<std::int64_t> window =
            alternate ? config_.compaction_model->context_window_tokens
                      : preset_.context_window_tokens;
        // After an overflow, on the same scaled basis the elision measured
        // at: the count fell short of the context that overflowed. An
        // unknown size clamps nothing, like an unknown window.
        if (const auto input_tokens = SummarizerContext(SummarizerMeter(), trigger == "overflow")) {
            params.max_tokens = FitOutputCap(params.max_tokens, window, *input_tokens);
        }
    }

    // core.pre_compact: observe-only, fired once per compaction attempt, after
    // the boundary is known to be safe and before the summarizer call. Both the
    // auto trigger and /compact land here; `trigger` is filterable, since the
    // two are different events to an audit sink even when the mechanics match.
    if (config_.hooks != nullptr) {
        config_.hooks->EmitAsync(hooks::kPreCompact,
                                 nlohmann::json{{"session_id", session_.session_id},
                                                {"project_root", session_.project_root.string()},
                                                {"trigger", trigger},
                                                {"history_messages", working_.messages().size()},
                                                {"occupancy_tokens", working_.tokens().last_occupancy()}});
    }

    std::optional<CompactionResult> result;
    try {
        result = summarizer(to_compact, *summarizer_provider, params);
    } catch (const std::exception& error) {
        session_.logger.warn("session {}: compaction summarizer threw: {}", session_.session_id,
                             error.what());
    } catch (...) {
        // A plugin summarizer is plugin code: any throw fails the compaction,
        // never the turn.
        session_.logger.warn("session {}: compaction summarizer threw a non-standard exception",
                             session_.session_id);
    }
    if (!result) {
        // No compaction this cycle; do not retry on every tool cycle of this turn.
        if (config_.hooks != nullptr) {
            config_.hooks->EmitAsync(hooks::kPostCompact,
                                     nlohmann::json{{"session_id", session_.session_id},
                                                    {"project_root", session_.project_root.string()},
                                                    {"trigger", trigger},
                                                    {"error", "summarization produced no result"}});
        }
        return std::nullopt;
    }

    // Persist the VIEW checkpoint so a resume reconstructs [summary + tail]
    // instead of re-summarizing the full uncompacted transcript -- which for a
    // transcript well beyond the model window could not even fit its own
    // summarization request. The checkpoint is a cache of derived state, never
    // part of the transcript: `messages` is untouched, and a failed write is an
    // optimization miss (log and continue), because the fold below is correct
    // with or without it.
    //
    // boundary_seq arithmetic rests on one invariant: the persisted messages
    // in working_.messages() are always a contiguous suffix of the stored transcript
    // (appends continue at MAX(seq)+1; compaction only folds from the head).
    // Persisted messages folded away = `cut` minus the synthetic head, so the
    // new first persisted seq is the boundary, +1.
    // The history's share of the context before and after, for GUARD 3 below
    // -- additive counts on both sides, so the comparison is like for like,
    // with the fixed part (system prompt, tools) taken out: it is the same on
    // both sides and would make any fold look ineffective at small sizes.
    // Unknown with no additive counter, and the guard is skipped.
    const std::optional<std::int64_t> history_tokens_before = request_.HistoryTokens();
    const std::optional<std::int64_t> fixed_tokens = request_.FixedContextTokens();

    CompactionEvent event;
    event.trigger = std::string(trigger);
    event.folded_messages = static_cast<std::int64_t>(cut);
    // Before and after on ONE basis -- the token counter's figure for the
    // context as the fold sees it (0: unknown). The backend-reported
    // occupancy is the previous response's, so it lags the tool results
    // appended since (a fold could show as "10.7k -> 10.3k" while the history
    // actually halved), and the after-figure can only be counted. Not the
    // compactor's number either: a plugin compactor may report anything.
    // Counted whole, the anchor left out, like the after-figure.
    event.tokens_before = meter_.CountWhole(request_.Fixed()).value_or(0);
    // Beside the estimate, not instead of it (read before any elision).
    event.reported_tokens_before = reported_tokens_before;
    event.summary_text = llm::TextOf(result->summary_message.content);
    event.created_at_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();

    // The summary is now the head WHATEVER the persisted bookkeeping did:
    // a loop constructed without a first-persisted seq (the direct-API case;
    // every Session seeding path sets one) still folds the summary into
    // working_.messages()[0], and leaving working_.head_is_summary() false would make every later
    // seq mapping -- and CheckpointBoundary() -- mis-count the synthetic head.
    std::optional<std::int64_t> boundary_seq;
    if (working_.first_persisted_seq().has_value()) {
        const std::int64_t persisted_removed =
            static_cast<std::int64_t>(cut) - (working_.head_is_summary() ? 1 : 0);
        boundary_seq = *working_.first_persisted_seq() + persisted_removed - 1;
    }

    // Rebuilt with moves, not copies: the kept tail is shifted once (moving
    // strings, which is pointer swaps) rather than duplicated, and the
    // summary moved in -- the checkpoint below reads it back from the head,
    // which DropStaleThinking leaves alone. The summary message lands at the
    // head, replacing everything the cut removed. What can throw (the
    // allocations) runs before anything moves, and the bookkeeping is
    // updated only after: a throw here leaves no claim of a fold.
    working_.MutateInPlace([&](std::vector<llm::Message>& messages) {
        std::vector<llm::Message> rebuilt;
        rebuilt.reserve(messages.size() - cut + 1);
        rebuilt.push_back(std::move(result->summary_message));
        std::move(messages.begin() + static_cast<long>(cut), messages.end(),
                  std::back_inserter(rebuilt));
        messages.swap(rebuilt);
    });
    if (boundary_seq.has_value()) working_.first_persisted_seq() = *boundary_seq + 1;
    working_.head_is_summary() = true;

    // The kept tail's THINKING goes, on backends that bind it to its prefix
    // (working set only; the transcript keeps it). Its blocks were produced
    // against the full, pre-fold prefix, and newer Claude models reject a
    // replay after that prefix changed ("preserved thinking" -- keep-tail
    // compaction is the documented breaking shape). Text and tool calls stay.
    // Chat-completions backends never replay thinking, so nothing changes.
    DropStaleThinking(1, working_.messages().size());

    // FORGET the report: it described the pre-fold context, so the next
    // MaybeCompact (the same turn's next tool cycle, or the next turn before
    // any response reported usage) would fire on a number that no longer
    // exists -- a manual /compact was once guaranteed a spurious second
    // summarization this way, and an auto one could chain. The counter's
    // figure stands in until the next report; the cumulative totals stay.
    event.tokens_after = meter_.CountWhole(request_.Fixed()).value_or(0);
    working_.tokens().ForgetLast();

    // GUARD 3: a fold that barely shrank the history (the summary is about as
    // large as what it replaced, or the kept tail is most of the history).
    // Not refused -- the summary is already in -- but said out loud.
    const std::optional<std::int64_t> history_tokens_after = request_.HistoryTokens();
    if (history_tokens_before && history_tokens_after && fixed_tokens &&
        *history_tokens_before > 0 &&
        *history_tokens_after >=
            common::PercentOf(*history_tokens_before, kCompactionFreedLittlePercent)) {
        event.warning = "compaction freed little: the history went from ~" +
                        std::to_string(*history_tokens_before) + " to ~" +
                        std::to_string(*history_tokens_after) +
                        " tokens (plus ~" + std::to_string(*fixed_tokens) +
                        " tokens of system prompt and tools)";
        session_.logger.warn("session {}: {}", session_.session_id, event.warning);
    }

    // Persist the record (the checkpoint resume seeds from, and the row
    // scrollback renders) only now that the after-size is known.
    if (boundary_seq.has_value()) {
        event.boundary_seq = *boundary_seq;
        event.at_seq = store_.last_appended_seq();
        try {
            const auto stamp = store_.SaveCompactionCheckpoint(
                *boundary_seq, working_.messages().front(),
                session::CompactionMeta{event.folded_messages, event.tokens_before,
                                        event.tokens_after, event.trigger, event.warning,
                                        false, event.reported_tokens_before});
            // The record's own stamp (see EmitCompactionNotice): the fold above
            // can take milliseconds, so our earlier clock read and the store's
            // differ, and the client would render the summary twice.
            event.at_seq = stamp.at_seq;
            event.created_at_unix_ms = stamp.created_at_unix_ms;
        } catch (const std::exception& error) {
            // Resume falls back to the full-transcript load: today's behavior,
            // degraded only in cost, never in correctness.
            session_.logger.warn("session {}: failed to save compaction checkpoint: {}",
                                 session_.session_id, error.what());
        }
    }

    // "context was" rather than "compacted N tokens", because that is what the
    // number is: the size of the whole context that tripped the trigger, not
    // the size of the prefix replaced.
    session_.logger.info(
        "session {}: context was ~{} tokens, now ~{}; compacted the oldest {} of {} messages "
        "into one summary",
        session_.session_id, event.tokens_before, event.tokens_after, cut,
        working_.messages().size() + cut - 1);

    if (session_.compaction_sink) {
        try {
            session_.compaction_sink(event);
        } catch (const std::exception& error) {
            session_.logger.warn("session {}: compaction event dropped: {}", session_.session_id,
                                 error.what());
        }
    }

    if (config_.hooks != nullptr) {
        config_.hooks->EmitAsync(hooks::kPostCompact,
                                 nlohmann::json{{"session_id", session_.session_id},
                                                {"project_root", session_.project_root.string()},
                                                {"trigger", trigger},
                                                {"folded_messages", cut},
                                                {"context_tokens_before", event.tokens_before},
                                                {"context_tokens_after", event.tokens_after},
                                                {"reported_tokens_before",
                                                 event.reported_tokens_before}});
    }

    // NO COOLDOWN ON SUCCESS, deliberately. Repeated compaction inside one turn
    // looks unbounded but is not: each pass replaces at least one message (the
    // cut is >= 1) and the report is forgotten for the smaller count, and `working_.messages().size()
    // < 2` is the floor. Across turns, compacting
    // again once new messages have pushed occupancy back over the trigger is the
    // intended behaviour, not a runaway.

    // The VIEW produced here is checkpointed above; the transcript is not
    // touched. The store keeps the full uncompacted record, so scrollback is
    // unaffected no matter how many times this runs.
    failure_guard.succeeded = true;
    folds_.fetch_add(1, std::memory_order_release);
    return cut;
}

}  // namespace minimal::agent
