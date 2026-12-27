#include "openai_variant_params.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "openai_dialects.hpp"
#include "openai_model_catalog.hpp"

namespace minimal::provider_openai {

using nlohmann::json;

std::optional<std::vector<std::string>> OpenAiVariantParams::AdvertisedEfforts(
    const json& metadata) const {
    if (!metadata.is_object()) return std::nullopt;
    const auto named = metadata.find(std::string(kDialectMetadataKey));
    if (named == metadata.end() || !named->is_string()) return std::nullopt;
    // A dialect since disabled says nothing: a metadata catalog's ladder
    // still applies.
    const Dialect* dialect = FindDialect(services_, named->get<std::string>());
    if (dialect == nullptr) return std::nullopt;
    return dialect->EffortLadder(metadata);
}

std::optional<std::pair<json, bool>> OpenAiVariantParams::DeriveParameters(
    const std::string& effort_word, std::optional<int> max_tokens, const json& metadata) const {
    (void)max_tokens;
    const auto advertised = AdvertisedEfforts(metadata);
    if (!advertised ||
        std::find(advertised->begin(), advertised->end(), effort_word) == advertised->end()) {
        return std::nullopt;  // core's generic reasoning_effort mapping
    }
    return std::pair{json{{"reasoning_effort", effort_word}}, false};
}

}  // namespace minimal::provider_openai
