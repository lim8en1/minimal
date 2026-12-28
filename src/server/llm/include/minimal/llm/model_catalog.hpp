#pragma once

// Model auto-discovery (track N, docs/EXTENSIBILITY.md §2.6).
//
// A ModelCatalog lists the models an OpenAI-shaped backend serves, so a
// providers.json entry does not have to name every `<model>` by hand -- and so
// `context_window_tokens`, the field window-relative compaction resolves
// against, stops being the one most likely to be stale or absent. One
// implementation beside provider-openai covers llama.cpp, vLLM and OpenRouter
// alike: a GET on the same base URL, with per-server field names.
//
// A SECOND REGISTRY, not a capability query on LlmProvider: that interface is
// deliberately two methods, and ARCHITECTURE.md deleted an earlier
// capability-query layer for having no users. The catalog is keyed by the SAME
// kind string the provider factory registry uses, so a providers.json entry's
// `backend` selects both how to chat and how to list.
//
// Nothing is ever written back to providers.json (config-read-once stands).
// The last good listing per provider is persisted in the data dir
// (model-discovery.json) and served by a fresh server at once; nothing is
// fetched at startup. A listing is fetched when an interactive client asks
// for a refresh, or by a full resolve that finds none (or one due); a refresh
// of a stored listing revalidates it (ListIfChanged). Starting a session
// never fetches. Failure degrades: static models still resolve.

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/provider.hpp"
#include "minimal/plugins/attributed_registry.hpp"

namespace minimal::llm {

// One model as the backend reports it. `id` is the <model> half of
// <provider>/<model>. `context_window_tokens` feeds compaction and the status
// surface. `metadata` (pricing, quantization, ...) is opaque to core: only
// the backend's own plugin reads it (its effort ladder, through
// VariantParamsProvider::AdvertisedEfforts; its thinking shape).
// `max_tokens` is the backend's own output cap when it reports one; LAST so
// existing brace-initializers that stop at `metadata` keep compiling.
// `artifact` names the weights the backend serves the model from, when its
// listing says (a GGUF file's base name, a model repository): the lookup hint
// a metadata catalog that knows models by their weights matches on
// (MetadataQuery::artifact). Empty: the listing does not say.
struct DiscoveredModel {
    std::string id;
    std::optional<std::int64_t> context_window_tokens;
    nlohmann::json metadata = nlohmann::json::object();
    std::optional<int> max_tokens;
    std::string artifact = {};  // initialized: brace-initializers may stop before it
};

// What a stored listing's response said about its own version (ETag,
// Last-Modified), sent back on the next listing so an unchanged catalog
// answers "not modified" instead of the whole document again.
struct CatalogValidators {
    std::string etag;
    std::string last_modified;
    bool empty() const { return etag.empty() && last_modified.empty(); }
    // A not_modified answer's validators applied to the stored ones: each
    // one the answer names replaces its stored twin, one it leaves out
    // stands (a 304 updates the header fields it carries, not the set).
    void Update(const CatalogValidators& answered) {
        if (!answered.etag.empty()) etag = answered.etag;
        if (!answered.last_modified.empty()) last_modified = answered.last_modified;
    }
};

// A conditional listing's answer: the models and the validators to store with
// them, or not_modified -- the stored listing stands (models empty), and so do
// its validators, each one replaced only when the answer names it (Update).
struct CatalogListing {
    std::vector<DiscoveredModel> models;
    bool not_modified = false;
    CatalogValidators validators;
};

class ModelCatalog {
public:
    virtual ~ModelCatalog() = default;

    // List, conditional on the catalog having changed since `stored` was
    // returned with a listing. A catalog that cannot revalidate (its backend
    // sends no validators) keeps this default: an unconditional List.
    virtual CatalogListing ListIfChanged(const ProviderConfig& config,
                                         const CatalogValidators& stored) const {
        (void)stored;
        return CatalogListing{List(config), false, {}};
    }

    // Lists every model the backend behind `config` currently serves. Const
    // because implementations hold no mutable state across calls -- the same
    // contract as LlmProvider, which is what makes sharing one instance safe
    // across resolvers on session workers and the command pool.
    //
    // Throws on transport failure or a non-2xx response; the caller (the
    // discovery cache) negative-caches the failure rather than retrying per
    // resolve. `config.model_name` is unused here -- a catalog lists, it does
    // not chat.
    virtual std::vector<DiscoveredModel> List(const ProviderConfig& config) const = 0;
};

// Kind-string -> catalog. Mirrors ProviderFactoryRegistry: no closed enum, the
// first registration for a kind wins, and Register returns false on a
// collision so the loader can report which two plugins claimed it.
class ModelCatalogRegistry : public plugins::AttributedRegistry<std::shared_ptr<ModelCatalog>> {
public:
    // False for a null catalog or a kind already taken (recorded in
    // collisions()); the loader, not this, decides whether that is fatal.
    bool Register(std::string kind, std::shared_ptr<ModelCatalog> catalog);

    // nullptr when no plugin registered a catalog for this kind. A providers.json
    // entry with "discover": true whose backend has no catalog is a startup
    // sanity-check warning, not a crash: the entry may still have static models.
    ModelCatalog* Find(std::string_view kind) const;
};

}  // namespace minimal::llm
