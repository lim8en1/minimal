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
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minimal/agent/child_session_service.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/agent/signal_service.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/notice_tags.hpp"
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

// A child's task as a label -- its background task's row, its tab's title
// until it is named: "<preset>: <first line of the task>", cut to a row's
// width; a JSON task (a node preset's input) is labelled by its preset alone.
// The whole task on one line, as the child's tab and row are titled: every
// control character (C1 included) and whitespace run read as one space. Core
// names the row from it and bounds that name; the TUI elides the tab's.
std::string TitleOf(const std::string& task) {
    const std::string folded = common::FoldControls(task);
    std::string title;
    bool gap = false;
    for (const char c : folded) {
        if (common::IsAsciiSpace(c)) {
            gap = !title.empty();
            continue;
        }
        if (gap) title += ' ';
        gap = false;
        title += c;
    }
    return title;
}

// The model wrote the task: a control character in it (CR, ESC, a tab, a C1
// CSI) would reach every row and listing that shows the label. The label is
// its first line that says something, cut to a row's width, on one line.
std::string OneLineOf(const std::string& task) {
    const auto start = task.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    const std::string_view rest = std::string_view(task).substr(start);
    const std::string_view first_line = rest.substr(0, rest.find('\n'));
    std::string label = common::TruncateCodePoints(first_line, tools::kTaskLabelChars);
    const bool cut = label.size() < first_line.size() ||
                     rest.find_first_not_of(" \t\r\n", first_line.size()) != std::string_view::npos;
    label = common::FoldControls(label);
    if (cut) label += "...";
    return label;
}

std::string TaskLabel(const std::string& preset_name, const nlohmann::json& task_value) {
    if (!task_value.is_string()) return preset_name;
    return preset_name + ": " + OneLineOf(task_value.get<std::string>());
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

// The continue line up to the child's id, rendered for the calling session:
// the tool under the name its model calls it by. Only the template is
// rendered: the id and the preset are data.
std::string ContinuePrefix(const tools::ToolContext& ctx) {
    return ctx.ResolveToolReferences(
        "[to continue this child: {tool:spawn_subagent} with session_id \"");
}

// What a spawn's answer, acknowledgement or later <task-result> ends with:
// its own last line, set off by a blank one so a JSON answer above it stays
// whole, saying how to continue the child. It names the child's preset too:
// agent_preset is required, and a different one switches the child, so a
// model copying the line must not have to guess it. The key is a file
// stem: quoted as a JSON string, so a quote or a newline in one cannot break
// the line.
std::string ContinueLine(const std::string& prefix, const std::string& child_id,
                         const std::string& preset_key) {
    return "\n\n" + prefix + child_id + "\" and agent_preset " + DumpValue(preset_key) + "]";
}

std::string ContinueLine(const tools::ToolContext& ctx, const std::string& child_id,
                         const std::string& preset_key) {
    return ContinueLine(ContinuePrefix(ctx), child_id, preset_key);
}

// A tool result in full (the brace form leaves fields to a warning).
tools::ToolResult Answer(bool is_error, std::string text) {
    tools::ToolResult result;
    result.is_error = is_error;
    result.content_text = std::move(text);
    return result;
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
    std::string agent_preset;
    // A brief (a string), or a node preset's input (an object -- or a string
    // holding one, read leniently once the preset is known).
    nlohmann::json task;
    std::string session_id;  // set: continue that child
    bool blocking = true;
    int max_turns = 0;  // 0 = the preset's bound, or none
    std::optional<common::ModelRef> model;
};

// A node preset's task handed over as text: the JSON it holds, read the way
// a model writes it -- surrounding blanks, a markdown code fence, comments.
// nullopt when it holds none.
std::optional<nlohmann::json> LenientJson(const std::string& text) {
    std::string_view body = text;
    const auto trim = [](std::string_view& view) {
        while (!view.empty() && std::isspace(static_cast<unsigned char>(view.front())) != 0) {
            view.remove_prefix(1);
        }
        while (!view.empty() && std::isspace(static_cast<unsigned char>(view.back())) != 0) {
            view.remove_suffix(1);
        }
    };
    trim(body);
    if (body.substr(0, 3) == "```") {
        const auto newline = body.find('\n');
        const auto close = body.rfind("```");
        if (newline != std::string_view::npos && close != std::string_view::npos &&
            close > newline) {
            body = body.substr(newline + 1, close - newline - 1);
            trim(body);
        } else if (close != std::string_view::npos && close > 3) {
            // One line, "```json{...}```": the fence, its language tag, the
            // object.
            body = body.substr(3, close - 3);
            while (!body.empty() && std::isalpha(static_cast<unsigned char>(body.front())) != 0) {
                body.remove_prefix(1);
            }
            trim(body);
        }
    }
    nlohmann::json value = nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false,
                                                 /*ignore_comments=*/true);
    if (value.is_discarded()) return std::nullopt;
    return value;
}

// Whether a task's text holds a JSON object or array: what reads as a JSON
// task, not a brief, for its title and label. (A bare number or word is a
// brief's text as much as JSON's.)
bool HoldsJsonDocument(const std::string& text) {
    const auto value = LenientJson(text);
    return value && (value->is_object() || value->is_array());
}

// One spawn's state, shared by the tool call and the child's callbacks (the
// child ends on its own worker, possibly while the call still returns).
struct Spawn {
    std::string parent_id;
    std::string tool_use_id;
    nlohmann::json task;
    // The background task's id: the child's own for a new child; for a
    // continue, unique to this call -- a task that ended stays ended.
    bool continued = false;
    // The child's preset takes a JSON task (known once its plan is): its
    // label is the preset alone, whatever form the JSON came in.
    std::atomic<bool> json_task{false};
    bool blocking = true;
    std::shared_ptr<SpawnTree> tree;
    std::shared_ptr<SpawnTree::Node> ticket;
    hooks::HookPoint completed;
    std::function<bool(llm::Message)> schedule_injection;
    std::function<void(const tools::BackgroundTaskEvent&)> emit_task_event;
    // ContinuePrefix of the call: a non-blocking child's result ends with the
    // continue line too, and arrives where no tool context is left.
    std::string continue_prefix;
    std::promise<agent::ChildOutcome> done;

    std::mutex mu;
    std::string preset_key;  // the child's, once resolved (prepare)
    std::string child_id;    // once started

    // A non-blocking child's task events: STARTED once the child exists, the
    // terminal one when it finishes -- each at most once, and no end for a
    // task whose start was never reported.
    enum Phase : int { kNotStarted, kRunning, kEnded };
    std::atomic<int> phase{kNotStarted};

    // Under mu.
    std::string TaskId() const { return continued ? child_id + "@" + tool_use_id : child_id; }

    void TaskEvent(tools::BackgroundTaskEvent::State state) {
        if (!emit_task_event) return;
        tools::BackgroundTaskEvent event;
        {
            std::lock_guard<std::mutex> lock(mu);
            event.task_id = TaskId();
            event.command = json_task.load() ? preset_key : TaskLabel(preset_key, task);
        }
        event.tool_use_id = tool_use_id;
        event.state = state;
        emit_task_event(event);
    }
};

class SpawnTool final : public tools::Tool {
public:
    explicit SpawnTool(SpawnDeps deps) : deps_(std::move(deps)), spec_(SpawnSpec()) {}

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        SpawnRequest request;
        if (auto problem = Parse(input, request)) return Answer(true, *problem);
        // Without the injection channel a non-blocking child's result would
        // be lost at its end, after the acknowledgement promised it (bash's
        // ExecuteBackground and python's detach refuse the same way).
        if (!request.blocking && !ctx.schedule_injection) {
            return Answer(true, "a non-blocking subagent is unavailable in this session; spawn it "
                                "with blocking=true");
        }

        auto* children =
            deps_.services != nullptr
                ? static_cast<agent::ChildSessionService*>(
                      deps_.services->Find(agent::kChildSessionServiceName))
                : nullptr;
        if (children == nullptr) {
            return Answer(true, "subagents are not available here -- do the task yourself");
        }
        const auto config = deps_.config->Get();

        // Whether this preset may start the target was the gate's to say
        // (the spawn permission model, per target): a call reaching here
        // was allowed, or asked and approved.

        // Where the task runs: a new child one level below this session, or
        // the continued child at its own place -- core's record, so the
        // depth limit holds however the child was reopened.
        const auto here = children->PlaceOf(ctx.session_id);
        if (!here) return Answer(true, "cannot spawn a subagent: this session is not recorded");
        std::string root_id = here->root_session_id;
        int child_depth = here->depth + 1;
        if (!request.session_id.empty()) {
            const auto there = children->PlaceOf(request.session_id);
            if (!there) return Answer(true, UnknownChild(request.session_id));
            // Refused as core would refuse them, before anything is counted
            // against a unit's limits: a session that is no subagent, and
            // another unit's subagent (what this session or its subagents
            // started shares its root). A sibling in this unit still meets
            // core's lineage check after admission.
            if (there->depth == 0) return Answer(true, NotASubagent(request.session_id));
            if (there->root_session_id != here->root_session_id) {
                return Answer(true, NotLaunchedHere(request.session_id));
            }
            root_id = there->root_session_id;
            child_depth = there->depth;
            // Deeper than subagents nest now (the limit was lowered since).
            if (child_depth > config->max_depth) {
                return Answer(true, "subagent " + request.session_id +
                                        " sits deeper than subagents may nest -- start a new "
                                        "one instead");
            }
        }

        // The limits, admitted and counted at once (SpawnTree).
        SpawnTree::Admission admission =
            deps_.tree->Admit(ctx.session_id, root_id, child_depth, *config);
        if (!admission.ticket) return Answer(true, admission.refusal);
        // Until a task exists to give it back (OnFinished), the place is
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
        spawn->continued = !request.session_id.empty();
        spawn->blocking = request.blocking;
        spawn->tree = deps_.tree;
        spawn->ticket = admission.ticket;
        spawn->completed = deps_.completed;
        spawn->schedule_injection = ctx.schedule_injection;
        if (!request.blocking) {
            spawn->emit_task_event = ctx.emit_task_event;
            spawn->continue_prefix = ContinuePrefix(ctx);
        }

        agent::ChildSpec child;
        child.parent_session_id = ctx.session_id;
        child.agent_preset = request.agent_preset;
        // The model, by precedence: the call's own; the session's
        // /subagent-model choice; then (core's rule) the child preset's own
        // `model:`, default_model, the parent's model. The same for a
        // continue: the task runs on what a new child would.
        child.model = request.model ? request.model : deps_.choices->Get(ctx.session_id);
        child.default_model = config->default_model;
        if (request.max_turns > 0) child.max_turns = request.max_turns;
        child.system_prefix_prompt = kSystemPrefixPrompt;
        // At the deepest level allowed, the child is never offered the tool
        // (and core refuses a call that reaches past that).
        if (child_depth >= config->max_depth) child.withheld_tools = {kSpawnToolName};
        // A JSON task, in either form, is no title: the preset is.
        // The model wrote it: one line, as the label is.
        child.title = request.task.is_string() && !HoldsJsonDocument(request.task.get<std::string>())
                          ? TitleOf(request.task.get<std::string>())
                          : request.agent_preset;
        child.focus = request.blocking;

        const auto* contracts =
            static_cast<const node::ContractService*>(deps_.services->Find(node::kContractServiceName));
        child.prepare = [spawn, request, contracts](const agent::ChildPlan& plan,
                                                    std::string& task) -> std::string {
            {
                std::lock_guard<std::mutex> lock(spawn->mu);
                spawn->preset_key = plan.preset_key;
            }
            const auto contract = contracts != nullptr
                                      ? contracts->ContractOf(plan.preset.plugin_states)
                                      : std::nullopt;
            spawn->json_task.store(contract && contract->input_schema);
            return Seed(request, plan, contracts, task);
        };
        child.on_started = [spawn, services = deps_.services,
                            started = deps_.started](const std::string& child_id) {
            {
                std::lock_guard<std::mutex> lock(spawn->mu);
                spawn->child_id = child_id;
            }
            // Before its turn is submitted: the child cannot finish before it
            // starts. And before the work below that can throw: the start
            // already counts, so its task must not be left unannounced.
            if (int phase = Spawn::kNotStarted;
                !spawn->blocking && spawn->phase.compare_exchange_strong(phase, Spawn::kRunning)) {
                spawn->TaskEvent(tools::BackgroundTaskEvent::State::kStarted);
            }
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
                                             {"continued", spawn->continued},
                                             {"blocking", spawn->blocking},
                                             {"agent_preset", preset_key},
                                             {"task", spawn->task.is_string()
                                                          ? spawn->task.get<std::string>()
                                                          : DumpValue(spawn->task)}});
        };
        child.on_finished = [spawn](const agent::ChildOutcome& outcome) {
            OnFinished(*spawn, outcome, common::DefaultLogger());
        };

        const agent::ChildStart start = request.session_id.empty()
                                            ? children->Start(std::move(child))
                                            : children->Continue(request.session_id, std::move(child));
        if (start.error != agent::ChildStartError::kNone) {
            return Answer(true, StartRefusal(start, request));  // the guard releases
        }
        ticket_guard.kept = true;  // OnFinished gives it back
        std::string preset_key;  // resolved by prepare, which a start runs first
        {
            std::lock_guard<std::mutex> lock(spawn->mu);
            preset_key = spawn->preset_key;
        }
        ctx.logger.info("session {}: {} {} subagent {}", ctx.session_id,
                        spawn->continued ? "continued" : "spawned",
                        request.blocking ? "blocking" : "non-blocking", start.child_id);

        if (!request.blocking) {
            std::string task_id;
            {
                std::lock_guard<std::mutex> lock(spawn->mu);
                task_id = spawn->TaskId();
            }
            return Answer(false, std::string("subagent ") +
                                     (spawn->continued ? "continued" : "started") +
                                     "; when it finishes, its result arrives as a separate "
                                     "<task-result> message -- at your next turn if this one "
                                     "has ended by then, or inside this turn by waiting on task " +
                                     task_id +
                                     ctx.ResolveToolReferences(
                                         " with {tool:wait_task}, if you have it.") +
                                     ContinueLine(ctx, start.child_id, preset_key));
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
        agent::ChildOutcome outcome;
        try {
            outcome = future.get();
        } catch (const std::exception& e) {
            // The finish could not hand its outcome over (Wake): the child
            // ended, what it said is lost -- an error, not a hung worker.
            ctx.logger.warn("session {}: blocking subagent {} ended without a result: {}",
                            ctx.session_id, start.child_id, e.what());
            return Answer(true, "the subagent ended but its result was lost" +
                                    ContinueLine(ctx, start.child_id, preset_key));
        }
        const ChildResult result = ResultOf(outcome);
        ctx.logger.info("session {}: blocking subagent {} done ({})", ctx.session_id,
                        start.child_id, result.is_error ? "error" : "ok");
        // The way to continue the child rides the answer, last, whatever the
        // answer says.
        return Answer(result.is_error, result.text + ContinueLine(ctx, start.child_id, preset_key));
    }

    // The call's row in the chat and an export's brief tool lines: the target
    // and the task's first line, as the child's background task is labelled
    // -- the raw input read as JSON. A JSON task (a node child's input) is
    // labelled by its preset alone, as the child's title is.
    std::string Summary(const nlohmann::json& input) const override {
        if (!input.is_object()) return {};
        const auto preset = input.find("agent_preset");
        if (preset == input.end() || !preset->is_string() || preset->get<std::string>().empty()) {
            return {};
        }
        const std::string name = common::FoldControls(preset->get<std::string>());
        const auto task = input.find("task");
        if (task == input.end() || !task->is_string() ||
            HoldsJsonDocument(task->get<std::string>())) {
            return name;
        }
        // A blank task (controls fold to spaces) reads as its target alone,
        // not "explore: ".
        if (OneLineOf(task->get<std::string>()).find_first_not_of(' ') == std::string::npos) {
            return name;
        }
        return TaskLabel(name, *task);
    }

    // Gated per target preset (spawn_permission_model.hpp); when a rule asks,
    // a human approves the spawn, and showing what the child gets is what
    // makes that approval informed: the target preset, and the task's first
    // line -- or, for a node child, the input it runs on instead. No grants
    // offered: a spawn is a one-off act, not a repeatable binary.
    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& /*ctx*/) const override {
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
            // C1 too (U+009B is a one-character CSI), as TitleOf folds.
            text = common::FoldControls(text);
            if (common::CountCodePoints(text) > agent::kPermissionPreviewChars) {
                text = common::TruncateCodePoints(text, agent::kPermissionPreviewChars) + "...";
            } else if (more_lines) {
                text += "...";
            }
            return text;
        };
        // The target, always: the permission is per target preset, so an
        // approval must say which (a call naming none is refused anyway).
        const std::string preset = string_at("agent_preset");
        const std::string continued = string_at("session_id");
        std::string summary = continued.empty() ? "spawn subagent" : "continue subagent";
        if (!preset.empty()) summary += " (" + one_line(preset) + ")";
        if (!continued.empty()) summary += " " + one_line(continued);
        if (input.is_object() && input.contains("task") && !input.at("task").is_string()) {
            summary += " with input " + one_line(DumpValue(input.at("task")));
        } else if (const std::string task = one_line(string_at("task")); !task.empty()) {
            summary += ": " + task;
        }
        disclosure.summary = std::move(summary);
        disclosure.complete = true;  // nameable, and no grant is offered anyway
        return disclosure;
    }

private:
    static std::optional<std::string> Parse(const nlohmann::json& input, SpawnRequest& request) {
        if (!input.is_object()) return "spawn_subagent takes an object of arguments";
        if (!input.contains("agent_preset") || !input.at("agent_preset").is_string() ||
            input.at("agent_preset").get<std::string>().empty()) {
            return "spawn_subagent requires \"agent_preset\": the preset that runs the task";
        }
        request.agent_preset = input.at("agent_preset").get<std::string>();
        if (!input.contains("task")) return "spawn_subagent requires \"task\"";
        request.task = input.at("task");
        if (request.task.is_string()) {
            if (request.task.get<std::string>().find_first_not_of(" \t\r\n") ==
                std::string::npos) {
                return "spawn_subagent requires a non-empty \"task\"";
            }
        } else if (request.task.is_null()) {
            return "spawn_subagent \"task\" must be a brief (a string), or JSON for a preset "
                   "that takes it";
        }
        // A null optional is an omitted one: some models send every field,
        // and a type error would not tell them to leave it out.
        const auto given = [&input](const char* key) {
            return input.contains(key) && !input.at(key).is_null();
        };
        if (given("session_id")) {
            if (!input.at("session_id").is_string() ||
                input.at("session_id").get<std::string>().empty()) {
                return "spawn_subagent \"session_id\" must be a subagent's session id";
            }
            request.session_id = input.at("session_id").get<std::string>();
        }
        if (given("blocking")) {
            if (!input.at("blocking").is_boolean()) {
                return "spawn_subagent \"blocking\" must be a boolean";
            }
            request.blocking = input.at("blocking").get<bool>();
        }
        if (given("max_turns")) {
            // Read wide first: a huge value must be refused, not wrap.
            const auto& value = input.at("max_turns");
            // An unsigned value past int64 would throw reading it signed.
            const bool too_big = value.is_number_unsigned() &&
                                 value.get<std::uint64_t>() >
                                     static_cast<std::uint64_t>(std::numeric_limits<int>::max());
            if (!value.is_number_integer() || too_big || value.get<std::int64_t>() < 0 ||
                value.get<std::int64_t>() > std::numeric_limits<int>::max()) {
                return "spawn_subagent \"max_turns\" must be a non-negative integer";
            }
            request.max_turns = value.get<int>();
        }
        if (given("model")) {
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
        return std::nullopt;
    }

    // The child's seed turn, once its preset is known: a node preset with an
    // input schema gets its JSON task alone (its prompt is a document, and
    // the schema is its contract) -- the value, or text holding it (any JSON
    // its schema admits, an array as much as an object) -- checked first, then
    // rendered into its prompt where the preset declares a template; any
    // other preset gets its brief with its round budget.
    static std::string Seed(const SpawnRequest& request, const agent::ChildPlan& plan,
                            const node::ContractService* contracts, std::string& task) {
        const auto contract =
            contracts != nullptr ? contracts->ContractOf(plan.preset.plugin_states) : std::nullopt;
        if (contract && contract->input_schema) {
            // Quoted only by a refusal.
            const auto schema = [&contract] { return QuotedSchema(*contract->input_schema); };
            std::optional<nlohmann::json> input;
            if (!request.task.is_string()) {
                input = request.task;
            } else {
                input = LenientJson(request.task.get<std::string>());
                // A schema that takes a string takes the text itself where
                // its JSON reading does not fit ("hello", or "42" for a
                // string).
                const nlohmann::json text = request.task;
                if ((!input || !contracts->CheckInput(*contract->input_schema, *input).empty()) &&
                    contracts->CheckInput(*contract->input_schema, text).empty()) {
                    input = text;
                }
            }
            if (!input) {
                return "agent preset '" + plan.preset_key +
                       "' takes JSON as its task, matching its input schema:\n" + schema();
            }
            if (std::string violations = contracts->CheckInput(*contract->input_schema, *input);
                !violations.empty()) {
                return "the task does not match the input schema of agent preset '" +
                       plan.preset_key + "' -- fix it and call again:\n" + violations +
                       "\nThe schema: " + schema();
            }
            // No budget line: the child's prompt is its input, exactly as a
            // `minimal run` of the node gets it -- the document, or what the
            // preset's template renders of it.
            auto prompt = contracts->PromptFor(plan.preset.plugin_states, *input);
            if (!prompt.error.empty()) {
                return "the task does not fit agent preset '" + plan.preset_key +
                       "' -- fix it and call again:\n" + prompt.error;
            }
            task = prompt.text ? std::move(*prompt.text) : DumpValue(*input);
            return {};
        }
        if (!request.task.is_string()) {
            return "agent preset '" + plan.preset_key +
                   "' takes a brief as its task, not JSON -- write the task as text, or use a "
                   "preset this tool's description lists as taking JSON";
        }
        task = request.task.get<std::string>();
        // The child's budget rides its first message: a child that cannot see
        // its limit cannot pace itself, and reaches its final round with half
        // the task unexplored. The line says what that round allows: a child
        // told its last round has no tools would answer in prose where its
        // preset can only answer through the tool that submits.
        if (plan.max_turns.has_value()) {
            const bool answers_through_tool =
                plan.preset.tool_choice != agent::PresetToolChoice::Auto;
            task += std::string(common::kTaskBudgetOpening) + std::to_string(*plan.max_turns) +
                    (*plan.max_turns == 1 ? " round" : " rounds") +
                    (answers_through_tool
                         ? ". On the last one, give your answer through the tool that submits it.)"
                         : ". The last one is for your answer, given as your reply; a tool "
                           "call there is not run unless it ends your task.)");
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
                } catch (...) {
                    // A destructor must not throw (copying the outcome can):
                    // the waiter is woken with the failure instead, and if
                    // even that throws, the server still does not terminate.
                    try {
                        spawn.done.set_exception(std::current_exception());
                    } catch (...) {
                    }
                }
            }
        } wake{spawn, outcome};
        spawn.tree->Release(spawn.ticket);
        // Classified once: the hook must not call a submit_result child
        // (EndTurn, no text) or a max_turns wrap-up an error when the parent
        // is told it succeeded.
        const ChildResult result = ResultOf(outcome);
        std::string child_id;
        std::string preset_key;
        {
            std::lock_guard<std::mutex> lock(spawn.mu);
            child_id = spawn.child_id;
            preset_key = spawn.preset_key;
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
        // notification, never a second tool_result. The staged result first,
        // then the terminal event -- the order every background task keeps
        // (ToolContext::schedule_injection), so whoever sees the task end
        // finds its result already staged.
        const bool report_end = spawn.phase.exchange(Spawn::kEnded) == Spawn::kRunning;
        // Contained: the end below must still be reported, or the task reads
        // running in the parent forever.
        try {
            // The way to continue the child rides the result too, last, as it
            // rides a blocking call's answer: the acknowledgement that said it
            // may be far back, or compacted away, by the time the result lands.
            const std::string text =
                child_id.empty() ? result.text
                                 : result.text +
                                       ContinueLine(spawn.continue_prefix, child_id, preset_key);
            // The result goes nowhere unless staged; say why. No handle is
            // refused at the call, so that branch is a guard.
            if (!spawn.schedule_injection) {
                logger.warn("subagent {} finished ({}); result dropped: the parent has no "
                            "injection channel",
                            child_id, result.is_error ? "error" : "ok");
            } else if (spawn.schedule_injection(
                           llm::MakeTaskResultMessage(spawn.tool_use_id, result.is_error, text))) {
                logger.info("subagent {} finished ({}); result queued for its parent", child_id,
                            result.is_error ? "error" : "ok");
            } else {
                logger.warn("subagent {} finished ({}); parent refused injection "
                            "(terminating or queue full), result dropped",
                            child_id, result.is_error ? "error" : "ok");
            }
        } catch (const std::exception& error) {
            try {
                logger.warn("subagent {} finished; result dropped: staging it threw: {}",
                            child_id, error.what());
            } catch (...) {
            }
        } catch (...) {
            try {
                logger.warn("subagent {} finished; result dropped: staging it threw", child_id);
            } catch (...) {
            }
        }
        if (report_end) spawn.TaskEvent(TaskStateOf(outcome, result.is_error));
    }

    // No session with this id, as the model reads it.
    static std::string UnknownChild(const std::string& id) {
        return "no session " + id +
               " -- `session_id` must be a subagent you or a subagent of yours started, by the "
               "id the call that started it returned; omit it to start a new one";
    }

    static std::string NotASubagent(const std::string& id) {
        return "session " + id +
               " is not a subagent -- only a subagent can be continued; omit `session_id` to "
               "start one";
    }

    static std::string NotLaunchedHere(const std::string& id) {
        return "subagent " + id +
               " was not started by you or by a subagent of yours -- you can continue only those";
    }

    // A start core refused, in the words the model can act on. Why is the
    // operator's (core logged it).
    static std::string StartRefusal(const agent::ChildStart& start, const SpawnRequest& request) {
        const std::string& preset = start.preset_key;
        const std::string& id = request.session_id;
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
            case agent::ChildStartError::kUnknownSession:
                return UnknownChild(id);
            case agent::ChildStartError::kNotAChild: return NotASubagent(id);
            case agent::ChildStartError::kNotLaunchedHere: return NotLaunchedHere(id);
            case agent::ChildStartError::kBusy:
                return "subagent " + id +
                       " is still running a task -- wait for its result, then continue it";
            case agent::ChildStartError::kPruned:
                return "subagent " + id +
                       "'s conversation is gone (only its record is left) -- start a new one";
            case agent::ChildStartError::kUnavailable:
            case agent::ChildStartError::kNone:
                break;
        }
        // The failure may lie in what the model did not pass (the preset's
        // own model, the session's subagent model): retrying the same call is
        // not a way out, so the text offers the ones that are.
        std::string text = std::string("could not ") + (id.empty() ? "start" : "continue") +
                           " a subagent with agent preset '" + preset + "'";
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
