#pragma once

// `submit_result`: the node's one way to finish. Its input schema IS the
// preset's output contract (the output_schema in its node options, swapped in per
// preset by the definition builder), and a valid call ends the turn with the
// input as the turn's structured result (tools::ToolResult::turn_result).

#include <memory>

#include "minimal/agent/preset_extensions.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::node {

std::unique_ptr<tools::Tool> MakeSubmitResultTool();

// The per-preset definition: the output schema as input_schema, strict when
// the schema allows it; an empty name (withheld) for a preset without one.
// A broken contract never reaches it: the preset's state binder refused it
// (node_config.hpp, MakeNodeBinder), and the preset did not resolve.
llm::ToolDefinition BuildSubmitResultDefinition(const agent::PresetToolContext& context);

}  // namespace minimal::node
