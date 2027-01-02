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
//   input_template a template (common/template.hpp) the validated input is
//                  rendered through, as `input`: the text is the prompt the
//                  run receives. Needs input_schema: it renders what that
//                  schema admits.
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
#include "minimal/common/template.hpp"

namespace minimal::node {

// The plugin's name: its entry in a preset's plugins map, and the prefix of
// its tools' qualified permission keys.
inline constexpr const char* kPluginName = "node";
inline constexpr const char* kSubmitToolName = "submit_result";
inline constexpr const char* kFailureToolName = "report_failure";
// What input_template calls the input: `{{ input.field }}`.
inline constexpr const char* kTemplateInputName = "input";

struct NodeConfig {
    std::optional<nlohmann::json> input_schema;
    std::optional<nlohmann::json> output_schema;
    std::string description;
    std::optional<std::string> input_template;
};

// Parses the node options. Throws std::invalid_argument naming the problem:
// non-object options, an unknown key, a schema that is not a JSON object, a
// description or template that is not a string, a template without an input
// schema.
NodeConfig ParseNodeConfig(const nlohmann::json& options);

// A preset's node contract as its resolve bound it (the plugin's state,
// config/preset_state.hpp): the options parsed, each schema and the
// template compiled once.
struct NodeState {
    NodeConfig config;
    std::shared_ptr<const common::CompiledSchema> input_schema;   // null: none declared
    std::shared_ptr<const common::CompiledSchema> output_schema;  // null: none declared
    std::optional<common::Template> input_template;               // nullopt: none declared
};

// The plugin's state binder (agent::PresetStateBinder): a NodeState for a
// preset that gives node options, none (null) for one that does not. Both
// schemas and the template compile HERE, so a broken contract fails the
// preset when it resolves, not on the first turn or the first submit:
// malformed options, a schema or a template that does not compile throw,
// naming the key (and the template's line:col).
agent::PresetStateBinder MakeNodeBinder(std::shared_ptr<common::SchemaCache> schemas);

// The prompt a run of the node receives for `input`, which its input schema
// has admitted: `input` rendered through the input template, or nullopt for
// a node without one (the input is its own prompt, as sent). Throws
// std::invalid_argument saying why the input does not render -- a name it
// does not define (with the template's line:col), output past the cap, or
// an empty prompt -- for the caller to report as an input error.
std::optional<std::string> RenderInputPrompt(const NodeState& state, const nlohmann::json& input);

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
