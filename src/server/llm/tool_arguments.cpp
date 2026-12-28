#include "minimal/llm/tool_arguments.hpp"

#include <algorithm>
#include <cstddef>
#include <string>

#include <nlohmann/json.hpp>

#include "minimal/llm/json_depth.hpp"
#include "minimal/llm/json_policy.hpp"

namespace minimal::llm {

void MarkToolInputTooDeep(ToolUseBlock& block) {
    block.input = nlohmann::json::object();
    block.input_too_deep = true;
    block.malformed_input = "more than " + std::to_string(kMaxJsonDepth) +
                            " levels of nested objects and arrays; the limit is " +
                            std::to_string(kMaxJsonDepth);
}

void ParseToolArguments(ToolUseBlock& block, std::string_view arguments) {
    block.input = nlohmann::json::object();
    block.malformed_input.reset();
    block.input_too_deep = false;
    if (arguments.empty()) return;
    if (!JsonDepthWithinLimit(arguments)) {
        MarkToolInputTooDeep(block);
        return;
    }
    try {
        block.input = nlohmann::json::parse(arguments);
    } catch (const nlohmann::json::parse_error& error) {
        // nlohmann's message leads with its own error id and a line/column
        // the byte offset below states better; the reason follows ": ".
        std::string_view reason = error.what();
        if (const auto column = reason.find("column "); column != std::string_view::npos) {
            if (const auto colon = reason.find(": ", column); colon != std::string_view::npos) {
                reason.remove_prefix(colon + 2);
            }
        }
        // `byte` counts from 1 and may point one past the end at a cut.
        const std::size_t at = std::min<std::size_t>(error.byte, arguments.size());
        block.malformed_input = "parsing stopped at byte " + std::to_string(at) + " of " +
                                std::to_string(arguments.size()) + " received: " +
                                std::string(reason);
    }
}

}  // namespace minimal::llm
