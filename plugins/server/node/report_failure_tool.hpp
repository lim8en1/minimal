#pragma once

// report_failure: a node's way to say its task cannot be done. The contract
// (output_schema) holds for every result submit_result accepts, so the only
// honest exit for "the input does not support a result" is a failure that is
// reported AS a failure -- not a value shaped to pass the schema.

#include <memory>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::node {

inline constexpr const char* kFailureToolName = "report_failure";

std::unique_ptr<tools::Tool> MakeReportFailureTool();

// Offered exactly where submit_result is: a preset declaring
// tool_config.node.output_schema. Empty name otherwise (withheld). Reads only
// the preset's own config, never context.parent: whether a subagent keeps the
// tool is the spawn's tool intersection, applied after this.
llm::ToolDefinition BuildReportFailureDefinition(const agent::PresetToolContext& context);

// Whether the request built for this preset will carry report_failure: its
// resolved allowed list grants it -- "*", the bare name, or the qualified
// "node.report_failure" (`plugins:` groups are already expanded into it) -- and, for a subagent, so does the parent's -- the child's list is
// intersected with the parent's after resolve. submit_result names it only
// then.
bool GrantsReportFailure(const agent::PresetToolContext& context);

}  // namespace minimal::node
