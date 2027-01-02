#include "minimal/agent/session_sinks.hpp"

#include <string>
#include <utility>

#include "minimal/common/utf8.hpp"

namespace minimal::agent {

namespace {

std::string CategoryLabel(llm::LlmErrorCategory category) {
    switch (category) {
        case llm::LlmErrorCategory::Transport: return "network";
        case llm::LlmErrorCategory::RateLimit: return "rate limited";
        case llm::LlmErrorCategory::ServerError: return "server error";
        case llm::LlmErrorCategory::AuthError: return "auth error";
        case llm::LlmErrorCategory::RequestError: return "request error";
        case llm::LlmErrorCategory::ParseError: return "parse error";
        case llm::LlmErrorCategory::ModelUnavailable: return "model unavailable";
    }
    return "error";
}

// Whole seconds once the wait is long enough for them to be what a reader
// counts in; milliseconds for the short waits tests and a zero base produce.
std::string FormatRetryDelay(std::chrono::milliseconds delay) {
    if (delay < std::chrono::seconds(1)) return std::to_string(delay.count()) + "ms";
    return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(delay).count()) + "s";
}

}  // namespace

SessionSinks BuildSessionSinks(const SessionSinkDeps& deps) {
    SessionSinks out{SessionContext{deps.logger}, {}};
    SessionContext& context = out.context;
    context.session_id = deps.session_id;
    context.project_root = deps.project_root;
    // ToolContext::history for every tool this session runs; null when there
    // is no SQLite-backed reader behind it.
    context.history = deps.history;

    // The domain channels block (background task bookkeeping, injections)
    // still needs sharing with sinks that OUTLIVE their invocation --
    // background bash's watcher captures it past the tool call, the turn,
    // and this worker's lifetime. event_sink needs no such care: every copy
    // of it is independently self-sufficient (it is backed by an
    // rpc::EventTranslator, whose own copy of the transport shared_ptr keeps
    // the broadcaster alive on its own), so any sink below may capture it by
    // value regardless of which thread ends up calling it.
    const auto channels = deps.channels;
    const auto event_sink = deps.event_sink;
    const std::string session_id = deps.session_id;

    context.injections = std::shared_ptr<InjectionQueue>(channels, &channels->injections);
    context.session_lifetime = deps.lifetime;
    // ToolContext::schedule_injection for every tool (the loop copies this onto
    // each context): how a background task hands its result back at a turn
    // boundary. Background bash and python REFUSE to start without it ("no
    // deferred-completion channel"), so leaving it unset made them unavailable in
    // every real session. Captures the channels block, not the Session, because
    // the tool's handle outlives the session; Push refuses after Terminate closes
    // the queue or while it is full, and Wake reaches the worker only while the
    // session lives.
    context.injection_sink = [channels](llm::Message message) {
        const bool staged = channels->injections.Push(std::move(message));
        if (staged) channels->Wake();
        return staged;
    };
    // Its other end: a tool waiting on background work inside the turn claims
    // the result it waited for, so it is delivered inline and never again --
    // and, gone from the queue, never wakes the session afterwards.
    context.claim_task_result = [channels](const std::string& tool_use_id)
        -> std::optional<std::string> {
        auto claimed = channels->injections.ClaimTaskResult(tool_use_id);
        if (!claimed) return std::nullopt;
        return llm::TextOf(*claimed);
    };
    context.running_tasks = [channels] { return channels->RunningTasks(); };
    context.started_tasks = [channels] { return channels->StartedTasks(); };
    context.clear_started_tasks = [channels] { channels->ClearStartedTasks(); };

    // The plugin prompt: the loop copies this into every ToolContext (see
    // SessionContext::prompt_user). Null broker leaves it null -- the tool
    // degrades -- rather than wiring a call that would dereference nothing.
    // UNLIKE the handles above it does not capture the channels block: it
    // borrows the Session-owned broker, which the session outlives every tool
    // invocation by, so it is valid for the duration of the call it was
    // handed to and no longer (tool.hpp's prompt_user contract).
    if (deps.prompt_broker != nullptr) {
        tools::PromptBroker& broker = *deps.prompt_broker;
        context.prompt_user = [&broker](const tools::PromptRequest& request) {
            return broker.Prompt(request);
        };
    }

    context.tool_output_sink = [sink = event_sink](std::string_view tool_use_id,
                                                   std::string_view chunk) {
        // The sink never blocks (event_broadcaster.hpp): a slow or absent
        // subscriber drops its oldest and resyncs, and no subscriber at all
        // buffers in the backlog. The turn never waits on a client.
        //
        // ToolOutputDeltaEvent.chunk is a proto3 string: raw process output
        // that is not UTF-8 (a binary `cat`, Latin-1) made the CLIENT's parse
        // of the whole event fail. Scrubbed here, the one door every tool's
        // live output passes; a character split between two reads is held
        // back upstream (AgentLoop's emit_output) so it is not scrubbed.
        sink(SessionEvent{ToolOutputDelta{std::string(tool_use_id), common::ScrubUtf8(chunk)}});
    };

    context.task_event_sink = [channels, sink = event_sink,
                               session_id](const tools::BackgroundTaskEvent& task) {
        // Quiescence bookkeeping for the reaper, and background_tasks_live
        // with it (see TrackTask).
        channels->TrackTask(task);
        // The caller may be the watcher thread, never the worker. The sink
        // never blocks and refuses only a closed broadcaster (termination):
        // that is the one case worth a warning, because "dropped" events
        // during normal operation are the designed degradation for a stalled
        // subscriber -- the transcript, not this status channel, is the
        // authoritative record.
        if (!sink(SessionEvent{task})) {
            // DefaultLogger is process-lifetime; the session logger is the
            // same object. This lambda can outlive the session's logger
            // reference, but not the logger itself.
            common::DefaultLogger().warn("session {}: background task event for '{}' dropped "
                                         "(session terminated)",
                                         session_id, task.task_id);
        }
        // The observer side: a no-op once the session has terminated (see
        // SessionChannels::SetTaskObserver).
        channels->NotifyTaskObserver(task);
    };

    // A compaction rewrites only the working set, never a transcript row, so
    // this event is the client's one live signal that it happened (the same
    // record rides scrollback pages via the compactions table).
    context.compaction_sink = [sink = event_sink](const CompactionEvent& compaction) {
        sink(SessionEvent{compaction});
    };

    // A notice, not an error: the turn goes on, and a headless run neither
    // fails nor exits non-zero for a retry that then succeeds.
    context.retry_sink = [sink = event_sink](const ProviderRetry& retry) {
        std::string message = "model request failed";
        std::string tag = CategoryLabel(retry.category);
        if (retry.http_status) tag += ", HTTP " + std::to_string(*retry.http_status);
        message += " (" + tag + "): " + retry.message + " -- retry " +
                   std::to_string(retry.attempt) + "/" + std::to_string(retry.max_retries) +
                   " in " + FormatRetryDelay(retry.delay);
        sink(SessionEvent{SessionNotice{std::move(message), retry}});
    };

    // A notice too: the turn goes on, on another model, and succeeds or fails
    // as it would have.
    context.fallback_sink = [sink = event_sink](const ProviderFallback& fallback) {
        std::string tag = CategoryLabel(fallback.category);
        if (fallback.http_status) tag += ", HTTP " + std::to_string(*fallback.http_status);
        std::string message = "model " + fallback.from_model + " unavailable (" + tag +
                              "): " + fallback.message + " -- this turn continues on " +
                              fallback.to_model + " (fallback " + std::to_string(fallback.index) +
                              "/" + std::to_string(fallback.count) + "); the next turn tries " +
                              fallback.session_model + " again";
        sink(SessionEvent{SessionNotice{std::move(message), std::nullopt, fallback}});
    };

    context.tool_lifecycle_sink = [sink = event_sink, observers = &deps.observers,
                                   info_snapshot = deps.info_snapshot,
                                   hook_labels = deps.hook_labels](
                                      const ToolLifecycleEvent& lifecycle) {
        sink(SessionEvent{lifecycle});

        // AND THE OBSERVER SIDE, which had no producer at all. ARCHITECTURE.md
        // documents OnToolExecuted as one of the four SessionObserver hooks, and
        // NotifyToolExecuted's only caller in the whole tree was its own unit
        // test -- so a plugin implementing the documented hook got silence,
        // which is worse than the hook not existing.
        //
        // On the FINISH event only: a started/finished pair is the wire's
        // concern (a client has a panel to clear), whereas an observer wants one
        // record of a completed call. Fired for a FAILED tool too, for the same
        // reason the wire event is.
        if (lifecycle.started) return;
        ToolInvocation invocation;
        invocation.tool_use_id = lifecycle.tool_use_id;
        invocation.tool_name = lifecycle.tool_name;
        invocation.is_error = lifecycle.is_error;
        invocation.duration = lifecycle.duration;
        auto labels = hook_labels(lifecycle.tool_name, lifecycle.input);
        invocation.permission_key = std::move(labels.permission_key);
        invocation.plugin = std::move(labels.plugin);
        // `summary` stays empty deliberately: the only honest summary is the
        // tool's own disclosure, which is built for a permission prompt and is
        // not reached when the call is pre-approved. An observer that wants
        // detail has SessionReader and the tool_use_id.
        observers->NotifyToolExecuted(info_snapshot(), std::move(invocation));
    };

    // Returning false aborts the provider request. This is the cancellation path
    // that termination reuses -- there is no second mechanism, and adding one is
    // how a session ends up with two half-working ways to stop.
    //
    // The sink's cancel check is the cancel half (a full queue can no longer
    // refuse anything -- the sink is drop-oldest, never blocking). The refusal
    // false is now purely Terminate: closed means the session is ending, and the
    // request must stop.
    out.stream_event_sink = [is_cancelled = deps.is_cancelled,
                             sink = event_sink](const llm::StreamEvent& stream) {
        if (is_cancelled()) return false;
        return sink(SessionEvent{stream});
    };

    // The real-time steering gate. Runs on the WORKER (the loop's flush is
    // worker-only), which is what makes the hook subprocess safe here -- the
    // same thread contract as the turn-pop veto in RunOneTurn. A user-text
    // injection that the core.user_prompt_submit hook or a turn gate refuses
    // is dropped before it is persisted, with the reason on the wire --
    // identical observable semantics to a vetoed turn-pop. The gate asks
    // about the MESSAGE, not the turn it lands in. A seeded task is never
    // steered (SubmitTurnWithOverrides), so nothing gated here is a seed, and
    // text a person types into a child's tab while its seeded turn runs
    // passes the same seam as anywhere. The hook payload names the launcher
    // and the depth so a hook can tell.
    //
    // Turn gates see a steered message as a CONTINUATION
    // (TurnGateRequest::continues_session): it is a word into a turn already
    // running under this preset, whose input was checked when it started.
    context.steer_gate = [hooks = deps.hooks, turn_gates = deps.turn_gates, session_id,
                          launched_by_session_id = deps.launched_by_session_id,
                          depth = deps.depth,
                          project_root = deps.project_root,
                          is_cancelled = deps.is_cancelled,
                          effective_preset = deps.effective_preset, sink = event_sink,
                          &logger = deps.logger](const llm::Message& message) {
        if (hooks == nullptr && turn_gates == nullptr) return true;
        std::string prompt;
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                if (!prompt.empty()) prompt += "\n";
                prompt += text->text;
            }
        }
        if (hooks != nullptr) {
            nlohmann::json payload{{"session_id", session_id},
                                   {"launched_by_session_id", launched_by_session_id},
                                   {"depth", depth},
                                   {"project_root", project_root.string()},
                                   {"prompt", prompt}};
            if (auto blocked = hooks->Emit(hooks::kUserPromptSubmit, std::move(payload),
                                           [&] { return is_cancelled(); })) {
                logger.warn("session {}: user_prompt_submit hook blocked a steered message: {}",
                            session_id, *blocked);
                sink(SessionEvent{SessionError{"steered message rejected by hook: " + *blocked}});
                return false;
            }
        }
        if (turn_gates != nullptr && effective_preset) {
            // A continuation: no gate replaces it (TurnGateRegistry::Check).
            if (auto rejection = turn_gates->Check(TurnGateRequest{session_id, effective_preset(),
                                                                   prompt, true, nullptr})
                                     .rejection) {
                logger.warn("session {}: turn gate rejected a steered message: {}", session_id,
                            *rejection);
                sink(SessionEvent{SessionError{"steered message rejected: " + *rejection}});
                return false;
            }
        }
        return true;
    };

    return out;
}

}  // namespace minimal::agent
