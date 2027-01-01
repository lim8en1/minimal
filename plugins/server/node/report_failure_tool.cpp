#include "report_failure_tool.hpp"

#include <string>

#include "node_config.hpp"

#include "minimal/agent/agent_preset.hpp"

namespace minimal::node {
namespace {

constexpr const char* kDescription =
    "Report that this task cannot be done, and why: the task's input lacks what the task "
    "needs, or no honest result fits the result's schema. The call ends the task as "
    "FAILED, and the reason reaches whoever ran it. Use it instead of submitting a "
    "made-up value or one shaped only to pass the schema.";

nlohmann::json Schema() {
    return nlohmann::json{
        {"type", "object"},
        {"required", nlohmann::json::array({"reason"})},
        {"additionalProperties", false},
        {"properties",
         {{"reason",
           {{"type", "string"},
            {"description",
             "What is missing or wrong, specifically enough to act on (e.g. \"the text "
             "has line items but no grand total\"). Must contain text, not only whitespace."}}}}}};
}

tools::ToolSpec MakeSpec() {
    tools::ToolSpec spec;
    spec.name = kFailureToolName;
    // Same reasoning as submit_result: no side effect, and a headless node
    // (no human to ask) must be able to take this exit unprompted.
    spec.definition.name = kFailureToolName;
    spec.definition.description = kDescription;
    spec.definition.input_schema = Schema();
    return spec;
}

class ReportFailureTool final : public tools::Tool {
public:
    ReportFailureTool() : spec_(MakeSpec()) {}

    const tools::ToolSpec& spec() const override { return spec_; }
    bool ends_turn() const override { return true; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        (void)ctx;
        tools::ToolResult result;
        const auto reason = input.is_object() ? input.find("reason") : input.end();
        if (!input.is_object() || reason == input.end() || !reason->is_string() ||
            reason->get<std::string>().find_first_not_of(" \t\r\n\f\v") == std::string::npos) {
            result.is_error = true;
            result.content_text =
                "report_failure needs a \"reason\" string with text, not only whitespace.";
            return result;
        }
        result.content_text = "Failure reported.";
        result.turn_failure = reason->get<std::string>();
        return result;
    }

private:
    tools::ToolSpec spec_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeReportFailureTool() {
    return std::make_unique<ReportFailureTool>();
}

llm::ToolDefinition BuildReportFailureDefinition(const agent::PresetToolContext& context) {
    const NodeState* state = NodeStateOf(context.preset_state);
    if (state == nullptr || !state->output_schema) {
        return {};  // empty name: the preset does not get the tool
    }
    llm::ToolDefinition definition = MakeSpec().definition;
    definition.strict = true;  // closed and fully required
    return definition;
}

}  // namespace minimal::node
