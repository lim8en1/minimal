#pragma once

// `result: structured_output`: the node's result is its final reply, not a
// submit_result call. The plugin hands core a response format
// (AgentPreset::response_format): output_schema rides the requests as the
// provider's native structured outputs, and the text of the reply that ends
// the turn is parsed and validated against it here -- valid, it is the turn's
// result; anything else fails the turn with why. report_failure stays the
// exit for a task the input does not support, and a brief in the system
// prompt says what the final reply is.

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/llm/context_section.hpp"

#include "schema_cache.hpp"

namespace minimal::node {

// The name the schema is sent under (OpenAI's json_schema.name).
inline constexpr const char* kResponseSchemaName = "result";

// The preset's response format: nullopt unless its node slice says
// `result: structured_output`. The output schema compiled by submit_result's
// builder (the same cache) is the one the verdict validates against. Throws
// std::invalid_argument naming the preset for a malformed slice or schema.
std::optional<agent::ResponseFormat> BuildResponseFormat(const agent::PresetToolContext& context,
                                                         std::shared_ptr<SchemaCache> schemas);

// The system-prompt brief for a structured_output node: what its final reply
// is, the schema it validates against, and the failure exit. Empty for any
// other preset.
std::vector<llm::ContextSection> ResponseBrief(const agent::PresetToolContext& context);

// The verdict on a final reply's text: parsed as JSON (surrounding
// whitespace, or one code fence around the whole of it, allowed) and
// validated against `schema`.
agent::ResponseVerdict JudgeReply(std::string_view text, const CompiledSchema& schema);

}  // namespace minimal::node
