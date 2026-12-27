#pragma once

// A LiteLLM proxy behind provider-openai: what it reports beyond the plain
// protocol.
//
//   catalog       /models rows carry max_input_tokens / max_output_tokens;
//                 a second GET on <url>/model/info attaches each model's
//                 info row as metadata["model_info"] (EnrichCatalog), and
//                 fills a window or cap the listing left out.
//   effort ladder the info row's reasoning flags (EffortLadder).
//
// Its FastAPI {"detail": ...} errors need no dialect: the host reads them on
// every entry.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/ext/provider-openai/dialect.hpp"

namespace minimal::openai_litellm {

inline constexpr std::string_view kDialectName = "litellm";

// Pure: parses a LiteLLM-shaped /model/info body into each row's `model_info`
// object, keyed by `model_name` (the id the listing serves). Rows without a
// usable name or info object are skipped; of several rows for one name (a
// LiteLLM alias load-balanced over deployments) the first stands. Throws
// std::runtime_error on a body that is not an object with a "data" array --
// the caller degrades, but must know the enrichment failed rather than
// mistake it for "nothing advertised".
std::map<std::string, nlohmann::json> ParseModelInfo(const std::string& body);

// Attaches each info row to the listed model of the same id, as
// metadata["model_info"]. The listing stays the source of truth for the id
// set, and its window/cap stand; where it left one out, the info row's fills
// it. An info row for an unlisted id is dropped. Returns the number of models
// enriched.
std::size_t MergeModelInfo(std::vector<llm::DiscoveredModel>& models,
                           std::map<std::string, nlohmann::json> info);

class LiteLlmDialect final : public ext::provider_openai::Dialect {
public:
    std::optional<std::int64_t> ContextWindow(const nlohmann::json& row) const override;
    std::optional<int> OutputCap(const nlohmann::json& row) const override;
    // A failed or absent /model/info DEGRADES -- a 404, an auth failure
    // scoped to the endpoint, a malformed body all leave the listing
    // standing -- with a warning in the log.
    void EnrichCatalog(const llm::ProviderConfig& config, std::vector<llm::DiscoveredModel>& models,
                       const ext::provider_openai::CatalogFetch& fetch) const override;

    // The info row's `supports_reasoning` means the proxy maps
    // reasoning_effort's standard low/medium/high for the model, and
    // per-level flags add the model-specific rungs (none/minimal/xhigh/max)
    // or, set false, withdraw a standard one. Flags present-but-null -- the
    // proxy's spelling for "no data" -- say nothing: a row without a boolean
    // `supports_reasoning` is no answer (nullopt), so a metadata catalog's
    // ladder applies.
    std::optional<std::vector<std::string>> EffortLadder(
        const nlohmann::json& metadata) const override;
};

}  // namespace minimal::openai_litellm
