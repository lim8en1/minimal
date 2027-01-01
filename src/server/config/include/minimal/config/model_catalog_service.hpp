#pragma once

// The runtime half of the model catalog: lazy discovery fetches (single-flight
// per provider), enrichment from discovery and from the metadata catalog,
// variant materialisation, and the Resolve / ModelRefs / VariantsOf /
// discovery_status / RefreshDiscovery answers built on them.
//
// It reads the immutable parse result (ImmutableCatalog) it was bound to and
// owns all the mutable state (CatalogRuntime). ProvidersConfig owns one and
// delegates to it; the public ProvidersConfig API is unchanged.
//
// THREAD-SAFETY: called from RPC threads (ListModels), session workers, the
// command pool and the background discovery refresh at once. Everything mutable
// lives behind CatalogRuntime::mutex_ plus the per-provider fetch gates (lock
// order: gate -> mutex_), except the coalesced refresh in flight (flight_),
// which is refresh_mutex_'s (lock order: refresh_mutex_ -> mutex_, a stale
// check; never a gate under it -- the fetches run unlocked). The discovery and metadata hooks run holding only
// a gate, never mutex_ (they do network I/O); the variant-params hook runs
// UNDER mutex_ (building a variant sibling), and the efforts hook both under
// it (publishing a listing, enriching a static model) and with no config
// lock at all (deciding, inside a fetch, whether to ask the metadata
// catalog) -- so both must be quick, thread-safe and must not re-enter the
// config. They are trusted plugin code: a table lookup, never I/O.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/config/catalog_runtime.hpp"
#include "minimal/config/discovery_cache.hpp"
#include "minimal/config/providers_types.hpp"

namespace minimal::config {

class ModelCatalogService {
public:
    // Bound to `catalog` by reference: the catalog must outlive the service and
    // stay at one address. Neither copyable nor movable for that reason.
    explicit ModelCatalogService(const ImmutableCatalog& catalog) : catalog_(catalog) {}
    ModelCatalogService(const ModelCatalogService&) = delete;
    ModelCatalogService& operator=(const ModelCatalogService&) = delete;

    // `cached_only`: ProvidersConfig::ResolveCached -- never a catalog fetch.
    std::shared_ptr<const ResolvedModel> Resolve(const ModelRef& ref,
                                                 bool cached_only = false) const;
    std::shared_ptr<const ResolvedModel> Peek(const ModelRef& ref) const;
    std::vector<std::string> ModelRefs() const;
    std::vector<std::string> VariantsOf(const ModelRef& ref) const;
    DiscoveryStatus discovery_status(const std::string& provider_name) const;
    // Every discover entry (`only_stale`: only those whose listing is missing,
    // failed or older than kDiscoveryRefreshMinAge), fetched in parallel, one
    // fetch per endpoint. Coalesced: a call while another is in flight waits
    // for it and fetches only what it did not.
    std::vector<DiscoveryRefreshOutcome> RefreshDiscovery(bool only_stale = false) const;
    // One discover entry's refresh: fetch under its gate, then evict and
    // republish (a failed fetch keeps a previous good listing). No lock held.
    // `only_if_metadata_pending`: skip it, under the gate, unless the
    // published listing is still waiting on the metadata catalog.
    DiscoveryRefreshOutcome RefreshProvider(const ProviderEntry& entry,
                                            bool only_if_metadata_pending = false) const;
    // ProvidersConfig::EnrichStaticModels / ReconsultMetadata. No lock held.
    void EnrichStaticModels(const std::function<bool()>& stop = {}) const;
    void ReconsultMetadata(const std::function<bool()>& stop = {}) const;
    // Serves `cache`'s listings now and persists every good fetch from here
    // on. After the hooks are injected (publishing reads the efforts hook).
    // `has_catalog` (null: every backend has one) skips a stored listing
    // whose backend kind no loaded catalog serves.
    void UseDiscoveryCache(std::shared_ptr<DiscoveryCacheFile> cache,
                           const std::function<bool(const std::string&)>& has_catalog = {});

    void SetDiscoveryHook(DiscoveryHook hook);
    void SetDiscoveryHook(RevalidatingDiscoveryHook hook);
    void SetDiscoveryRetryBackoff(std::chrono::milliseconds backoff);
    void SetMetadataHook(MetadataHook hook);
    void SetVariantParamsHook(VariantParamsHook hook);
    void SetEffortsHook(EffortsHook hook);
    void SetChangedHook(std::function<void()> hook);

    // Takes over `other`'s runtime state (the catalog binding is untouched).
    // Config load only, before any thread can see either side. A self-move
    // is a no-op (CatalogRuntime::MoveFrom).
    void MoveRuntimeFrom(ModelCatalogService&& other) {
        runtime_.MoveFrom(std::move(other.runtime_));
    }

private:
    const ImmutableCatalog& catalog_;
    CatalogRuntime runtime_;

    // Calls the changed hook when the content version moved between its
    // construction and its destruction -- a public call that may change
    // what is answered holds one for its whole span, so the hook runs once
    // per call, after it, with no lock held (also on a throw). Nested calls
    // each hold their own: an outer one fires again only for changes after
    // the inner one's start, which the hook's signal coalesces.
    class ChangeNotice;

    const ProviderEntry* FindProviderLocked(const std::string& name) const;
    // The body of VariantsOf, minus the ref parse -- shared with ModelRefs'
    // variant-refs union, which needs the same precedence (static-catalog
    // siblings first, the discovery cache's autodetected ladder only where the
    // base has none and did not opt out) while already holding runtime_.mutex_.
    // runtime_.mutex_ held.
    std::vector<std::string> VariantsOfLocked(const std::string& provider_name,
                                              const std::string& base_id) const;
    // The hooks a fetch runs with, and the generation they belong to --
    // snapshotted together under runtime_.mutex_, so a record published from
    // the fetch is stamped with the generation it was FETCHED under, not the
    // one current at publish (a SetDiscoveryHook mid-fetch must leave it
    // stale).
    struct FetchHooks {
        RevalidatingDiscoveryHook discovery;
        MetadataHook metadata;
        EffortsHook efforts;
        std::uint64_t generation = 0;
    };
    // Requires NO lock held (takes runtime_.mutex_).
    FetchHooks SnapshotHooks() const;
    // The listing as the backend answered it -- the network I/O. No lock held.
    // `stored`: the validators of the listing being refreshed, if any.
    static DiscoveryOutcome CallDiscoveryHook(const ProviderEntry& entry, const FetchHooks& hooks,
                                              const llm::CatalogValidators& stored);
    // The metadata catalog's gap-fill of `outcome` for this entry (its own
    // knobs: two entries sharing one endpoint may fill differently). No lock.
    static void FillFromMetadata(const ProviderEntry& entry, const FetchHooks& hooks,
                                 DiscoveryOutcome& outcome);
    // ReconsultMetadata's half for discover entries: each listing this
    // process fetched while the metadata catalog had no data
    // (metadata_pending) gets its gaps filled from what the catalog holds
    // now, and is republished and persisted -- never listed again. No lock
    // held; takes each provider's gate. `stop` as for ReconsultMetadata.
    void RefillPendingListings(const std::function<bool()>& stop) const;
    // Both, for one entry. `entry` points into catalog_.providers_, which is
    // parse-time only and never mutated after.
    struct Fetched {
        DiscoveryOutcome outcome;
        std::uint64_t generation = 0;
    };
    Fetched FetchOutcome(const ProviderEntry& entry, const llm::CatalogValidators& stored) const;
    // Builds the provider's new immutable discovery record from one outcome, swaps it in, and materializes every discovered
    // model into the overlay, so a later Resolve of any of them is a lookup,
    // never a rebuild. runtime_.mutex_ held. Only through ReplaceLocked.
    // `from_disk_cache`: the outcome is the discovery cache's, not a fetch's.
    std::shared_ptr<const CatalogRuntime::ProviderDiscovery> PublishLocked(
        const ProviderEntry& entry, const DiscoveryOutcome& outcome, std::uint64_t generation,
        std::chrono::system_clock::time_point fetched_at, bool from_disk_cache) const;
    // Every publish: evicts the provider's overlay entries (models, enriched
    // twins and variant siblings built from the record being replaced), then
    // publishes -- so nothing keeps serving the old record's window or ladder
    // beside the new one. A throwing publish restores the evicted entries.
    // runtime_.mutex_ held.
    // A not_modified answer for `previous`: the same listing, re-stamped
    // (fetch time, generation) and published without evicting anything --
    // nothing it built has changed. runtime_.mutex_ held.
    std::shared_ptr<const CatalogRuntime::ProviderDiscovery> RevalidatedLocked(
        const ProviderEntry& entry, const CatalogRuntime::ProviderDiscovery& previous,
        const llm::CatalogValidators& validators, std::uint64_t generation,
        std::chrono::system_clock::time_point fetched_at) const;
    // A failed fetch over `previous`, a good listing: kept as it is (its
    // models and their overlays stay), stamped with this attempt and
    // `generation`, and marked to be retried a backoff later. Logged.
    // runtime_.mutex_ held.
    std::shared_ptr<const CatalogRuntime::ProviderDiscovery> KeptOverFailureLocked(
        const ProviderEntry& entry, const CatalogRuntime::ProviderDiscovery& previous,
        const DiscoveryOutcome& failed, std::uint64_t generation) const;
    std::shared_ptr<const CatalogRuntime::ProviderDiscovery> ReplaceLocked(
        const ProviderEntry& entry, const DiscoveryOutcome& outcome, std::uint64_t generation,
        std::chrono::system_clock::time_point fetched_at, bool from_disk_cache = false) const;
    // Writes the good `record` published from `outcome` to the discovery
    // cache file, if one is in use (a not_modified outcome only re-stamps the
    // stored one). No lock held (takes runtime_.mutex_ briefly; the write is
    // file I/O). Never throws: a failure is logged.
    void Persist(const ProviderEntry& entry, const CatalogRuntime::ProviderDiscovery& record,
                 const DiscoveryOutcome& outcome) const;
    // One fetch for `members` -- entries that share an endpoint (backend,
    // url, dialect, credentials, headers, options, timeouts) -- published to each,
    // holding every member's gate (taken in name order). A failed fetch
    // keeps a member's previous good listing. Never throws.
    std::vector<DiscoveryRefreshOutcome> RefreshGroup(
        const std::vector<const ProviderEntry*>& members,
        bool only_if_metadata_pending = false) const;
    // RefreshGroup's body; a throw is every member's failure there.
    std::vector<DiscoveryRefreshOutcome> RefreshGroupOrThrow(
        const std::vector<const ProviderEntry*>& members, bool only_if_metadata_pending) const;
    // One failed outcome per entry, saying `error`.
    static std::vector<DiscoveryRefreshOutcome> FailedOutcomes(
        const std::vector<const ProviderEntry*>& entries, const std::string& error);
    // RefreshGroup per endpoint, the groups in parallel (inline when a thread
    // cannot be started). Throws only what allocating its result throws.
    std::vector<DiscoveryRefreshOutcome> RunRefresh(
        const std::vector<const ProviderEntry*>& entries) const;
    // Whether an only-stale refresh fetches `provider`. No lock held.
    bool StaleForRefresh(const std::string& provider) const;
    // The refresh in flight, which a concurrent RefreshDiscovery joins.
    struct RefreshFlight {
        bool done = false;
        std::vector<DiscoveryRefreshOutcome> outcomes;
    };
    mutable std::mutex refresh_mutex_;  // guards flight_
    mutable std::condition_variable refresh_cv_;
    mutable std::shared_ptr<RefreshFlight> flight_;
    // One Resolve call's working state: owns the unique_lock on runtime_.mutex_
    // for the call and the only code that releases it (around the per-provider
    // gate and around hook I/O), so the lock never appears in a signature and a
    // release is a lexical scope that re-locks on every exit path. Defined in
    // the .cpp; holds the discover / variant / metadata-enrichment halves of a
    // resolve.
    class Resolution;
};

}  // namespace minimal::config
