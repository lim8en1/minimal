#include "node_config.hpp"

#include <stdexcept>
#include <string>
#include <utility>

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
            // The output schema IS submit_result's parameters, which the
            // providers take only as an object schema: another root
            // resolved, then failed every request that offered the tool.
            if (key == "output_schema" &&
                (!value.contains("type") || value.at("type") != "object")) {
                throw std::invalid_argument(
                    "plugins: node: options.output_schema must have type: object at its root "
                    "(it becomes submit_result's parameters)");
            }
            (key == "input_schema" ? config.input_schema : config.output_schema) = value;
        } else if (key == "description") {
            if (!value.is_string()) {
                throw std::invalid_argument(
                    "plugins: node: options.description must be a string");
            }
            config.description = value.get<std::string>();
        } else if (key == "input_template") {
            if (!value.is_string()) {
                throw std::invalid_argument(
                    "plugins: node: options.input_template must be a string");
            }
            config.input_template = value.get<std::string>();
        } else {
            throw std::invalid_argument(
                "plugins: node: options: unknown key '" + key +
                "' (want input_schema, output_schema, description, input_template)");
        }
    }
    // The template renders the input the schema checked: without one, any
    // text is an input, and a prompt that is not JSON has nothing to render.
    if (config.input_template && !config.input_schema) {
        throw std::invalid_argument(
            "plugins: node: options.input_template needs an input_schema: it renders the "
            "input that schema admits");
    }
    return config;
}

agent::PresetStateBinder MakeNodeBinder(std::shared_ptr<common::SchemaCache> schemas) {
    return [schemas = std::move(schemas)](const agent::PresetStateContext& ctx)
               -> config::PresetState {
        if (ctx.options == nullptr) return nullptr;
        auto state = std::make_shared<NodeState>();
        state->config = ParseNodeConfig(*ctx.options);
        const auto compile = [&](const std::optional<nlohmann::json>& schema, const char* key) {
            if (!schema) return std::shared_ptr<const common::CompiledSchema>();
            try {
                return schemas->Get(*schema);
            } catch (const std::exception& error) {
                throw std::invalid_argument(std::string("plugins: node: options.") + key +
                                            " is not a valid JSON Schema: " + error.what());
            }
        };
        state->input_schema = compile(state->config.input_schema, "input_schema");
        state->output_schema = compile(state->config.output_schema, "output_schema");
        if (state->config.input_template) {
            try {
                state->input_template = common::Template::Compile(*state->config.input_template);
            } catch (const common::TemplateError& error) {
                throw std::invalid_argument(
                    std::string("plugins: node: options.input_template does not compile: ") +
                    error.what());
            }
        }
        return state;
    };
}

std::optional<std::string> RenderInputPrompt(const NodeState& state, const nlohmann::json& input) {
    if (!state.input_template) return std::nullopt;
    std::string prompt;
    try {
        // One name for the input whatever its type: a schema may admit an
        // array or a string as well as an object.
        prompt = state.input_template->Render(nlohmann::json{{kTemplateInputName, input}});
    } catch (const common::TemplateError& error) {
        throw std::invalid_argument(std::string("the input does not render into the agent's "
                                                "prompt: ") +
                                    error.what());
    }
    // A turn needs a prompt: the providers refuse a blank one.
    if (prompt.find_first_not_of(" \t\r\n\f\v") == std::string::npos) {
        throw std::invalid_argument("the input renders into an empty prompt for this agent");
    }
    return prompt;
}

std::vector<std::string> ImpliedTools(const NodeState* state) {
    if (state == nullptr || !state->output_schema) return {};
    return {kSubmitToolName, kFailureToolName};
}

}  // namespace minimal::node
