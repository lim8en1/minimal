#pragma once

// The node plugin's options in an agent preset: `plugins: {node: {options:
// {...}}}`.
//
//   input_schema   JSON Schema the turn's prompt must satisfy, parsed as JSON
//                  (checked by the input gate before anything runs)
//   output_schema  JSON Schema of the run's result: becomes submit_result's
//                  input_schema, and every submission is validated against it;
//                  the preset gets submit_result and report_failure with it
//   description    optional extra text for submit_result's description
//
// Either schema may be omitted. A preset that gives no node options is not a
// node and the plugin does nothing for it.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "schema_cache.hpp"

namespace minimal::node {

// The plugin's name: its entry in a preset's plugins map, and the prefix of
// its tools' qualified permission keys.
inline constexpr const char* kPluginName = "node";
inline constexpr const char* kSubmitToolName = "submit_result";
inline constexpr const char* kFailureToolName = "report_failure";

struct NodeConfig {
    std::optional<nlohmann::json> input_schema;
    std::optional<nlohmann::json> output_schema;
    std::string description;
};

// Parses the node options. Throws std::invalid_argument naming the problem:
// non-object options, an unknown key, a schema that is not a JSON object, a
// description that is not a string.
NodeConfig ParseNodeConfig(const nlohmann::json& options);

// Whether the node options (null: none) make the preset a node that submits
// a result: well-formed options with an output_schema. Malformed ones answer
// false; submit_result's builder reports them as the preset's resolve error.
bool DeclaresOutputSchema(const nlohmann::json* options);

// The tools the plugin implies for a preset (PresetExtensionRegistry::
// AddImpliedTools): submit_result and report_failure for a node with an
// output_schema, which has no way to end its task without either; nothing
// otherwise.
std::vector<std::string> ImpliedTools(const nlohmann::json* options);

}  // namespace minimal::node
