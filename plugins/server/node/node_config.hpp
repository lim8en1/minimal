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

#include "minimal/agent/preset_extensions.hpp"

#include "minimal/common/json_schema.hpp"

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

// A preset's node contract as its resolve bound it (the plugin's state,
// config/preset_state.hpp): the options parsed, each schema compiled once.
struct NodeState {
    NodeConfig config;
    std::shared_ptr<const common::CompiledSchema> input_schema;   // null: none declared
    std::shared_ptr<const common::CompiledSchema> output_schema;  // null: none declared
};

// The plugin's state binder (agent::PresetStateBinder): a NodeState for a
// preset that gives node options, none (null) for one that does not. Both
// schemas compile HERE, so a broken contract fails the preset when it
// resolves, not on the first turn or the first submit: malformed options or
// a schema that does not compile throw, naming the key.
agent::PresetStateBinder MakeNodeBinder(std::shared_ptr<common::SchemaCache> schemas);

// The state a preset bound (ToolContext::preset_state and its siblings), or
// null when it is no node.
inline const NodeState* NodeStateOf(const void* preset_state) {
    return static_cast<const NodeState*>(preset_state);
}

// The tools the plugin implies for a preset (PresetExtensionRegistry::
// AddImpliedTools): submit_result and report_failure for a node with an
// output_schema, which has no way to end its task without either; nothing
// otherwise.
std::vector<std::string> ImpliedTools(const NodeState* state);

}  // namespace minimal::node
