#include "spawn_tool.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "minimal/agent/child_session_service.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/agent/signal_service.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/ext/node/contracts.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/tools/policy.hpp"

namespace minimal::subagents {
namespace {

// What the parent sees of a finished child, whatever the mode. Cancelled and
// failed turns are errors with a reason; a natural stop with no text is an
// error too, because a silent empty result reads like success.
struct ChildResult {
    bool is_error;
    std::string text;
};

// A submitted value as the parent reads it. The value is the child model's:
// text it wrote may not be valid UTF-8, which must not throw here.
std::string DumpValue(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

ChildResult ResultOf(const agent::ChildOutcome& result) {
    if (result.stop_reason == llm::StopReason::Cancelled) {
        return {true, "subagent was terminated before it finished"};
    }
    // The turn threw: say what went wrong and whether trying again can help,
    // so the parent can tell "spawn it again later" from "don't".
    if (result.error) {
        std::string text = "subagent failed: " + result.error->message + "\n";
        text += result.error->transient
                    ? "This is a transient provider error that outlasted its retries: the same "
                      "task may succeed if you spawn it again later."
                    : "This error is not transient: spawning the same task again will most "
                      "likely fail the same way.";
        return {true, std::move(text)};
    }
    // A child that ended its turn through a tool (a node preset's
    // submit_result / report_failure) has no final text: the tool's outcome is
    // its answer. A failure is an error the parent sees with its reason; a
    // result is the value itself.
    if (result.turn_failure) {
        return {true, "subagent reported that the task failed: " + *result.turn_failure};
    }
    if (result.turn_result) {
        // Submitted on its last round, after the notice asked for whatever it
        // had: a value, but maybe not a finished one.
        if (result.hit_max_turns) {
            return {false,
                    "[The subagent submitted this on its last tool round (max_turns), "
                    "when told to submit what it had; the result may be partial.]\n\n" +
                        DumpValue(*result.turn_result)};
        }
        return {false, DumpValue(*result.turn_result)};
    }
    // A plugin stopped it (a budget, a looping response): whatever text it
    // left is not an answer. The guard's reason is written for the user and
    // may point at a plugin's config; the child's own stream and the log
    // carry it. The parent model gets what it can do.
    if (result.stop_reason == llm::StopReason::Guarded) {
        return {true,
                "subagent was stopped before it finished, so it gave no answer -- spawn it "
                "again with a narrower task, or tell the user"};
    }
    // A child that used its whole budget answered on a final round. Text that
    // rode a tool call on that round is narration, and the loop clears it, so
    // text here is the wrap-up report: delivered, but labelled, so the parent
    // does not take it for a finished task. No text is an error.
    if (result.hit_max_turns) {
        if (result.final_text.empty()) {
            return {true, "subagent reached its max_turns limit without producing a result"};
        }
        return {false,
                "[The subagent used all of its tool rounds (max_turns) and wrote this on its "
                "final round; the work may be incomplete.]\n\n" +
                    result.final_text};
    }
    if (result.final_text.empty()) {
        // A paused child's task ended at the tool-call return; there
        // is no completed answer, but the reason is not a failure either.
        if (result.stop_reason == llm::StopReason::Paused) {
            return {true, "subagent was paused before it produced a result"};
        }
        if (result.stop_reason == llm::StopReason::Unknown) {
            return {true, "subagent failed to produce a result"};
        }
        return {true, "subagent finished without producing any text"};
    }
    return {false, result.final_text};
}

// A non-blocking child as a background task: "<preset>: <first line of the
// task>", cut to a row's width.
// The model wrote the task: a control character in it (CR, ESC, a tab)
// would reach every row and listing that shows the label, so each is a space.
std::string TaskLabel(const std::string& preset_name, const std::string& task) {
    const std::string_view first_line = std::string_view(task).substr(0, task.find('\n'));
    std::string label = common::TruncateCodePoints(first_line, tools::kTaskLabelChars);
    if (label.size() < first_line.size() || first_line.size() < task.size()) label += "...";
    for (char& c : label) {
        if (std::iscntrl(static_cast<unsigned char>(c)) != 0) c = ' ';
    }
    return preset_name + ": " + label;
}

// How a finished non-blocking child reads as a task: cancelled (its parent's
// teardown, or its own tab) is killed; an error result failed.
tools::BackgroundTaskEvent::State TaskStateOf(const agent::ChildOutcome& result, bool is_error) {
    if (result.stop_reason == llm::StopReason::Cancelled) {
        return tools::BackgroundTaskEvent::State::kKilled;
    }
    return is_error ? tools::BackgroundTaskEvent::State::kFailed
                    : tools::BackgroundTaskEvent::State::kCompleted;
}

// A schema quoted in a refusal, cut when it would crowd the context.
std::string QuotedSchema(const nlohmann::json& schema) {
    std::string text = schema.dump();
    if (text.size() > kSchemaInRefusalBytes) {
        text = common::TruncateUtf8Bytes(text, kSchemaInRefusalBytes) + "... (cut)";
    }
    return text;
}

// What the model handed the tool, validated.
struct SpawnRequest {
    std::string task;
    std::string agent_preset;  // empty = the parent's own preset
    bool blocking = true;
    int max_turns = 0;  // 0 = the preset's bound, or none
    std::optional<common::ModelRef> model;
    std::optional<nlohmann::json> input;
};

// One spawn's state, shared by the tool call and the child's callbacks (the
// child ends on its own worker, possibly while the call still returns).
struct Spawn {
    std::string parent_id;
    std::string tool_use_id;
    std::string task;
    bool blocking = true;
    std::shared_ptr<SpawnTree> tree;
    std::shared_ptr<SpawnTree::Node> ticket;
    hooks::HookPoint completed;
    std::function<bool(llm::Message)> schedule_injection;
    std::function<void(const tools::BackgroundTaskEvent&)> emit_task_event;
    std::promise<agent::ChildOutcome> done;

    std::mutex mu;
    std::string preset_key;  // the child's, once resolved (prepare)
    std::string child_id;    // once started

    // A non-blocking child's task events: STARTED once the child exists, the
    // terminal one when it finishes -- each at most once, and no end for a
    // task whose start was never reported.
    enum Phase : int { kNotStarted, kRunning, kEnded };
    std::atomic<int> phase{kNotStarted};

    void TaskEvent(tools::BackgroundTaskEvent::State state) {
        if (!emit_task_event) return;
        tools::BackgroundTaskEvent event;
        {
            std::lock_guard<std::mutex> lock(mu);
            event.task_id = child_id;
            event.command = TaskLabel(preset_key, task);
        }
        event.tool_use_id = tool_use_id;
        event.state = state;
        // A child session, not a process: stopping the parent's background
        // work does not reach it.
        event.kind = tools::BackgroundTaskKind::kSession;
        emit_task_event(event);
    }
};

class SpawnTool final : public tools::Tool {
public:
    explicit SpawnTool(SpawnDeps deps) : deps_(std::move(deps)), spec_(SpawnSpec()) {}

    const tools::ToolSpec& spec() const override { return spec_; }
    std::string_view config_namespace() const override { return kConfigNamespace; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        SpawnRequest request;
        if (auto problem = Parse(input, request)) return {true, *problem};

        auto* children =
            deps_.services != nullptr
                ? static_cast<agent::ChildSessionService*>(
                      deps_.services->Find(agent::kChildSessionServiceName))
                : nullptr;
        if (children == nullptr) {
            return {true, "subagents are not available here -- do the task yourself"};
        }
        const auto config = deps_.config->Get();

        // The allow-list of the preset this turn runs under (ctx.tool_config:
        // the effective preset's slice). A name the schema never offers is a
        // name the tool refuses, so neither surface drifts from the other.
        std::optional<std::vector<std::string>> allowed;
        try {
            allowed = AllowedOfSlice(ctx.tool_config);
        } catch (const std::exception& e) {
            ctx.logger.warn("session {}: {}", ctx.session_id, e.what());
            return {true, "spawning is not set up correctly for this agent -- tell the user"};
        }
        const auto is_allowed = [allowed](const std::string& key) {
            return !allowed.has_value() ||
                   std::find(allowed->begin(), allowed->end(), key) != allowed->end();
        };
        const auto not_allowed = [](const std::string& key) {
            return "agent preset '" + key +
                   "' is not one this agent may spawn -- use one this tool's description lists";
        };
        if (!request.agent_preset.empty() && !is_allowed(request.agent_preset)) {
            return {true, not_allowed(request.agent_preset)};
        }

        // Depth and the limits, admitted and counted at once (SpawnTree).
        SpawnTree::Admission admission = deps_.tree->Admit(ctx.session_id, *config);
        if (!admission.ticket) return {true, admission.refusal};
        // Until a child exists to give it back (OnFinished), the place is
        // this call's: a refused start or anything unwinding releases it.
        struct TicketGuard {
            SpawnTree& tree;
            std::shared_ptr<SpawnTree::Node> ticket;
            bool kept = false;
            ~TicketGuard() {
                if (!kept) tree.Release(ticket);
            }
        } ticket_guard{*deps_.tree, admission.ticket};

        auto spawn = std::make_shared<Spawn>();
        spawn->parent_id = ctx.session_id;
        spawn->tool_use_id = ctx.tool_use_id;
        spawn->task = request.task;
        spawn->blocking = request.blocking;
        spawn->tree = deps_.tree;
        spawn->ticket = admission.ticket;
        spawn->completed = deps_.completed;
        spawn->schedule_injection = ctx.schedule_injection;
        if (!request.blocking) spawn->emit_task_event = ctx.emit_task_event;

        agent::ChildSpec child;
        child.parent_session_id = ctx.session_id;
        child.agent_preset = request.agent_preset;
        // The model, by precedence: the call's own; the session's
        // /subagent-model choice; then (core's rule) the child preset's own
        // `model:`, default_model, the parent's model.
        child.model = request.model ? request.model : deps_.choices->Get(ctx.session_id);
        child.fallback_model = config->default_model;
        child.task = request.task;
        if (request.max_turns > 0) child.max_turns = request.max_turns;
        child.system_prefix = deps_.system_prefix;
        // At the deepest level allowed, the child is never offered the tool
        // (and core refuses a call that reaches past that).
        if (admission.depth >= config->max_depth) child.withheld_tools = {kSpawnToolName};
        child.title = request.task;
        child.focus = request.blocking;

        const auto* contracts =
            static_cast<const node::ContractService*>(deps_.services->Find(node::kContractServiceName));
        child.prepare = [spawn, request, contracts, is_allowed, not_allowed](
                            const agent::ChildPlan& plan, std::string& task) -> std::string {
            {
                std::lock_guard<std::mutex> lock(spawn->mu);
                spawn->preset_key = plan.preset_key;
            }
            // The default (the parent's own preset) passes the allow-list too.
            if (!is_allowed(plan.preset_key)) return not_allowed(plan.preset_key);
            return Seed(request, plan, contracts, task);
        };
        child.on_started = [spawn, services = deps_.services, started = deps_.started,
                            agent_preset = request.agent_preset](const std::string& child_id) {
            {
                std::lock_guard<std::mutex> lock(spawn->mu);
                spawn->child_id = child_id;
            }
            spawn->tree->Started(spawn->ticket, child_id);
            WireChannels(services, spawn->parent_id, child_id);
            // Observe-only, fired as the child is announced. The task text is
            // the parent model's own formulation -- payload data, deliberately
            // not filterable.
            std::string preset_key;
            {
                std::lock_guard<std::mutex> lock(spawn->mu);
                preset_key = spawn->preset_key;
            }
            started.EmitAsync(nlohmann::json{{"parent_session_id", spawn->parent_id},
                                             {"child_session_id", child_id},
                                             {"blocking", spawn->blocking},
                                             {"agent_preset", preset_key},
                                             {"task", spawn->task}});
            // Before its turn is submitted: the child cannot finish before it
            // starts.
            if (int phase = Spawn::kNotStarted;
                !spawn->blocking && spawn->phase.compare_exchange_strong(phase, Spawn::kRunning)) {
                spawn->TaskEvent(tools::BackgroundTaskEvent::State::kStarted);
            }
        };
        child.on_finished = [spawn](const agent::ChildOutcome& outcome) {
            OnFinished(*spawn, outcome, common::DefaultLogger());
        };

        const agent::ChildStart start = children->Start(std::move(child));
        if (start.error != agent::ChildStartError::kNone) {
            return {true, StartRefusal(start, request, *spawn)};  // the guard releases
        }
        ticket_guard.kept = true;  // OnFinished gives it back
        ctx.logger.info("session {}: spawned {} subagent {}", ctx.session_id,
                        request.blocking ? "blocking" : "non-blocking", start.child_id);

        if (!request.blocking) {
            return {false, "subagent " + start.child_id +
                               " started; when it finishes, its result arrives as a "
                               "separate <task-result> message -- at your next turn if "
                               "this one has ended by then. " +
                               ctx.ResolveToolReferences("If {tool:wait_task} is among your "
                                                         "tools, call it with this id to get "
                                                         "the result inside this turn "
                                                         "instead.")};
        }

        // Blocking: wait here -- a tool call, which may block -- polling the
        // parent's cancellation so a CancelTurn or a closing client propagates
        // into the child instead of being waited out. Terminating the child is
        // what unblocks this wait: its on_finished fires during the teardown.
        auto future = spawn->done.get_future();
        while (future.wait_for(common::kCancelPollSlice) != std::future_status::ready) {
            if (ctx.is_cancelled && ctx.is_cancelled()) {
                children->Terminate(start.child_id);
                break;
            }
        }
        const ChildResult result = ResultOf(future.get());
        ctx.logger.info("session {}: blocking subagent {} done ({})", ctx.session_id,
                        start.child_id, result.is_error ? "error" : "ok");
        return {result.is_error, result.text};
    }

    // Gated per target preset (spawn_permission_model.hpp); when a rule asks,
    // a human approves the spawn, and showing what the child gets is what
    // makes that approval informed: the target preset, and the task's first
    // line -- or, for a node child, the input it runs on instead. No grants
    // offered: a spawn is a one-off act, not a repeatable binary.
    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        tools::PermissionDisclosure disclosure;
        const auto string_at = [&input](const char* key) {
            return input.is_object() && input.contains(key) && input.at(key).is_string()
                       ? input.at(key).get<std::string>()
                       : std::string();
        };
        // One line of it: enough to judge the spawn. Either cut is marked:
        // an approval of a text that reads complete but is not would be an
        // approval of something else. Control characters are blanked: the
        // text is the model's, and the prompt is a terminal.
        const auto one_line = [](std::string text) {
            const auto newline = text.find_first_of("\r\n");
            const bool more_lines = newline != std::string::npos &&
                                    text.find_first_not_of(" \t\r\n", newline) !=
                                        std::string::npos;
            if (newline != std::string::npos) text.resize(newline);
            for (char& c : text) {
                const auto byte = static_cast<unsigned char>(c);
                if (byte < 0x20 || byte == 0x7f) c = ' ';  // NOLINT(readability-magic-numbers): C0 and DEL
            }
            if (common::CountCodePoints(text) > agent::kPermissionPreviewChars) {
                text = common::TruncateCodePoints(text, agent::kPermissionPreviewChars) + "...";
            } else if (more_lines) {
                text += "...";
            }
            return text;
        };
        // The target, always: the permission is per target preset, so an
        // approval must say which -- the caller's own when the call names none.
        std::string preset = string_at("agent_preset");
        if (preset.empty()) preset = ctx.preset_key;
        std::string summary = "spawn subagent";
        if (!preset.empty()) summary += " (" + one_line(preset) + ")";
        if (input.is_object() && input.contains("input")) {
            summary += " with input " + one_line(input.at("input").dump());
        } else if (const std::string task = one_line(string_at("task")); !task.empty()) {
            summary += ": " + task;
        }
        disclosure.summary = std::move(summary);
        disclosure.complete = true;  // nameable, and no grant is offered anyway
        return disclosure;
    }

private:
    static std::optional<std::string> Parse(const nlohmann::json& input, SpawnRequest& request) {
        if (!input.is_object() || !input.contains("task") || !input.at("task").is_string()) {
            return "spawn_subagent requires \"task\" as a string";
        }
        request.task = input.at("task").get<std::string>();
        if (request.task.find_first_not_of(" \t\r\n") == std::string::npos) {
            return "spawn_subagent requires a non-empty \"task\"";
        }
        if (input.contains("agent_preset")) {
            if (!input.at("agent_preset").is_string()) {
                return "spawn_subagent \"agent_preset\" must be a string";
            }
            request.agent_preset = input.at("agent_preset").get<std::string>();
        }
        if (input.contains("blocking")) {
            if (!input.at("blocking").is_boolean()) {
                return "spawn_subagent \"blocking\" must be a boolean";
            }
            request.blocking = input.at("blocking").get<bool>();
        }
        if (input.contains("max_turns")) {
            // Read wide first: a huge value must be refused, not wrap.
            const auto& value = input.at("max_turns");
            if (!value.is_number_integer() || value.get<std::int64_t>() < 0 ||
                value.get<std::int64_t>() > std::numeric_limits<int>::max()) {
                return "spawn_subagent \"max_turns\" must be a non-negative integer";
            }
            request.max_turns = value.get<int>();
        }
        if (input.contains("model")) {
            if (!input.at("model").is_string()) {
                return "spawn_subagent \"model\" must be a \"<provider>/<model>\" string";
            }
            auto model = common::SplitModelRef(input.at("model").get<std::string>());
            if (!model) {
                return "spawn_subagent \"model\" must be \"<provider>/<model>\" (got \"" +
                       input.at("model").get<std::string>() + "\")";
            }
            request.model = std::move(*model);
        }
        if (input.contains("input")) {
            if (!input.at("input").is_object()) {
                return "spawn_subagent \"input\" must be a JSON object";
            }
            request.input = input.at("input");
        }
        return std::nullopt;
    }

    // The child's seed turn, once its preset is known: a node preset with an
    // input schema gets the `input` JSON alone (its prompt is a document,
    // and the schema is its contract), checked first; any other preset gets
    // the task with its round budget.
    static std::string Seed(const SpawnRequest& request, const agent::ChildPlan& plan,
                            const node::ContractService* contracts, std::string& task) {
        const auto contract =
            contracts != nullptr ? contracts->ContractOf(plan.preset.tool_config) : std::nullopt;
        if (contract && contract->input_schema) {
            const std::string schema = QuotedSchema(*contract->input_schema);
            if (!request.input) {
                return "agent preset '" + plan.preset_key +
                       "' takes JSON input: pass `input` matching its input schema:\n" + schema;
            }
            if (std::string violations =
                    contracts->CheckInput(*contract->input_schema, *request.input);
                !violations.empty()) {
                return "`input` does not match the input schema of agent preset '" +
                       plan.preset_key + "' -- fix it and spawn again:\n" + violations +
                       "\nThe schema: " + schema;
            }
            // JSON only, no budget line: the child's prompt is its input
            // document, exactly as a `minimal -p` run of the node gets it.
            task = request.input->dump();
            return {};
        }
        if (request.input) {
            return "agent preset '" + plan.preset_key +
                   "' takes no `input` -- put the brief in `task`, or spawn a preset listed with "
                   "an input schema";
        }
        // The child's budget rides its first message: a child that cannot see
        // its limit cannot pace itself, and reaches its final round with half
        // the task unexplored. The line says what that round allows: a child
        // told its last round has no tools would answer in prose where its
        // preset can only answer through the tool that submits.
        if (plan.max_turns.has_value()) {
            const bool answers_through_tool =
                plan.preset.tool_choice != agent::PresetToolChoice::Auto;
            task += "\n\n(Budget: " + std::to_string(*plan.max_turns) +
                    (*plan.max_turns == 1 ? " round" : " rounds") +
                    (answers_through_tool
                         ? ". On the last one, give your answer through the tool that submits it.)"
                         : ". The last one runs without tools, for your answer.)");
        }
        return {};
    }

    // The parent and the child can message each other: each subscribed to
    // the internal "sessions" source, which delivery addresses by id.
    // Best-effort: a host without the seam has no messaging to wire.
    static void WireChannels(plugins::ServiceRegistry* services, const std::string& parent_id,
                             const std::string& child_id) {
        auto* signals = services != nullptr ? static_cast<agent::SignalService*>(
                                                  services->Find(agent::kSignalServiceName))
                                            : nullptr;
        if (signals == nullptr) return;
        for (const std::string* session : {&child_id, &parent_id}) {
            std::string error;
            if (!signals->Subscribe(*session, agent::kInternalSignalSource, error)) {
                common::DefaultLogger().info("subagents: {} not subscribed to messages: {}",
                                             *session, error);
            }
        }
    }

    static void OnFinished(Spawn& spawn, const agent::ChildOutcome& outcome,
                           common::Logger& logger) {
        // Whatever else fails below, a blocking waiter must wake.
        struct Wake {
            Spawn& spawn;
            const agent::ChildOutcome& outcome;
            ~Wake() {
                try {
                    spawn.done.set_value(outcome);
                } catch (const std::future_error&) {
                    // already set
                }
            }
        } wake{spawn, outcome};
        spawn.tree->Release(spawn.ticket);
        // Classified once: the hook must not call a submit_result child
        // (EndTurn, no text) or a max_turns wrap-up an error when the parent
        // is told it succeeded.
        const ChildResult result = ResultOf(outcome);
        std::string child_id;
        {
            std::lock_guard<std::mutex> lock(spawn.mu);
            child_id = spawn.child_id;
        }
        // Fired from the child's completion, which lands on EVERY exit path
        // -- success, failure, cancellation, teardown: a hook sees the same
        // record a parent does.
        spawn.completed.EmitAsync(
            nlohmann::json{{"child_session_id", child_id},
                           {"stop_reason", hooks::StopReasonName(outcome.stop_reason)},
                           {"hit_max_turns", outcome.hit_max_turns},
                           {"is_error", result.is_error}});
        if (spawn.blocking) return;  // the waiter words the result itself (Wake)
        // Non-blocking: the call already got its "started" ack, so the result
        // arrives at the parent's next turn boundary as a task-result
        // notification, never a second tool_result. The terminal event first,
        // then the staged result -- the order every background task keeps, so
        // a reader of the task's state never sees the result before its end.
        if (spawn.phase.exchange(Spawn::kEnded) == Spawn::kRunning) {
            spawn.TaskEvent(TaskStateOf(outcome, result.is_error));
        }
        if (spawn.schedule_injection &&
            spawn.schedule_injection(
                llm::MakeTaskResultMessage(spawn.tool_use_id, result.is_error, result.text))) {
            logger.info("subagent {} finished ({}); result queued for its parent", child_id,
                        result.is_error ? "error" : "ok");
        } else {
            // Refused: the parent is terminating, or its staging queue is
            // full. Either way the result goes nowhere; say so.
            logger.warn("subagent {} finished ({}); parent refused injection "
                        "(terminating or queue full), result dropped",
                        child_id, result.is_error ? "error" : "ok");
        }
    }

    // A start core refused, in the words the model can act on. Why is the
    // operator's (core logged it).
    static std::string StartRefusal(const agent::ChildStart& start, const SpawnRequest& request,
                                    Spawn& spawn) {
        (void)spawn;
        const std::string& preset = start.preset_key;
        switch (start.error) {
            case agent::ChildStartError::kParentGone:
                return "cannot spawn a subagent: the parent session is gone";
            case agent::ChildStartError::kRefused:
                return start.detail;
            case agent::ChildStartError::kSourceUnavailable:
                return "subagent preset '" + preset + "' needs '" + start.detail +
                       "', which is not available -- use another preset, or tell the user";
            case agent::ChildStartError::kNotRecorded:
                return "could not start a subagent: its session could not be recorded -- try "
                       "again later, or tell the user";
            case agent::ChildStartError::kUnavailable:
            case agent::ChildStartError::kNone:
                break;
        }
        // The failure may lie in what the model did not pass (the preset's
        // own model, the session's subagent model): retrying the same call is
        // not a way out, so the text offers the ones that are.
        std::string text = "could not start a subagent with agent preset '" + preset + "'";
        if (request.model) text += " and model '" + request.model->str() + "'";
        text += " -- ";
        if (request.model) text += "omit `model` for the default, ";
        text += "use another preset this tool's description lists, or tell the user";
        return text;
    }

    SpawnDeps deps_;
    tools::ToolSpec spec_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeSpawnTool(SpawnDeps deps) {
    return std::make_unique<SpawnTool>(std::move(deps));
}

}  // namespace minimal::subagents
