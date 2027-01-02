#include "contract_service.hpp"

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "node_config.hpp"

namespace minimal::node {
namespace {

class NodeContracts final : public ContractService {
public:
    explicit NodeContracts(std::shared_ptr<common::SchemaCache> schemas)
        : schemas_(std::move(schemas)) {}

    std::optional<NodeContract> ContractOf(const config::PresetStates& states) const override {
        // This plugin's own state only.
        const NodeState* state = NodeStateOf(config::PresetStateOf(states, kPluginName));
        if (state == nullptr) return std::nullopt;
        return NodeContract{state->config.input_schema, state->config.output_schema};
    }

    // The input gate's check, minus the parse: a caller hands a value.
    std::string CheckInput(const nlohmann::json& schema,
                           const nlohmann::json& input) const override {
        try {
            const auto violations = schemas_->Get(schema)->Validate(input);
            return violations.empty() ? std::string() : common::FormatViolations(violations);
        } catch (const std::exception& e) {
            return std::string("the input schema is not a valid draft-7 schema: ") + e.what();
        }
    }

    // The input gate's rendering, on a value the caller has checked.
    NodePrompt PromptFor(const config::PresetStates& states,
                         const nlohmann::json& input) const override {
        const NodeState* state = NodeStateOf(config::PresetStateOf(states, kPluginName));
        if (state == nullptr) return {};
        try {
            return NodePrompt{RenderInputPrompt(*state, input), {}};
        } catch (const std::invalid_argument& e) {
            return NodePrompt{std::nullopt, e.what()};
        }
    }

private:
    std::shared_ptr<common::SchemaCache> schemas_;
};

}  // namespace

std::unique_ptr<ContractService> MakeContractService(
    std::shared_ptr<common::SchemaCache> schemas) {
    return std::make_unique<NodeContracts>(std::move(schemas));
}

}  // namespace minimal::node
