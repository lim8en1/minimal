#include "anthropic_thinking.hpp"

#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/llm/json_depth.hpp"

namespace minimal::provider_anthropic {
namespace {

constexpr const char* kSignatureKey = "signature";
constexpr const char* kDataKey = "data";

// Only a non-empty string is a record: an empty signature verifies nothing
// and an empty blob replays nothing.
std::optional<std::string> StringField(const nlohmann::json& record, const char* key) {
    const auto field = record.find(key);
    if (field == record.end() || !field->is_string() || field->get_ref<const std::string&>().empty()) {
        return std::nullopt;
    }
    return field->get<std::string>();
}

// The record as text. The API's bytes went through a lenient parse, so they
// may not be valid UTF-8: replaced, not thrown, as the request builder does
// (a mangled signature is refused by the API, not by a crash here).
std::string Dump(const char* key, std::string value) {
    return nlohmann::json{{key, std::move(value)}}.dump(-1, ' ', false,
                                                        nlohmann::json::error_handler_t::replace);
}

}  // namespace

llm::ThinkingBlock SignedThinking(std::string text, std::optional<std::string> signature) {
    llm::ThinkingBlock block;
    block.text = std::move(text);
    if (signature && !signature->empty()) block.provider_data = Dump(kSignatureKey, std::move(*signature));
    return block;
}

llm::ThinkingBlock RedactedThinking(std::string data) {
    llm::ThinkingBlock block;
    if (!data.empty()) block.provider_data = Dump(kDataKey, std::move(data));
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
