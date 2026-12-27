#include "anthropic_thinking.hpp"

#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/llm/json_depth.hpp"

namespace minimal::provider_anthropic {
namespace {

constexpr const char* kSignatureKey = "signature";
constexpr const char* kDataKey = "data";

std::optional<std::string> StringField(const nlohmann::json& record, const char* key) {
    const auto field = record.find(key);
    if (field == record.end() || !field->is_string()) return std::nullopt;
    return field->get<std::string>();
}

}  // namespace

llm::ThinkingBlock SignedThinking(std::string text, std::optional<std::string> signature) {
    llm::ThinkingBlock block;
    block.text = std::move(text);
    if (signature) block.provider_data = nlohmann::json{{kSignatureKey, std::move(*signature)}}.dump();
    return block;
}

llm::ThinkingBlock RedactedThinking(std::string data) {
    llm::ThinkingBlock block;
    block.provider_data = nlohmann::json{{kDataKey, std::move(data)}}.dump();
    return block;
}

ThinkingRecord ReadThinkingRecord(const llm::ThinkingBlock& block) {
    if (!block.provider_data || !llm::JsonDepthWithinLimit(*block.provider_data)) return {};
    const auto record =
        nlohmann::json::parse(*block.provider_data, nullptr, /*allow_exceptions=*/false);
    if (!record.is_object()) return {};
    return {StringField(record, kSignatureKey), StringField(record, kDataKey)};
}

}  // namespace minimal::provider_anthropic
