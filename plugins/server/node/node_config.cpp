#include "node_config.hpp"

#include <stdexcept>

namespace minimal::node {

NodeConfig ParseNodeConfig(const nlohmann::json& slice) {
    if (!slice.is_object()) {
        throw std::invalid_argument("tool_config.node must be a map");
    }
    NodeConfig config;
    for (const auto& [key, value] : slice.items()) {
        if (key == "input_schema" || key == "output_schema") {
            if (!value.is_object()) {
                throw std::invalid_argument("tool_config.node." + key +
                                            " must be a JSON Schema object");
            }
            (key == "input_schema" ? config.input_schema : config.output_schema) = value;
        } else if (key == "result") {
            const std::string mode = value.is_string() ? value.get<std::string>() : std::string();
            if (mode == "tool_call") {
                config.result = ResultMode::kToolCall;
            } else if (mode == "structured_output") {
                config.result = ResultMode::kStructuredOutput;
            } else {
                throw std::invalid_argument(
                    "tool_config.node.result must be \"tool_call\" or \"structured_output\"");
            }
        } else if (key == "description") {
            if (!value.is_string()) {
                throw std::invalid_argument("tool_config.node.description must be a string");
            }
            config.description = value.get<std::string>();
        } else {
            throw std::invalid_argument(
                "tool_config.node: unknown key '" + key +
                "' (want input_schema, output_schema, description, result)");
        }
    }
    if (config.result == ResultMode::kStructuredOutput && !config.output_schema) {
        throw std::invalid_argument(
            "tool_config.node.result: structured_output needs an output_schema to hold the "
            "final reply to");
    }
    return config;
}

const nlohmann::json* FindNodeSlice(const nlohmann::json& tool_config) {
    if (!tool_config.is_object()) return nullptr;
    const auto it = tool_config.find(kNamespace);
    return it == tool_config.end() ? nullptr : &it.value();
}

std::optional<NodeConfig> ParsedNodeConfig(const nlohmann::json& tool_config) {
    const nlohmann::json* slice = FindNodeSlice(tool_config);
    if (slice == nullptr) return std::nullopt;
    try {
        return ParseNodeConfig(*slice);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool DeclaresOutputSchema(const nlohmann::json& tool_config) {
    const auto config = ParsedNodeConfig(tool_config);
    return config && config->output_schema.has_value();
}

std::vector<std::string> ImpliedTools(const nlohmann::json& tool_config) {
    const auto config = ParsedNodeConfig(tool_config);
    if (!config || !config->output_schema) return {};
    if (config->result == ResultMode::kStructuredOutput) return {kFailureToolName};
    return {kSubmitToolName, kFailureToolName};
}

}  // namespace minimal::node
