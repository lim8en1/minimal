#pragma once

// providers.json: what backends exist, and which models each one serves.
//
// A PROVIDER IS A CONNECTION, NOT A MODEL, and that split is the whole point of
// this file's shape. The previous schema made an entry *be* a model -- name,
// base_url and model_name in one flat record -- which meant two models on one
// endpoint had to duplicate the connection, and `parameters`/`max_tokens` came
// from the entry no matter which model a preset had selected. One llama.cpp
// serving a 128k model and a 32k model was inexpressible: there was nowhere to
// put the second context window.
//
//   {
//     "providers": {
//       "local": {
//         "backend": "openai",
//         "url": "http://localhost:8000/v1",
//         "discover": true,                         <- list /models instead of naming every model
//         "max_tokens": 4096,                       <- default for every model here
//         "parameters": { "temperature": 0.3 },
//         "models": {                               <- optional when discover is true
//           "qwen4": { "context_window_tokens": 131072 },
//           "small": { "context_window_tokens": 32768, "max_tokens": 1024 }
//         }
//       }
//     }
//   }
//
// A MAP, not an array: the key IS the provider name, so it cannot disagree with
// a `name` field sitting beside it. Models nest the same way for the same reason.
//
// Addressed as `<provider>/<model>` -- "local/qwen4" -- everywhere a model is
// named: preset frontmatter, settings.default_model, /model, --model. One syntax,
// so a name that works in one place works in all of them.
//
// `backend` names a ProviderFactoryRegistry kind, looked up at session
// construction and not validated here: any plugin-registered kind is legal, so
// there is no closed enum to keep in sync.
//
// DISCOVERY (track N, docs/EXTENSIBILITY.md §2.6): `"discover": true` lets the
// entry's backend list its models at runtime instead of -- or in addition to --
// naming them statically, through a hook injected after plugin load (the config
// layer never links plugins). Results live in a runtime cache and are NEVER
// written back to providers.json; the file remains the user's, read once. Good
// listings ARE persisted to the server's data dir (UseDiscoveryCache), so a
// fresh server serves the last one at once. Nothing fetches at startup: a
// session starts on ResolveCached (never a fetch), an interactive client's
// start asks for RefreshStaleDiscovery in the background, ctrl+r for
// RefreshDiscovery, and only a plain Resolve() -- /model, a config check --
// fetches lazily on a cold cache. A failed discovery is negative-cached (not
// re-attempted per resolve) and degrades: static models still resolve, and a
// miss distinguishes "discovery succeeded, model not served" (a typo or a
// removed model) from "discovery failed" (a dead catalog) through
// discovery_status().
//
// THREAD-SAFETY: Resolve()/ModelRefs()/discovery_status() are called from many
// session workers AND the beside-turn command pool (which runs beside live
// turns), so the lazy state is mutex-guarded. Resolve() returns a shared
// snapshot: it stays valid for as long as the holder keeps it, across a
// refresh that replaces the entry.

#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/providers_types.hpp"

namespace minimal::config {

class ModelCatalogService;

class ProvidersConfig {
public:
    // Movable so an owner can replace a config wholesale (the sanity check
    // loads its own copy). Not copyable -- the mutex. Moves happen only during
    // config load, before any thread can see either side; the mutexes are
    // locked anyway so the guarantee does not rest on that.
    ProvidersConfig(ProvidersConfig&& other) noexcept;
    ProvidersConfig& operator=(ProvidersConfig&& other) noexcept;
    ProvidersConfig(const ProvidersConfig&) = delete;
    ProvidersConfig& operator=(const ProvidersConfig&) = delete;
    ProvidersConfig();
    ~ProvidersConfig();
    // A snapshot of the resolved model -- null when the provider or the model
    // within it is unknown. Callers report; this layer does not know whether a
    // miss is a typo in a preset, in settings.json, or in something a user just
    // typed. The snapshot stays valid however long the holder keeps it, even
    // across a /providers refresh that replaces the entry.
    //
    // May fetch a discover-entry's catalog when its listing is due: none
    // published yet (nor loaded from the discovery cache), one from before
    // the current discovery hook, or a failure whose retry backoff elapsed
    // (SetDiscoveryRetryBackoff; a failed refetch keeps a good listing and
    // is retried the same way). A listing still waiting on the metadata
    // catalog is refetched on that backoff too. May consult the metadata
    // catalog for a static model's gaps. So a "miss" can mean the model is
    // genuinely absent even under a discover-entry. See discovery_status().
    std::shared_ptr<const ResolvedModel> Resolve(const ModelRef& ref) const;

    // Resolve for STARTING a session (its preset's model, the default, a
    // resumed or remembered pick): answers from what is cached and NEVER
    // fetches a catalog. A discover-entry's model the cache does not list is
    // taken on trust -- the entry's connection with the id as written, and
    // the entry's own window and cap if it declares them -- and so is an
    // `@effort` of a known effort word when nothing cached gives the model's
    // ladder (the backend's variant hook maps the word; a cached ladder still
    // validates it; a word the backend's variant hook refuses -- trusted or
    // from a recorded ladder -- is a miss, never a throw). A backend that
    // does not serve the id refuses the first
    // request, which reports as a model error. What is taken on trust is not
    // cached: the next listing, not the guess, is what later resolves see.
    // Nor does it consult the metadata catalog (whose first use may download
    // it): a static model gets what an earlier Resolve enriched it with,
    // else its parsed self, and a known effort word of a model whose ladder
    // nothing recorded yet is taken on trust the same way -- unless its entry
    // sets "metadata": false (no catalog will ever give it a ladder, so only
    // its declared variants exist) or the catalog already said it does not
    // know the model -- under a discover entry too, once the cached listing
    // has answered without it (before that, the listing may still give the
    // ladder). No fetch gate is taken, so a discovery hook may call it.
    std::shared_ptr<const ResolvedModel> ResolveCached(const ModelRef& ref) const;

    // What a listing shows for `ref` without resolving it: the built model
    // (static, enriched or discovered), or for a variant not built yet its
    // base -- a variant shares its base's window and wire id unless it
    // declares its own, which makes it a static entry. Null when nothing is
    // built. Never fetches, never enriches.
    std::shared_ptr<const ResolvedModel> Peek(const ModelRef& ref) const;

    // Whether the file declares any model of its own. False for a
    // discover-only file even once its catalogs have listed models -- what
    // DescribeModels needs to tell "filtered out" from "not listed yet".
    bool declares_models() const { return !catalog_.models_.empty(); }

    // Every `<provider>/<model>` the file declares (static models and their
    // parse-time variant siblings), sorted, WITHOUT the picker's
    // whitelist/blacklist: those filter a listing, never resolution, so a
    // filtered model still serves -- what the startup check needs to judge
    // whether any model is usable.
    std::vector<std::string> DeclaredModelRefs() const;

    // Every `<provider>/<model>` this config can serve right now, sorted:
    // static entries plus DISCOVERED models and their variant siblings already
    // in the runtime cache. A cold cache contributes none -- this is a
    // listing, not a trigger to fetch. What `/providers` lists and what a
    // "no such model" error offers as alternatives.
    std::vector<std::string> ModelRefs() const;

    // The providers this file defines, keyed by name -- including discover
    // entries that name no static model. Parse-time only, plus direct
    // construction in tests.
    const std::map<std::string, ProviderEntry>& provider_entries() const { return catalog_.providers_; }

    // Entries left out because no loaded plugin registers their backend (a
    // disabled backend plugin): provider name -> backend. Their keys may be
    // the missing plugin's to check, so they are not parsed, and nothing of
    // them resolves; the startup check warns once per entry.
    const std::map<std::string, std::string>& unavailable_entries() const {
        return catalog_.unavailable_;
    }

    // Injection point for discovery (main.cpp, after plugin load). The hook
    // does network I/O, so it is called with NO config lock held -- only the
    // provider's fetch gate, which serializes fetches of one provider; hooks
    // for different providers run concurrently, so it must be thread-safe.
    // It must not call anything here that may fetch (Resolve, a refresh: one
    // of the same provider would wait on the gate the call holds);
    // ResolveCached and the other readers take no gate and are safe.
    // Setting it invalidates every discovery attempted so far (a lookup made
    // before the hook existed was negative-cached), so each provider refetches
    // at its next resolve.
    void SetDiscoveryHook(DiscoveryHook hook);
    // The same injection, for a hook that revalidates: a refresh of a stored
    // listing hands it the listing's validators, and a not_modified answer
    // keeps the listing (no parse, no re-publish) and restarts its age.
    void SetDiscoveryHook(RevalidatingDiscoveryHook hook);

    // How long a FAILED discovery stays negative-cached before the next
    // resolve of that provider retries it. A backend that was down (or simply
    // started after the server) used to stay "unknown model" until a manual
    // ctrl+r; a success is kept until a refresh -- unless the metadata
    // catalog had no data when it was published, which is refetched on the
    // same backoff until the catalog has answered. Default 30 s. A retry runs
    // under the per-provider gate like any fetch, so a dead catalog costs one
    // transport timeout per interval, not one per resolve.
    void SetDiscoveryRetryBackoff(std::chrono::milliseconds backoff);

    // Injects the metadata-enrichment hook (docs/EXTENSIBILITY.md §2.7).
    // Consulted lazily: when a static model of a non-discover entry resolves
    // whose config leaves its window, cap or (declaring no variants) ladder
    // open; when a discover-entry's static model with a gap is not one its
    // listing names; or when a listing leaves a model's window or cap unset
    // or says nothing about its ladder -- never at startup, and never for a
    // model whose config already declares all three.
    void SetMetadataHook(MetadataHook hook);

    // Injection point for the DISCOVERED-variant path (ResolveVariant),
    // mirroring SetDiscoveryHook/SetMetadataHook -- consulted lazily, after
    // this object already exists, so a post-construction setter works fine
    // here (unlike the static list-form path, which needs the hook DURING
    // ParseProvidersConfig -- see VariantParametersFor's own threading).
    // Once per process; called under the config mutex, must not re-enter.
    void SetVariantParamsHook(VariantParamsHook hook);
    // The backend's own reading of a model's advertised ladder (EffortsFor),
    // for discovered models. Same once-per-process rule, and the same
    // no-re-entry rule: it is called under the config mutex when a listing
    // is published, and also with no config lock held (deciding, inside a
    // fetch, whether to ask the metadata catalog), so it must be safe to
    // call from any thread.
    void SetEffortsHook(EffortsHook hook);

    // Whether discovery failed for a provider, and why. Untouched
    // (attempted == false) for a non-discover provider, or a discover-entry
    // with no listing yet -- neither fetched nor loaded from the discovery
    // cache.
    DiscoveryStatus discovery_status(const std::string& provider_name) const;

    // Refetches every discover-entry's listing now, so the result of
    // /providers refresh is the fresh list, not a promise to fetch later. A
    // good fetch replaces the provider's listing and evicts what was built
    // from the old one (discovered models, enriched twins, variant siblings,
    // the metadata ladders recorded for its static models); a failed one
    // over a good listing keeps that listing and evicts nothing, while one
    // with no good listing to keep is recorded like a good one -- evicting
    // what was built, so the next resolve rebuilds it. Returns one outcome
    // per discover-entry (empty when the file declares none). Const because
    // it touches only mutex-guarded mutable cache state. Each fetch runs holding only its providers' fetch gates --
    // never the global mutex -- so refreshing a slow catalog does not stall
    // other config readers. Endpoints are fetched in parallel, one fetch per
    // endpoint (entries sharing url, backend, dialect, credentials, headers,
    // options and timeouts share it), so a refresh costs the slowest catalog. A call
    // while another refresh is in flight joins it instead of fetching again,
    // then fetches only what that one skipped. Good results are persisted;
    // a failed fetch keeps the previous good listing, in memory and on disk.
    std::vector<DiscoveryRefreshOutcome> RefreshDiscovery() const;
    // RefreshDiscovery limited to the entries whose listing is missing,
    // failed, or older than kDiscoveryRefreshMinAge -- an interactive client's
    // start, so back-to-back starts fetch nothing.
    std::vector<DiscoveryRefreshOutcome> RefreshStaleDiscovery() const;

    // Consults the metadata catalog for every static model of an entry that
    // does not decline it ("metadata": false) and is not a discover entry,
    // as a Resolve of each would -- what fills their windows, caps and
    // ladders for the listing and for ResolveCached, which never consults
    // it. May download the catalog's data: an interactive client's
    // background refresh runs it, after the stale listings, never a
    // session's start. Models already answered are not asked again.
    // `stop`, asked between models, ends it early (a lookup in flight is
    // not interrupted): shutdown waits for one lookup, not one per model.
    void EnrichStaticModels(const std::function<bool()>& stop = {}) const;

    // Asks the metadata catalog AGAIN about every static model it has
    // answered (an enriched copy, or a recorded "unknown") -- after a fetch
    // of its data ended, which may have changed the answers -- and keeps the
    // new answer: a changed window, cap or ladder replaces the old one (and
    // the variant siblings built from it), a model it no longer knows loses
    // what it filled. A catalog without data keeps what stands. A model it
    // has not answered is not asked: that question might start a download.
    // Then fills the gaps of each discover listing this process fetched
    // while the catalog had no data (its models were asked then), and
    // republishes and persists it. Never fetches a listing. `stop` as for
    // EnrichStaticModels.
    void ReconsultMetadata(const std::function<bool()>& stop = {}) const;

    // Called whenever what this config answers may have changed: a refresh
    // published a listing, a metadata answer filled, replaced or withdrew a
    // model's fields, or a resolve (a cached one too) kept a model it built
    // that a listing now shows. Called once per public call that changed
    // something (the outermost, when calls nest), on the calling thread as
    // it returns, with no config lock held; it must be quick and must not
    // block (signal a worker, never work). Never for a
    // 304 revalidation or a failed fetch that kept a listing. Once per
    // process (main.cpp); an empty hook removes it.
    void SetChangedHook(std::function<void()> hook);

    // Persists good listings to `path` (the server's data dir) and serves the
    // ones already there at once -- a fresh server then needs no fetch for a
    // discovered model. A record is used only while its entry's backend, url
    // and dialect are unchanged. After the hooks are injected (publishing a
    // listing reads the efforts hook). A missing or unreadable file is a
    // cold start, never an error. `has_catalog` (null: every backend has one)
    // skips a record whose backend kind no loaded catalog serves.
    void UseDiscoveryCache(const std::filesystem::path& path,
                           const std::function<bool(const std::string&)>& has_catalog = {});

    // Insertion is parse-time only; exposed so ParseProvidersConfig can build one
    // without friending it, and so tests can construct a config directly.
    void Add(const ModelRef& ref, ResolvedModel resolved);
    void AddProvider(ProviderEntry entry);
    void AddUnavailable(std::string provider_name, std::string backend);

    // The variant NAMES declared for `ref`'s base model -- from the model's own
    // entry recipe (static) or the provider-level recipe filtered by what the
    // catalog advertised (discovered; cold cache contributes nothing, the same
    // rule ModelRefs applies). The base ref itself is NOT included: the base is
    // always addressable, and callers that want "base plus variants" concatenate.
    // Read-only, mutex-guarded, safe from the command pool; never triggers a
    // discovery fetch.
    std::vector<std::string> VariantsOf(const ModelRef& ref) const;

private:
    // Immutable once parsed: written only at insertion (Add/AddProvider,
    // parse-time), never mutated in place, no lock needed.
    ImmutableCatalog catalog_;
    // The lazy discovery / enrichment runtime. Bound to catalog_ by reference,
    // which is safe because the service is never moved or copied: a
    // ProvidersConfig move re-points nothing, it moves catalog_'s contents in
    // place and hands the runtime state over (ModelCatalogService::
    // MoveRuntimeFrom). Behind a pointer so this SDK header does not carry the
    // service's machinery (model_catalog_service.hpp is core's).
    std::unique_ptr<ModelCatalogService> service_;
};

// What providers.json actually offers, for a "no such model" error. A miss is
// almost always a typo or a provider the user has not configured yet, and
// both are answered by seeing the list rather than by being told the name was
// wrong.
std::string DescribeModels(const ProvidersConfig& providers);

// Miss reporting: a typo and a dead catalog must read differently. Silent
// when discovery was never attempted or succeeded -- the latter means the
// model is genuinely not served, which DescribeModels already says.
std::string DescribeDiscovery(const ProvidersConfig& providers, const std::string& provider_name);

// Pure (given `variant_params_hook`). Throws std::runtime_error on: a
// top-level array (the pre-`models` schema -- refused by name rather than
// silently misparsed), a provider missing `backend`/`url`, a provider with no
// `models` UNLESS it sets "discover": true (a discover-entry is addressable
// through its catalog), an `api_key` reference that can never resolve (a
// malformed one -- see secrets.hpp), a key two models claim (a literal "m@high"
// beside model m's @high variant), or an effort a backend's variant hook
// refuses. No api_key is NOT an error -- local servers routinely need none --
// and neither is an unset "env:" variable or a "secret:" reference not stored
// yet: both load with a warning, and each request through them fails naming
// the fix.
//
// `variant_params_hook` derives wire parameters for a static
// `"variants": [<effort names>]` list-form entry -- see VariantParamsHook.
// Defaulted to {} so a caller with no plugin registry handy (most tests, and
// any caller that only wants the generic reasoning_effort shape) keeps
// compiling.
//
// `extensions` (nullable): plugin translators applied to each entry before it
// is parsed, and the backends the loaded plugins register -- an entry whose
// backend none does is skipped, not parsed (unavailable_entries()).
ProvidersConfig ParseProvidersConfig(const nlohmann::json& doc,
                                     const VariantParamsHook& variant_params_hook = {},
                                     const ProviderConfigExtensions* extensions = nullptr);

// Thin: reads the file and parses it. Throws if the file is missing or is not
// valid JSON, or per ParseProvidersConfig above.
ProvidersConfig LoadProvidersConfig(const std::filesystem::path& path,
                                    const VariantParamsHook& variant_params_hook = {},
                                    const ProviderConfigExtensions* extensions = nullptr);

}  // namespace minimal::config
