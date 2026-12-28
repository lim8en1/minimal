#include "minimal/config/model_catalog_service.hpp"

#include "minimal/config/providers_internal.hpp"
#include <algorithm>
#include <stdexcept>
#include <utility>
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/common/json_config_loader.hpp"

namespace minimal::config {

std::vector<std::string> ModelCatalogService::VariantsOf(const ModelRef& ref) const {
    // A ref that already names a variant answers with nothing -- the base is
    // the thing that carries a variant list; `@x@y` is not a shape anyone can
    // have declared.
    const auto [base_id, variant_name] = SplitVariantSuffix(ref.model);
    if (!variant_name.empty()) return {};
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    return VariantsOfLocked(ref.provider, base_id);
}

// The variant recipe lookup under runtime_.mutex_ -- the body of VariantsOf,
// shared with ModelRefs' variant-refs union (which needs the same
// static-catalog-beats-discovery-cache precedence while already holding the
// mutex). See VariantsOf's public contract for the rules.
std::vector<std::string> ModelCatalogService::VariantsOfLocked(const std::string& provider_name,
                                                           const std::string& base_id) const {
    std::vector<std::string> out;
    const std::string key = provider_name + "/" + base_id;

    // Static base: parse-time synthesis put every declared sibling in the
    // catalog; list the refs that share the base prefix. A static base that
    // declared its own variants answers from here alone -- explicit beats
    // autodetection. But a static base that declared NONE on a discover entry
    // (the common shape: a static twin supplying parameters the discovery
    // listing cannot express) still carries the autodetected ladder, so an
    // empty answer falls through to the discovery-cache lookup below.
    const std::string prefix = key + "@";
    if (const auto base_it = catalog_.models_.find(key); base_it != catalog_.models_.end()) {
        // The siblings are one contiguous run of the sorted map: a scan of the
        // whole catalog per base made a listing (ModelRefs walks every key)
        // quadratic in it.
        for (auto it = catalog_.models_.lower_bound(prefix);
             it != catalog_.models_.end() && it->first.rfind(prefix, 0) == 0; ++it) {
            out.push_back(it->first.substr(prefix.size()));
        }
        if (!out.empty()) return out;
        // An explicit `variants: []` (or `{}`) is an operator's deliberate
        // opt-out, not "nothing to say" -- honor it here rather than falling
        // through to the discovery cache's autodetected ladder below, which
        // would silently re-enable the variants the entry tried to suppress.
        if (base_it->second->variants_declared) return out;
    }
    // Discovered base (cold cache contributes nothing -- a listing, never a
    // fetch trigger, the same rule ModelRefs applies), or a static base whose
    // discovery twin advertises a ladder: the recipe recorded at publish.
    // NB: cold-cache-here does NOT consult metadata either -- VariantsOf is a
    // listing, and triggering enrichment I/O from a listing would make the
    // picker latency-bound. The ladder lands here the first time the base (or
    // one of its variants) actually resolves.
    if (const auto record = runtime_.discovery_record(provider_name); record && record->ok) {
        const auto variants_it = record->variants_by_model.find(base_id);
        if (variants_it != record->variants_by_model.end()) {
            for (const auto& variant : variants_it->second) out.push_back(variant.name);
            return out;
        }
        // Discovery is ok but this base is a static-only model its listing
        // does not name: fall through -- the metadata recipe (if the base was
        // enriched) still applies.
    }
    // The metadata-enrichment recipe, when the base has been enriched
    // already. Not a consultation trigger -- see the NB above.
    if (const auto metadata_it = runtime_.metadata_variants_.find(key);
        metadata_it != runtime_.metadata_variants_.end()) {
        for (const auto& variant : metadata_it->second) out.push_back(variant.name);
    }
    return out;
}

const ProviderEntry* ModelCatalogService::FindProviderLocked(const std::string& name) const {
    const auto it = catalog_.providers_.find(name);
    return it == catalog_.providers_.end() ? nullptr : &it->second;
}

void ModelCatalogService::SetDiscoveryHook(DiscoveryHook hook) {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    runtime_.hook_ = std::move(hook);
    // A discovery attempted under the previous hook -- typically none at all,
    // when the startup sanity check resolved against this catalog before
    // plugins' catalogs were wired in -- is stale: refetch it at next resolve
    // rather than serving its negative-cached "no discovery hook set".
    ++runtime_.generation_;
}

void ModelCatalogService::SetDiscoveryRetryBackoff(std::chrono::milliseconds backoff) {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    runtime_.discovery_retry_backoff_ = backoff;
}

void ModelCatalogService::SetMetadataHook(MetadataHook hook) {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    runtime_.metadata_hook_ = std::move(hook);
}

void ModelCatalogService::SetVariantParamsHook(VariantParamsHook hook) {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    runtime_.variant_params_hook_ = std::move(hook);
}

void ModelCatalogService::SetEffortsHook(EffortsHook hook) {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    runtime_.efforts_hook_ = std::move(hook);
}

// One Resolve call's working state. Owns the unique_lock on runtime_.mutex_ for
// the call; the only places it is released are Unlocked scopes, which re-lock on
// every exit path (a throwing hook included), so "the config lock is held
// unless this block says otherwise" is something the compiler checks rather than
// a convention each function repeats.
class ModelCatalogService::Resolution {
public:
    explicit Resolution(const ModelCatalogService& service)
        : svc_(service),
          catalog_(service.catalog_),
          runtime_(service.runtime_),
          lock_(service.runtime_.mutex_) {}

    std::shared_ptr<const ResolvedModel> Resolve(const ModelRef& ref);

private:
    // Whether `provider`'s published listing is waiting on the metadata
    // catalog and a backoff has passed since the last attempt to fill it;
    // true marks this call as the attempt, so concurrent resolvers do not all
    // refetch. Config lock held.
    bool MetadataRetryDueLocked(const std::string& provider) {
        const auto record = runtime_.discovery_record(provider);
        if (!record || !record->ok || !record->metadata_pending) return false;
        const auto now = std::chrono::steady_clock::now();
        auto last = record->attempted_at;
        if (const auto it = runtime_.metadata_retried_at_.find(provider);
            it != runtime_.metadata_retried_at_.end() && it->second > last) {
            last = it->second;
        }
        if (now - last < runtime_.discovery_retry_backoff_) return false;
        runtime_.metadata_retried_at_[provider] = now;
        return true;
    }

    // Releases the config lock for a scope (hook I/O, waiting on a gate).
    class Unlocked {
    public:
        explicit Unlocked(std::unique_lock<std::mutex>& lock) : lock_(lock) { lock_.unlock(); }
        ~Unlocked() { lock_.lock(); }
        Unlocked(const Unlocked&) = delete;
        Unlocked& operator=(const Unlocked&) = delete;

    private:
        std::unique_lock<std::mutex>& lock_;
    };

    // Takes the provider's fetch gate, returning with BOTH the gate held and the
    // config lock re-held. Lock order is always gate -> runtime_.mutex_, never
    // the reverse (runtime_.gates_ is only ever touched through gate_for, under
    // mutex_, or locked before it) -- and this is the one place it is spelled.
    std::unique_lock<std::mutex> AcquireGate(const std::string& provider) {
        std::unique_lock<std::mutex> gate;
        const Unlocked released(lock_);
        gate = std::unique_lock<std::mutex>(runtime_.gate_for(provider).mtx);
        return gate;
    }

    // The discover-entry half of Resolve: ensures the provider's catalog has
    // been consulted this generation (fetching under the per-provider gate
    // with no config lock held, double-checking after the wait), then returns
    // the model -- from the overlay when it is already there, else built from
    // the entry and the discovery cache. Null on a dead catalog or a model it
    // does not serve.
    std::shared_ptr<const ResolvedModel> ResolveDiscovered(const ProviderEntry& entry,
                                                           const std::string& model_id,
                                                           const std::string& ref_key);
    // The provider's discovery record for THIS generation: fetched and
    // published now when there is none, it predates the current hook (the
    // startup sanity check resolves before plugins' catalogs are wired in), or
    // a failure's backoff elapsed. The caller holds the provider's gate; the
    // config lock is released only around the fetch.
    std::shared_ptr<const CatalogRuntime::ProviderDiscovery> CurrentDiscovery(
        const ProviderEntry& entry);
    // Resolves `<base>@<variant>` -- strips the suffix, resolves the base (any
    // path: static, enriched, or discovered), rebuilds the sibling via
    // MakeVariantResolved, and serves it from overlay_ so the rebuild happens
    // at most once per ref per process. Null when the base is unknown or the
    // variant name was never declared for it (an unknown variant is a MISS --
    // the caller reports "unknown model", never a synthesized guess).
    std::shared_ptr<const ResolvedModel> ResolveVariant(const ProviderEntry& entry,
                                                        const std::string& base_id,
                                                        const std::string& variant_name,
                                                        const std::string& ref_key);
    // The metadata-enrichment half of a resolve: the static model at `ref_key`
    // is missing window/cap (or has no autodetected ladder recorded), the
    // entry has not declined enrichment, and a metadata hook is injected.
    // Consults the hook under the per-provider gate with the config lock
    // released, then writes the gap-filled overlay copy plus the autodetected
    // variant recipe into metadata_variants_.
    void EnrichFromMetadata(const ProviderEntry& entry, const std::string& model_id,
                            const std::string& ref_key);

    const ModelCatalogService& svc_;
    const ImmutableCatalog& catalog_;
    const CatalogRuntime& runtime_;
    std::unique_lock<std::mutex> lock_;
};

std::shared_ptr<const ResolvedModel> ModelCatalogService::Resolve(const ModelRef& ref) const {
    Resolution resolution(*this);
    return resolution.Resolve(ref);
}

std::shared_ptr<const ResolvedModel> ModelCatalogService::Resolution::Resolve(const ModelRef& ref) {
    const std::string key = ref.str();

    // A listing published while the metadata catalog had no data lacks what
    // the catalog would have filled. Its models are already materialized, so
    // nothing below would ever fetch again: the next resolve of any of them,
    // a backoff after the last attempt, fetches and republishes the provider
    // (a refresh's evict-and-replace), until the catalog has answered.
    if (const ProviderEntry* entry = svc_.FindProviderLocked(ref.provider);
        entry != nullptr && entry->discover && MetadataRetryDueLocked(entry->name)) {
        const Unlocked released(lock_);
        try {
            (void)svc_.RefreshProvider(*entry, /*only_if_metadata_pending=*/true);
        } catch (...) {
            // The published listing stands; the next due resolve tries again.
        }
    }

    // A `@variant` suffix is checked FIRST: the ref does not exist as a static
    // or discovered id, and the suffix must be validated against the base
    // model's declared variants, not treated as a (missing) raw id.
    if (const auto [base_id, variant_name] = SplitVariantSuffix(ref.model);
        !variant_name.empty()) {
        const std::string base_key = ref.provider + "/" + base_id;
        // The base may be a static entry or a discovered one; Resolve of the
        // stripped ref answers that (and triggers the lazy fetch, which is
        // what makes a discovered base's variants resolvable on first use).
        if (const ProviderEntry* entry = svc_.FindProviderLocked(ref.provider);
            entry != nullptr) {
            if (auto resolved = ResolveVariant(*entry, base_id, variant_name, key)) {
                return resolved;
            }
        }
        // Fall through to the plain-id paths ONLY when the base id itself
        // contains an '@' that SplitVariantSuffix would have misread. Re-split
        // is unnecessary: if the base id exists as a literal (no live catalog
        // serves '@', but a hand-written one may), honor it verbatim.
        if (catalog_.models_.count(key) != 0) {
            return catalog_.models_.at(key);
        }
        // Not a declared variant, not a literal '@' id: a miss, reported by
        // the caller as "unknown model" -- never a synthesized guess.
        return nullptr;
    }

    if (const auto it = catalog_.models_.find(key); it != catalog_.models_.end()) {
        if (it->second->context_window_tokens && it->second->max_tokens) {
            // Window and cap are config's. What is left for the metadata
            // catalog is the effort ladder of a non-discover entry's model
            // that declares no variants -- the base's twin of the consult
            // ResolveVariant makes for an `...@effort` ref, so the listing
            // and a sibling resolve agree. A discover entry's static twin
            // takes its listing's ladder instead (VariantsOf), never at the
            // cost of a fetch here.
            const ProviderEntry* entry = svc_.FindProviderLocked(ref.provider);
            if (it->second->variants_declared || entry == nullptr || entry->discover ||
                !entry->metadata) {
                return it->second;
            }
            EnrichFromMetadata(*entry, ref.model, key);
            if (const auto enriched = runtime_.overlay_.find(key);
                enriched != runtime_.overlay_.end()) {
                return enriched->second;
            }
            return it->second;
        }
        // A static entry usually resolves as parsed. Under a discover-entry, a
        // model whose context_window_tokens or max_tokens is absent can still
        // be enriched from the catalog -- but only by handing back an overlay
        // COPY: the parsed node must never be mutated after a snapshot of it
        // has escaped.
        if (const auto enriched = runtime_.overlay_.find(key); enriched != runtime_.overlay_.end()) {
            return enriched->second;
        }
        if (const ProviderEntry* entry = svc_.FindProviderLocked(ref.provider);
             entry != nullptr && entry->discover) {
            // The catalog's answer for a model it lists, or nothing when the
            // fetch failed. A STATIC hit degrades to its parsed self either
            // way -- a dead backend must not take a hand-written model down
            // with it (this is the "failed discovery degrades to the entry's
            // static models" rule; before the output cap, a windowed static
            // model never reached discovery at all, so the degradation was
            // only ever observable for window-less ones).
            if (auto resolved = ResolveDiscovered(*entry, ref.model, key)) {
                return resolved;
            }
            // Discovery could not fill the gaps (failed fetch, or the model is
            // a static twin its listing does not name): the metadata layer
            // gets its turn before the parsed self is handed back.
            if (entry->metadata) {
                EnrichFromMetadata(*entry, ref.model, key);
                if (const auto enriched = runtime_.overlay_.find(key);
                    enriched != runtime_.overlay_.end()) {
                    return enriched->second;
                }
            }
            return it->second;
        }
        // Metadata enrichment (docs/EXTENSIBILITY.md §2.7): a non-discover
        // entry's static model missing its window/cap consults the metadata
        // registry -- the auto default, declined per entry with
        // "metadata": false. Same overlay-copy rule as above.
        if (const ProviderEntry* entry = svc_.FindProviderLocked(ref.provider);
            entry != nullptr && entry->metadata) {
            EnrichFromMetadata(*entry, ref.model, key);
            if (const auto enriched = runtime_.overlay_.find(key); enriched != runtime_.overlay_.end()) {
                return enriched->second;
            }
        }
        return it->second;
    }

    // A static miss under a discover-entry may still be a model the backend
    // serves. Static entries elsewhere miss as today -- null, caller reports.
    if (const ProviderEntry* entry = svc_.FindProviderLocked(ref.provider);
        entry != nullptr && entry->discover) {
        return ResolveDiscovered(*entry, ref.model, key);
    }
    return nullptr;
}

std::shared_ptr<const ResolvedModel> ModelCatalogService::Resolution::ResolveDiscovered(
    const ProviderEntry& entry, const std::string& model_id, const std::string& ref_key) {
    // The fetch runs holding ONLY this provider's gate (see AcquireGate): a slow
    // catalog must not stall other config reads -- session creation, listings --
    // which take runtime_.mutex_ alone.
    const std::unique_lock<std::mutex> gate = AcquireGate(entry.name);

    // Double-check under the gate: another resolver may have fetched while we
    // waited, and its publish may already serve this model.
    if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) return it->second;

    const auto record = CurrentDiscovery(entry);
    // A refresh may have published while we fetched; prefer its result.
    if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) return it->second;
    if (!record->ok) return nullptr;

    if (const auto static_it = catalog_.models_.find(ref_key); static_it != catalog_.models_.end()) {
        // A STATIC model under a discover-entry: its own inheritance stands,
        // and the discovered window / output cap fill only the gaps that made
        // Resolve consult discovery at all -- each field independently, since
        // a model with a window but no cap reaches here too.
        const auto discovered = record->models.find(model_id);
        if (discovered != record->models.end()) {
            return runtime_.overlay_.emplace(ref_key, std::make_shared<const ResolvedModel>(
                                                        EnrichFromDiscovery(*static_it->second,
                                                                            discovered->second)))
                .first->second;
        }
        // Nothing the listing could enrich it with: null, so the caller's
        // metadata fallback gets its turn before the parsed self is returned.
        return nullptr;
    }
    if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) return it->second;
    return nullptr;  // discovery succeeded; the backend does not serve this id
}

std::shared_ptr<const CatalogRuntime::ProviderDiscovery>
ModelCatalogService::Resolution::CurrentDiscovery(const ProviderEntry& entry) {
    // A failed attempt is retried once its backoff elapsed: the negative cache
    // protects against a fetch per resolve, not against a backend that came up
    // after the first look.
    const auto due = [&](const std::shared_ptr<const CatalogRuntime::ProviderDiscovery>& record) {
        const bool failed_and_due =
            record && record->attempted && !record->ok &&
            std::chrono::steady_clock::now() - record->attempted_at >=
                runtime_.discovery_retry_backoff_;
        return !record || !record->attempted || record->generation != runtime_.generation_ ||
               failed_and_due;
    };
    auto record = runtime_.discovery_record(entry.name);
    if (!due(record)) return record;
    // The hook does network I/O -- no config lock held across it.
    const DiscoveryOutcome outcome = [&] {
        const Unlocked released(lock_);
        return svc_.FetchOutcome(entry);
    }();
    // A record published while we fetched is as fresh as ours: keep it.
    if (record = runtime_.discovery_record(entry.name); record && !due(record)) return record;
    return svc_.PublishLocked(entry, outcome);
}

std::shared_ptr<const ResolvedModel> ModelCatalogService::Resolution::ResolveVariant(
    const ProviderEntry& entry, const std::string& base_id, const std::string& variant_name,
    const std::string& ref_key) {
    // Served-from-overlay first: the sibling is built at most once per ref per
    // process, exactly like every other overlay value (RefreshDiscovery evicts
    // wholesale, so a rebuild after a refresh picks up a changed recipe).
    if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) {
        return it->second;
    }

    const std::string base_key = entry.name + "/" + base_id;

    // The variant must be DECLARED for this base. Static bases declared theirs
    // at parse time -- and their siblings were materialized into the catalog
    // then, so a static variant simply IS a catalog entry; check that first and
    // skip the rebuild entirely.
    if (const auto static_it = catalog_.models_.find(ref_key); static_it != catalog_.models_.end()) {
        return static_it->second;
    }

    // Everything else resolves through the base. Resolve the base WITHOUT the
    // suffix: a static base resolves as parsed (plus the discovery
    // enrichment, EnrichFromDiscovery), a discovered base runs the
    // lazy fetch (ResolveDiscovered unlocks around the hook, per its contract),
    // which is what makes `...@high` on a discover-entry fetch on first use.
    std::shared_ptr<const ResolvedModel> base;
    if (const auto base_it = catalog_.models_.find(base_key); base_it != catalog_.models_.end()) {
        // Enrich the static base from its discovery twin -- the sibling must
        // carry the same window/cap a session on the base would get, or a
        // /think switch silently drops compaction. The twin's ladder is
        // discovery's answer, so discovery runs first if it has not this
        // generation: reading whatever record was there made a static model's
        // `@effort` unknown on a fresh server until the warm-up published --
        // a --model or default_model naming one failed every cold start.
        if (entry.discover) {
            std::shared_ptr<const CatalogRuntime::ProviderDiscovery> record;
            {
                const std::unique_lock<std::mutex> gate = AcquireGate(entry.name);
                record = CurrentDiscovery(entry);
            }
            // A concurrent resolver may have built this sibling meanwhile.
            if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) {
                return it->second;
            }
            if (record->ok) {
                const auto discovered = record->models.find(base_id);
                if (discovered != record->models.end()) {
                    base = std::make_shared<const ResolvedModel>(
                        EnrichFromDiscovery(*base_it->second, discovered->second));
                }
            }
        }
        if (!base) base = base_it->second;
    } else if (entry.discover) {
        base = ResolveDiscovered(entry, base_id, base_key);
    }
    if (base == nullptr) return nullptr;  // unknown base; caller reports the miss

    // The declared variant for this name. A static base: its recipe lived in
    // providers.json -- but parse-time synthesis put every declared static
    // sibling in the catalog (handled above), so reaching here with a static
    // base means the variant was NOT declared by config. It may still have an
    // AUTODETECTED ladder from metadata enrichment: consult the recorded
    // recipe (EnrichFromMetadata fills it on the base's first resolve; the
    // consult in the static branch below covers a `...@high` ref arriving
    // before any base resolve). A discovered base: the entry's recipe
    // (defaulting to the model's autodetected ladder), with what the
    // catalog's metadata advertised -- PublishLocked already recorded that
    // intersection in the discovery cache's variant list when it materialized
    // the base, so this is a lookup, never a re-derivation.
    std::optional<ModelVariant> declared;
    if (!entry.discover) {
        // A static twin's explicit `variants: []` opt-out (see VariantsOf's
        // identical check) applies here too: reaching this line already means
        // no static sibling matched `variant_name`, so an opted-out base must
        // answer "undeclared" rather than consulting the metadata ladder.
        if (base->variants_declared) return nullptr;
        // A `...@high` ref can arrive before the base itself was ever
        // resolved -- pull the metadata recipe in (no-op when it already
        // exists; the same per-provider-gate consult EnrichFromMetadata owns).
        if (entry.metadata) EnrichFromMetadata(entry, base_id, base_key);
        // The base must be the ENRICHED copy (window/cap/parameters), not the
        // parsed node the overlay also holds -- the sibling carries what a
        // session on the base would get, exactly as ResolveDiscovered's static
        // branch does for the discovery twin.
        if (const auto enriched_it = runtime_.overlay_.find(base_key);
            enriched_it != runtime_.overlay_.end()) {
            base = enriched_it->second;
        }
        const auto metadata_it = runtime_.metadata_variants_.find(base_key);
        if (metadata_it == runtime_.metadata_variants_.end()) return nullptr;
        const auto name_it = std::find_if(metadata_it->second.begin(),
                                          metadata_it->second.end(),
                                          [&](const ModelVariant& v) {
                                              return v.name == variant_name;
                                          });
        if (name_it == metadata_it->second.end()) return nullptr;
        return runtime_
            .overlay_.emplace(ref_key, std::make_shared<const ResolvedModel>(MakeVariantResolved(
                                           *base, *name_it, runtime_.variant_params_hook_,
                                           base->declared_metadata)))
            .first->second;
    }
    // A static twin's explicit `variants: []` opt-out (see VariantsOf's
    // identical check) applies here too: reaching this line already means no
    // static sibling matched `variant_name`, so an opted-out base must answer
    // "undeclared" rather than falling through to the autodetected ladder.
    if (base->variants_declared) return nullptr;
    // The record is held for the metadata read below: the variant's wire
    // shape may depend on what the backend reported about the base model.
    const auto record = runtime_.discovery_record(entry.name);
    if (record && record->ok) {
        const auto variants_it = record->variants_by_model.find(base_id);
        if (variants_it != record->variants_by_model.end()) {
            const auto name_it = std::find_if(variants_it->second.begin(),
                                              variants_it->second.end(),
                                              [&](const ModelVariant& v) {
                                                  return v.name == variant_name;
                                              });
            if (name_it != variants_it->second.end()) declared = *name_it;
        }
    }
    if (!declared) return nullptr;  // undeclared (or the model advertises no efforts)

    // What discovery reported, else what the static entry declared.
    const nlohmann::json* metadata = &base->declared_metadata;
    if (const auto model_it = record->models.find(base_id); model_it != record->models.end()) {
        metadata = &model_it->second.metadata;
    }
    return runtime_
        .overlay_.emplace(ref_key, std::make_shared<const ResolvedModel>(MakeVariantResolved(
                                       *base, *declared, runtime_.variant_params_hook_, *metadata)))
        .first->second;
}

void ModelCatalogService::Resolution::EnrichFromMetadata(const ProviderEntry& entry,
                                                         const std::string& model_id,
                                                         const std::string& ref_key) {
    // The config lock is held on entry: the hook snapshot and the
    // already-enriched checks below read mutex-guarded state directly.
    MetadataHook hook = runtime_.metadata_hook_;
    // Already enriched (or already answered "no answer"): the overlay or
    // tombstone IS the result; a second consult would repeat the Lookup on
    // every resolve of the same model.
    if (runtime_.overlay_.count(ref_key) != 0 || runtime_.metadata_tombstones_.count(ref_key) != 0) {
        return;
    }
    if (!hook) return;

    // The hook may do I/O (a catalog plugin reads its cache; a refresh
    // may hit the network). Hold ONLY this provider's gate across it -- the
    // same discipline ResolveDiscovered uses, for the same reason.
    const std::unique_lock<std::mutex> gate = AcquireGate(entry.name);

    // Double-check UNDER the gate (ResolveDiscovered does the same): resolvers
    // that all passed the unlocked check above queue on the gate, and without
    // this each of them re-consulted the catalog after the first one had
    // already answered -- N concurrent resolves of one model meant N Lookups.
    if (runtime_.overlay_.count(ref_key) != 0 || runtime_.metadata_tombstones_.count(ref_key) != 0) {
        return;
    }

    llm::MetadataQuery query;
    query.model_id = model_id;
    query.base_url = entry.connection.base_url;
    query.backend = entry.backend;
    query.provider_name = entry.name;
    query.metadata_provider = entry.metadata_provider;
    llm::MetadataResult result;
    {
        const Unlocked released(lock_);  // the hook may do I/O
        try {
            result = hook(query, entry.metadata_match);
        } catch (...) {
            // The hook's own contract is to degrade, not throw; this is
            // defense-in-depth, and it degrades the same way no answer would.
            result = {};
        }
    }
    std::optional<llm::MetadataAnswer>& answer = result.answer;
    // A refresh may have published while we consulted; prefer its result.
    if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) return;
    // The model was parsed away? It cannot be -- catalog_ is parse-time only
    // and ProvidersConfig has no removal path. The double-check under the gate
    // still re-verifies the tombstone in case a concurrent resolver enriched
    // terminal, so re-consulting never happens either way.
    if (runtime_.metadata_tombstones_.count(ref_key) != 0) return;

    if (!answer.has_value()) {
        // A final miss is remembered. An unavailable catalog's is not: the
        // next resolve asks again, so a model first resolved while the
        // catalog had no data is enriched once it has some -- remembering
        // that miss would leave the model without its metadata until a
        // restart.
        if (!result.unavailable) runtime_.metadata_tombstones_.emplace(ref_key, true);
        return;
    }

    const auto static_it = catalog_.models_.find(ref_key);
    if (static_it == catalog_.models_.end()) {
        // Unreachable by construction (Lookup is keyed by an existing id) --
        // recorded as a miss rather than trusted.
        runtime_.metadata_tombstones_.emplace(ref_key, true);
        return;
    }
    // Gap-fill only: user-declared fields always win (EnrichFromDiscovery's
    // rule), and the overlay copy never mutates the parsed node.
    ResolvedModel enriched = EnrichFromDiscovery(
        *static_it->second,
        llm::DiscoveredModel{model_id, answer->context_window_tokens, nlohmann::json::object(),
                             answer->max_tokens});
    // The autodetected ladder from the metadata answer, for models that
    // declare no variants of their own -- the same recipe PublishLocked
    // computes for discovered models. A static model has no listing; what
    // stands in for it is the report its config declares about the model
    // (`declared_metadata`, a backend's own shape): the backend's reading of
    // that outranks the catalog's ladder. Unknown effort names warn-and-skip
    // so an autodetected selector never resolves to a request identical to
    // the base model with no trace why.
    std::vector<ModelVariant> ladder;
    if (!enriched.variants_declared) {
        std::vector<std::string> efforts = answer->efforts;
        try {
            if (auto own = EffortsFor(enriched.backend, static_it->second->declared_metadata,
                                      runtime_.efforts_hook_)) {
                efforts = std::move(*own);
            }
        } catch (...) {
            // A throwing reading says nothing: the catalog's ladder stands.
        }
        for (const auto& effort : efforts) {
            if (!IsKnownEffortName(effort)) {
                common::DefaultLogger().warn(
                    "providers.json: model '{}' advertises an unknown effort '{}' via metadata "
                    "enrichment; skipping that variant (known: high, low, max, medium, minimal, "
                    "none, xhigh)",
                    model_id, effort);
                continue;
            }
            ladder.push_back(ModelVariant{effort, {}, std::nullopt, std::nullopt, true});
        }
    }
    runtime_.metadata_variants_.emplace(ref_key, std::move(ladder));
    runtime_.overlay_.emplace(ref_key, std::make_shared<const ResolvedModel>(std::move(enriched)));
}

DiscoveryOutcome ModelCatalogService::FetchOutcome(const ProviderEntry& entry) const {
    DiscoveryOutcome outcome;
    // Snapshot the hook under runtime_.mutex_ (lock order gate -> mutex_, per
    // CatalogRuntime) rather than reading it bare: SetDiscoveryHook
    // writes it under that mutex, and a bare read of a std::function mid-assign
    // is UB, however unlikely the overlap. The copy is released before the
    // hook runs -- the network I/O must not hold any config lock.
    DiscoveryHook hook;
    MetadataHook metadata_hook;
    EffortsHook efforts_hook;
    {
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        hook = runtime_.hook_;
        metadata_hook = runtime_.metadata_hook_;
        efforts_hook = runtime_.efforts_hook_;
    }
    if (!hook) {
        // Uninjected (a test or an unhosted config): report rather than treat
        // as success-with-zero-models, which would read as "backend serves
        // nothing".
        outcome.catalog_present = true;
        outcome.error = "no discovery hook set";
        return outcome;
    }
    outcome = hook(entry.backend, entry.connection);
    // Metadata defaults (docs/EXTENSIBILITY.md §2.7). The fallback order, per
    // field: the model's own config (a static twin), then the entry's
    // provider-level config, then the backend's listing, then the metadata
    // catalog. The listing wins on ids and, after config, on anything IT
    // reports;
    // the catalog fills only what it leaves unset -- a listed model with no
    // context window (a local server listed without its dialect) gets the
    // catalog's window without a line of config, and a model whose backend
    // says nothing about reasoning gets the catalog's effort ladder.
    // Consulted HERE, inside the same per-provider gate the fetch holds, so
    // the fill is serialized with the fetch that feeds it and a refreshed
    // listing re-fills from the current metadata answer. An entry that
    // declares its own `variants` keeps them: the catalog's ladder is not
    // even asked for, and PublishLocked's declared-recipe precedence is
    // untouched.
    if (outcome.ok && entry.metadata && metadata_hook && !outcome.models.empty()) {
        for (auto& model : outcome.models) {
            try {
                // A backend that answered for the ladder -- a list, or
                // "none" -- outranks the catalog, whatever it would say.
                // A throwing backend reading asks nothing of the catalog for
                // the ladder, and leaves the window and cap fill below intact.
                bool wants_ladder = false;
                if (!entry.variants_declared) {
                    try {
                        wants_ladder =
                            !EffortsFor(entry.backend, model.metadata, efforts_hook).has_value();
                    } catch (...) {
                    }
                }
                // A provider-level value is the entry's config for every
                // model it lists: it outranks the listing and the catalog
                // alike (BuildDiscoveredModel), so nothing is asked for it.
                const bool wants_window = !model.context_window_tokens.has_value() &&
                                          !entry.context_window_tokens.has_value();
                const bool wants_cap =
                    !model.max_tokens.has_value() && !entry.max_tokens.has_value();
                if (!wants_window && !wants_cap && !wants_ladder) continue;
                llm::MetadataQuery query;
                query.model_id = model.id;
                query.base_url = entry.connection.base_url;
                query.backend = entry.backend;
                query.provider_name = entry.name;
                query.metadata_provider = entry.metadata_provider;
                llm::MetadataResult result = metadata_hook(query, entry.metadata_match);
                if (!result.answer) outcome.metadata_unavailable |= result.unavailable;
                if (auto& fill = result.answer; fill.has_value()) {
                    if (wants_window && fill->context_window_tokens.has_value()) {
                        model.context_window_tokens = fill->context_window_tokens;
                    }
                    if (wants_cap && fill->max_tokens.has_value()) {
                        model.max_tokens = fill->max_tokens;
                    }
                    if (wants_ladder && !fill->efforts.empty()) {
                        outcome.catalog_efforts.insert_or_assign(model.id,
                                                                 std::move(fill->efforts));
                    }
                }
            } catch (...) {
                // Enrichment must never fail a listing; the unfilled model
                // degrades exactly as if no metadata catalog existed.
            }
        }
    }
    return outcome;
}

std::shared_ptr<const CatalogRuntime::ProviderDiscovery> ModelCatalogService::PublishLocked(
    const ProviderEntry& entry, const DiscoveryOutcome& outcome) const {
    // Built privately and published last, as an immutable record: readers that
    // copied the previous record's pointer keep a consistent view, and a
    // failure partway never leaves a half-filled record visible.
    auto built = std::make_shared<CatalogRuntime::ProviderDiscovery>();
    CatalogRuntime::ProviderDiscovery& cache = *built;
    const auto publish = [&]() -> std::shared_ptr<const CatalogRuntime::ProviderDiscovery> {
        std::shared_ptr<const CatalogRuntime::ProviderDiscovery> record = std::move(built);
        runtime_.discovery_[entry.name] = record;
        return record;
    };
    cache.attempted = true;
    cache.attempted_at = std::chrono::steady_clock::now();
    cache.generation = runtime_.generation_;
    if (!outcome.catalog_present) {
        cache.ok = false;
        cache.error = "no model catalog registered for backend '" + entry.backend + "'";
        return publish();
    }
    if (!outcome.ok) {
        cache.ok = false;
        cache.error = outcome.error.empty() ? "catalog request failed" : outcome.error;
        return publish();
    }
    cache.ok = true;
    cache.error.clear();
    cache.metadata_pending = outcome.metadata_unavailable;
    for (auto& model : outcome.models) {
        if (model.id.empty()) continue;  // unaddressable; not a config the caller wrote
        cache.models.insert_or_assign(model.id, std::move(model));
    }
    // The variant recipe per discovered model, computed ONCE here: the entry's
    // declared recipe (list of effort names or named bodies), or -- when the
    // entry declares none -- the model's own advertised ladder, verbatim: the
    // backend's reading of its listing, else the metadata catalog's
    // (FetchOutcome). This is the autodetection: a listing that advertises
    // ["max","high","low"] for a model gives it @max, @high and @low without
    // a line of config. A model advertising no ladder (a bare reasoning
    // toggle, or nothing reasoning-shaped) gets none.
    // List-form entries carry no parameters of their own: MakeVariantResolved
    // derives them at sibling-build time, where the model's resolved
    // max_tokens is available for the anthropic budget clamp. Map-form
    // entries were validated at parse and pass through verbatim.
    // An entry that DECLARED variants -- an explicit empty list included, the
    // operator's opt-out -- is never autodetected over.
    for (const auto& [id, discovered] : cache.models) {
        std::vector<ModelVariant> declared = entry.variants;
        if (!entry.variants_declared) {
            std::vector<std::string> efforts;
            if (auto own = EffortsFor(entry.backend, discovered.metadata, runtime_.efforts_hook_)) {
                efforts = std::move(*own);
            } else if (const auto it = outcome.catalog_efforts.find(id);
                       it != outcome.catalog_efforts.end()) {
                efforts = it->second;
            }
            if (efforts.empty()) continue;  // no ladder advertised: no variants
            // The model's OWN ladder, in the catalog's order -- the rungs the
            // backend says exist, autodetected.
            // Validated against the known vocabulary, unlike the config-file
            // path (ParseVariants) which already rejects unknown names at
            // parse time: an autodetected name outside it would otherwise
            // resolve as an addressable variant whose parameters are never
            // derived (MakeVariantResolved's IsKnownEffortName guard skips
            // it), sending a request byte-for-byte identical to the base
            // model with no warning that the selector did nothing.
            for (const auto& effort : efforts) {
                if (!IsKnownEffortName(effort)) {
                    common::DefaultLogger().warn(
                        "providers.json: model '{}' advertises an unknown effort '{}' via "
                        "discovery; skipping that variant (known: high, low, max, medium, "
                        "minimal, none, xhigh)",
                        id, effort);
                    continue;
                }
                declared.push_back(ModelVariant{effort, {}, std::nullopt, std::nullopt, true});
            }
        }
        if (declared.empty()) continue;
        // List-form entries carry no parameters of their own: MakeVariantResolved
        // derives them at sibling-build time, where the model's resolved
        // max_tokens is available for the anthropic budget clamp. Map-form
        // entries were validated at parse and pass through untouched.
        cache.variants_by_model.emplace(id, std::move(declared));
    }
    // Materialize every discovered model now: this is what puts them in
    // ModelRefs() and the /model picker's ListModels, and it means a later
    // Resolve() of any of
    // them is a lookup, never a rebuild. Values are written here -- once,
    // under the mutex, before any snapshot escapes -- and never mutated after.
    for (const auto& [id, discovered] : cache.models) {
        const ModelRef ref{entry.name, id};
        const std::string key = ref.str();
        if (catalog_.models_.count(key) || runtime_.overlay_.count(key)) continue;
        runtime_.overlay_.emplace(
            key, std::make_shared<const ResolvedModel>(BuildDiscoveredModel(entry, discovered)));
        // Variant siblings materialize lazily (ResolveVariant serves them from
        // overlay_ on first resolve) -- NOT here: a discover-entry lists
        // hundreds of models, and pre-building three siblings each would trade
        // the lazy-fetch design for an eager one. The ref-keyed lookup in
        // ResolveVariant makes the cost pay-per-use.
    }
    return publish();
}

std::vector<std::string> ModelCatalogService::ModelRefs() const {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    // Static ∪ cached-discovered ∪ cached-discovered variant siblings. All
    // three sources are individually sorted, but a concatenation interleaves
    // wrongly ("local/zdisc" sorts before "mixed/static1" yet lives in the
    // other map) -- so merge, skipping refs a static entry already provides
    // (an enriched static model and a parsed static variant sibling both live
    // in the catalog), and sort once at the end. A cold cache contributes
    // nothing: this is a listing, never a discovery trigger.
    std::vector<std::string> out;
    out.reserve(catalog_.models_.size() + runtime_.overlay_.size());
    for (const auto& [key, unused] : catalog_.models_) out.push_back(key);
    for (const auto& [key, unused] : runtime_.overlay_) {
        if (!catalog_.models_.count(key)) out.push_back(key);
    }
    // The variant siblings of every model the discovery cache lists --
    // discovered ones and static twins alike. VariantsOfLocked applies the
    // same precedence the resolver does: a static base's own declared
    // siblings are catalog entries already (the dedup below drops the
    // overlap), and an explicit `variants: []` opt-out suppresses the
    // autodetected ladder. A static model the listing does not name has no
    // discovered ladder to list. Static keys are walked as well as the
    // overlay: a twin sits in the overlay only once something resolved it,
    // and a refresh evicts it, so walking the overlay alone dropped a twin's
    // ladder from the listing after every ctrl+r. A variant sibling
    // re-derives its base, which keeps a /think switch from changing the
    // listing.
    const auto add_variants = [&](const std::string& key) {
        const auto slash = key.find('/');
        if (slash == std::string::npos) return;
        const std::string provider = key.substr(0, slash);
        const std::string model_id = SplitVariantSuffix(key.substr(slash + 1)).first;
        const auto record = runtime_.discovery_record(provider);
        if (!record || !record->ok) return;
        if (!record->models.count(model_id)) return;
        for (const auto& name : VariantsOfLocked(provider, model_id)) {
            out.push_back(provider + "/" + model_id + "@" + name);
        }
    };
    for (const auto& [key, unused] : catalog_.models_) add_variants(key);
    for (const auto& [key, unused] : runtime_.overlay_) add_variants(key);

    // The picker filters: whitelist keeps only the listed
    // model ids for that provider, then blacklist removes the listed ones.
    // Resolution is untouched -- this is a listing concern, not an access rule.
    // Providers_ is keyed by name and stable after parse, so the lookups are
    // safe without a second lock.
    bool filtered = false;
    for (const auto& [name, entry] : catalog_.providers_) {
        if (!entry.whitelist.empty() || !entry.blacklist.empty()) filtered = true;
    }
    if (filtered) {
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [&](const std::string& key) {
                                     const auto slash = key.find('/');
                                     if (slash == std::string::npos) return false;
                                     const auto entry = catalog_.providers_.find(key.substr(0, slash));
                                     if (entry == catalog_.providers_.end()) return false;
                                     // A variant ref filters by its BASE id: hiding
                                     // a model must hide its variants too, and a
                                     // whitelist of base ids must keep them.
                                     const std::string model_id =
                                         SplitVariantSuffix(key.substr(slash + 1)).first;
                                     if (!entry->second.whitelist.empty() &&
                                         std::find(entry->second.whitelist.begin(),
                                                   entry->second.whitelist.end(),
                                                   model_id) == entry->second.whitelist.end()) {
                                         return true;
                                     }
                                     return std::find(entry->second.blacklist.begin(),
                                                      entry->second.blacklist.end(),
                                                      model_id) != entry->second.blacklist.end();
                                 }),
                    out.end());
    }

    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

DiscoveryStatus ModelCatalogService::discovery_status(const std::string& provider_name) const {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    const auto record = runtime_.discovery_record(provider_name);
    if (!record) return {};
    return DiscoveryStatus{record->attempted, record->ok, record->error};
}

std::vector<DiscoveryRefreshOutcome> ModelCatalogService::RefreshDiscovery() const {
    std::vector<DiscoveryRefreshOutcome> outcomes;
    for (const auto& [name, entry] : catalog_.providers_) {
        if (!entry.discover) continue;
        outcomes.push_back(RefreshProvider(entry));
    }
    return outcomes;
}

DiscoveryRefreshOutcome ModelCatalogService::RefreshProvider(const ProviderEntry& entry,
                                                             bool only_if_metadata_pending) const {
    const std::string& name = entry.name;
    // Fetch holding only this provider's gate: refreshing a hung catalog
    // costs this provider its 10 s, never the process its config reads, and
    // distinct providers refresh in parallel. gate_for looks the gate up
    // under runtime_.mutex_ and releases it before the gate is taken (lock
    // order gate -> mutex_): a bare gates_ lookup here raced a concurrent
    // resolver inserting another provider's gate.
    std::lock_guard<std::mutex> gate_lock(runtime_.gate_for(name).mtx);
    if (only_if_metadata_pending) {
        // Another refresh may have filled it while this one waited.
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        const auto record = runtime_.discovery_record(name);
        if (!record || !record->metadata_pending) return {name, true, "", 0};
    }
    const DiscoveryOutcome outcome = FetchOutcome(entry);

    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    // A FAILED refresh over a previously good fetch keeps the good data: the
    // backend being down for this Ctrl+R must not empty the picker or make
    // models that resolved a minute ago "unknown". The failure is reported in
    // the outcome (and logged), not stored over the cache.
    if (!outcome.ok) {
        const auto previous = runtime_.discovery_record(name);
        if (previous && previous->ok) {
            const std::string error =
                outcome.error.empty() ? "catalog request failed" : outcome.error;
            common::DefaultLogger().warn(
                "providers.json: discovery refresh for '{}' failed ({}); keeping the previous "
                "{} models",
                name, error, previous->models.size());
            return DiscoveryRefreshOutcome{name, false, error, previous->models.size()};
        }
    }
    // Evict and republish atomically, under one lock acquisition: the listing
    // switches to the fresh data the moment the lock is released, and readers
    // holding snapshots of the old overlays keep those objects alive --
    // replacing an entry never pulls it out from under a holder. The evicted
    // entries are kept until the publish succeeds: a publish that throws (a
    // backend's efforts hook) must not leave the old record serving models
    // whose overlays are gone.
    std::map<std::string, std::shared_ptr<const ResolvedModel>> evicted;
    for (auto it = runtime_.overlay_.begin(); it != runtime_.overlay_.end();) {
        if (it->second->ref.provider == name) {
            evicted.insert(runtime_.overlay_.extract(it++));
        } else {
            ++it;
        }
    }
    try {
        const auto record = PublishLocked(entry, outcome);
        return DiscoveryRefreshOutcome{name, record->ok, record->error, record->models.size()};
    } catch (...) {
        for (auto& [key, model] : evicted) runtime_.overlay_.insert_or_assign(key, std::move(model));
        throw;
    }
}

}  // namespace minimal::config
