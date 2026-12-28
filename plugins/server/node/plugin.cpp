// node -- an agent preset as a pipeline step with JSON contracts.
//
// A preset becomes a node by declaring `tool_config: {node: {input_schema,
// output_schema}}` (node_config.hpp). The plugin then owns both ends:
//
//   input   a turn gate parses the prompt as JSON and validates it against
//           input_schema before anything runs; a violation rejects the turn
//           (StopReason::Rejected -- `minimal -p -` exits 65).
//   output  the `submit_result` tool advertises output_schema as its input
//           schema (a preset definition builder), validates every call
//           against it, and a valid call finishes the turn with the input as
//           the turn's structured result (ToolResult::turn_result --
//           `minimal --output-format result` prints it alone).
//           `report_failure` ends it as failed instead. A preset with an
//           output_schema gets both whatever its `tools:` says (implied
//           tools): a node missing either has no way to end its task.
//           With `result: structured_output` the final reply is the result
//           instead (response_format.hpp): output_schema rides the requests
//           as the provider's structured outputs, the reply's text is
//           validated here, and report_failure stays.
//
// Pair it with `tool_choice: final` or `required` in the preset so the model
// cannot end the turn in prose: the only way out is submit_result,
// report_failure or the turn ceiling. (Not in structured_output, whose turn
// ends in the reply: core refuses the pair.) Core knows nothing about schemas; every
// contract decision is here.

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "permission.hpp"

#include <memory>

#include "contract_service.hpp"
#include "input_gate.hpp"
#include "node_config.hpp"
#include "report_failure_tool.hpp"
#include "response_format.hpp"
#include "schema_cache.hpp"
#include "submit_result_tool.hpp"

namespace {

// One cache for the tool, its builder, the gate and the contract service: a
// schema compiles once.
std::shared_ptr<minimal::node::SchemaCache> Schemas() {
    static const auto schemas = std::make_shared<minimal::node::SchemaCache>();
    return schemas;
}

// Process lifetime, like the plugin handle: Provided by pointer.
minimal::node::ContractService& Contracts() {
    static const auto service = minimal::node::MakeContractService(Schemas());
    return *service;
}

}  // namespace

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS(minimal::node::kPluginName)

void minimal_plugin_register_tools(minimal::tools::ToolRegistry& registry,
                                   const minimal::plugins::PluginRegistrationContext& context) {
    (void)context;  // configured per preset (tool_config.node), not in plugins.d
    registry.Register(minimal::node::MakeSubmitResultTool(Schemas()));
    registry.Register(minimal::node::MakeReportFailureTool());
}

void minimal_plugin_register_preset_extensions(
    minimal::agent::PresetExtensionRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    (void)context;
    registry.AddDefinitionBuilder(
        minimal::node::kSubmitToolName,
        [schemas = Schemas()](const minimal::agent::PresetToolContext& preset) {
            return minimal::node::BuildSubmitResultDefinition(preset, *schemas);
        });
    registry.AddDefinitionBuilder(minimal::node::kFailureToolName,
                                  [](const minimal::agent::PresetToolContext& preset) {
                                      return minimal::node::BuildReportFailureDefinition(preset);
                                  });
    registry.AddImpliedTools([](const minimal::agent::PresetToolContext& preset) {
        return minimal::node::ImpliedTools(preset.preset.tool_config);
    });
    // result: structured_output -- the final reply is the result.
    registry.AddPromptAppendix([](const minimal::agent::PresetToolContext& preset) {
        return minimal::node::ResponseBrief(preset);
    });
    registry.AddResponseFormat(
        [schemas = Schemas()](const minimal::agent::PresetToolContext& preset) {
            return minimal::node::BuildResponseFormat(preset, schemas);
        });
}

void minimal_plugin_register_turn_gates(minimal::agent::TurnGateRegistry& registry,
                                        const minimal::plugins::PluginRegistrationContext& context) {
    (void)context;
    registry.Register(minimal::node::MakeInputGate(Schemas()));
}

// The node contracts another plugin reads (minimal/ext/node/contracts.hpp).
void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext& context) {
    (void)context;
    registry.Provide(std::string(minimal::node::kContractServiceName), &Contracts());
}

// The permissions of this plugin's tools (permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& /*context*/) {
    registry.RegisterSpec(minimal::node::MakePermissionSpec());
}

}  // extern "C"
