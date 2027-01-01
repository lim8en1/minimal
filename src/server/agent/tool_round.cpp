#include "minimal/agent/tool_round.hpp"

#include "minimal/sidecar/launch_context.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>

#include "minimal/common/utf8.hpp"
#include "minimal/tools/tool_output_spill.hpp"
#include "tool_result_caps.hpp"

namespace minimal::agent {

namespace {

// The answer to a call whose arguments were not valid JSON, or nested too
// deeply to parse. Read by the model that made the call: what happened to it,
// why, and what to send instead.
std::string MalformedCallAnswer(const llm::ToolUseBlock& use, bool output_limit_reached) {
    // A provider filling the block by hand may set the flag without the
    // reason (PLUGINS.md invites hand-built blocks): the answer still reads.
    const std::string reason = use.malformed_input ? " (" + *use.malformed_input + ")" : "";
    if (use.input_too_deep) {
        // Checked first: such arguments were refused whole, not cut, so the
        // output-limit advice below would be wrong even on a MaxTokens stop.
        return "The call to `" + use.name + "` was not run: its arguments nest too deeply" +
               reason +
               ". Send the call again with flatter arguments: fewer levels of nested objects "
               "and arrays.";
    }
    std::string text = "The call to `" + use.name +
                       "` was not run: its arguments were not valid JSON" + reason + ".";
    if (output_limit_reached) {
        text += " Your response reached its output token limit while writing them, which cut "
                "the call off. Send the call again with smaller arguments: split large content "
                "across several calls.";
    } else {
        text += " Send the call again with its arguments as one complete JSON object.";
    }
    return text;
}

}  // namespace

ToolRound::Outcome ToolRound::Run(const std::vector<const llm::ToolUseBlock*>& tool_uses,
                                  std::vector<std::string>& tool_names_invoked,
                                  bool output_limit_reached,
                                  const std::optional<std::string>& refuse_unless_ends_turn) {
    // Parallel dispatch (ARCHITECTURE.md "Tool dispatch"), in two phases.
    //
    // Phase 1 -- GATE. Every call's permission decision resolves here,
    // sequentially on this worker, in assistant-block order. Prompts still
    // arrive one at a time (better UX than five simultaneous modals); a
    // grant an earlier call of the round acquires satisfies later ones; and
    // nothing below can park in the permission checker on a pool thread,
    // which is what keeps Session::Terminate's fixed order deadlock-free.
    // Prepare never throws: a gate refusal or a plugin throw becomes the
    // denial result Execute returns.
    struct PendingCall {
        std::size_t index{};  // position in assistant-block order
        tools::PreparedInvocation prepared{};
        tools::ToolContext ctx;
        bool to_pool = false;
        // Written by whichever thread executes the call; read after Wait().
        std::optional<nlohmann::json> turn_result{};
        std::optional<std::string> turn_failure{};
    };
    std::vector<PendingCall> calls;
    calls.reserve(tool_uses.size());
    // "Deny and stop" (PreparedInvocation::stop_turn): once any call of the
    // round is denied that way, the operator is done with this turn -- the
    // later calls are answered without prompting, the earlier (already
    // allowed) ones without running, and no provider call follows. Nothing
    // has executed yet when the flag lands: gating precedes all execution.
    bool stop_requested = false;
    const auto stopped_by_user = [](const std::string& tool_use_id) {
        return llm::ToolResultBlock{
            tool_use_id, {llm::TextBlock{"not run: the user stopped the turn"}}, true};
    };
    // A plugin tool's flag, read like Summary() and backgroundable() are: a
    // throw is the conservative answer (false), never an unwind out of the
    // round that leaves the assistant's tool_use blocks unanswered.
    const auto guarded = [](const auto& read) {
        try {
            return static_cast<bool>(read());
        } catch (...) {
            return false;
        }
    };
    for (std::size_t i = 0; i < tool_uses.size(); ++i) {
        const auto* use = tool_uses[i];
        // Aggregate-built around its context: ToolContext holds a Logger
        // reference, so it (and therefore PendingCall) is construct-in-place
        // only -- no default construction, no assignment.
        PendingCall call{i,
                         {},
                         [&] {
                             tools::ToolContext ctx{session_.logger};
                              ctx.session_id = session_.session_id;
                              ctx.project_root = session_.project_root;
                              ctx.preset_key = preset_.key;
                              ctx.is_cancelled = is_cancelled_;
                             ctx.cancel_token = cancel_token_;
                             ctx.auto_detach = config_.tool_auto_detach;
                             ctx.max_runtime = config_.tool_max_runtime;
                             // Per invocation, from the Session-owned window: a
                             // subagent sees only its own transcript, because the
                             // window is bound to THIS session's id
                             // (docs/EXTENSIBILITY.md §2.1).
                             ctx.history = session_.history;
                              if (session_.tool_output_sink) {
                                  const std::string tool_use_id = use->id;
                                  // A process's reads split anywhere -- also inside
                                  // a multi-byte character. The incomplete tail is
                                  // held back and prepended to the next chunk, so
                                  // the sink's UTF-8 scrub (session.cpp) does not
                                  // turn it into U+FFFD. Locked: stdout and stderr
                                  // readers may emit concurrently.
                                  struct Carry {
                                      std::mutex mu;
                                      std::string pending;
                                  };
                                  // Captures the sink by value, never `this`:
                                  // a background task keeps emit_output past
                                  // the round, the loop and the Session.
                                  ctx.emit_output = [sink = session_.tool_output_sink,
                                                     tool_use_id,
                                                     carry = std::make_shared<Carry>()](
                                                        std::string_view chunk) {
                                      std::string text;
                                      {
                                          std::lock_guard lock(carry->mu);
                                          text = std::move(carry->pending);
                                          carry->pending.clear();
                                          text.append(chunk);
                                          const std::size_t tail =
                                              common::IncompleteUtf8Tail(text);
                                          carry->pending.assign(text, text.size() - tail,
                                                                tail);
                                          text.resize(text.size() - tail);
                                      }
                                      if (!text.empty()) sink(tool_use_id, text);
                                  };
                              }
                              // Deferred-completion surface, copied verbatim from the session's
                              // wiring (see SessionContext): a tool that schedules work beyond
                              // its own invocation captures these, and their lifetime is the
                              // session's shared channels block -- not this call, not this loop.
                              ctx.schedule_injection = session_.injection_sink;
                              ctx.claim_task_result = session_.claim_task_result;
                              ctx.running_tasks = session_.running_tasks;
                              ctx.session_lifetime = session_.session_lifetime;
                              // The round in which only a turn-ending call
                              // runs: a node's last chance to submit.
                              ctx.final_round = refuse_unless_ends_turn.has_value();
                              // Stamped with the invoking tool's surface name, so
                              // a client labels a background row without knowing
                              // which tools run background work -- and with the
                              // call's id where the producer left it out: the
                              // task's <task-result> is keyed by it.
                              if (session_.task_event_sink) {
                                  ctx.emit_task_event =
                                      [sink = session_.task_event_sink, tool_name = use->name,
                                       tool_use_id = use->id](
                                          const tools::BackgroundTaskEvent& event) {
                                          tools::BackgroundTaskEvent stamped = event;
                                          stamped.tool_name = tool_name;
                                          if (stamped.tool_use_id.empty()) {
                                              stamped.tool_use_id = tool_use_id;
                                          }
                                          sink(stamped);
                                      };
                              }
                              ctx.prompt_user = session_.prompt_user;
                              return ctx;
                          }(),
                          false};

        // Recorded at gate time, in block order: what ran is the question,
        // not what succeeded, and call order is the model's order -- not
        // the order executions happen to finish in.
        tool_names_invoked.push_back(use->name);

        // THE GLOBAL TOOL-INPUT CEILING, checked before anything else
        // consumes the input: no hook payload, no permission request, no
        // execution -- one error result the model adapts to, the same
        // shape as every other refusal. (The lifecycle events still fire
        // with the input, so a client panel shows WHAT was refused.)
        tools::PreparedInvocation prepared;
        prepared.tool_use_id = use->id;
        prepared.tool_name = use->name;
        bool denied_for_input = false;
        // A cancel landing during an earlier call's prompt must also stop
        // the remaining gates: otherwise each one raises a fresh prompt
        // (the epoch bump only released the waiter that was parked).
        if (!stop_requested && Cancelled()) stop_requested = true;
        if (stop_requested) {
            // Not prompted, not run: see stop_requested above. Takes the
            // same skip-Prepare path as an oversized input.
            prepared.denial = stopped_by_user(use->id);
            denied_for_input = true;
        } else if (!config_.withheld_tools.empty() &&
                   std::find(config_.withheld_tools.begin(), config_.withheld_tools.end(),
                             registry_.OriginalNameFor(use->name)) !=
                       config_.withheld_tools.end()) {
            // Withheld from this session (LoopConfig::withheld_tools): never
            // offered, so a call is the model reaching past its tools array
            // -- refused like an unknown tool, before any gate or hook (and
            // before the last-round rule, which is about offered tools).
            prepared.denial = llm::ToolResultBlock{
                use->id, {llm::TextBlock{use->name + " is not available in this session"}}, true};
            denied_for_input = true;
        } else if (const auto group = registry_.GroupOf(registry_.OriginalNameFor(use->name));
                   group.has_value() &&
                   std::find(request_.tool_groups().begin(), request_.tool_groups().end(),
                             *group) == request_.tool_groups().end()) {
            // A tool-source tool (an MCP server's, an SDK toolset's) of a
            // member this session's preset never activated: registered for
            // the sessions that did, never offered here, so -- like a
            // withheld tool -- refused before any gate. Its permission
            // default was written for the sessions that opted in.
            prepared.denial = llm::ToolResultBlock{
                use->id, {llm::TextBlock{use->name + " is not available in this session"}}, true};
            denied_for_input = true;
        } else if (const auto tool = refuse_unless_ends_turn ? registry_.Find(use->name) : nullptr;
                   tool != nullptr && !guarded([&] { return tool->ends_turn(); })) {
            // Not gated, not run: the turn's budget is spent, and only a
            // call that ends it may still run. Before the malformed-call
            // check, whose "send it again" would be false advice here. An
            // unknown name is not refused: "unknown tool" says more.
            prepared.denial =
                llm::ToolResultBlock{use->id, {llm::TextBlock{*refuse_unless_ends_turn}}, true};
            denied_for_input = true;
        } else if (use->malformed_input || use->input_too_deep) {
            // Arguments that did not parse: the provider kept the call with
            // an empty input, which no tool may run as if the model had sent
            // it. Answered before any gate -- there is nothing to ask about.
            prepared.denial = llm::ToolResultBlock{
                use->id, {llm::TextBlock{MalformedCallAnswer(*use, output_limit_reached)}}, true};
            denied_for_input = true;
        } else if (const auto reply = config_.strategy_tool_replies.find(use->name);
                   reply != config_.strategy_tool_replies.end()) {
            // A compaction strategy's tool, declared on every request of a
            // session compacting with it, for its summarizer's sake (see
            // ComputeSystemAndTools); outside a compaction it does nothing.
            // Any registered strategy's: a session that switched strategy
            // at /reload may still see a call to the one it offered before.
            prepared.denial = llm::ToolResultBlock{use->id, {llm::TextBlock{reply->second}}, true};
            denied_for_input = true;
        } else if (config_.max_tool_input_bytes > 0) {
            // Replace, not the strict default: a provider may hand over a
            // string that is not UTF-8, and a throw here would fail the
            // whole turn instead of answering this one call.
            const std::size_t input_bytes =
                use->input.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).size();
            if (input_bytes > static_cast<std::size_t>(config_.max_tool_input_bytes)) {
                // The model gets the limit and what to do; the setting that
                // sets it is the operator's, in the log.
                session_.logger.warn(
                    "tool {}: a {}-byte input refused (settings.json tools.max_input_bytes = {})",
                    use->name, input_bytes, config_.max_tool_input_bytes);
                prepared.denial = llm::ToolResultBlock{
                    use->id,
                    {llm::TextBlock{"the tool input is " + std::to_string(input_bytes) +
                                    " bytes, over the " +
                                    std::to_string(config_.max_tool_input_bytes) +
                                    "-byte limit for one call; send a smaller input -- split "
                                    "the work across calls"}},
                    true};
                denied_for_input = true;
            }
        }
        if (!denied_for_input) {
            // The state the preset bound for the tool's plugin, set
            // BEFORE Prepare: Disclose() and grant checks run inside it, so
            // the disclosure (Ask prompt, grant keys) must already see it.
            // Points into preset_, which outlives the call: a preset swap
            // (Session::ApplyPreset) lands on this worker, between turns or
            // at a tool-call boundary (a turn-fencing command), never while
            // a call runs. By the plugin that registered the tool: a
            // group tool's is the namespace owner's, an aliased one's its
            // own plugin's (PluginOf takes the permission key, the name the
            // tool declared).
            call.ctx.preset_states = &preset_.plugin_states;
            call.ctx.preset_state = config::PresetStateOf(
                preset_.plugin_states, registry_.PluginOf(registry_.PermissionKeyFor(use->name)));
            prepared = executor_.Prepare(use->id, use->name, use->input, call.ctx);
            if (prepared.stop_turn) stop_requested = true;
        }
        // Unknown tools arrive here with no resolved tool; they execute as
        // their denial result and have no exclusivity to protect.
        call.to_pool = !denied_for_input && prepared.tool &&
                       guarded([&] { return prepared.tool->parallel_safe(); });
        call.prepared = std::move(prepared);
        calls.push_back(std::move(call));
    }

    // Calls gated BEFORE the stopping one were allowed but have not run:
    // stop means stop, so they are answered unrun too. Every tool_use still
    // gets its result, which keeps the transcript paired.
    if (stop_requested) {
        for (auto& call : calls) {
            if (call.prepared.denial) continue;
            call.prepared.denial = stopped_by_user(tool_uses[call.index]->id);
            call.to_pool = false;
        }
    }

    // Phase 2 -- RUN. The brackets below run on whichever thread executes
    // the call: both sinks are thread-safe (the lifecycle/output sinks end
    // in the session's EventQueue, already multi-producer; the observer
    // registry dispatches internally on its one ordered thread). Results
    // land by index, so the appended User message is in block order
    // regardless of completion order -- a deterministic transcript and a
    // stable prompt-cache prefix.
    std::vector<llm::ContentBlock> results;
    results.resize(tool_uses.size());
    // Read here, on the worker: RequestBuilder is worker-thread only, and
    // the calls below may run on pool threads.
    const std::int64_t result_byte_cap = request_.ToolResultByteCap();
    // Wire-event failure must never take the tool result down: the sinks
    // end in the session's EventQueue, the transcript is the authoritative
    // record, and a throw here would otherwise unwind through a pool task.
    auto emit_lifecycle = [this](const ToolLifecycleEvent& event) {
        try {
            if (session_.tool_lifecycle_sink) session_.tool_lifecycle_sink(event);
        } catch (const std::exception& error) {
            session_.logger.warn("tool lifecycle event dropped: {}", error.what());
        } catch (...) {
            session_.logger.warn("tool lifecycle event dropped (unknown exception)");
        }
    };
    auto execute_body = [&](PendingCall& call) {
        const auto* use = tool_uses[call.index];
        ToolLifecycleEvent lifecycle;
        lifecycle.tool_use_id = use->id;
        lifecycle.tool_name = use->name;
        lifecycle.input = use->input;
        if (call.prepared.tool) {
            try {
                lifecycle.summary = call.prepared.tool->Summary(use->input);
            } catch (...) {
                // A display nicety: a throwing Summary just leaves it empty.
            }
            lifecycle.backgroundable = call.prepared.tool->backgroundable();
        }
        lifecycle.started = true;
        lifecycle.started_at_unix_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        emit_lifecycle(lifecycle);
        // Only the started event carries the input (see the finish below):
        // released now, not held through the whole call.
        lifecycle.input = {};

        const auto tool_started = std::chrono::steady_clock::now();
        llm::ToolResultBlock tool_result;
        try {
            struct InToolScope {
                InToolScope() { g_in_tool_execution = true; }
                ~InToolScope() { g_in_tool_execution = false; }
            } in_tool;
            tool_result =
                executor_.Execute(call.prepared, call.ctx, &call.turn_result, &call.turn_failure);
        } catch (const std::exception& error) {
            // Execute never throws by contract (tool_executor.hpp) -- but
            // this is the one seam whose failure mode is std::terminate
            // THROUGH a pool worker, and an unwind here would also race
            // the round's other submitted tasks against this stack frame.
            // An error result keeps every guarantee instead: the transcript
            // stays paired, the round appends, the model adapts.
            session_.logger.warn("tool {} threw past its executor guard: {}", use->name,
                                 error.what());
            tool_result = llm::ToolResultBlock{
                use->id, {llm::TextBlock{"tool execution failed unexpectedly"}}, true};
        } catch (...) {
            session_.logger.warn("tool {} threw past its executor guard (unknown exception)",
                                 use->name);
            tool_result = llm::ToolResultBlock{
                use->id, {llm::TextBlock{"tool execution failed unexpectedly"}}, true};
        }

        // THE GLOBAL TOOL-RESULT CEILING (see CapToolResult): applies
        // regardless of which tool produced this, including MCP tools and
        // any third-party plugin tool that caps nothing on its own.
        // The spill (two scans of the text, a stat) only for a result the
        // ceiling cuts.
        if (result_byte_cap > 0 &&
            ResultTextBytes(tool_result) > static_cast<std::size_t>(result_byte_cap)) {
            // A tool that spilled already (bash) keeps the full stream under
            // <tool_use_id>.txt: the cut names that file rather than saving
            // the tool's already-cut text as "the full output".
            tools::ToolOutputSpill spill =
                ResultSpill(call.ctx.project_root, call.ctx.session_id, tool_result);
            CapToolResult(tool_result, result_byte_cap, &spill);
        }
        if (const std::size_t dropped =
                CapToolDisplay(tool_result, config_.max_tool_display_bytes)) {
            session_.logger.warn(
                "tool {}: display payload ({} bytes) exceeds tools.max_display_bytes ({}); "
                "dropped, the client falls back to text",
                use->name, dropped, config_.max_tool_display_bytes);
        }

        // Emitted even when Execute() reports an error, and before the
        // result is appended: a client that showed a tool as started must
        // always see it finish, or its running-tools panel accumulates
        // entries that never clear. The input rode the STARTED event; the
        // finish event carries the outcome, not another full copy of the
        // input -- for a Write with a 1 MB payload that was a second
        // megabyte into the (now byte-bounded) outbound queue per call,
        // for data every consumer already had.
        // The call's one-liner rides the persisted result too: a denied or
        // failed result has no display payload, and without it the client's
        // row could only show the raw input JSON.
        tool_result.summary = lifecycle.summary;
        lifecycle.started = false;
        lifecycle.is_error = tool_result.is_error;
        lifecycle.duration = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tool_started);
        emit_lifecycle(lifecycle);

        results[call.index] = std::move(tool_result);
    };
    // TOTAL: every call leaves a tool_result in its slot. The body guards
    // Execute, but not the plugin code around it (backgroundable(), the caps
    // and their spill); a throw there would unwind into ToolPool, which logs
    // and drops the task, leaving the slot's default empty text -- an orphaned
    // tool_use in the committed round, refused by every later request.
    auto execute_one = [&](PendingCall& call) {
        const auto* use = tool_uses[call.index];
        try {
            execute_body(call);
            return;
        } catch (const std::exception& error) {
            session_.logger.warn("tool {}: its call failed outside the tool: {}", use->name,
                                 error.what());
        } catch (...) {
            session_.logger.warn("tool {}: its call failed outside the tool", use->name);
        }
        results[call.index] = llm::ToolResultBlock{
            use->id, {llm::TextBlock{"tool execution failed unexpectedly"}}, true};
        // The model is answered with an error: the turn must not then end on
        // the payload the tool's Execute returned before the failure.
        call.turn_result.reset();
        call.turn_failure.reset();
    };

    // Parallel-safe calls go to the pool first, so the serial ones below
    // overlap as much of the batch as possible. Serial-only tools
    // (parallel_safe() == false) run here on the worker, one at a time, in
    // block order: their contract is "my invocations never overlap each
    // other", and the worker is the thread that guarantees it.
    //
    // RAII, not a bare call after both loops: pool tasks capture `&call`
    // into `calls`, which lives on THIS stack frame (ToolPool rule 3 --
    // the caller's stack must outlive Wait()). If anything between the
    // submit loop and the explicit Wait() below throws -- a serial
    // execute_one(), or Submit() itself hitting the pool's own
    // exceptions -- the stack would unwind past `calls` without ever
    // joining the pool, leaving its threads holding dangling references.
    // Wait() is documented idempotent, so the guard's destructor and the
    // explicit call below (kept for the ordinary, non-throwing path's
    // readability) cost nothing extra when both run.
    struct PoolWaitGuard {
        tools::ToolPool& pool;
        ~PoolWaitGuard() { pool.Wait(); }
    } wait_guard{pool_};

    for (auto& call : calls) {
        if (call.to_pool) {
            // `call` lives in `calls` on this stack until Wait() returns,
            // which is why a reference capture is sound (ToolPool rule 3).
            // The pool thread runs the call on the session's behalf: carry
            // its launch context (sidecar/launch_context.hpp) over.
            pool_.Submit([&call, &execute_one, launch = sidecar::CurrentLaunchContext()] {
                const sidecar::ScopedLaunchContext scope(launch);
                execute_one(call);
            });
        }
    }
    for (auto& call : calls) {
        if (!call.to_pool) execute_one(call);
    }
    pool_.Wait();

    // The FIRST turn end in block order wins, result or failure -- the
    // model's order, not completion order, so a round with two submissions is
    // deterministic. The other calls already ran and are answered normally.
    std::optional<nlohmann::json> turn_result;
    std::optional<std::string> turn_failure;
    for (auto& call : calls) {
        if (call.turn_result || call.turn_failure) {
            turn_result = std::move(call.turn_result);
            turn_failure = std::move(call.turn_failure);
            break;
        }
    }

    return Outcome{std::move(results), stop_requested, std::move(turn_result),
                   std::move(turn_failure)};
}

}  // namespace minimal::agent
