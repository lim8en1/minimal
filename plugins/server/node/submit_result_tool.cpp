#include "submit_result_tool.hpp"

#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "node_config.hpp"
#include "policy.hpp"

#include "minimal/agent/agent_preset.hpp"
#include "minimal/common/utf8.hpp"

namespace minimal::node {
namespace {

// What the model cannot infer: that prose is not the result (so it does not
// answer in text and stop), and that a task its input does not support is
// never met by a value invented or shaped to pass validation. "Input" names
// only the task's input (a node's prompt is an input document); the call's
// own payload is its "arguments". The schema decides which properties are
// required -- a strict one requires all of them -- so the text says "validate",
// not "match exactly". The exit for an unsupported task is report_failure,
// which every preset offered this tool gets too (the plugin implies both): a
// partial result is no exit, since a strict schema rejects it.
constexpr const char* kBaseDescription =
    "Submit the final result of this task. Your arguments to this call are the result; "
    "a text reply is not. They must validate against this tool's schema. A valid call "
    "ends the task -- make it once, when the result is complete. An invalid call "
    "submits nothing and returns the schema violations to fix. Never invent a value, "
    "or shape one only to pass validation: a property the schema does not require may "
    "be left out when the task's input lacks it. If the input does not support a valid "
    "result, call {tool:report_failure} with the reason instead.";

// What the model reads when the session cannot take a result at all: nothing
// it submits can fix that, so it says what is left to do. Not "tell the
// user": a node preset (tool_choice required or final) cannot end its turn in
// prose, so it would only call submit_result again. report_failure ends it
// (it reads no tool_config); without it, a turn that stops calling the tool
// ends at the loop's own bound.
constexpr const char* kUnavailableText =
    "submit_result cannot take a result in this session, so nothing was submitted, and "
    "calling it again will not change that. If {tool:report_failure} is among your tools, "
    "call it with the reason \"the result could not be submitted\"; otherwise stop without "
    "a result.";

// What a model that calls submit_result anyway reads when the preset takes its
// result as the final reply (result: structured_output): not a dead end, the
// way to deliver the result instead.
constexpr const char* kReplyInsteadText =
    "Nothing was submitted: this task's result is your final reply, not a call. When the "
    "task is done, reply with the result alone, as JSON in the form your instructions "
    "give. If the input does not support a valid result, call {tool:report_failure} "
    "with the reason.";

// A result submitted with work still running ends the task under it: the
// session ends, and the work is killed unseen. Since a long bash command or
// python code moves to the background on its own, this is the common case,
// not a rare one -- so the submit is refused, naming the work and the way to
// wait for it.
// One line per task: "- bg-3 (bash): make test".
std::string ListTasks(const std::vector<tools::RunningBackgroundTask>& tasks) {
    std::string text;
    for (const auto& task : tasks) {
        std::string label = task.command.substr(0, task.command.find('\n'));
        if (label.size() > kRunningLabelChars) {
            label = common::TruncateUtf8Bytes(label, kRunningLabelChars) + "...";
        }
        text += "\n- " + task.task_id + " (" + task.tool_name + ")" +
                (label.empty() ? "" : ": " + label);
    }
    return text;
}

std::string RunningWorkRefusal(const std::vector<tools::RunningBackgroundTask>& running,
                               const tools::ToolContext& ctx) {
    std::string text =
        "Nothing was submitted: work this session started is still running in the background:" +
        ListTasks(running);
    text += ctx.ResolveToolReferences(
        "\nWait for it with {tool:wait_task} or {tool:wait_tasks} if you have them, or stop what "
        "you no longer need; then call submit_result again. Retried while the work runs, it is "
        "refused the same way -- until your last round, which accepts it and stops the work.");
    return text;
}

std::string Description(const std::string& extra) {
    return extra.empty() ? kBaseDescription : std::string(kBaseDescription) + "\n\n" + extra;
}

tools::ToolSpec MakeSpec() {
    tools::ToolSpec spec;
    spec.name = kSubmitToolName;
    // No side effect anywhere: the call's whole effect is ending the turn with
    // a value. ReadOnly is pre-allowed, which a headless node (ALLOW_ONLY, no
    // human to ask) needs -- an Ask would auto-deny the node's only exit.
    spec.definition.name = kSubmitToolName;
    spec.definition.description = Description("");
    // Placeholder: a preset without an output schema never sees the tool (the
    // builder withholds it), and one with a schema gets that schema instead.
    nlohmann::json schema = nlohmann::json::object();
    schema["type"] = "object";
    spec.definition.input_schema = std::move(schema);
    return spec;
}

class SubmitResultTool final : public tools::Tool {
public:
    explicit SubmitResultTool(std::shared_ptr<SchemaCache> schemas)
        : spec_(MakeSpec()), schemas_(std::move(schemas)) {}

    const tools::ToolSpec& spec() const override { return spec_; }
    std::string_view config_namespace() const override { return kNamespace; }
    bool ends_turn() const override { return true; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        tools::ToolResult result;
        // The builder withholds the tool from presets without an output
        // schema, so reaching here without one means the advertised and the
        // active preset diverged (a mid-session /agent swap) -- refuse rather
        // than accept an unchecked result. That is the operator's to fix: the
        // log names the preset key, the model reads only that it cannot
        // submit and what it can still do (docs/PLUGINS.md "What a tool
        // tells the model").
        // Logged once per distinct detail, not per call: the state is fixed
        // for the session, and a node calls again every round.
        const auto unavailable = [&](const std::string& detail) {
            {
                std::lock_guard<std::mutex> lock(logged_mu_);
                if (detail != last_logged_) {
                    last_logged_ = detail;
                    ctx.logger.error("session {}: submit_result is unavailable: {}",
                                     ctx.session_id, detail);
                }
            }
            result.is_error = true;
            result.content_text = ctx.ResolveToolReferences(kUnavailableText);
            return result;
        };
        if (ctx.tool_config == nullptr) {
            return unavailable("the active agent declares no tool_config.node.output_schema");
        }
        NodeConfig config;
        std::shared_ptr<const CompiledSchema> schema;
        try {
            config = ParseNodeConfig(*ctx.tool_config);
            if (!config.output_schema) {
                return unavailable("the active agent declares no tool_config.node.output_schema");
            }
            if (config.result == ResultMode::kStructuredOutput) {
                // Not the operator's to fix: the preset says where its result
                // goes, and the model only called the wrong exit.
                result.is_error = true;
                result.content_text = ctx.ResolveToolReferences(kReplyInsteadText);
                return result;
            }
            schema = schemas_->Get(*config.output_schema);
        } catch (const std::exception& error) {
            return unavailable(std::string("the active agent's tool_config.node is invalid: ") +
                               error.what());
        }

        // On the last round the refusal would end the turn with no result at
        // all: the submit is taken, and the work it leaves is stopped (below).
        std::vector<tools::RunningBackgroundTask> running;
        if (ctx.running_tasks) running = ctx.running_tasks();
        if (!running.empty() && !ctx.final_round) {
            result.is_error = true;
            result.content_text = RunningWorkRefusal(running, ctx);
            return result;
        }

        const auto violations = schema->Validate(input);
        if (!violations.empty()) {
            result.is_error = true;
            result.content_text =
                "The result does not match the required schema; nothing was submitted. "
                "Fix these and call submit_result again:\n" +
                FormatViolations(violations);
            return result;
        }
        result.content_text = "Result accepted.";
        result.turn_result = input;
        if (!running.empty()) {
            // It would die with the session anyway; stopped now, it does not
            // outlive a result that no longer waits for it. A child session
            // (its producer says so, whatever its tool is called) is not
            // reached by the stop and finishes on its own.
            if (ctx.stop_background_work) ctx.stop_background_work();
            std::vector<tools::RunningBackgroundTask> stopped;
            std::vector<tools::RunningBackgroundTask> left;
            for (const auto& task : running) {
                (task.kind == tools::BackgroundTaskKind::kSession ? left : stopped).push_back(task);
            }
            if (!stopped.empty()) {
                result.content_text +=
                    " Background work still running was stopped:" + ListTasks(stopped);
            }
            if (!left.empty()) {
                result.content_text +=
                    "\nSubagents still running finish on their own:" + ListTasks(left);
            }
        }
        return result;
    }

private:
    tools::ToolSpec spec_;
    std::shared_ptr<SchemaCache> schemas_;
    std::mutex logged_mu_;     // execute runs on several sessions' threads
    std::string last_logged_;  // the last unavailability logged, to log each once
};

}  // namespace

std::unique_ptr<tools::Tool> MakeSubmitResultTool(std::shared_ptr<SchemaCache> schemas) {
    return std::make_unique<SubmitResultTool>(std::move(schemas));
}

llm::ToolDefinition BuildSubmitResultDefinition(const agent::PresetToolContext& context,
                                                SchemaCache& schemas) {
    llm::ToolDefinition withheld;  // empty name: the preset does not get the tool
    const nlohmann::json* slice = FindNodeSlice(context.preset.tool_config);
    if (slice == nullptr) return withheld;

    const auto fail = [&](const std::string& what) {
        return std::invalid_argument("agent preset '" + context.preset_key + "': " + what);
    };
    NodeConfig config;
    try {
        config = ParseNodeConfig(*slice);
    } catch (const std::exception& error) {
        throw fail(error.what());
    }
    // Both schemas compile HERE, at resolve time: a broken contract fails the
    // preset when it is selected, not on the first turn or the first submit.
    if (config.input_schema) {
        try {
            schemas.Get(*config.input_schema);
        } catch (const std::exception& error) {
            throw fail(std::string("tool_config.node.input_schema is not a valid JSON Schema: ") +
                       error.what());
        }
    }
    if (!config.output_schema) return withheld;
    try {
        schemas.Get(*config.output_schema);
    } catch (const std::exception& error) {
        throw fail(std::string("tool_config.node.output_schema is not a valid JSON Schema: ") +
                   error.what());
    }
    // The final reply carries the result there (response_format.cpp).
    if (config.result == ResultMode::kStructuredOutput) return withheld;

    llm::ToolDefinition definition;
    definition.name = kSubmitToolName;
    definition.description = Description(config.description);
    definition.input_schema = *config.output_schema;
    // Constrained decoding where the provider can do it; submit_result's own
    // validation enforces the contract either way.
    definition.strict = IsStrictCompatible(*config.output_schema);
    return definition;
}

}  // namespace minimal::node
