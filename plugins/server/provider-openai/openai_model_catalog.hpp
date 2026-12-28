#pragma once

// Model catalog for OpenAI-shaped backends (track N, docs/EXTENSIBILITY.md
// §2.6): a GET on <base_url>/models, the same shape on every
// OpenAI-compatible server. What differs per platform is the entry's
// dialect's (minimal/ext/provider-openai/dialect.hpp): the field that carries
// a row's context window and output cap (OpenAI's own rows have neither), and
// anything the platform reports elsewhere (Dialect::EnrichCatalog). A model
// without a discoverable window degrades to nullopt (compaction stays off
// for it), never to a guessed number.
//
// Every model listed through a dialect carries its name in metadata under
// kDialectMetadataKey (a static model's is stamped at parse, StampDialect),
// so the backend's reading of a model's ladder (AdvertisedEfforts, which
// sees only its metadata) knows whose shape to read. Its rungs are spelled
// with the entry's own dialect (DeriveParameters gets the connection), which
// a model taken on trust before any listing has too.

#include <string>
#include <string_view>
#include <vector>

#include "minimal/lifetime/pending_task_service.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai_dialects.hpp"

namespace minimal::provider_openai {

// The metadata member naming the dialect a model was listed through.
inline constexpr std::string_view kDialectMetadataKey = "provider-openai.dialect";

// Pure: parses an OpenAI-shaped /models response body. Throws std::runtime_error
// on a body that is not JSON or not an object with a "data" array -- the
// caller negative-caches the failure. A malformed ROW (not an object, no
// usable "id") is skipped: it cannot be addressed as <provider>/<model>, and
// failing the whole list over it would take every good model down with it.
// The window and cap come from the dialect (Dialect::ContextWindow/OutputCap).
std::vector<llm::DiscoveredModel> ParseModelList(const std::string& body,
                                                 const Dialect& dialect = GenericDialect());

// The transport half. Stateless, like the provider: List() may be called
// concurrently from resolvers on several session workers and the command pool.
// The entry's dialect is resolved per call from `services`; one no loaded
// plugin provides fails the listing, naming what is loaded. A listing is a
// pending task (core.pending_tasks, from `services`) while it runs: once the
// server is shutting down, its transfers stop instead of running out their
// transport timeouts while the exit waits on them.
class OpenAiModelCatalog : public llm::ModelCatalog {
public:
    OpenAiModelCatalog(const net::HttpClient& http, const plugins::ServiceRegistry* services);

    std::vector<llm::DiscoveredModel> List(const llm::ProviderConfig& config) const override;
    // Revalidates <url>/models with the stored ETag / Last-Modified: a 304
    // skips the download, the parse and the dialect's enrichment.
    llm::CatalogListing ListIfChanged(const llm::ProviderConfig& config,
                                      const llm::CatalogValidators& stored) const override;

private:
    net::HttpClient http_;
    const plugins::ServiceRegistry* services_;
    lifetime::PendingTaskService* tasks_;  // null: listings never stop early
};

}  // namespace minimal::provider_openai
