#pragma once

// Metadata catalogs (docs/EXTENSIBILITY.md §2.7): enrichment defaults for
// models a config ALREADY addresses. A second registry beside
// ModelCatalogRegistry -- not a third capability on it -- because that
// registry's kind slots are the provider wire shapes' (an entry's `backend`
// selects both how to chat and how to list), one catalog per kind,
// first-wins: an enrichment source that serves several backends at once (a
// third-party dataset knows openai- and anthropic-shaped models alike)
// cannot claim one without displacing the listing catalog.
//
// The contract is a LOOKUP, not a List, for the same structural reason: an
// enrichment source answers for a model id that is already addressable --
// declared statically or listed by the backend's own catalog -- and core
// never asks it for an id that is not. A metadata answer can therefore only
// FILL FIELDS of an existing model (context window, output cap, and, through
// its effort ladder, variant siblings), never add one. That
// invariant is what makes auto-use safe: with metadata defaults on by
// default, a catalog that invents ids still cannot widen the addressable set.
//
// Unlike ModelCatalog::List (pure, no mutable state), a MetadataCatalog is
// EXPECTED to hold a cache: the point of the seam is a large third-party
// dataset read once and shared. Implementations own their concurrency
// discipline; Find() results are shared across threads like every other
// registry object, so Lookup must be safe for concurrent calls.

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minimal/plugins/attributed_registry.hpp"

namespace minimal::llm {

// How strictly Lookup matches `model_id` against the catalog's ids.
enum class MetadataMatch {
    // Exact id equality. The safe default: a wrong answer here is invisible
    // (wrong window, wrong cap), so matching stays conservative unless the
    // operator asks otherwise.
    Full,
    // Either id contains the other as a substring -- catches dated ids
    // (`claude-sonnet-4-5-20250929` in the catalog vs `claude-sonnet-4-5`
    // configured) and vendor prefixes. Ambiguous (several candidates) yields
    // no match and a warning: enrichment guesses nothing.
    Substring,
};

struct MetadataQuery {
    // The <model> half being enriched -- already addressable, never invented.
    std::string model_id;
    // The entry's connection base_url, for catalogs that organize by endpoint
    // (a dataset with one table per hosting platform). Empty when the caller
    // has none.
    std::string base_url;
    // The providers.json entry's `backend` kind. Lets one catalog serve
    // several backends and lets the caller stay ignorant of catalog-specific
    // selection rules.
    std::string backend;
    // The entry's own name (providers.json key) -- diagnostic context for
    // warnings, never a matching key.
    std::string provider_name;
    // The entry's `metadata_provider` pin, verbatim: the caller does not know
    // what a catalog's tables are called, so this is passed through untouched
    // and the catalog validates its own spelling. Empty when unpinned.
    std::string metadata_provider;
};

// What a catalog knows about one model, in core's own terms: no catalog's
// field names or reasoning shape reach core. Each field is a gap-filler: the
// model's config or its backend's listing wins wherever either says
// something, and an absent field fills nothing.
struct MetadataAnswer {
    // The model's context window, in tokens.
    std::optional<std::int64_t> context_window_tokens;
    // The model's output cap, in tokens.
    std::optional<int> max_tokens;
    // The "@effort" rungs the model takes, in selector order, as effort words
    // ("low", "high", ...). Unvalidated: core keeps only the words in its
    // known vocabulary and warns about the rest. Empty: the catalog has no
    // ladder for the model (a reasoning toggle or token budget among them),
    // which gives it no variants -- an empty list fills nothing either.
    std::vector<std::string> efforts;
};

// One lookup's outcome. No answer comes in two kinds, and the caller treats
// them differently: a FINAL one (the catalog's data does not know the model)
// is remembered, while an UNAVAILABLE one (the catalog has no data to
// consult -- offline, a failed download) is not, so a model resolved during
// an outage is enriched once the data arrives instead of staying without
// its metadata until a restart.
struct MetadataResult {
    std::optional<MetadataAnswer> answer;
    // Meaningful only without an answer.
    bool unavailable = false;
};

class MetadataCatalog {
public:
    virtual ~MetadataCatalog() = default;

    // What this catalog knows for `query`'s model. No answer is NOT an
    // error. May block while the catalog obtains its data (a download), and
    // should: an "unavailable" result costs the caller a retry, but a guess
    // that data is missing for good would freeze a model without its
    // metadata. A throw is a catalog-internal failure: reported once per
    // catalog, and counted as UNAVAILABLE -- the fallbacks still get the
    // question, and the model is asked again later. A final "I do not know
    // this model", which the caller remembers, is {nullopt, false}.
    virtual MetadataResult Lookup(const MetadataQuery& query, MetadataMatch match) const = 0;
};

// Kind-string -> catalog. Mirrors ModelCatalogRegistry exactly -- no closed
// enum, first registration for a kind wins, Register returns false on a
// collision so the loader can name both plugins -- with one addition:
// RegisterFallback, for catalogs willing to answer for ANY kind, including
// the kinds of wire-shape plugins that load after them. Fallbacks are
// consulted in registration order after the kind's own slot.
class MetadataCatalogRegistry
    : public plugins::AttributedRegistry<std::shared_ptr<MetadataCatalog>> {
public:
    // False for a null catalog or a kind already taken (recorded in
    // collisions()).
    bool Register(std::string kind, std::shared_ptr<MetadataCatalog> catalog);

    // Appends to the fallback list, attributed like a kind slot. A null
    // catalog or a repeat registration of the same instance is refused
    // (false): one fallback per plugin is the shape, and double-firing one
    // catalog would double-log every miss.
    bool RegisterFallback(std::shared_ptr<MetadataCatalog> catalog);

    // The kind slot, else nullptr. Does NOT consult fallbacks -- callers that
    // want the fallback chain use LookupForQuery.
    MetadataCatalog* Find(std::string_view kind) const;

    // The answer for a query: the kind's own catalog's, else (none, or no
    // answer from it) the fallback chain's. Multiple fallbacks answering in
    // turn would make enrichment order-dependent, so only the FIRST
    // registered fallback that answers
    // wins -- the same first-wins rule the kind slots apply. Each catalog is
    // asked ONCE and its answer is the one returned: choosing a catalog by
    // probing it and then asking again did a miss's work twice and trusted
    // the second call to repeat the first.
    //
    // A throwing catalog -- the kind's own or a fallback -- counts as
    // unavailable (asked again later, never remembered as a final miss) and
    // the chain goes on, so a broken enrichment catalog cannot break
    // resolution -- logged, once per catalog. A catalog registered both
    // as the kind's and as a fallback is asked once. Without an answer, the result is unavailable when
    // any catalog asked was: one of them may still know the model.
    MetadataResult LookupForQuery(const MetadataQuery& query,
                                  MetadataMatch match = MetadataMatch::Full) const;

    // The fallback chain, for diagnostics (the sanity check names what would
    // answer for a kind with no own slot).
    const std::vector<std::shared_ptr<MetadataCatalog>>& fallbacks() const {
        return fallbacks_;
    }
    bool HasFallbackFrom(const std::string& plugin_name) const;

    // Kind slots AND fallbacks.
    void RemoveByAttribution(const std::string& plugin_name);

private:
    // `owner` empty: looked up among the fallbacks.
    void ReportFailure(const MetadataCatalog& catalog, std::string owner,
                       const std::string& what) const;

    std::vector<std::shared_ptr<MetadataCatalog>> fallbacks_;
    std::vector<std::string> fallback_plugins_;  // parallel to fallbacks_
    // Catalogs whose throw was reported (once each); lookups run on many
    // threads at once.
    mutable std::mutex reported_mutex_;
    mutable std::set<const MetadataCatalog*> reported_;
};

}  // namespace minimal::llm
