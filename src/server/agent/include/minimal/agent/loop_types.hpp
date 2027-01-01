#pragma once

// The value types the agent loop and its components share: configuration
// (LoopConfig), the callbacks Session wires in (SessionContext), the events the
// loop emits, and a turn's result / resume seed. Split out of agent_loop.hpp so
// the loop's internal components can use them without including the loop.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/context_compactor.hpp"
#include "minimal/agent/injection_queue.hpp"
#include "minimal/agent/retry_policy.hpp"
#include "minimal/agent/session_channels.hpp"
#include "minimal/agent/session_observer.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/chat.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/llm/stream_event.hpp"
#include "minimal/llm/token_accounting.hpp"
#include "minimal/llm/token_counter.hpp"
#include "minimal/session/history_store.hpp"
#include "minimal/session/history_window.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_pool.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/common/units.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/config/policy.hpp"

namespace minimal::agent {

class TurnGateRegistry;
class StreamGuardRegistry;
class RoundGateRegistry;
class RoundGuardRegistry;

// True on a thread while it runs a tool's execute(): a permission check
// marshalled onto the session worker from there would deadlock (the worker
// is waiting for this very tool), so Session::CheckPermission refuses it.
// Per thread: a thread the tool starts is not covered (see
// permission_gate_service.hpp).
inline thread_local bool g_in_tool_execution = false;

// The provider a request built from `preset` goes to, as observers and round
// gates are told it.
inline RequestProvider RequestProviderOf(const AgentPreset& preset) {
    return RequestProvider{preset.model_ref.provider, preset.provider.base_url,
                           preset.model_listing};
}

struct LoopConfig {
    bool auto_compact = true;
    // When to compact. Never (the default) means compaction only ever runs on
    // explicit /compact. Window-relative strategies resolve against the active
    // preset's context_window_tokens at trigger time -- see compaction_trigger.
    config::CompactionTriggerSettings compaction_trigger{};
    std::int64_t compaction_keep_recent_tokens = 0;
    // settings.json compaction.compaction_replace_percent. When keep_recent is 0,
    // Compact() turns this into a keep-recent token budget of
    // (100 - percent)% of the working history's estimate, so the cut is by
    // token weight rather than message count. 0 (the default for hand-built
    // configs) cuts by message count instead: history.size()/2.
    int compaction_replace_percent = 0;
    // The reply a stray call to any registered compaction strategy's request
    // tool gets outside a compaction (CompactionStrategyRegistry::
    // StrayCallReplies). Registry-wide, not the session's own strategy's: a
    // session that switched strategy at /reload may still see a call to the
    // tool it offered before. main.cpp fills it; empty for hand-built configs.
    std::map<std::string, std::string> strategy_tool_replies{};
    // Per session (SessionParams::withheld_tools): declared tool names this
    // session is never offered (OfferedToolDefinitions) and may not run
    // (ToolRound refuses the call), whatever its preset lists.
    std::vector<std::string> withheld_tools{};
    // settings.json provider_retry; main.cpp copies it in.
    int max_retries = config::kDefaultProviderMaxRetries;
    int max_turns = 0;  // 0 = unbounded; child sessions bound their own life

    // Parallel tool dispatch width (ARCHITECTURE.md "Tool dispatch"): how many
    // tool calls of one round may execute concurrently. 1 is exactly the
    // sequential behavior -- the ToolPool degenerates to inline execution and
    // starts no threads. Sourced from settings.json's
    // tools.max_parallel_tool_calls.
    int max_parallel_tool_calls = config::kDefaultMaxParallelToolCalls;

    // The global tool-input ceiling (settings.json tools.max_input_bytes).
    // Checked at the gate, before Prepare: no hook payload, no permission
    // request, no execution -- one error result the model adapts to.
    std::int64_t max_tool_input_bytes = config::kDefaultMaxToolInputBytes;

    // The global tool-RESULT ceiling (settings.json tools.max_result_bytes).
    // Mirrors max_tool_input_bytes on the output side: a core tool like bash
    // caps its own output, but that cap lives in the plugin, not the harness
    // -- an MCP tool or a third-party plugin tool has no ceiling at all
    // short of this one. Checked once, right after Execute() returns, so it
    // applies uniformly to every tool regardless of who wrote it. 0 disables.
    std::int64_t max_tool_result_bytes = config::kDefaultMaxToolResultBytes;
    // tools.max_result_window_percent: the same ceiling as a share of the
    // context window (RequestBuilder::ToolResultByteCap takes the smaller).
    std::int64_t max_tool_result_window_percent = config::kDefaultMaxToolResultWindowPercent;

    // Ceiling on a result's display payload (settings.json
    // tools.max_display_bytes). Over it the payload is dropped whole. 0 disables.
    std::int64_t max_tool_display_bytes = config::kDefaultMaxToolDisplayBytes;

    // settings.json tools.auto_detach_s and tools.max_runtime_s, handed to
    // every tool call on its context (ToolContext::auto_detach,
    // ToolContext::max_runtime); the tools that run processes apply them.
    std::chrono::milliseconds tool_auto_detach = config::kDefaultToolAutoDetach;
    std::chrono::milliseconds tool_max_runtime = config::kDefaultToolMaxRuntime;

    // Exponential-with-EQUAL-jitter backoff between retries: half the ceiling
    // is a fixed floor, the other half random. Full jitter can legally draw
    // zero, which leaves a real 429 unbackoffed and makes the wait
    // unassertable. Zero base delay disables the wait, which is what the tests
    // that assert on attempt COUNTS want -- they would otherwise pay the delay
    // for nothing.
    std::chrono::milliseconds retry_base_delay = config::kDefaultProviderRetryBaseDelay;
    std::chrono::milliseconds retry_max_delay = config::kDefaultProviderRetryMaxDelay;

    // The process-wide hook dispatcher (track O). Borrowed; null in tests that
    // do not exercise hooks -- both compaction emissions are observe-only
    // EmitAsync calls and become no-ops. Owned by main, shared by every
    // session, read-only after Configure.
    const hooks::HookDispatcher* hooks = nullptr;

    // Plugin prompt vetoes (turn_gate.hpp). Borrowed, process-wide, wired by
    // the SessionRegistry funnel exactly like `hooks`; null = no gates.
    const TurnGateRegistry* turn_gates = nullptr;
    // Plugin stream guards (stream_guard.hpp), wired like `turn_gates`; null =
    // none.
    const StreamGuardRegistry* stream_guards = nullptr;
    // Plugin round gates (round_gate.hpp), asked before every provider
    // request; wired like `turn_gates`; null = none.
    const RoundGateRegistry* round_gates = nullptr;
    // Plugin round guards (round_guard.hpp), wired the same way; null = none.
    const RoundGuardRegistry* round_guards = nullptr;

    // S4: the settings-level compaction strategy, by NAME
    // (compaction.compaction_strategy): resolved against the strategy
    // registry at each use (EffectiveStrategy), so /config can change it.
    // SessionRegistry copies the current name into each new session, and a
    // running session takes a changed one at its /reload only -- the
    // strategy's request tools are part of every request, and swapping them
    // mid-session would re-send the whole context uncached. Empty, or a name
    // nothing registered (typo, the providing plugin disabled -- the sanity
    // check warns; /config refuses it), means the built-in behavior: the
    // summarize cut (token budget, or history.size()/2 with no budget) and
    // compact_messages. Neither half ever bypasses snap_compaction_boundary,
    // which AgentLoop::Compact() applies unconditionally.
    std::string compaction_strategy{};

    // compaction.compaction_model: an alternate <provider>/<model> for the
    // SUMMARIZER call only -- never the session's own turns. Resolved once by
    // SessionRegistry at startup (settings.compaction.compaction_model against
    // providers.json + the shared provider cache) and copied into loop_config_ whole, so
    // every session compacts on the cheap model without per-turn lookups.
    // Unset = compact on the session's own provider, model and settings.
    struct CompactionModel {
        std::shared_ptr<llm::LlmProvider> provider;
        std::string model_name;
        nlohmann::json parameters = nlohmann::json::object();
        std::optional<int> max_tokens = std::nullopt;
        // Clamps max_tokens so the summarizer request fits the window.
        std::optional<std::int64_t> context_window_tokens = std::nullopt;
        // Who serves the summarizer call, for its BilledCall.
        RequestProvider billed_provider = {};
        // What its token counter is asked about (ContextMeter): its window
        // and tokenizer are its own, so the summarizer's fit is counted for
        // it, not for the session's model.
        std::string backend = {};
        llm::ProviderConfig connection = {};
        std::optional<std::string> token_counter = std::nullopt;
    };
    std::optional<CompactionModel> compaction_model{};

    // The token counters (token_counter.hpp) and settings.json
    // tokens.counter, the counter for a model that names none ("" none).
    // Borrowed, process-wide; null = no counters, the context is known only
    // from what the backend reports (ContextMeter).
    const llm::TokenCounterRegistry* token_counters = nullptr;
    std::string token_counter = "estimate";

    // Per-provider-round usage signal, fired the moment each response lands
    // (NOT at turn end) -- the seam a cost tracker uses to keep a RUNNING
    // total visible while the turn is still working, subagent runs included.
    // Session wires this to SessionObserverRegistry::NotifyProviderRound; null
    // in tests that construct a bare AgentLoop. Fired for estimated rounds
    // too, flagged -- a consumer must record the round's existence without
    // pricing its tokens (RoundUsage::usage_estimated). Runs on the session
    // worker thread inside the turn; the callback must not block (the same
    // fire-and-forget dispatch contract every observer notification has).
    std::function<void(RoundUsage)> on_provider_round{};
    // A billed provider call outside the turn rounds -- the compaction
    // summarizer, auto or /compact (BilledCall). Same contract as above;
    // may run between turns.
    std::function<void(BilledCall)> on_billed_call{};

    // The producer-resolved summarizer. The settings-level strategy is the
    // `compaction_strategy` name above; an AGENT PRESET may override the
    // format per agent by declaring `compaction_strategy:` frontmatter --
    // AgentPreset carries that NAME too (config code cannot see the strategy
    // registry). Both resolve against the registry, which the LoopConfig
    // holds no reference to, so it is passed in per call.
    //
    // Precedence, first hit wins:
    //   1. the test/direct-API injection seam (AgentLoop's `compactor` ctor
    //      argument -- AgentLoop consults it BEFORE this, see Compact());
    //   2. preset.compaction_strategy naming a REGISTERED kind -- an unknown
    //      name (typo, or the providing plugin is disabled) warns once (in
    //      Compact(), which owns the per-loop once-flag) and
    //      falls through: a typo'd agent file must not brick compaction for
    //      every session running it;
    //   3. the settings-level name, when registered;
    //   4. compact_messages, the built-in free-text compactor -- the
    //      historical final fallback.
    //
    // Centralized here so the consumers (the compaction controller, the
    // request builder declaring the strategy's tools, /reload) agree. A null
    // registry (tests that never built one) skips steps 2 and 3.
    Compactor EffectiveCompactor(const AgentPreset& preset,
                                 const CompactionStrategyRegistry* strategies) const {
        const CompactionStrategy& strategy = EffectiveStrategy(preset, strategies);
        return strategy.summarize ? strategy.summarize : Compactor(compact_messages);
    }

    // The name steps 2-3 above pick; "" for the built-in. A copy: both
    // names it reads are replaced at /reload and /agent.
    std::string EffectiveStrategyName(const AgentPreset& preset,
                                      const CompactionStrategyRegistry* strategies) const {
        if (strategies == nullptr) return {};
        if (!preset.compaction_strategy.empty() &&
            strategies->Find(preset.compaction_strategy) != nullptr) {
            return preset.compaction_strategy;
        }
        if (strategies->Find(compaction_strategy) != nullptr) return compaction_strategy;
        return {};
    }

    // The strategy steps 2-3 above pick, WHOLE: the cut, the summary and the
    // request tools all come from the same one, so a preset's strategy cuts
    // where it summarizes, and a session declares only its own strategy's
    // tools. A registered strategy always has both halves (Register refuses
    // less); the built-in is empty, which means the summarize cut, the
    // built-in compactor and no request tools.
    const CompactionStrategy& EffectiveStrategy(const AgentPreset& preset,
                                                const CompactionStrategyRegistry* strategies) const {
        static const CompactionStrategy kBuiltIn{};
        const std::string name = EffectiveStrategyName(preset, strategies);
        return name.empty() ? kBuiltIn : *strategies->Find(name);
    }
};

// Brackets one tool invocation, surfaced to the client as ToolExecutionEvent.
// Distinct from a permission request, which BLOCKS and needs an answer: this is
// a non-gated status push, so a client can show "Running bash..." for a call
// that was never gated at all.
//
// Carries no summary line. Producing one means asking the tool to Disclose(),
// which for bash resolves argv[0] against the session PATH -- worth paying when
// a human is about to be asked a question, not on every call of an
// already-allowed tool. Rendering from tool_name + input is the client's job.
struct ToolLifecycleEvent {
    std::string tool_use_id;
    std::string tool_name;
    nlohmann::json input;
    bool started = false;
    bool is_error = false;  // meaningful only when started == false
    std::string summary;    // Tool::Summary; empty = client summarizes the input
    std::int64_t started_at_unix_ms = 0;
    // Tool::backgroundable, on the STARTED event: alt+b can move this call
    // to the background.
    bool backgroundable = false;
    // Wall time the call took, set on the FINISH event only. SessionObserver's
    // ToolInvocation carries a duration and this is the only place that knows
    // it; the wire event derives its own from the start timestamp.
    std::chrono::milliseconds duration{0};
    // Set for a /-command's own reported work (commands::RunReporter), never
    // for a tool call; see ToolExecutionEvent.command_request_id.
    std::string command_request_id;
};

// One successful compaction, surfaced to the client as a CompactionEvent and
// persisted beside the checkpoint so scrollback can render it after resume.
// boundary_seq is the last transcript seq the summary replaced (-1 when the
// loop has no persisted mapping -- direct-API loops). tokens_before/after are
// the token counter's whole-context figures (one basis, so they compare; 0
// when no counter can count);
// reported_tokens_before is the backend's own count of the last request's
// context (llm::request_context_tokens), the status bar's basis, 0 when it
// reported none.
struct CompactionEvent {
    std::int64_t at_seq = -1;  // the last persisted seq when it ran
    std::int64_t boundary_seq = -1;
    std::int64_t folded_messages = 0;
    std::int64_t tokens_before = 0;
    std::int64_t tokens_after = 0;
    std::int64_t reported_tokens_before = 0;
    std::string summary_text;
    std::string trigger;  // "auto" | "manual"
    std::int64_t created_at_unix_ms = 0;
    // A guard's message: why a compaction was skipped (skipped = true: nothing
    // was folded, no summary) or why a completed one looks ineffective.
    std::string warning;
    bool skipped = false;
};

// A failed provider request about to be retried, announced before the wait
// (SessionContext::retry_sink): the client learns why the turn is stalled,
// and that whatever the failed attempt streamed is superseded by the next.
struct ProviderRetry {
    llm::LlmErrorCategory category = llm::LlmErrorCategory::Transport;
    std::string message;
    std::optional<int> http_status;
    int attempt = 0;  // 1-based: this is retry `attempt` of `max_retries`
    int max_retries = 0;
    std::chrono::milliseconds delay{0};
};

// A turn moving to a fallback model (SessionContext::fallback_sink),
// announced before the fallback's first request: why the turn's model failed,
// and that whatever its last attempt streamed is superseded.
struct ProviderFallback {
    // The failure that ended the model the turn was on.
    llm::LlmErrorCategory category = llm::LlmErrorCategory::Transport;
    std::string message;
    std::optional<int> http_status;
    // "<provider>/<model>": the model that failed, the one taking the turn,
    // and the session's own model, which the next turn tries again.
    std::string from_model;
    std::string to_model;
    std::string session_model;
    int index = 0;  // 1-based: fallback `index` of `count`
    int count = 0;
};

// A fallback model, resolved against the preset the turn runs under
// (SessionContext::resolve_fallback): that preset with the model applied, and
// the shared instance serving it. The loop holds `provider` until the turn
// ends.
struct FallbackTarget {
    AgentPreset preset;
    std::shared_ptr<llm::LlmProvider> provider;
};

// Session-scoped, as distinct from the preset (which is switchable via /agent)
// and the config (which is tuning). project_root in particular is per-session,
// not server-global: it is the boundary for path confinement, @-mentions, and
// bash's initial cwd.
struct SessionContext {
    explicit SessionContext(common::Logger& logger) : logger(logger) {}

    std::string session_id;
    std::filesystem::path project_root;
    // The run this session belongs to, for round gates (round_gate.hpp): its
    // launcher ("" when nothing launched it), the top of its unit ("" =
    // itself) and its depth under it, and the run's plugin options
    // (CreateSessionRequest.plugin_options, plugin name -> object; a child
    // session inherits its launcher's).
    std::string launched_by_session_id;
    std::string root_session_id;
    int depth = 0;
    nlohmann::json run_options = nlohmann::json::object();

    // Incremental tool output. Separate from StreamEventSink because tool output
    // is not part of the LLM stream -- it reaches the client as its own
    // ToolOutputDeltaEvent. Left unset until the RPC layer wires it.
    std::function<void(std::string_view tool_use_id, std::string_view chunk)> tool_output_sink;

    // Start/finish brackets for each tool call. Optional: unset in tests that
    // only care about the transcript.
    std::function<void(const ToolLifecycleEvent&)> tool_lifecycle_sink;

    // Fired once per successful compaction, on the worker, after the fold.
    // Optional: unset in tests that only care about the working set.
    std::function<void(const CompactionEvent&)> compaction_sink;

    // Fired before each provider retry's backoff wait. Optional: unset in
    // tests that only count attempts.
    std::function<void(const ProviderRetry&)> retry_sink;

    // PER-TURN MODEL FALLBACK (AgentLoop::StreamWithFallback). The settings
    // list, read when a turn falls back -- so a live edit reaches a running
    // session -- and used only when the turn's preset names none of its own
    // (AgentPreset::fallback_models). Null: no settings list.
    std::function<std::vector<common::ModelRef>()> fallback_models;
    // Resolves one entry against `base`, the preset the turn runs under, so
    // a borrowed --agent keeps its prompt and policies. Throws
    // std::exception naming why it cannot serve (unknown model, no plugin
    // for its backend); the loop skips it. Null: no fallback at all.
    std::function<FallbackTarget(const AgentPreset& base, const common::ModelRef& model)>
        resolve_fallback;
    // Fired before the fallback's first request. Optional.
    std::function<void(const ProviderFallback&)> fallback_sink;

    // Handed to every ToolContext this session builds. Session-scoped rather than
    // a free function so a later per-session sink (session-id prefix) is an
    // implementation detail of the wiring, not of the tools.
    common::Logger& logger;

    // The real-time steering gate, applied at flush time to every USER-TEXT
    // injection (a mid-turn UserChatTurn routed here by Session). Runs on the
    // worker -- the flush is worker-only -- which is where the
    // core.user_prompt_submit subprocess budget is allowed to land, matching
    // the turn-pop veto seam; the turn gates are asked too (turn_gate.hpp). Returning false DROPS the message (it is never
    // persisted; the gate itself surfaces the reason on the wire). Null means
    // ungated: plain test loops that never wired hooks.
    std::function<bool(const llm::Message&)> steer_gate;

    // The session's cross-thread staging queue for out-of-band messages
    // (non-blocking subagent completions, background task results). Shared
    // because the producers are foreign threads whose handles must stay safe
    // past this loop's death: the queue lives in the session's shared channels
    // block, and Push refuses after Terminate closes it or while it is full.
    // Null in plain tests that never inject -- the loop then creates a private
    // one, which is behaviorally identical for a loop nothing else talks to.
    std::shared_ptr<InjectionQueue> injections;

    // --- Deferred-completion wiring, copied into every ToolContext -----------
    //
    // All three are lifetime-safe (the sinks are backed by the session's
    // shared channels block; session_lifetime by a token only the Session
    // owns, released at Terminate), which is the whole point: a tool
    // capturing them beyond its own
    // invocation -- background bash's watcher thread -- degrades cleanly after
    // the session dies instead of dangling. See tools/tool.hpp for the
    // contract each one carries.

    // Stages a message for injection at a turn boundary; false = refused:
    // the session is terminating or the queue is full.
    std::function<bool(llm::Message)> injection_sink;
    // Expires with the session; a watcher polls it and self-terminates.
    std::weak_ptr<const void> session_lifetime;
    // BackgroundTaskEvent lifecycle, mapped onto a wire event by the session.
    std::function<void(const tools::BackgroundTaskEvent&)> task_event_sink;
    // Takes a staged <task-result> back out of the injection queue by its
    // tool_use_id (ToolContext::claim_task_result); backed by the same
    // channels block as injection_sink. Null where injection_sink is.
    std::function<std::optional<std::string>(const std::string&)> claim_task_result;
    // The session's background tasks still running (ToolContext::
    // running_tasks); backed by the same channels block. Null where
    // task_event_sink is.
    std::function<std::vector<tools::RunningBackgroundTask>()> running_tasks;
    // The tasks started since the log was last cleared, with whether each
    // ended (SessionChannels::StartedTasks), and the clear: which tasks a turn
    // started, for the wait before its last round. Null where running_tasks
    // is.
    std::function<std::vector<StartedTask>()> started_tasks;
    std::function<void()> clear_started_tasks;

    // The plugin prompt (ToolContext::prompt_user), forwarded from the
    // session's PromptBroker wiring. Null when the session has no prompt
    // broker (see SessionParams::prompt_broker) -- a prompting tool then
    // reports "unavailable" instead of parking a worker nobody can answer.
    // Unlike the handles above this BLOCKS for a human, so it must only run
    // where tool execution already allows blocking.
    std::function<tools::PromptResult(const tools::PromptRequest&)> prompt_user;

    // The session's tool-facing history window (see ToolContext::history). Owned
    // by the Session, which outlives this loop; null when the session's store is
    // not SQLite-backed (test fakes), which makes ctx.history null -- the
    // natural "unavailable" case, not an error path.
    const session::HistoryWindow* history = nullptr;
};

// Why a turn failed. `transient`: a provider error the loop retries
// (transport, rate limit, server error) that outlasted its retries -- the
// same request may succeed later. Anything else (a refused request, an
// unusable response, an internal fault) is not: resending fails the same way.
struct TurnError {
    std::string message;
    bool transient = false;
};

struct TurnResult {
    llm::StopReason stop_reason = llm::StopReason::Unknown;
    // Final assistant text. A subagent's whole result is this string, handed
    // back to the parent as its ToolResultBlock.
    std::string final_text;
    llm::Usage last_usage;
    int provider_calls = 0;
    bool hit_max_turns = false;
    // Every tool this turn invoked, in call order, duplicates included -- it is
    // a record of what happened, not a set. Feeds TurnSummary::tool_names_invoked,
    // which ARCHITECTURE.md has always specified and which was shipped
    // permanently empty because nothing populated it.
    std::vector<std::string> tool_names_invoked;
    // The model id this turn's provider calls were made with -- the request's
    // model (a fallback's once one took over: usage_by_model has each), not
    // the backend-reported one, so a per-model cost rate resolves
    // against the same name the user's config keys it under. Set as soon as the
    // first request is built, so a turn that failed or was cancelled before any
    // response still reports what it would have billed.
    std::string model;
    // The provider `model` was served by (TurnSummary::provider), set with it.
    RequestProvider provider;
    // turn_usage by the model that served it (TurnSummary::usage_by_model),
    // in first-answer order; one entry unless a fallback took over.
    std::vector<ModelUsage> usage_by_model;
    // "<provider>/<model>" of the fallback that took over the turn; empty
    // when the session's own model served it (wire:
    // TurnCompletedEvent.fallback_model).
    std::string fallback_model;
    // True when last_usage is the token counter's figure for the request
    // rather than a backend-reported count (the zero-usage proxy gap). The wire mirrors it
    // on TurnCompletedEvent and TurnSummary carries it to observers. Cost
    // pricing does not read it: turn_usage_fully_reported covers every round.
    bool usage_estimated = false;
    // The turn's CUMULATIVE usage: the sum across every reported provider
    // round (each round is a separately-billed request; `last_usage` is only
    // the final round's occupancy-shaped count). Estimated rounds contribute
    // nothing. Session copies this into TurnSummary::turn_usage for observers.
    llm::Usage turn_usage;
    // False when ANY round of the turn went unreported, or the turn threw
    // (AgentLoop::TakeFailedTurn): the sum above is then a lower bound, never
    // to be presented as the whole bill.
    bool turn_usage_fully_reported = true;
    // Set when a tool finished the turn with a structured result
    // (tools::ToolResult::turn_result); the turn then ends with EndTurn.
    // Wire: TurnCompletedEvent.result_json.
    std::optional<nlohmann::json> turn_result;
    // Set when a tool finished the turn as failed (tools::ToolResult::
    // turn_failure), with the reason; EndTurn as well. Wire:
    // TurnCompletedEvent.result_failure.
    std::optional<std::string> turn_failure;
    // Set when a plugin stopped the turn (StopReason::Guarded) -- a stream
    // guard, a round guard or a round gate: "'<plugin>': <reason>", for the
    // error the client sees and a subagent's parent.
    std::optional<std::string> guard_stop;
    // With guard_stop: the plugin that stopped the turn, and its stop code
    // ("" when it gave none) -- the machine-readable half (stop_code.hpp).
    std::string guard_plugin;
    std::string guard_code;
    // Set when the turn FAILED: it threw out of the loop (Session::ExecuteTurn
    // catches it), and the rest of this result is only what it billed.
    std::optional<TurnError> error;
    // The turn's identity, the number its rounds carried (RoundUsage::turn);
    // 0 for a turn that never ran. Session copies it into TurnSummary::turn.
    std::uint64_t turn = 0;
};

// RESUME: the stored transcript, loaded without being re-appended -- the
// store already holds it. Empty/default-constructed for a fresh session.
// The three fields must agree with each other (see first_persisted_seq
// below), which is exactly why they travel as one struct instead of three
// separately-threaded constructor arguments: Session and AgentLoop each used
// to take them as three trailing params that had to stay in sync by
// convention across two call sites.
struct ResumeSeed {
    // Construction-time seeding (rather than a later setter) means a turn can
    // never run against a half-initialized history. The token counter sizes
    // the seeded history, so auto-compaction can fire BEFORE the first
    // post-resume provider call -- without that, a resumed session whose
    // stored context exceeds the window would fail the call outright. With
    // no counter it waits for the first report; the overflow rescue is the
    // backstop.
    std::vector<llm::Message> history{};
    // Where the seed's PERSISTED portion begins in the store's seq space --
    // what the compaction checkpoint's boundary_seq derives from. nullopt for
    // a fresh session (nothing persisted yet) or a seed with no persisted
    // messages. With a checkpoint seed, this is boundary_seq + 1 and
    // head_is_summary is true: the seed's first message is the synthetic
    // summary, which is not in the store. The INVARIANT that makes this one
    // number sufficient: the persisted messages in history_ are always a
    // contiguous suffix of the stored transcript, because appends continue at
    // MAX(seq)+1 and compaction only ever folds from the head.
    std::optional<std::int64_t> first_persisted_seq{};
    bool head_is_summary = false;
    // With a checkpoint seed: the last seq the compaction KEPT verbatim (its
    // at_seq). Messages up to it were produced against the pre-fold prefix,
    // so the loop drops their thinking when the provider binds thinking to
    // its prefix -- exactly what the live fold did. Later messages were
    // produced after the fold, against the prefix a resume reproduces, and
    // keep theirs. -1 = none.
    std::int64_t kept_through_seq = -1;
};

}  // namespace minimal::agent
