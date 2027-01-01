#include "openai_model_catalog.hpp"

#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>

#include "openai_error_mapping.hpp"
#include "openai_options.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/llm/policy.hpp"

namespace minimal::provider_openai {
namespace {

using nlohmann::json;

// A listing is a bounded, latency-sensitive call made from paths that serve
// users (--model resolution, the /model picker's ListModels) -- not from the
// chat path. A hung
// backend must therefore not wedge a caller for the chat-length request
// timeout; a short bound caps the worst case while local servers answer in
// milliseconds (llm::kListModelsTimeout).

// <base_url>/<endpoint>, tolerating a trailing slash on the configured url.
std::string EndpointUrl(const std::string& base_url, std::string_view endpoint) {
    std::string url = base_url;
    while (!url.empty() && url.back() == '/') url.pop_back();
    url += '/';
    url += endpoint;
    return url;
}

// One discovery GET against `endpoint`, 2xx-checked. Classified the same way
// a chat call against the same backend would be, so a 401 from a stale key
// reads as an auth error, not "catalog failed" -- and Retry-After on a 429
// survives into the message.
// `stopping` aborts the transfer (the server is shutting down).
net::HttpResponse GetResponse(const net::HttpClient& http, const llm::ProviderConfig& config,
                              const Dialect& dialect, std::string_view endpoint,
                              const std::function<bool()>& stopping,
                              const llm::CatalogValidators& stored = {}) {
    net::HttpRequest request;
    request.validators = net::HttpValidators{stored.etag, stored.last_modified};
    request.url = EndpointUrl(config.base_url, endpoint);
    request.connect_timeout = config.connect_timeout;
    request.request_timeout = llm::kListModelsTimeout;
    request.should_abort = stopping;
    if (const auto key = llm::RequestApiKey(config)) {
        request.headers.push_back({"Authorization", "Bearer " + *key});
    }
    // Same headers the chat path sends (see OpenAiProvider::BuildHttpRequest):
    // a header-auth gateway (tenant id, routing tags) 401s every discovery
    // call that carries only the bearer token.
    for (const auto& [name, value] : EntryHeaders(config, dialect)) {
        request.headers.push_back({name, value});
    }

    net::HttpResponse response = http.Get(request);
    if (response.not_modified() && !stored.empty()) return response;
    if (!common::IsSuccessStatus(response.status)) {
        throw ClassifyHttpFailure(response.status, response.body, response.headers, dialect);
    }
    return response;
}

std::string Get(const net::HttpClient& http, const llm::ProviderConfig& config,
                const Dialect& dialect, std::string_view endpoint,
                const std::function<bool()>& stopping) {
    return std::move(GetResponse(http, config, dialect, endpoint, stopping).body);
}

}  // namespace

std::vector<llm::DiscoveredModel> ParseModelList(const std::string& body, const Dialect& dialect) {
    // The chat path's guard, for the same reason: the body is a remote's (up
    // to the 8 MiB catalog cap), and nesting that deep overflows the stack.
    if (!llm::JsonDepthWithinLimit(body)) {
        throw std::runtime_error("model list: response exceeds the JSON nesting limit");
    }
    json doc;
    try {
        doc = json::parse(body);
    } catch (const json::exception&) {
        throw std::runtime_error("model list: response is not valid JSON");
    }
    if (!doc.is_object() || !doc.contains("data") || !doc.at("data").is_array()) {
        throw std::runtime_error("model list: expected an object with a \"data\" array");
    }

    // Not reserved for the array's length: a remote's body of skipped rows
    // reserved hundreds of MB for an empty result. It grows with kept models.
    std::vector<llm::DiscoveredModel> out;
    for (auto& entry : doc.at("data")) {
        if (!entry.is_object()) continue;
        if (!entry.contains("id") || !entry.at("id").is_string() ||
            entry.at("id").get<std::string>().empty()) {
            // An entry without an id cannot be addressed as <provider>/<model>;
            // skipping it is honest -- failing the whole list over one malformed
            // row would take every good model down with it.
            continue;
        }

        llm::DiscoveredModel model;
        model.id = entry.at("id").get<std::string>();
        model.context_window_tokens = dialect.ContextWindow(entry);
        model.max_tokens = dialect.OutputCap(entry);
        model.artifact = dialect.Artifact(entry);
        // Everything the backend said about the model minus the id: pricing,
        // quantization, ... -- opaque to core, free for a future consumer.
        // MOVED, not copied: OpenRouter entries carry multi-KB descriptions
        // and pricing, and a 1000-model list under the 8 MiB body cap made
        // this a second full DOM of the catalog per discovery fetch.
        json metadata = std::move(entry);
        metadata.erase("id");
        // The member is the host's stamp (List), never a row's: one sent by
        // the backend would pick the dialect the variant params read through.
        metadata.erase(std::string(kDialectMetadataKey));
        model.metadata = std::move(metadata);
        out.push_back(std::move(model));
    }
    return out;
}

OpenAiModelCatalog::OpenAiModelCatalog(const net::HttpClient& http,
                                       const plugins::ServiceRegistry* services)
    : http_(http),
      services_(services),
      tasks_(services != nullptr ? static_cast<lifetime::PendingTaskService*>(
                                       services->Find(lifetime::kPendingTaskServiceName))
                                 : nullptr) {}

std::vector<llm::DiscoveredModel> OpenAiModelCatalog::List(const llm::ProviderConfig& config) const {
    return ListIfChanged(config, {}).models;
}

llm::CatalogListing OpenAiModelCatalog::ListIfChanged(const llm::ProviderConfig& config,
                                                      const llm::CatalogValidators& stored) const {
    const Dialect& dialect = ResolveDialect(services_, config.dialect);
    const std::unique_ptr<lifetime::PendingTask> task =
        tasks_ != nullptr ? tasks_->Begin("provider-openai: model listing",
                                          lifetime::PendingTaskKind::kModelMetadata)
                          : nullptr;
    const std::function<bool()> stopping = [task = task.get()] {
        return task != nullptr && task->cancel_requested();
    };
    net::HttpResponse response = GetResponse(http_, config, dialect, "models", stopping, stored);
    llm::CatalogListing listing;
    const net::HttpValidators validators = response.validators();
    listing.validators = llm::CatalogValidators{validators.etag, validators.last_modified};
    if (response.not_modified()) {
        // Unchanged: no parse, no enrichment -- the stored listing (enriched
        // when it was fetched) stands.
        listing.not_modified = true;
        return listing;
    }
    std::vector<llm::DiscoveredModel>& models = listing.models;
    models = ParseModelList(response.body, dialect);
    dialect.EnrichCatalog(config, models, [&](std::string_view endpoint) {
        return Get(http_, config, dialect, endpoint, stopping);
    });
    // A dialect may catch its enrichment fetch's failure and keep the plain
    // list (dialect.hpp) -- a cancel included. A listing the exit cut short
    // is not a good one: stored, it would stand un-enriched until the next
    // refresh.
    if (stopping()) {
        throw net::HttpError(net::HttpErrorKind::Cancelled,
                             "model listing cancelled: the server is exiting");
    }
    // The member is ours, never the backend's (ParseModelList dropped a
    // row's own; a dialect's enrichment must not add one either).
    for (auto& model : models) {
        if (config.dialect.empty()) {
            model.metadata.erase(std::string(kDialectMetadataKey));
        } else {
            model.metadata[std::string(kDialectMetadataKey)] = config.dialect;
        }
    }
    return listing;
}

}  // namespace minimal::provider_openai
