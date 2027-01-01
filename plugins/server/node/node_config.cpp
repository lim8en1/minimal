#include "node_config.hpp"

#include <stdexcept>

namespace minimal::node {

NodeConfig ParseNodeConfig(const nlohmann::json& options) {
    if (!options.is_object()) {
        throw std::invalid_argument("plugins: node: options must be a map");
    }
    NodeConfig config;
    for (const auto& [key, value] : options.items()) {
        if (key == "input_schema" || key == "output_schema") {
            if (!value.is_object()) {
                throw std::invalid_argument("plugins: node: options." + key +
                                            " must be a JSON Schema object");
            }
            (key == "input_schema" ? config.input_schema : config.output_schema) = value;
        } else if (key == "description") {
            if (!value.is_string()) {
                throw std::invalid_argument(
                    "plugins: node: options.description must be a string");
            }
            config.description = value.get<std::string>();
        } else {
            throw std::invalid_argument("plugins: node: options: unknown key '" + key +
                                        "' (want input_schema, output_schema, description)");
        }
    }
    return config;
}

bool DeclaresOutputSchema(const nlohmann::json* options) {
    if (options == nullptr) return false;
    try {
        return ParseNodeConfig(*options).output_schema.has_value();
    } catch (const std::exception&) {
        return false;
    }
}

std::vector<std::string> ImpliedTools(const nlohmann::json* options) {
    if (!DeclaresOutputSchema(options)) return {};
    return {kSubmitToolName, kFailureToolName};
}

}  // namespace minimal::node
