#include "minimal/config/model_catalog_service.hpp"

#include "minimal/config/providers_internal.hpp"
#include <algorithm>
#include <iterator>
#include <map>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/common/json_config_loader.hpp"

namespace minimal::config {

namespace {

// Whether two ladders name the same rungs, in order.
bool SameVariantNames(const std::vector<ModelVariant>& a, const std::vector<ModelVariant>& b) {
    return std::equal(
        a.begin(), a.end(), b.begin(), b.end(),
        [](const ModelVariant& x, const ModelVariant& y) { return x.name == y.name; });
}

// The rungs of `ladder` a publish turns into variants (the rest warn and skip).
std::vector<std::string> KnownEfforts(const std::vector<std::string>& ladder) {
    std::vector<std::string> known;
    std::copy_if(ladder.begin(), ladder.end(), std::back_inserter(known),
                 [](const std::string& word) { return IsKnownEffortName(word); });
    return known;
}

}  // namespace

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
    // A hook that cannot revalidate ignores the stored validators and never
    // answers not_modified: every refresh is a full listing.
    RevalidatingDiscoveryHook adapted;
    if (hook) {
        adapted = [hook = std::move(hook)](const std::string& kind,
                                           const llm::ProviderConfig& connection,
                                           const llm::CatalogValidators&) {
            return hook(kind, connection);
        };
    }
    SetDiscoveryHook(std::move(adapted));
}

void ModelCatalogService::SetDiscoveryHook(RevalidatingDiscoveryHook hook) {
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

void ModelCatalogService::SetChangedHook(std::function<void()> hook) {
    auto shared = hook ? std::make_shared<const std::function<void()>>(std::move(hook)) : nullptr;
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    runtime_.changed_hook_ = std::move(shared);
}

// Calls nest (a resolve's lazy listing fetch is RefreshProvider; the static
// warm-up resolves each model): only the outermost notice for a catalog on
// a thread reports, once, for everything under it. Per catalog: a call on
// one inside a call on another (two configs live at startup) is outermost
// for its own.
class ModelCatalogService::ChangeNotice {
public:
    explicit ChangeNotice(const ModelCatalogService& service) : runtime_(service.runtime_) {
        if (std::find(open_.begin(), open_.end(), &runtime_) != open_.end()) return;
        {
            std::lock_guard<std::mutex> lock(runtime_.mutex_);
            start_ = runtime_.content_version_;
        }
        open_.push_back(&runtime_);  // last: a throw leaves nothing open
        outermost_ = true;
    }
    ~ChangeNotice() {
        if (!outermost_) return;
        // Still open while the hook runs: a hook that calls back in (it
        // should only signal) is nested, and cannot re-enter itself.
        Report();
        open_.erase(std::find(open_.begin(), open_.end(), &runtime_));
    }
    ChangeNotice(const ChangeNotice&) = delete;
    ChangeNotice& operator=(const ChangeNotice&) = delete;

private:
    void Report() const {
        std::shared_ptr<const std::function<void()>> hook;
        {
            std::lock_guard<std::mutex> lock(runtime_.mutex_);
            if (runtime_.content_version_ == start_) return;
            hook = runtime_.changed_hook_;
        }
        if (hook == nullptr || !*hook) return;
        // A signal by contract; a throw must not leave a destructor, nor
        // undo the change it reports.
        try {
            (*hook)();
        } catch (...) {
        }
    }

    // The catalogs with a notice open on this thread.
    static thread_local std::vector<const CatalogRuntime*> open_;
    const CatalogRuntime& runtime_;
    bool outermost_ = false;
    std::uint64_t start_ = 0;
};

thread_local std::vector<const CatalogRuntime*> ModelCatalogService::ChangeNotice::open_;

// One Resolve call's working state. Owns the unique_lock on runtime_.mutex_ for
// the call; the only places it is released are Unlocked scopes, which re-lock on
// every exit path (a throwing hook included), so "the config lock is held
// unless this block says otherwise" is something the compiler checks rather than
// a convention each function repeats.
class ModelCatalogService::Resolution {
public:
    Resolution(const ModelCatalogService& service, bool cached_only)
        : svc_(service),
          catalog_(service.catalog_),
          runtime_(service.runtime_),
          cached_only_(cached_only),
          lock_(service.runtime_.mutex_) {}

    std::shared_ptr<const ResolvedModel> Resolve(const ModelRef& ref);
    // ReconsultMetadata's question for one static model: the metadata
    // catalog asked again, its answer replacing the recorded one.
    void Reconsult(const ModelRef& ref) {
        if (const ProviderEntry* entry = svc_.FindProviderLocked(ref.provider);
            entry != nullptr && entry->metadata) {
            EnrichFromMetadata(*entry, ref.model, ref.str(), /*again=*/true);
        }
    }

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

    // An `@effort` sibling taken on trust (ResolveCached, nothing recorded
    // for the base's ladder): provisional, never cached. Null when the
    // backend's variant hook refuses the word (anthropic has no `minimal`)
    // -- a word nothing listed is a miss like any other, never a throw out
    // of a lookup that promises a model or null.
    std::shared_ptr<const ResolvedModel> Trusted(const ResolvedModel& base,
                                                 const ModelVariant& variant,
                                                 const nlohmann::json& metadata) const {
        try {
            ResolvedModel trusted =
                MakeVariantResolved(base, variant, runtime_.variant_params_hook_, metadata);
            trusted.provisional = true;
            return std::make_shared<const ResolvedModel>(std::move(trusted));
        } catch (const std::exception&) {
            return nullptr;
        }
    }

    // What a resolve built, kept in the overlay for the next one. The
    // overlay is what Peek and ModelRefs read, so a new entry can change a
    // listing row (a static twin's window, a ladder's sibling listed): a
    // change, which the call's ChangeNotice reports.
    std::shared_ptr<const ResolvedModel> Memo(const std::string& ref_key, ResolvedModel built) {
        const auto [it, inserted] = runtime_.overlay_.emplace(
            ref_key, std::make_shared<const ResolvedModel>(std::move(built)));
        if (inserted) ++runtime_.content_version_;
        return it->second;
    }

    // An `@effort` sibling from a RECORDED ladder (the listing's, the
    // metadata catalog's), built once and served from the overlay. The
    // backend's variant hook can still refuse a word a ladder recorded:
    // Resolve reports that, ResolveCached answers it as a miss -- its promise
    // is a model or null, never a throw (see Trusted).
    std::shared_ptr<const ResolvedModel> Recorded(const std::string& ref_key,
                                                  const ResolvedModel& base,
                                                  const ModelVariant& variant,
                                                  const nlohmann::json& metadata) {
        try {
            return Memo(ref_key, MakeVariantResolved(base, variant,
                                                     runtime_.variant_params_hook_, metadata));
        } catch (const std::exception&) {
            if (!cached_only_) throw;
            return nullptr;
        }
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
    // `again` (Reconsult): asked even though the model was answered, and
    // the answer replaces the recorded one -- withdrawn when the catalog no
    // longer knows the model, kept when it has no data.
    void EnrichFromMetadata(const ProviderEntry& entry, const std::string& model_id,
                            const std::string& ref_key, bool again = false);
    // Drops what metadata enrichment recorded for `ref_key`: the enriched
    // copy, its ladder and the variant siblings built from it. Config lock
    // held.
    void ForgetMetadataLocked(const std::string& ref_key) {
        runtime_.overlay_.erase(ref_key);
        runtime_.metadata_variants_.erase(ref_key);
        const std::string siblings = ref_key + "@";
        for (auto it = runtime_.overlay_.lower_bound(siblings);
             it != runtime_.overlay_.end() && it->first.rfind(siblings, 0) == 0;) {
            it = runtime_.overlay_.erase(it);
        }
    }

    // The discovery record a resolve reads: fetched now when it is due
    // (CurrentDiscovery, under the provider's gate), or -- cached_only_ --
    // whatever is published, possibly nothing.
    std::shared_ptr<const CatalogRuntime::ProviderDiscovery> UsableDiscovery(
        const ProviderEntry& entry) {
        if (cached_only_) return runtime_.discovery_record(entry.name);
        const std::unique_lock<std::mutex> gate = AcquireGate(entry.name);
        return CurrentDiscovery(entry);
    }

    const ModelCatalogService& svc_;
    const ImmutableCatalog& catalog_;
    const CatalogRuntime& runtime_;
    // ResolveCached: answer from what is published, never fetch; a
    // discover-entry's model or @effort nothing cached speaks for is taken
    // on trust (built, not cached -- the next listing replaces it).
    const bool cached_only_;
    std::unique_lock<std::mutex> lock_;
};

std::shared_ptr<const ResolvedModel> ModelCatalogService::Resolve(const ModelRef& ref,
                                                                  bool cached_only) const {
    // A cached resolve fetches nothing, but may keep what it built (a
    // static twin enriched from the stored listing): a change too.
    const ChangeNotice notice(*this);
    Resolution resolution(*this, cached_only);
    return resolution.Resolve(ref);
}

void ModelCatalogService::EnrichStaticModels(const std::function<bool()>& stop) const {
    const ChangeNotice notice(*this);
    std::vector<ModelRef> refs;
    {
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        for (const auto& [key, model] : catalog_.models_) {
            const ProviderEntry* entry = FindProviderLocked(model->ref.provider);
            if (entry == nullptr || entry->discover || !entry->metadata) continue;
            // A parse-time variant sibling: its base's resolve answers for it.
            if (!SplitVariantSuffix(model->ref.model).second.empty()) continue;
            refs.push_back(model->ref);
        }
    }
    for (const auto& ref : refs) {
        if (stop && stop()) return;
        // One model's failure is its own: the others are still asked.
        try {
            Resolution resolution(*this, /*cached_only=*/false);
            (void)resolution.Resolve(ref);
        } catch (...) {
        }
    }
}

void ModelCatalogService::ReconsultMetadata(const std::function<bool()>& stop) const {
    const ChangeNotice notice(*this);
    std::vector<ModelRef> refs;
    {
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        // What the catalog answered: an enriched copy, or a recorded miss.
        // Only a non-discover entry's static models: a discover entry's
        // overlay is its listing's, filled with the listing (below, or at
        // its next refresh).
        const auto answered = [&](const std::string& key) {
            const auto model = catalog_.models_.find(key);
            if (model == catalog_.models_.end()) return;  // a variant sibling, or a listed model
            const ProviderEntry* entry = FindProviderLocked(model->second->ref.provider);
            if (entry == nullptr || entry->discover || !entry->metadata) return;
            refs.push_back(model->second->ref);
        };
        for (const auto& [key, unused] : runtime_.overlay_) answered(key);
        for (const auto& [key, unused] : runtime_.metadata_tombstones_) {
            if (runtime_.overlay_.count(key) == 0) answered(key);
        }
    }
    for (const auto& ref : refs) {
        if (stop && stop()) return;
        try {
            Resolution resolution(*this, /*cached_only=*/false);
            resolution.Reconsult(ref);
        } catch (...) {
        }
    }
    RefillPendingListings(stop);
}

void ModelCatalogService::RefillPendingListings(const std::function<bool()>& stop) const {
    // Only the gaps of a listing still waiting on the metadata catalog: a
    // window or cap filled before stands, as a listed one would (the next
    // fetch fills afresh). Its models were asked when it was fetched, so
    // this asks about no model the catalog was not asked about before.
    const auto waiting = [](const CatalogRuntime::ProviderDiscovery* record) {
        return record != nullptr && record->ok && record->metadata_pending &&
               !record->from_disk_cache;
    };
    std::vector<const ProviderEntry*> entries;
    {
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        for (const auto& [name, entry] : catalog_.providers_) {
            if (entry.discover && entry.metadata &&
                waiting(runtime_.discovery_record(name).get())) {
                entries.push_back(&entry);
            }
        }
    }
    for (const ProviderEntry* entry : entries) {
        if (stop && stop()) return;
        // One provider's failure is its own: its listing stands as it was.
        try {
            // Under the gate (lock order gate -> mutex_): no fetch of this
            // provider publishes meanwhile, nor persists over what this does.
            const std::lock_guard<std::mutex> gate(runtime_.gate_for(entry->name).mtx);
            const FetchHooks hooks = SnapshotHooks();
            std::shared_ptr<const CatalogRuntime::ProviderDiscovery> record;
            {
                std::lock_guard<std::mutex> lock(runtime_.mutex_);
                record = runtime_.discovery_record(entry->name);
            }
            // A record from an older hook is refetched at its next resolve.
            if (!waiting(record.get()) || record->generation != hooks.generation) continue;
            DiscoveryOutcome outcome;
            outcome.catalog_present = true;
            outcome.ok = true;
            outcome.validators = record->validators;
            outcome.models.reserve(record->models.size());
            for (const auto& [id, model] : record->models) outcome.models.push_back(model);
            // The ladders it published stand unless the catalog answers one
            // anew: a model the catalog cannot answer now keeps its rungs
            // when another model's fill republishes the listing. (Where the
            // listing advertises its own, PublishLocked reads that first.)
            if (!entry->variants_declared) {
                for (const auto& [id, variants] : record->variants_by_model) {
                    std::vector<std::string> ladder;
                    ladder.reserve(variants.size());
                    for (const auto& variant : variants) ladder.push_back(variant.name);
                    outcome.catalog_efforts.emplace(id, std::move(ladder));
                }
            }
            // The published ladders, to tell an answer the fill replaced.
            const auto published_efforts = outcome.catalog_efforts;
            FillFromMetadata(*entry, hooks, outcome);
            // A ladder PublishLocked turns into variants: one rung it knows,
            // and not the one the listing already publishes.
            const auto ladder_publishes = [&](const std::string& id) {
                const auto it = outcome.catalog_efforts.find(id);
                if (it == outcome.catalog_efforts.end() ||
                    std::none_of(it->second.begin(), it->second.end(),
                                 [](const std::string& word) { return IsKnownEffortName(word); })) {
                    return false;
                }
                const auto was = published_efforts.find(id);
                return was == published_efforts.end() || KnownEfforts(was->second) !=
                                                             KnownEfforts(it->second);
            };
            // Still waiting, and nothing new: nothing to publish (a publish
            // drops what the provider's models built, and is announced).
            const auto filled_anew = [&] {
                for (const auto& model : outcome.models) {
                    const auto was = record->models.find(model.id);
                    if (was == record->models.end() ||
                        model.context_window_tokens != was->second.context_window_tokens ||
                        model.max_tokens != was->second.max_tokens ||
                        ladder_publishes(model.id)) {
                        return true;
                    }
                }
                return false;
            };
            if (outcome.metadata_unavailable && !filled_anew()) continue;
            std::shared_ptr<const CatalogRuntime::ProviderDiscovery> published;
            {
                std::lock_guard<std::mutex> lock(runtime_.mutex_);
                if (runtime_.discovery_record(entry->name) != record) continue;
                published = ReplaceLocked(*entry, outcome, record->generation, record->fetched_at);
            }
            Persist(*entry, *published, outcome);
        } catch (...) {
        }
    }
}

std::shared_ptr<const ResolvedModel> ModelCatalogService::Peek(const ModelRef& ref) const {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    const auto lookup = [&](const std::string& key) -> std::shared_ptr<const ResolvedModel> {
        if (const auto it = runtime_.overlay_.find(key); it != runtime_.overlay_.end()) {
            return it->second;
        }
        if (const auto it = catalog_.models_.find(key); it != catalog_.models_.end()) {
            return it->second;
        }
        return nullptr;
    };
    if (auto found = lookup(ref.str())) return found;
    // A variant not built yet: its base's window and wire id are its own (a
    // variant declaring different ones is a parse-time catalog entry).
    const auto [base_id, variant_name] = SplitVariantSuffix(ref.model);
    if (variant_name.empty()) return nullptr;
    return lookup(ref.provider + "/" + base_id);
}

std::shared_ptr<const ResolvedModel> ModelCatalogService::Resolution::Resolve(const ModelRef& ref) {
    const std::string key = ref.str();

    // A listing published while the metadata catalog had no data lacks what
    // the catalog would have filled. Its models are already materialized, so
    // nothing below would ever fetch again: the next resolve of any of them,
    // a backoff after the last attempt, fetches and republishes the provider
    // (a refresh's evict-and-replace), until the catalog has answered.
    if (const ProviderEntry* entry = svc_.FindProviderLocked(ref.provider);
        !cached_only_ && entry != nullptr && entry->discover &&
        MetadataRetryDueLocked(entry->name)) {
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
    if (cached_only_) {
        // What the published listing says, else the id on trust: a session
        // starts on the one model it names without waiting on -- or, for a
        // burst of headless runs, rate-limiting each other on -- a catalog
        // fetch. A wrong id is the backend's to refuse, as a model error.
        if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) {
            return it->second;
        }
        const llm::DiscoveredModel* listed = nullptr;
        if (const auto record = runtime_.discovery_record(entry.name); record && record->ok) {
            if (const auto it = record->models.find(model_id); it != record->models.end()) {
                listed = &it->second;  // the record is immutable and lives in discovery_
            }
        }
        if (const auto static_it = catalog_.models_.find(ref_key);
            static_it != catalog_.models_.end()) {
            // A static twin is real either way: enriched from the listing it
            // is in, else the caller's fallbacks (metadata, its parsed self).
            if (listed == nullptr) return nullptr;
            return Memo(ref_key, EnrichFromDiscovery(*static_it->second, *listed));
        }
        if (listed != nullptr) {
            // Listed but not materialized (cannot happen after PublishLocked;
            // built rather than trusted to that).
            return Memo(ref_key, BuildDiscoveredModel(entry, *listed));
        }
        // On trust: the entry's own window and cap, if it declares them; the
        // listing's arrive with the next refresh. Not cached, so that refresh
        // is what a later resolve sees.
        ResolvedModel trusted = BuildDiscoveredModel(
            entry, llm::DiscoveredModel{model_id, std::nullopt, nlohmann::json::object(),
                                        std::nullopt});
        trusted.provisional = true;
        return std::make_shared<const ResolvedModel>(std::move(trusted));
    }
    // Built already: answered without the gate, which a fetch in flight holds
    // for its whole round trip -- the double-check below returns the overlay
    // whatever the record says, so waiting first only stalled this resolve.
    if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) return it->second;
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
            return Memo(ref_key, EnrichFromDiscovery(*static_it->second, discovered->second));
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
            record && record->attempted && (!record->ok || record->refetch_failed) &&
            std::chrono::steady_clock::now() - record->attempted_at >=
                runtime_.discovery_retry_backoff_;
        return !record || !record->attempted || record->generation != runtime_.generation_ ||
               failed_and_due;
    };
    auto record = runtime_.discovery_record(entry.name);
    if (!due(record)) return record;
    // A good listing from an older hook is revalidated rather than refetched
    // outright, when the backend can say "unchanged" -- unless it still waits
    // on the metadata catalog: a "not modified" would keep its gaps, so it is
    // listed afresh and filled again.
    const auto previous = record && record->ok ? record : nullptr;
    const llm::CatalogValidators stored = previous && !previous->metadata_pending
                                              ? previous->validators
                                              : llm::CatalogValidators{};
    // The hook does network I/O -- no config lock held across it.
    const Fetched fetched = [&] {
        const Unlocked released(lock_);
        return svc_.FetchOutcome(entry, stored);
    }();
    // A record published while we fetched is as fresh as ours: keep it.
    if (record = runtime_.discovery_record(entry.name); record && !due(record)) return record;
    const auto now = std::chrono::system_clock::now();
    if (fetched.outcome.not_modified && previous) {
        record = svc_.RevalidatedLocked(entry, *previous, fetched.outcome.validators,
                                        fetched.generation, now);
    } else if (!fetched.outcome.ok && fetched.outcome.catalog_present && previous) {
        // The refresh rule (RefreshGroup): a failed fetch never replaces a
        // good listing, nor evicts the models it built. Kept, and retried a
        // backoff later; nothing is persisted. No catalog for the backend at
        // all (its plugin disabled) is no outage: the listing goes.
        return svc_.KeptOverFailureLocked(entry, *previous, fetched.outcome, fetched.generation);
    } else {
        record = svc_.ReplaceLocked(entry, fetched.outcome, fetched.generation, now);
    }
    if (record->ok) {
        // Still under the gate, so a concurrent fetch of this provider cannot
        // persist an older listing over this one.
        const Unlocked released(lock_);
        svc_.Persist(entry, *record, fetched.outcome);
    }
    return record;
}

std::shared_ptr<const ResolvedModel> ModelCatalogService::Resolution::ResolveVariant(
    const ProviderEntry& entry, const std::string& base_id, const std::string& variant_name,
    const std::string& ref_key) {
    // Served-from-overlay first: the sibling is built at most once per ref per
    // process, exactly like every other overlay value (every publish evicts
    // the provider's, so a rebuild after a refresh picks up a changed recipe).
    if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) {
        return it->second;
    }

    const std::string base_key = entry.name + "/" + base_id;

    // The variant must be DECLARED for this base. Static bases declared theirs
    // at parse time -- and their siblings were materialized into the catalog
    // then, so a static variant simply IS a catalog entry; check that first and
    // skip the rebuild entirely.
    if (const auto static_it = catalog_.models_.find(ref_key); static_it != catalog_.models_.end()) {
        const auto& sibling = static_it->second;
        // Under a discover entry the parse-time sibling copied a base whose
        // window or cap the listing fills: fill the sibling's the same way,
        // or a session on `m@high` runs without the compaction `m` gets.
        if (entry.discover && (!sibling->context_window_tokens || !sibling->max_tokens)) {
            const auto record = UsableDiscovery(entry);
            if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) {
                return it->second;
            }
            if (record && record->ok) {
                if (const auto listed = record->models.find(base_id);
                    listed != record->models.end()) {
                    return Memo(ref_key, EnrichFromDiscovery(*sibling, listed->second));
                }
            }
            // Not listed (or no listing): the metadata catalog fills the
            // base's gaps, as Resolve(base) does past a listing that does not
            // name it -- and the sibling takes the same window and cap.
            if (entry.metadata) EnrichFromMetadata(entry, base_id, base_key);
            if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) {
                return it->second;
            }
            if (const auto enriched = runtime_.overlay_.find(base_key);
                enriched != runtime_.overlay_.end()) {
                return Memo(ref_key,
                            EnrichFromDiscovery(
                                *sibling, llm::DiscoveredModel{
                                              base_id, enriched->second->context_window_tokens,
                                              nlohmann::json::object(),
                                              enriched->second->max_tokens}));
            }
        }
        return sibling;
    }

    // Everything else resolves through the base. Resolve the base WITHOUT the
    // suffix: a static base resolves as parsed (plus the discovery
    // enrichment, EnrichFromDiscovery), a discovered base runs the
    // lazy fetch (ResolveDiscovered unlocks around the hook, per its contract),
    // which is what makes `...@high` on a discover-entry fetch on first use.
    std::shared_ptr<const ResolvedModel> base;
    // Taken on trust (ResolveCached, nothing listed): built, never cached.
    bool provisional = false;
    bool static_base = false;
    if (const auto base_it = catalog_.models_.find(base_key); base_it != catalog_.models_.end()) {
        static_base = true;
        // Enrich the static base from its discovery twin -- the sibling must
        // carry the same window/cap a session on the base would get, or a
        // /think switch silently drops compaction. The twin's ladder is
        // discovery's answer, so discovery runs first if it has not this
        // generation: reading whatever record was there made a static model's
        // `@effort` unknown on a fresh server until a listing published --
        // a --model or default_model naming one failed every cold start.
        if (entry.discover) {
            const auto record = UsableDiscovery(entry);
            // A concurrent resolver may have built this sibling meanwhile.
            if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) {
                return it->second;
            }
            if (record && record->ok) {
                const auto discovered = record->models.find(base_id);
                if (discovered != record->models.end()) {
                    base = std::make_shared<const ResolvedModel>(
                        EnrichFromDiscovery(*base_it->second, discovered->second));
                }
            }
            // Not in the listing: the metadata-enriched copy -- the same base
            // a session on it would get, and its recorded ladder -- consulted
            // now when no base resolve made one yet: a cold `m@high` found
            // no ladder where resolving `m` first would have.
            if (!base) {
                if (entry.metadata) EnrichFromMetadata(entry, base_id, base_key);
                if (const auto it = runtime_.overlay_.find(ref_key); it != runtime_.overlay_.end()) {
                    return it->second;
                }
                if (const auto enriched = runtime_.overlay_.find(base_key);
                    enriched != runtime_.overlay_.end()) {
                    base = enriched->second;
                }
            }
        }
        if (!base) base = base_it->second;
    } else if (entry.discover) {
        base = ResolveDiscovered(entry, base_id, base_key);
        provisional = base != nullptr && base->provisional;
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
        if (metadata_it == runtime_.metadata_variants_.end()) {
            // No ladder recorded: ResolveCached consulted nothing
            // (EnrichFromMetadata), and a full resolve's consult just now
            // found a catalog with no data yet -- a final answer records a
            // ladder or a miss. Either way a known effort word is taken on
            // trust, as for a discovered model below -- unless the catalog
            // already said it has no answer, or (a full resolve) there is no
            // catalog to ask, so nothing will ever record one.
            if (!entry.metadata || !IsKnownEffortName(variant_name) ||
                runtime_.metadata_tombstones_.count(base_key) != 0 ||
                (!cached_only_ && !runtime_.metadata_hook_)) {
                return nullptr;
            }
            return Trusted(*base, ModelVariant{variant_name, {}, std::nullopt, std::nullopt, true},
                           base->declared_metadata);  // not cached: a later resolve consults
        }
        const auto name_it = std::find_if(metadata_it->second.begin(),
                                          metadata_it->second.end(),
                                          [&](const ModelVariant& v) {
                                              return v.name == variant_name;
                                          });
        if (name_it == metadata_it->second.end()) return nullptr;
        return Recorded(ref_key, *base, *name_it, base->declared_metadata);
    }
    // A static twin's explicit `variants: []` opt-out (see VariantsOf's
    // identical check) applies here too: reaching this line already means no
    // static sibling matched `variant_name`, so an opted-out base must answer
    // "undeclared" rather than falling through to the autodetected ladder.
    if (base->variants_declared) return nullptr;
    // The ladder, by VariantsOfLocked's precedence -- what the listing shows is
    // exactly what resolves: the listing's recipe for the base, else the
    // metadata catalog's recorded one. The record is held for the metadata
    // read below: the variant's wire shape may depend on what the backend
    // reported about the base model.
    const auto record = runtime_.discovery_record(entry.name);
    const llm::DiscoveredModel* listed = nullptr;
    const std::vector<ModelVariant>* ladder = nullptr;
    if (record && record->ok) {
        if (const auto it = record->models.find(base_id); it != record->models.end()) {
            listed = &it->second;
        }
        if (const auto it = record->variants_by_model.find(base_id);
            it != record->variants_by_model.end()) {
            ladder = &it->second;
        }
    }
    if (ladder == nullptr) {
        if (const auto it = runtime_.metadata_variants_.find(base_key);
            it != runtime_.metadata_variants_.end()) {
            ladder = &it->second;
        }
    }
    const auto named = [&](const std::vector<ModelVariant>& variants) {
        const auto it = std::find_if(variants.begin(), variants.end(),
                                     [&](const ModelVariant& v) { return v.name == variant_name; });
        if (it != variants.end()) declared = *it;
    };
    if (ladder != nullptr) {
        named(*ladder);
    } else if (cached_only_ && listed == nullptr) {
        // A static model the cached listing already answered for -- it is
        // not in it -- has one source of a ladder left, the metadata catalog.
        // With that off for the entry, or its answer already "unknown",
        // nothing will ever give the model one: no word is taken on trust,
        // exactly as for a static model under a plain entry.
        if (static_base && record && record->ok &&
            (!entry.metadata || runtime_.metadata_tombstones_.count(base_key) != 0)) {
            return nullptr;
        }
        // Nothing cached speaks for this model's ladder, and ResolveCached
        // never fetches one. The ladder only says which effort words a model
        // takes; the request needs none of it -- the backend's variant hook
        // maps the word to its wire form -- so the entry's own recipe, else
        // any word of the known vocabulary, is taken on trust, and a backend
        // that refuses it answers as a model error. A word outside the
        // vocabulary is still refused here.
        if (entry.variants_declared) {
            named(entry.variants);
        } else if (IsKnownEffortName(variant_name)) {
            declared = ModelVariant{variant_name, {}, std::nullopt, std::nullopt, true};
        }
        provisional = true;
    }
    if (!declared) return nullptr;  // undeclared (or the model advertises no efforts)

    // What discovery reported, else what the static entry declared.
    const nlohmann::json& metadata = listed != nullptr ? listed->metadata : base->declared_metadata;
    // On trust: not cached, so the next listing is what a later resolve sees
    // -- and the picker (ModelRefs, which lists the overlay) never shows it.
    if (provisional) return Trusted(*base, *declared, metadata);
    return Recorded(ref_key, *base, *declared, metadata);
}

void ModelCatalogService::Resolution::EnrichFromMetadata(const ProviderEntry& entry,
                                                         const std::string& model_id,
                                                         const std::string& ref_key, bool again) {
    // ResolveCached consults nothing: the hook may download a whole
    // metadata catalog, and it waits on the provider's gate behind a
    // listing fetch in flight. What an earlier resolve enriched (the
    // overlay, the recorded ladder) is what a cached resolve reads.
    if (cached_only_) return;
    // The config lock is held on entry: the hook snapshot and the
    // already-enriched checks below read mutex-guarded state directly.
    MetadataHook hook = runtime_.metadata_hook_;
    // Already enriched (or already answered "no answer"): the overlay or
    // tombstone IS the result; a second consult would repeat the Lookup on
    // every resolve of the same model. Asked again (Reconsult) is the one
    // exception: the catalog's data may have changed under the answer.
    const auto answered = [&] {
        return runtime_.overlay_.count(ref_key) != 0 ||
               runtime_.metadata_tombstones_.count(ref_key) != 0;
    };
    if (!again && answered()) return;
    if (!hook) return;

    // The hook may do I/O (a catalog plugin reads its cache; a refresh
    // may hit the network). Hold ONLY this provider's gate across it -- the
    // same discipline ResolveDiscovered uses, for the same reason.
    const std::unique_lock<std::mutex> gate = AcquireGate(entry.name);

    // Double-check UNDER the gate (ResolveDiscovered does the same): resolvers
    // that all passed the unlocked check above queue on the gate, and without
    // this each of them re-consulted the catalog after the first one had
    // already answered -- N concurrent resolves of one model meant N Lookups.
    if (!again && answered()) return;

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
    // The model was parsed away? It cannot be -- catalog_ is parse-time only
    // and ProvidersConfig has no removal path. The double-check under the gate
    // still re-verifies the tombstone in case a concurrent resolver enriched
    // terminal, so re-consulting never happens either way. Asked again, the
    // answer replaces what stands: that is the point of asking.
    if (!again && answered()) return;

    if (!answer.has_value()) {
        // A final miss is remembered. An unavailable catalog's is not: the
        // next resolve asks again, so a model first resolved while the
        // catalog had no data is enriched once it has some -- remembering
        // that miss would leave the model without its metadata until a
        // restart. Asked again, an unavailable catalog keeps what stands,
        // and a final miss withdraws what the catalog once filled.
        if (result.unavailable) return;
        if (again && runtime_.overlay_.count(ref_key) != 0) {
            ForgetMetadataLocked(ref_key);
            ++runtime_.content_version_;
        }
        runtime_.metadata_tombstones_.insert_or_assign(ref_key, true);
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
    bool ladder_answered = enriched.variants_declared;
    if (!enriched.variants_declared) {
        std::vector<std::string> efforts = llm::MetadataEffortLadder(*answer);
        ladder_answered = !efforts.empty();
        try {
            if (auto own = EffortsFor(enriched.backend, static_it->second->declared_metadata,
                                      runtime_.efforts_hook_)) {
                efforts = std::move(*own);
                ladder_answered = true;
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
    // An answer with a gap a catalog without data may still fill is not
    // remembered either: the overlay would freeze it. The next resolve asks
    // again; one that leaves no gap stands, whatever else had no data.
    if (result.unavailable &&
        (!enriched.context_window_tokens || !enriched.max_tokens || !ladder_answered)) {
        return;
    }
    if (again) {
        // The same answer as before changes nothing -- above all not the
        // variant siblings a session may be running on.
        const auto held = runtime_.overlay_.find(ref_key);
        const auto held_ladder = runtime_.metadata_variants_.find(ref_key);
        if (held != runtime_.overlay_.end() && held_ladder != runtime_.metadata_variants_.end() &&
            held->second->context_window_tokens == enriched.context_window_tokens &&
            held->second->max_tokens == enriched.max_tokens &&
            SameVariantNames(held_ladder->second, ladder)) {
            return;
        }
        // Siblings were built from the old base: rebuilt from the new one
        // at their next resolve.
        ForgetMetadataLocked(ref_key);
        runtime_.metadata_tombstones_.erase(ref_key);
    }
    // Assigned, not emplaced: a refresh evicts the provider's overlay and
    // recorded ladders together (ReplaceLocked), and a re-consult's answer
    // is the one that stands.
    runtime_.metadata_variants_.insert_or_assign(ref_key, std::move(ladder));
    runtime_.overlay_.insert_or_assign(ref_key,
                                       std::make_shared<const ResolvedModel>(std::move(enriched)));
    ++runtime_.content_version_;
}

ModelCatalogService::FetchHooks ModelCatalogService::SnapshotHooks() const {
    // Under runtime_.mutex_ (lock order gate -> mutex_, per CatalogRuntime)
    // rather than read bare: SetDiscoveryHook writes them under that mutex,
    // and a bare read of a std::function mid-assign is UB, however unlikely
    // the overlap. The copies are released before any hook runs -- the
    // network I/O must not hold any config lock.
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    return FetchHooks{runtime_.hook_, runtime_.metadata_hook_, runtime_.efforts_hook_,
                      runtime_.generation_};
}

ModelCatalogService::Fetched ModelCatalogService::FetchOutcome(
    const ProviderEntry& entry, const llm::CatalogValidators& stored) const {
    const FetchHooks hooks = SnapshotHooks();
    Fetched fetched{CallDiscoveryHook(entry, hooks, stored), hooks.generation};
    // Unchanged: the stored listing was filled when it was fetched.
    if (!fetched.outcome.not_modified) FillFromMetadata(entry, hooks, fetched.outcome);
    return fetched;
}

DiscoveryOutcome ModelCatalogService::CallDiscoveryHook(const ProviderEntry& entry,
                                                        const FetchHooks& hooks,
                                                        const llm::CatalogValidators& stored) {
    DiscoveryOutcome outcome;
    if (!hooks.discovery) {
        // Uninjected (a test or an unhosted config): report rather than treat
        // as success-with-zero-models, which would read as "backend serves
        // nothing".
        outcome.catalog_present = true;
        outcome.error = "no discovery hook set";
        return outcome;
    }
    try {
        outcome = hooks.discovery(entry.backend, entry.connection, stored);
        if (outcome.not_modified && stored.empty()) {
            // "Unchanged" from what? Nothing was stored to compare against.
            outcome = DiscoveryOutcome{};
            outcome.catalog_present = true;
            outcome.error = "the catalog answered \"not modified\" to an unconditional request";
        }
        return outcome;
    } catch (const std::exception& error) {
        // main.cpp's hook never throws; any other degrades the way a failed
        // listing does.
        outcome.catalog_present = true;
        outcome.error = error.what();
    } catch (...) {
        outcome.catalog_present = true;
        outcome.error = "unknown error";
    }
    return outcome;
}

void ModelCatalogService::FillFromMetadata(const ProviderEntry& entry, const FetchHooks& hooks,
                                           DiscoveryOutcome& outcome) {
    const MetadataHook& metadata_hook = hooks.metadata;
    const EffortsHook& efforts_hook = hooks.efforts;
    // Metadata defaults (docs/EXTENSIBILITY.md §2.7). The fallback order, per
    // field: the model's own config (a static twin), then the entry's
    // provider-level config, then the backend's listing, then the metadata
    // catalog. The listing wins on ids and, after config, on anything IT
    // reports;
    // the catalog fills only what it leaves unset -- a listed model with no
    // context window (a local server listed without its dialect) gets the
    // catalog's window without a line of config, and a model whose backend
    // says nothing about reasoning gets the catalog's effort ladder.
    // Consulted inside the same per-provider gate the fetch holds, so
    // the fill is serialized with the fetch that feeds it and a refreshed
    // listing re-fills from the current metadata answer. An entry that
    // declares its own `variants` keeps them: the catalog's ladder is not
    // even asked for, and PublishLocked's declared-recipe precedence is
    // untouched.
    // What the metadata catalog actually filled, logged once per pass: the
    // only way to see whether it earns its download for this provider.
    std::size_t filled_windows = 0;
    std::size_t filled_caps = 0;
    std::size_t filled_ladders = 0;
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
                query.artifact = model.artifact;
                llm::MetadataResult result = metadata_hook(query, entry.metadata_match);
                bool filled_window = false;
                bool filled_cap = false;
                bool filled_ladder = false;
                if (auto& fill = result.answer; fill.has_value()) {
                    if (wants_window && fill->context_window_tokens.has_value()) {
                        model.context_window_tokens = fill->context_window_tokens;
                        filled_window = true;
                    }
                    if (wants_cap && fill->max_tokens.has_value()) {
                        model.max_tokens = fill->max_tokens;
                        filled_cap = true;
                    }
                    if (wants_ladder) {
                        std::vector<std::string> ladder = llm::MetadataEffortLadder(*fill);
                        if (!ladder.empty()) {
                            outcome.catalog_efforts.insert_or_assign(model.id, std::move(ladder));
                            filled_ladder = true;
                        }
                    }
                }
                filled_windows += filled_window ? 1 : 0;
                filled_caps += filled_cap ? 1 : 0;
                filled_ladders += filled_ladder ? 1 : 0;
                // A gap a catalog without data may still fill keeps the
                // listing pending; one only final misses left stands.
                const bool gap = (wants_window && !filled_window) || (wants_cap && !filled_cap) ||
                                 (wants_ladder && !filled_ladder);
                if (result.unavailable && gap) outcome.metadata_unavailable = true;
            } catch (...) {
                // Enrichment must never fail a listing; the unfilled model
                // degrades exactly as if no metadata catalog existed.
            }
        }
    }
    if (filled_windows + filled_caps + filled_ladders == 0) return;
    std::string filled;
    const auto add = [&](std::size_t count, const char* what) {
        if (count == 0) return;
        filled += (filled.empty() ? "" : ", ") + std::string(what) + " for " +
                  std::to_string(count);
    };
    add(filled_windows, "context window");
    add(filled_caps, "output cap");
    add(filled_ladders, "effort ladder");
    common::DefaultLogger().info("model discovery: '{}': metadata filled {} of {} listed models",
                                 entry.name, filled, outcome.models.size());
}

std::shared_ptr<const CatalogRuntime::ProviderDiscovery> ModelCatalogService::PublishLocked(
    const ProviderEntry& entry, const DiscoveryOutcome& outcome, std::uint64_t generation,
    std::chrono::system_clock::time_point fetched_at, bool from_disk_cache) const {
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
    cache.fetched_at = fetched_at;
    cache.generation = generation;
    cache.validators = outcome.validators;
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
    cache.from_disk_cache = from_disk_cache;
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
            // The backend's reading of remote metadata, guarded as at the
            // other two call sites: a throwing reading says nothing, and the
            // catalog's ladder (if any) stands -- it must not fail a listing
            // already fetched.
            std::optional<std::vector<std::string>> own;
            try {
                own = EffortsFor(entry.backend, discovered.metadata, runtime_.efforts_hook_);
            } catch (...) {
                own.reset();
            }
            if (own) {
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
    // listing. A static model whose ladder the metadata catalog answered
    // lists it too: VariantsOf and a resolve serve it.
    const auto add_variants = [&](const std::string& key) {
        const auto slash = key.find('/');
        if (slash == std::string::npos) return;
        const std::string provider = key.substr(0, slash);
        const std::string model_id = SplitVariantSuffix(key.substr(slash + 1)).first;
        const auto record = runtime_.discovery_record(provider);
        const bool listed = record && record->ok && record->models.count(model_id) != 0;
        if (!listed && runtime_.metadata_variants_.count(provider + "/" + model_id) == 0) return;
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

std::shared_ptr<const CatalogRuntime::ProviderDiscovery> ModelCatalogService::ReplaceLocked(
    const ProviderEntry& entry, const DiscoveryOutcome& outcome, std::uint64_t generation,
    std::chrono::system_clock::time_point fetched_at, bool from_disk_cache) const {
    // Evict and republish atomically, under one lock acquisition: the listing
    // switches to the fresh data the moment the lock is released, and readers
    // holding snapshots of the old overlays keep those objects alive --
    // replacing an entry never pulls it out from under a holder. The
    // metadata enrichment's recorded ladders and misses for the provider's
    // static models go with their overlay copies, so the next resolve asks
    // the catalog again and its answer -- not the old one -- is recorded.
    // The evicted entries are kept until the publish succeeds: a publish
    // that throws must not leave the old record serving models whose
    // overlays are gone.
    // Every map is keyed "<provider>/<model>" (a provider name holds no
    // '/'), so the provider's share is one prefix range.
    const std::string prefix = entry.name + "/";
    const auto extract_prefixed = [&prefix](auto& map) {
        std::remove_reference_t<decltype(map)> taken;
        for (auto it = map.lower_bound(prefix);
             it != map.end() && it->first.compare(0, prefix.size(), prefix) == 0;) {
            taken.insert(map.extract(it++));
        }
        return taken;
    };
    auto evicted = extract_prefixed(runtime_.overlay_);
    auto evicted_ladders = extract_prefixed(runtime_.metadata_variants_);
    auto evicted_misses = extract_prefixed(runtime_.metadata_tombstones_);
    try {
        auto published = PublishLocked(entry, outcome, generation, fetched_at, from_disk_cache);
        ++runtime_.content_version_;
        return published;
    } catch (...) {
        // What the publish inserted before it threw goes first: those models
        // are from a listing the restored record never published.
        (void)extract_prefixed(runtime_.overlay_);
        (void)extract_prefixed(runtime_.metadata_variants_);
        (void)extract_prefixed(runtime_.metadata_tombstones_);
        runtime_.overlay_.merge(evicted);
        runtime_.metadata_variants_.merge(evicted_ladders);
        runtime_.metadata_tombstones_.merge(evicted_misses);
        throw;
    }
}

void ModelCatalogService::Persist(const ProviderEntry& entry,
                                  const CatalogRuntime::ProviderDiscovery& record,
                                  const DiscoveryOutcome& outcome) const {
    std::shared_ptr<DiscoveryCacheFile> cache;
    {
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        cache = runtime_.disk_cache_;
    }
    if (!cache || !record.ok) return;
    // The file is a cache: a listing that cannot be written (out of memory
    // copying it) costs the next process a fetch, never this one its listing.
    try {
        if (outcome.not_modified) {
            // The stored rows stand; only their age and validators move.
            cache->Revalidated(entry.name, DiscoveryCacheFile::Fingerprint(entry),
                               record.fetched_at, record.validators);
            return;
        }
        DiscoveryOutcome stored = outcome;
        stored.error.clear();
        cache->Store(entry.name,
                     DiscoveryCacheFile::Record{DiscoveryCacheFile::Fingerprint(entry),
                                                record.fetched_at, std::move(stored)});
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("model discovery cache: '{}' not stored: {}", entry.name,
                                     error.what());
    }
}

std::shared_ptr<const CatalogRuntime::ProviderDiscovery> ModelCatalogService::RevalidatedLocked(
    const ProviderEntry& entry, const CatalogRuntime::ProviderDiscovery& previous,
    const llm::CatalogValidators& validators, std::uint64_t generation,
    std::chrono::system_clock::time_point fetched_at) const {
    auto copy = std::make_shared<CatalogRuntime::ProviderDiscovery>(previous);
    copy->attempted_at = std::chrono::steady_clock::now();
    copy->fetched_at = fetched_at;
    copy->generation = generation;
    copy->refetch_failed = false;
    copy->validators.Update(validators);
    std::shared_ptr<const CatalogRuntime::ProviderDiscovery> record = std::move(copy);
    runtime_.discovery_[entry.name] = record;
    return record;
}

std::shared_ptr<const CatalogRuntime::ProviderDiscovery>
ModelCatalogService::KeptOverFailureLocked(const ProviderEntry& entry,
                                           const CatalogRuntime::ProviderDiscovery& previous,
                                           const DiscoveryOutcome& failed,
                                           std::uint64_t generation) const {
    common::DefaultLogger().warn(
        "providers.json: discovery for '{}' failed ({}); keeping the previous {} models",
        entry.name, failed.error.empty() ? "catalog request failed" : failed.error,
        previous.models.size());
    auto copy = std::make_shared<CatalogRuntime::ProviderDiscovery>(previous);
    copy->attempted_at = std::chrono::steady_clock::now();
    copy->generation = generation;
    copy->refetch_failed = true;
    std::shared_ptr<const CatalogRuntime::ProviderDiscovery> record = std::move(copy);
    runtime_.discovery_[entry.name] = record;
    return record;
}

void ModelCatalogService::UseDiscoveryCache(std::shared_ptr<DiscoveryCacheFile> cache,
                                            const std::function<bool(const std::string&)>&
                                                has_catalog) {
    {
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        runtime_.disk_cache_ = cache;
    }
    if (!cache) return;
    std::map<std::string, std::string> current;
    for (const auto& [name, entry] : catalog_.providers_) {
        if (!entry.discover) continue;
        const std::string fingerprint = DiscoveryCacheFile::Fingerprint(entry);
        current.emplace(name, fingerprint);
        const auto stored = cache->Find(name, fingerprint);
        if (!stored) continue;  // never fetched, or an endpoint since edited
        // A listing whose backend no loaded plugin lists (its plugin since
        // disabled) would be served as live; the next fetch says why not.
        if (has_catalog && !has_catalog(entry.backend)) continue;
        const std::lock_guard<std::mutex> gate(runtime_.gate_for(name).mtx);
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        // A listing this process fetched already is newer than the file's.
        if (const auto current = runtime_.discovery_record(name);
            current && current->ok && current->generation == runtime_.generation_) {
            continue;
        }
        try {
            (void)ReplaceLocked(entry, stored->outcome, runtime_.generation_, stored->fetched_at,
                                /*from_disk_cache=*/true);
        } catch (const std::exception& error) {
            common::DefaultLogger().warn(
                "model discovery cache: '{}' not loaded ({}); it is fetched again", name,
                error.what());
        }
    }
    cache->Retain(current);
}

bool ModelCatalogService::StaleForRefresh(const std::string& provider) const {
    std::lock_guard<std::mutex> lock(runtime_.mutex_);
    const auto record = runtime_.discovery_record(provider);
    if (!record || !record->ok) return true;
    return std::chrono::system_clock::now() - record->fetched_at >= kDiscoveryRefreshMinAge;
}

std::vector<DiscoveryRefreshOutcome> ModelCatalogService::RefreshDiscovery(bool only_stale) const {
    const ChangeNotice notice(*this);
    // Coalesced: an interactive start's background refresh and a ctrl+r, or
    // two TUIs starting at once, must not fetch every catalog twice. A call
    // that finds one in flight waits for it, takes its outcomes, and then
    // fetches only what that one did not cover (an only-stale run skips
    // young listings a ctrl+r still wants).
    std::map<std::string, DiscoveryRefreshOutcome> outcomes;
    {
        std::unique_lock<std::mutex> lock(refresh_mutex_);
        for (;;) {
            if (flight_) {
                const auto joined = flight_;
                common::DefaultLogger().info(
                    "model discovery: joining the refresh in flight instead of fetching again");
                refresh_cv_.wait(lock, [&] { return joined->done; });
                for (const auto& outcome : joined->outcomes) {
                    outcomes.insert_or_assign(outcome.provider, outcome);
                }
                continue;
            }
            std::vector<const ProviderEntry*> wanted;
            for (const auto& [name, entry] : catalog_.providers_) {
                if (!entry.discover || outcomes.count(name) != 0) continue;
                if (only_stale && !StaleForRefresh(name)) continue;
                wanted.push_back(&entry);
            }
            if (wanted.empty()) break;
            const auto flight = std::make_shared<RefreshFlight>();
            flight_ = flight;
            lock.unlock();
            // RunRefresh catches what it can; anything that still escapes
            // (an allocation) is every wanted entry's failure -- and the
            // flight is landed on every path, or each later refresh would
            // wait on refresh_cv_ for it forever.
            // And should building those failures throw too, the flight is
            // landed empty on the way out: never left pending.
            struct LandOnThrow {
                const ModelCatalogService& self;
                std::unique_lock<std::mutex>& lock;
                const std::shared_ptr<RefreshFlight>& flight;
                bool armed = true;
                ~LandOnThrow() {
                    if (!armed) return;
                    if (!lock.owns_lock()) lock.lock();
                    flight->done = true;
                    self.flight_.reset();
                    self.refresh_cv_.notify_all();
                }
            } land{*this, lock, flight};
            std::vector<DiscoveryRefreshOutcome> fresh;
            try {
                fresh = RunRefresh(wanted);
            } catch (const std::exception& error) {
                fresh = FailedOutcomes(wanted, error.what());
            } catch (...) {
                fresh = FailedOutcomes(wanted, "the refresh failed");
            }
            land.armed = false;
            lock.lock();
            flight->outcomes = std::move(fresh);
            flight->done = true;
            flight_.reset();
            refresh_cv_.notify_all();
            for (const auto& outcome : flight->outcomes) {
                outcomes.insert_or_assign(outcome.provider, outcome);
            }
            break;
        }
    }
    // One outcome per discover entry, in name order; one this call did not
    // fetch (a young listing) reports the listing it keeps, not fetched.
    std::vector<DiscoveryRefreshOutcome> out;
    for (const auto& [name, entry] : catalog_.providers_) {
        if (!entry.discover) continue;
        if (const auto it = outcomes.find(name); it != outcomes.end()) {
            out.push_back(it->second);
            continue;
        }
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        const auto record = runtime_.discovery_record(name);
        out.push_back(record ? DiscoveryRefreshOutcome{name, record->ok, record->error,
                                                       record->models.size()}
                             : DiscoveryRefreshOutcome{name, false, "not fetched", 0});
    }
    return out;
}

namespace {

// One catalog request serves every entry it would be identical for: same
// backend, url and dialect, the same credentials (SecretHandle compares the
// reference's identity in memory -- nothing of it is kept), headers,
// options and the timeouts a catalog may give its request (the bundled ones
// take the connect timeout): the first member's connection is the group's.
// Two entries over one endpoint (a capped and an uncapped view of one
// server) then cost one fetch, not one each -- and one 429 less.
bool SameEndpoint(const ProviderEntry& a, const ProviderEntry& b) {
    return a.backend == b.backend && a.connection.base_url == b.connection.base_url &&
           a.connection.dialect == b.connection.dialect &&
           a.connection.api_key == b.connection.api_key &&
           a.connection.headers == b.connection.headers &&
           a.connection.options == b.connection.options &&
           a.connection.connect_timeout == b.connection.connect_timeout &&
           a.connection.request_timeout == b.connection.request_timeout;
}

}  // namespace

std::vector<DiscoveryRefreshOutcome> ModelCatalogService::FailedOutcomes(
    const std::vector<const ProviderEntry*>& entries, const std::string& error) {
    std::vector<DiscoveryRefreshOutcome> out;
    out.reserve(entries.size());
    for (const ProviderEntry* entry : entries) {
        out.push_back(DiscoveryRefreshOutcome{entry->name, false, error, 0, /*fetched=*/true});
    }
    return out;
}

std::vector<DiscoveryRefreshOutcome> ModelCatalogService::RunRefresh(
    const std::vector<const ProviderEntry*>& entries) const {
    std::vector<std::vector<const ProviderEntry*>> groups;
    for (const ProviderEntry* entry : entries) {
        const auto group = std::find_if(groups.begin(), groups.end(), [&](const auto& members) {
            return SameEndpoint(*members.front(), *entry);
        });
        if (group != groups.end()) {
            group->push_back(entry);
        } else {
            groups.push_back({entry});
        }
    }
    // In parallel: a refresh costs the slowest catalog, not the sum of them.
    // One thread per endpoint beyond the first -- a providers.json names a
    // handful.
    std::vector<std::vector<DiscoveryRefreshOutcome>> results(groups.size());
    // Nothing escapes a worker (std::terminate), and every started worker is
    // joined however this frame is left: a joinable std::thread destroyed
    // while unwinding terminates the process too.
    const auto refresh_group = [this, &groups, &results](std::size_t i) noexcept {
        try {
            results[i] = RefreshGroup(groups[i]);
        } catch (const std::exception& error) {
            results[i] = FailedOutcomes(groups[i], error.what());
        } catch (...) {
            results[i] = FailedOutcomes(groups[i], "the refresh failed");
        }
    };
    std::vector<std::thread> workers;
    struct JoinAll {
        std::vector<std::thread>& threads;
        ~JoinAll() {
            for (auto& thread : threads) {
                if (thread.joinable()) thread.join();
            }
        }
    } join_all{workers};
    workers.reserve(groups.size());
    std::vector<std::size_t> inline_groups;
    if (!groups.empty()) inline_groups.push_back(0);
    for (std::size_t i = 1; i < groups.size(); ++i) {
        try {
            workers.emplace_back(refresh_group, i);
        } catch (const std::system_error&) {
            // Out of threads: this endpoint is fetched on the calling thread.
            inline_groups.push_back(i);
        }
    }
    for (const std::size_t i : inline_groups) refresh_group(i);
    for (auto& worker : workers) worker.join();
    std::vector<DiscoveryRefreshOutcome> out;
    for (auto& result : results) {
        for (auto& outcome : result) out.push_back(std::move(outcome));
    }
    return out;
}

DiscoveryRefreshOutcome ModelCatalogService::RefreshProvider(const ProviderEntry& entry,
                                                             bool only_if_metadata_pending) const {
    const ChangeNotice notice(*this);
    return RefreshGroup({&entry}, only_if_metadata_pending).front();
}

std::vector<DiscoveryRefreshOutcome> ModelCatalogService::RefreshGroup(
    const std::vector<const ProviderEntry*>& members, bool only_if_metadata_pending) const {
    try {
        return RefreshGroupOrThrow(members, only_if_metadata_pending);
    } catch (const std::exception& error) {
        return FailedOutcomes(members, error.what());
    } catch (...) {
        return FailedOutcomes(members, "the refresh failed");
    }
}

std::vector<DiscoveryRefreshOutcome> ModelCatalogService::RefreshGroupOrThrow(
    const std::vector<const ProviderEntry*>& members, bool only_if_metadata_pending) const {
    // Fetch holding only the members' gates: refreshing a hung catalog costs
    // these providers their timeout, never the process its config reads.
    // gate_for looks a gate up under runtime_.mutex_ and releases it before
    // the gate is taken (lock order gate -> mutex_). Several gates are taken
    // in name order -- members come from the name-sorted providers map, and
    // nothing else holds two at once.
    std::vector<std::unique_lock<std::mutex>> gates;
    gates.reserve(members.size());
    for (const ProviderEntry* member : members) {
        gates.emplace_back(runtime_.gate_for(member->name).mtx);
    }
    if (only_if_metadata_pending) {
        // Another refresh may have filled it while this one waited.
        const std::string& name = members.front()->name;
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        const auto record = runtime_.discovery_record(name);
        if (!record || !record->metadata_pending) {
            return {DiscoveryRefreshOutcome{name, true, "", 0}};
        }
    }
    // Revalidate when every member holds a good listing with the same
    // validators (one fetch answers for all of them); otherwise list afresh.
    // A listing still waiting on the metadata catalog is listed afresh too:
    // "not modified" would keep it unfilled, and refetched, forever.
    llm::CatalogValidators stored;
    {
        std::lock_guard<std::mutex> lock(runtime_.mutex_);
        for (std::size_t i = 0; i < members.size(); ++i) {
            const auto record = runtime_.discovery_record(members[i]->name);
            if (!record || !record->ok || record->validators.empty() || record->metadata_pending ||
                (i > 0 && (record->validators.etag != stored.etag ||
                           record->validators.last_modified != stored.last_modified))) {
                stored = {};
                break;
            }
            stored = record->validators;
        }
    }
    const FetchHooks hooks = SnapshotHooks();
    const DiscoveryOutcome listing = CallDiscoveryHook(*members.front(), hooks, stored);
    const auto fetched_at = std::chrono::system_clock::now();
    std::vector<DiscoveryRefreshOutcome> out;
    for (const ProviderEntry* member : members) {
        const std::string& name = member->name;
        DiscoveryOutcome outcome = listing;
        if (!outcome.not_modified) FillFromMetadata(*member, hooks, outcome);
        std::shared_ptr<const CatalogRuntime::ProviderDiscovery> persist;
        DiscoveryRefreshOutcome result{name, false, "", 0};
        try {
            std::lock_guard<std::mutex> lock(runtime_.mutex_);
            // A FAILED refresh over a previously good fetch keeps the good
            // data: the backend being down for this refresh must not empty
            // the picker or make models that resolved a minute ago
            // "unknown". The failure is reported in the outcome (and
            // logged), not stored over the listing -- in memory or on disk.
            const auto previous = runtime_.discovery_record(name);
            if (outcome.not_modified && previous && previous->ok) {
                // Unchanged since it was stored: kept as is, its age restarted.
                persist = RevalidatedLocked(*member, *previous, outcome.validators,
                                            hooks.generation, fetched_at);
                result = DiscoveryRefreshOutcome{name, true, "", previous->models.size()};
            } else if (!outcome.ok && outcome.catalog_present && previous && previous->ok) {
                // (No catalog for the backend at all is not a failed fetch:
                // its listing is replaced below, so the models go.)
                const std::string error =
                    outcome.error.empty() ? "catalog request failed" : outcome.error;
                common::DefaultLogger().warn(
                    "providers.json: discovery refresh for '{}' failed ({}); keeping the "
                    "previous {} models",
                    name, error, previous->models.size());
                result = DiscoveryRefreshOutcome{name, false, error, previous->models.size()};
            } else {
                const auto record = ReplaceLocked(*member, outcome, hooks.generation, fetched_at);
                result = DiscoveryRefreshOutcome{name, record->ok, record->error,
                                                 record->models.size()};
                if (record->ok) persist = record;
            }
        } catch (const std::exception& error) {
            result = DiscoveryRefreshOutcome{name, false, error.what(), 0};
        } catch (...) {
            result = DiscoveryRefreshOutcome{name, false, "publishing the listing failed", 0};
        }
        // Still under the gate: no concurrent fetch of this provider can
        // persist an older listing over this one. Persist never throws.
        if (persist) Persist(*member, *persist, outcome);
        result.fetched = true;
        out.push_back(std::move(result));
    }
    return out;
}

}  // namespace minimal::config
