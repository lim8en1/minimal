#include "contract_service.hpp"

#include <exception>
#include <optional>
#include <string>
#include <utility>

#include "node_config.hpp"

namespace minimal::node {
namespace {

class NodeContracts final : public ContractService {
public:
    explicit NodeContracts(std::shared_ptr<SchemaCache> schemas) : schemas_(std::move(schemas)) {}

    std::optional<NodeContract> ContractOf(const config::PresetPlugins& plugins) const override {
        // This plugin's own entry only.
        const nlohmann::json* options = config::PresetOptionsOf(plugins, kPluginName);
        if (options == nullptr) return std::nullopt;
        try {
            NodeConfig config = ParseNodeConfig(*options);
            return NodeContract{std::move(config.input_schema), std::move(config.output_schema)};
        } catch (const std::exception&) {
            return std::nullopt;  // the preset's own resolve reports it
        }
    }

    // The input gate's check, minus the parse: a caller hands a value.
    std::string CheckInput(const nlohmann::json& schema,
                           const nlohmann::json& input) const override {
        try {
            const auto violations = schemas_->Get(schema)->Validate(input);
            return violations.empty() ? std::string() : FormatViolations(violations);
        } catch (const std::exception& e) {
            return std::string("the input schema is not a valid draft-7 schema: ") + e.what();
        }
    }

private:
    std::shared_ptr<SchemaCache> schemas_;
};

}  // namespace

std::unique_ptr<ContractService> MakeContractService(std::shared_ptr<SchemaCache> schemas) {
    return std::make_unique<NodeContracts>(std::move(schemas));
}

}  // namespace minimal::node
