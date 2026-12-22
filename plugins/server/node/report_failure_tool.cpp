#include "report_failure_tool.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "node_config.hpp"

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

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        (void)ctx;
        tools::ToolResult result;
        const auto reason = input.is_object() ? input.find("reason") : input.end();
        if (!input.is_object() || reason == input.end() || !reason->is_string() ||
            reason->get<std::string>().find_first_not_of(" \t\r\n") == std::string::npos) {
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
    llm::ToolDefinition withheld;  // empty name: the preset does not get the tool
    const nlohmann::json* slice = FindNodeSlice(context.preset.tool_config);
    if (slice == nullptr) return withheld;
    try {
        if (!ParseNodeConfig(*slice).output_schema) return withheld;
    } catch (const std::exception&) {
        // submit_result's builder reports a malformed slice as the preset's
        // resolve error; this one only decides whether to offer the tool.
        return withheld;
    }
    llm::ToolDefinition definition = MakeSpec().definition;
    definition.strict = true;  // closed and fully required
    return definition;
}

bool GrantsReportFailure(const agent::PresetToolContext& context) {
    // A preset names a tool by its permission key: the bare name, or
    // "node.report_failure" when another plugin registers the name too.
    const std::string qualified = std::string(kPluginName) + "." + kFailureToolName;
    const auto grants = [&qualified](const std::vector<std::string>& allowed) {
        return std::find_if(allowed.begin(), allowed.end(), [&qualified](const std::string& name) {
                   return name == "*" || name == kFailureToolName || name == qualified;
               }) != allowed.end();
    };
    // On the spawn path the builder runs before the subagent manager
    // intersects the child's tools with the parent's, so context.preset.tools
    // is still the child preset's own list. Under that intersection ("*" is
    // identity on either side) a name survives exactly when both lists grant
    // it, so checking both here gives the list the request will be built from.
    return grants(context.preset.tools) &&
           (context.parent == nullptr || grants(context.parent->tools));
}

}  // namespace minimal::node
