#pragma once

#include "minimal/llm/variant_params.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai_dialects.hpp"

namespace minimal::provider_openai {

// The "@effort" ladder and wire word for an OpenAI-shape backend. Registered
// under kind "openai" from plugin.cpp.
//
// The ladder is the dialect's (Dialect::EffortLadder): a model listed through
// one carries its name in metadata (kDialectMetadataKey), and the dialect
// reads its platform's shape from the rest -- a LiteLLM proxy's /model/info
// row, say. A model listed without a dialect, or one whose dialect says
// nothing (nullopt), is not this backend's answer, so a metadata catalog's
// ladder applies.
//
// A dialect that spells rungs its own way (Dialect::EffortParameters) says
// how each is sent -- the model's entry's dialect, whether the model was
// listed, declared or taken on trust. Otherwise a rung the dialect advertises is sent VERBATIM (reasoning_effort: "xhigh",
// "none"): the platform said the model takes it, and core's generic fold
// (xhigh/max -> high, none -> minimal) would send a different request than
// the variant names -- a duplicate of @high, or "minimal" to a model that
// only takes "none". Everything else gets that generic mapping.
class OpenAiVariantParams : public llm::VariantParamsProvider {
public:
    explicit OpenAiVariantParams(const plugins::ServiceRegistry* services) : services_(services) {}

    std::optional<std::pair<nlohmann::json, bool>> DeriveParameters(
        const std::string& effort_word, std::optional<int> max_tokens,
        const nlohmann::json& metadata, const llm::ProviderConfig& connection) const override;
    std::optional<std::vector<std::string>> AdvertisedEfforts(
        const nlohmann::json& metadata) const override;

private:
    // The dialect a model was listed through (its metadata names it), when
    // it is loaded; else null.
    const Dialect* ListedDialect(const nlohmann::json& metadata) const;

    const plugins::ServiceRegistry* services_;
};

}  // namespace minimal::provider_openai
