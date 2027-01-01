#include "estimate_counter.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <variant>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::tokens_estimate {

EstimateConfig ParseEstimateConfig(const nlohmann::json& config) {
    EstimateConfig out;
    config::Reader reader(config, common::PluginConfigLabel(common::kPluginConfigDirName,
                                                            "tokens-estimate"));
    reader.Describe("bytes_per_token",
                    {"Serialized bytes counted as one token. Lower counts more tokens for the "
                     "same text (dense output, CJK); the backend's reports correct the rest."});
    out.bytes_per_token = reader.Int("bytes_per_token", out.bytes_per_token, kMinBytesPerToken,
                                     kMaxBytesPerToken);
    reader.Finish();
    return out;
}

std::int64_t JsonSizeEstimate(const nlohmann::json& value) {
    switch (value.type()) {
        case nlohmann::json::value_t::string:
            return static_cast<std::int64_t>(value.get_ref<const std::string&>().size()) + 2;
        case nlohmann::json::value_t::object: {
            std::int64_t total = 2;  // {}
            for (const auto& [key, child] : value.items()) {
                total += static_cast<std::int64_t>(key.size()) + 4;  // "key":,
                total += JsonSizeEstimate(child);
            }
            return total;
        }
        case nlohmann::json::value_t::array: {
            std::int64_t total = 2;  // []
            for (const auto& child : value) total += JsonSizeEstimate(child) + 1;
            return total;
        }
        case nlohmann::json::value_t::null:
            return static_cast<std::int64_t>(std::string_view("null").size());
        case nlohmann::json::value_t::boolean:
            return static_cast<std::int64_t>(
                std::string_view(value.get<bool>() ? "true" : "false").size());
        default:
            return kJsonNumberBytes;  // numbers, binary
    }
}

std::int64_t EstimateBytes(const std::optional<std::string>& system,
                           std::span<const llm::ToolDefinition> tools,
                           std::span<const llm::Message> messages) {
    std::int64_t bytes = system ? static_cast<std::int64_t>(system->size()) : 0;
    for (const auto& def : tools) {
        bytes += static_cast<std::int64_t>(def.name.size() + def.description.size());
        bytes += JsonSizeEstimate(def.input_schema);
    }
    for (const auto& message : messages) {
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                bytes += static_cast<std::int64_t>(text->text.size());
            } else if (const auto* thinking = std::get_if<llm::ThinkingBlock>(&block)) {
                // provider_data rides the request back beside the text
                // (OpenRouter's reasoning_details; encrypted reasoning has no
                // text at all), so it fills the window too.
                bytes += static_cast<std::int64_t>(thinking->text.size());
                if (thinking->provider_data) {
                    bytes += static_cast<std::int64_t>(thinking->provider_data->size());
                }
            } else if (const auto* use = std::get_if<llm::ToolUseBlock>(&block)) {
                // Sized, not serialized: dump() would build the whole input
                // as a string only to read its size.
                bytes += static_cast<std::int64_t>(use->name.size()) + JsonSizeEstimate(use->input);
            } else if (const auto* result = std::get_if<llm::ToolResultBlock>(&block)) {
                for (const auto& item : result->content) {
                    if (const auto* text = std::get_if<llm::TextBlock>(&item)) {
                        bytes += static_cast<std::int64_t>(text->text.size());
                    }
                }
            }
        }
    }
    return bytes;
}

std::optional<std::int64_t> EstimateCounter::Count(const llm::TokenCountInput& input) const {
    // Rounded up: core counts per message and sums, and a floor per span
    // would sum short of the whole and count a short message as nothing.
    const std::int64_t ratio = std::max<std::int64_t>(config_.bytes_per_token, 1);
    return (EstimateBytes(input.system, input.tools, input.messages) + ratio - 1) / ratio;
}

}  // namespace minimal::tokens_estimate
