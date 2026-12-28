#pragma once

// Model catalog for the Anthropic Messages API (docs/EXTENSIBILITY.md §2.6):
// GET <base>/v1/models, paginated. Each entry reports its own limits and
// capabilities, so a `"discover": true` provider entry needs no per-model
// config at all:
//
//   max_input_tokens -> DiscoveredModel::context_window_tokens
//   max_tokens       -> DiscoveredModel::max_tokens (the output cap -- what
//                       anthropic_request.cpp otherwise demands by hand)
//   capabilities     -> metadata, verbatim: the effort ladder and the
//                       thinking shape are read from it by
//                       AnthropicVariantParams (AdvertisedEfforts,
//                       DeriveParameters)

#include <optional>
#include <string>
#include <vector>

#include "minimal/lifetime/pending_task_service.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/net/http_client.hpp"

namespace minimal::provider_anthropic {

// One page of a /v1/models listing.
struct ModelListPage {
    std::vector<llm::DiscoveredModel> models;
    // The `after_id` for the next page; nullopt when this was the last one.
    std::optional<std::string> next_after_id;
};

// Pure: parses one /v1/models response body. Throws std::runtime_error on a
// body that is not an object with a "data" array. An entry without a usable
// "id" is skipped, not fatal (the provider-openai posture).
ModelListPage ParseModelListPage(const std::string& body);

// The transport half. Stateless, like the provider: List() may be called
// concurrently from resolvers on several session workers and the command pool.
// A listing is a pending task (core.pending_tasks; null: none) while it runs:
// once the server is shutting down, its transfer stops instead of running out
// its transport timeout -- page after page -- while the exit waits on it.
class AnthropicModelCatalog : public llm::ModelCatalog {
public:
    explicit AnthropicModelCatalog(const net::HttpClient& http,
                                   lifetime::PendingTaskService* tasks = nullptr)
        : http_(http), tasks_(tasks) {}

    std::vector<llm::DiscoveredModel> List(const llm::ProviderConfig& config) const override;

private:
    net::HttpClient http_;
    lifetime::PendingTaskService* tasks_;
};

}  // namespace minimal::provider_anthropic
