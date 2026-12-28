#pragma once

// The node plugin's slice of an agent preset: `tool_config: {node: {...}}`.
//
//   input_schema   JSON Schema the turn's prompt must satisfy, parsed as JSON
//                  (checked by the input gate before anything runs)
//   output_schema  JSON Schema of the run's result: becomes submit_result's
//                  input_schema, and every submission is validated against it;
//                  the preset gets submit_result and report_failure with it
//   description    optional extra text for submit_result's description (in
//                  structured_output: for the brief on the final reply)
//   result         how the result comes back: "tool_call" (the default) through
//                  submit_result, or "structured_output" as the final reply's
//                  text, decoded under the provider's native structured outputs
//                  and validated against output_schema (it needs one)
//
// Either schema may be omitted. A preset with no `node` slice is not a node
// and the plugin does nothing for it.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "schema_cache.hpp"

namespace minimal::node {

inline constexpr const char* kNamespace = "node";
// The plugin's name: the prefix of its tools' qualified permission keys.
inline constexpr const char* kPluginName = "node";
inline constexpr const char* kSubmitToolName = "submit_result";
inline constexpr const char* kFailureToolName = "report_failure";

enum class ResultMode { kToolCall, kStructuredOutput };

struct NodeConfig {
    std::optional<nlohmann::json> input_schema;
    std::optional<nlohmann::json> output_schema;
    std::string description;
    ResultMode result = ResultMode::kToolCall;
};

// Parses a `node` slice. Throws std::invalid_argument naming the problem: a
// non-object slice, an unknown key, a schema that is not a JSON object, a
// description that is not a string, a result mode it does not know, or
// structured_output without an output_schema.
NodeConfig ParseNodeConfig(const nlohmann::json& slice);

// The preset's node slice, or nullptr when it declares none.
const nlohmann::json* FindNodeSlice(const nlohmann::json& tool_config);

// Whether a preset's tool_config makes it a node that submits a result: a
// well-formed node slice with an output_schema. A malformed slice answers
// false; submit_result's builder reports it as the preset's resolve error.
bool DeclaresOutputSchema(const nlohmann::json& tool_config);

// The preset's well-formed node slice, or nullopt (none, or malformed: the
// builders report that as the preset's resolve error).
std::optional<NodeConfig> ParsedNodeConfig(const nlohmann::json& tool_config);

// The tools the plugin implies for a preset (PresetExtensionRegistry::
// AddImpliedTools): submit_result and report_failure for a node with an
// output_schema, which has no way to end its task without either --
// report_failure alone in structured_output, whose result is the final
// reply; nothing otherwise.
std::vector<std::string> ImpliedTools(const nlohmann::json& tool_config);

}  // namespace minimal::node
