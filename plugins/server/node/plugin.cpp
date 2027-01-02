// node -- an agent preset as a pipeline step with JSON contracts.
//
// A preset becomes a node by giving this plugin options: `plugins: {node:
// {options: {input_schema, output_schema}}}` (node_config.hpp). The plugin then owns both ends:
//
//   input   a turn gate parses the prompt as JSON and validates it against
//           input_schema before anything runs; a violation rejects the turn
//           (StopReason::Rejected -- `minimal run -` exits 65). With an
//           input_template the gate replaces the prompt with the input
//           rendered through it; the contract service renders a child's the
//           same way.
//   output  the `submit_result` tool advertises output_schema as its input
//           schema (a preset definition builder), validates every call
//           against it, and a valid call finishes the turn with the input as
//           the turn's structured result (ToolResult::turn_result --
//           `minimal run --output-format result` prints it alone).
//           `report_failure` ends it as failed instead. A preset with an
//           output_schema gets both whatever its enabled_tools says (implied
//           tools): a node missing either has no way to end its task.
//
// Pair it with `tool_choice: final` or `required` in the preset so the model
// cannot end the turn in prose: the only way out is submit_result,
// report_failure or the turn ceiling. Core knows nothing about schemas; every
// contract decision is here.

#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/common/json_schema.hpp"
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
#include "submit_result_tool.hpp"

namespace {

// One cache for the state binder and the contract service: a schema two
// presets share compiles once.
std::shared_ptr<minimal::common::SchemaCache> Schemas() {
    static const auto schemas = std::make_shared<minimal::common::SchemaCache>();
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
    (void)context;  // configured per preset (its options), not in plugins.d
    registry.Register(minimal::node::MakeSubmitResultTool());
    registry.Register(minimal::node::MakeReportFailureTool());
}

void minimal_plugin_register_preset_extensions(
    minimal::agent::PresetExtensionRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    (void)context;
    // A preset's contract, parsed and compiled once when it resolves: what
    // the tools, their definitions, the input gate and the contract service
    // read.
    registry.SetStateBinder(minimal::node::MakeNodeBinder(Schemas()));
    registry.AddDefinitionBuilder(minimal::node::kSubmitToolName,
                                  [](const minimal::agent::PresetToolContext& preset) {
                                      return minimal::node::BuildSubmitResultDefinition(preset);
                                  });
    registry.AddDefinitionBuilder(minimal::node::kFailureToolName,
                                  [](const minimal::agent::PresetToolContext& preset) {
                                      return minimal::node::BuildReportFailureDefinition(preset);
                                  });
    registry.AddImpliedTools([](const minimal::agent::PresetToolContext& preset) {
        return minimal::node::ImpliedTools(minimal::node::NodeStateOf(preset.preset_state));
    });
}

void minimal_plugin_register_turn_gates(minimal::agent::TurnGateRegistry& registry,
                                        const minimal::plugins::PluginRegistrationContext& context) {
    (void)context;
    registry.Register(minimal::node::MakeInputGate());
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
