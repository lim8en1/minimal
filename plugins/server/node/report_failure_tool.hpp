#pragma once

// report_failure: a node's way to say its task cannot be done. The contract
// (output_schema) holds for every result submit_result accepts, so the only
// honest exit for "the input does not support a result" is a failure that is
// reported AS a failure -- not a value shaped to pass the schema.

#include <memory>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::node {

std::unique_ptr<tools::Tool> MakeReportFailureTool();

// Offered exactly where submit_result is: a preset whose node options declare
// an output_schema, which gets both whatever its node entry's enabled_tools
// says (the plugin implies them). Empty name otherwise (withheld).
llm::ToolDefinition BuildReportFailureDefinition(const agent::PresetToolContext& context);

}  // namespace minimal::node
