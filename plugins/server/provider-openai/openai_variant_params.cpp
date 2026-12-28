#include "openai_variant_params.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "openai_dialects.hpp"
#include "openai_model_catalog.hpp"

namespace minimal::provider_openai {

using nlohmann::json;

const Dialect* OpenAiVariantParams::ListedDialect(const json& metadata) const {
    if (!metadata.is_object()) return nullptr;
    const auto named = metadata.find(std::string(kDialectMetadataKey));
    if (named == metadata.end() || !named->is_string()) return nullptr;
    return FindDialect(services_, named->get<std::string>());
}

std::optional<std::vector<std::string>> OpenAiVariantParams::AdvertisedEfforts(
    const json& metadata) const {
    // A dialect since disabled says nothing: a metadata catalog's ladder
    // still applies.
    const Dialect* dialect = ListedDialect(metadata);
    if (dialect == nullptr) return std::nullopt;
    return dialect->EffortLadder(metadata);
}

std::optional<std::pair<json, bool>> OpenAiVariantParams::DeriveParameters(
    const std::string& effort_word, std::optional<int> max_tokens, const json& metadata,
    const llm::ProviderConfig& connection) const {
    (void)max_tokens;
    // The entry's dialect, not the metadata's stamp: a model taken on trust
    // before any listing has none, and is spelled the same as a listed one.
    // Its own spelling first (llama.cpp turns thinking off through the chat
    // template, not an effort word), then the rungs it advertises verbatim.
    // A dialect since disabled says nothing: core's generic mapping.
    const Dialect* dialect = FindDialect(services_, connection.dialect);
    if (dialect == nullptr) return std::nullopt;
    if (auto own = dialect->EffortParameters(effort_word, metadata); own && own->is_object()) {
        return std::pair{std::move(*own), false};
    }
    const auto advertised = dialect->EffortLadder(metadata);
    if (!advertised ||
        std::find(advertised->begin(), advertised->end(), effort_word) == advertised->end()) {
        return std::nullopt;  // core's generic reasoning_effort mapping
    }
    return std::pair{json{{"reasoning_effort", effort_word}}, false};
}

}  // namespace minimal::provider_openai
