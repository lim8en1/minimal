#pragma once

// The MUTABLE half of ProvidersConfig: everything the lazy discovery and
// enrichment machinery caches or injects at runtime, grouped so the split from
// the immutable parse result (ProvidersConfig::ImmutableCatalog) is structural,
// not a naming convention. Refresh replaces overlay entries wholesale -- old
// objects stay alive through any shared_ptr still holding them -- so a Resolve
// snapshot remains valid across refreshes.
//
// Lock order is always FetchGate::mtx -> mutex_, never the reverse.

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/config/discovery_cache.hpp"
#include "minimal/config/policy.hpp"
#include "minimal/config/providers_types.hpp"

namespace minimal::config {

struct CatalogRuntime {
    // Serializes catalog fetches per provider. The network call runs
    // holding ONLY the provider's gate, so one hung catalog cannot stall
    // session creation or listings -- the failure mode a global lock
    // across the fetch would produce. Lock order is always gate ->
    // mutex_, never the reverse.
    struct FetchGate {
        std::mutex mtx;
    };
    // Entries are created lazily, only through gate_for, and never erased,
    // so a gate reference held across an unlock stays valid.
    mutable std::map<std::string, FetchGate> gates_;  // by provider name
    // The provider's gate, created on first use. Takes mutex_ itself, so the
    // caller must NOT hold it (the fetch paths unlock first -- gate -> mutex_ is
    // the only legal order); the reference stays valid because gates are never
    // erased.
    FetchGate& gate_for(const std::string& provider) const {
        std::lock_guard<std::mutex> held(mutex_);
        return gates_.try_emplace(provider).first->second;
    }

    struct ProviderDiscovery {
        // The runtime_.generation_ the outcome was FETCHED under: a hook
        // change (SetDiscoveryHook) bumps generation_, and a record from an
        // older one is refetched at its next resolve.
        std::uint64_t generation = 0;
        // When the last attempt finished; a failed one is retried once
        // discovery_retry_backoff_ has elapsed.
        std::chrono::steady_clock::time_point attempted_at;
        // Wall-clock time of the fetch the record holds -- persisted with it,
        // so a listing loaded from the discovery cache keeps its real age for
        // the interactive refresh's throttle (kDiscoveryRefreshMinAge).
        std::chrono::system_clock::time_point fetched_at;
        // The response's ETag / Last-Modified, sent back by the next refresh.
        llm::CatalogValidators validators;
        bool attempted = false;
        bool ok = false;
        std::string error;
        std::map<std::string, llm::DiscoveredModel> models;  // by model id
        // The variant recipe applied per discovered model, computed ONCE at
        // publish (the entry recipe, or the model's autodetected ladder
        // the model's catalog-advertised efforts) -- ResolveVariant looks
        // the declared variant up here instead of re-deriving the
        // recipe-precedence rules a second time beside the publish path.
        std::map<std::string, std::vector<ModelVariant>> variants_by_model;
        // Published while the metadata catalog had no data
        // (DiscoveryOutcome::metadata_unavailable): a later resolve of the
        // provider's models fetches and publishes again once
        // discovery_retry_backoff_ has elapsed, so no model keeps the gaps
        // the catalog would have filled.
        bool metadata_pending = false;
        // Read from the discovery cache, not fetched by this process: the
        // metadata catalog was asked about its gaps by the process that
        // fetched it, and this one does not ask on its own (a headless
        // run's catalog watch must not start a download): RefillPendingListings
        // skips it, and its next fetch here fills it.
        bool from_disk_cache = false;
        // A good listing kept over a failed refetch (the resolve path's
        // generation refetch): it still serves, and is retried like a failed
        // record -- once discovery_retry_backoff_ has elapsed -- rather than
        // on every resolve or never.
        bool refetch_failed = false;
    };

    // Guards gates_, discovery_, overlay_, hook_, metadata_hook_,
    // variant_params_hook_, efforts_hook_, discovery_retry_backoff_,
    // metadata_variants_, metadata_tombstones_, metadata_retried_at_,
    // disk_cache_, generation_, changed_hook_ and content_version_.
    mutable std::mutex mutex_;
    // Always the revalidating form; a plain DiscoveryHook is adapted.
    RevalidatingDiscoveryHook hook_;
    MetadataHook metadata_hook_;
    // Consulted only by the discovered-variant path (ResolveVariant); the
    // static list-form path reads its hook from a function parameter
    // instead (see VariantParametersFor/ParseProvidersConfig).
    VariantParamsHook variant_params_hook_;
    EffortsHook efforts_hook_;
    std::uint64_t generation_ = 0;
    // ProvidersConfig::SetChangedHook's, called when content_version_ moved
    // over a public call (ModelCatalogService::ChangeNotice).
    // Shared, so ChangeNotice copies it without allocating.
    std::shared_ptr<const std::function<void()>> changed_hook_;
    // Bumped by every change to what a listing or a resolve answers: a
    // listing published over the provider's old one, a metadata answer
    // written or withdrawn, a model a resolve built and kept in the overlay
    // (Peek and ModelRefs read it). Not by a revalidation or a kept listing.
    mutable std::uint64_t content_version_ = 0;
    std::chrono::milliseconds discovery_retry_backoff_{kDiscoveryRetryBackoff};
    // Where good listings persist across server processes; null = nowhere
    // (tests, and the startup sanity check's own copy).
    std::shared_ptr<DiscoveryCacheFile> disk_cache_;
    // One IMMUTABLE record per provider, published by swapping the pointer: a
    // reader copies the shared_ptr under mutex_ and then reads it freely, and a
    // refresh builds a new record instead of mutating the one readers hold.
    // Absent until the provider's first attempt.
    mutable std::map<std::string, std::shared_ptr<const ProviderDiscovery>> discovery_;
    // mutex_ held.
    std::shared_ptr<const ProviderDiscovery> discovery_record(const std::string& provider) const {
        const auto it = discovery_.find(provider);
        return it == discovery_.end() ? nullptr : it->second;
    }
    // Discovered models, and overlay copies of static models enriched with
    // a discovered context window. Keyed "<provider>/<model>".
    mutable std::map<std::string, std::shared_ptr<const ResolvedModel>> overlay_;
    // The variant recipes metadata enrichment contributed, per
    // "<provider>/<model>" base key -- the static-side twin of
    // ProviderDiscovery::variants_by_model. Written by the lazy metadata
    // enrichment in Resolve/ResolveVariant, read by VariantsOfLocked and
    // ResolveVariant. Precedence makes this safe to fill eagerly or
    // lazily: a parse-time declared sibling lives in the catalog and wins
    // regardless of what lands here, and `variants_declared` bases never
    // consult it. An entry in metadata_tombstones_ has already consulted
    // the hook and gotten "no answer" -- recorded so a miss costs one
    // Lookup, not one per resolve.
    mutable std::map<std::string, std::vector<ModelVariant>> metadata_variants_;
    mutable std::map<std::string, bool> metadata_tombstones_;  // ref key -> miss recorded
    // Per provider: when a resolve last refetched a listing published while
    // the metadata catalog had no data (ProviderDiscovery::metadata_pending),
    // so a failing refetch is retried a backoff later, not on every resolve.
    mutable std::map<std::string, std::chrono::steady_clock::time_point> metadata_retried_at_;

    // Takes over `other`'s runtime state. The ONE place move semantics live:
    // ProvidersConfig's move-assign delegates here, so a member added above and
    // forgotten below is a single, local omission (it already happened once --
    // the hooks and tombstones were dropped) instead of one buried in a
    // hand-written assignment elsewhere. Moves happen only during config load,
    // before any thread can see either side; both mutexes are taken anyway.
    void MoveFrom(CatalogRuntime&& other) {
        // Both locks on one non-recursive mutex would be UB.
        if (this == &other) return;
        std::lock_guard<std::mutex> a(mutex_);
        std::lock_guard<std::mutex> b(other.mutex_);
        gates_ = std::move(other.gates_);
        hook_ = std::move(other.hook_);
        metadata_hook_ = std::move(other.metadata_hook_);
        variant_params_hook_ = std::move(other.variant_params_hook_);
        efforts_hook_ = std::move(other.efforts_hook_);
        generation_ = other.generation_;
        changed_hook_ = std::move(other.changed_hook_);
        content_version_ = other.content_version_;
        discovery_retry_backoff_ = other.discovery_retry_backoff_;
        disk_cache_ = std::move(other.disk_cache_);
        discovery_ = std::move(other.discovery_);
        overlay_ = std::move(other.overlay_);
        metadata_variants_ = std::move(other.metadata_variants_);
        metadata_tombstones_ = std::move(other.metadata_tombstones_);
        metadata_retried_at_ = std::move(other.metadata_retried_at_);
    }
};

}  // namespace minimal::config
