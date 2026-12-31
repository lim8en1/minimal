#pragma once

// Cost arithmetic and aggregation for the cost-tracker plugin. Pure logic --
// no Tool, no RPC, no storage -- so the tests exercise it directly.
//
// A TURN IS PRICED BY WHO SERVED IT, not by its model id alone: a server on
// the operator's own machine may serve a model under the very id a cloud
// catalog prices ("qwen/qwen3.5-9b", "deepseek-chat"), and a catalog's price
// is a guess about a provider it does not describe. Each record carries its
// provider (PricedProvider, from the observer payload's RequestProvider), and
// RateTable::Resolve answers, first hit wins:
//   1. the plugin's own config slice ("rates"): "<provider>/<model>" (the
//      providers.json entry's name and the wire model id), then the bare
//      "<model>" -- the operator's explicit prices outrank everything;
//   2. the price the provider itself reported for the model in its listing
//      (ListedRate: OpenRouter's /models `pricing`, the `model_info` a
//      LiteLLM gateway's /model/info adds), captured when the call was
//      recorded -- whatever the dialect, a listing that carries a price is
//      trusted, a self-hosted one included;
//   3. a catalog that describes THIS provider, the fetched snapshots in
//      CostSettings::rate_sources order and then the seeded bundled table
//      (cost-rates.json in the config dir). The provider's platform is named
//      by its url's host (ProviderPlatform: openrouter.ai is "openrouter",
//      api.openai.com "openai", ...). An `openrouter` snapshot prices only
//      the "openrouter" platform; a `litellm` snapshot or the bundled table
//      prices an entry only when the entry's platform (LiteLLM's
//      litellm_provider) is the provider's, under the model id or its
//      "<platform>/<model>" spelling; a `litellm-proxy` snapshot prices only
//      providers on its own gateway (the same host and port as its url).
//   4. otherwise nothing: unpriced. A local or self-hosted server whose
//      listing reports no price falls through every tier above.
// Records written before the provider was recorded (no PricedProvider) are
// priced by model id alone, as they always were: config, then any snapshot,
// then the bundled table.
//
// The fetched snapshots are cached in this plugin's storage, one key per
// source, by the startup auto-refresh (a server start fetches when a cached
// snapshot is older than rates_refresh_days; the .rpc refresh_rates method --
// `minimal plugin call cost-tracker refresh_rates` -- fetches on demand).
//
// ZERO-USAGE HONESTY. Some OpenAI-compatible proxies report all-zero usage
// (a known harness gap, ARCHITECTURE.md "Deferred"). A turn whose usage sums
// to zero is recorded with usage_reported = false and contributes "unknown",
// never $0.00: a missing price is not a price of zero.
//
// LOWER BOUNDS. A turn whose sum is real but incomplete -- some rounds
// reported and some did not, or the turn failed after billing rounds -- is
// PRICED (the dollars were spent) and flagged usage_partial: it adds to the
// cost, and the total becomes a floor (">= $X" once any dollar is priced;
// a floor of $0 -- a free-rate model -- renders "?" like an unknown), not an
// exact figure. Its tokens join the token sums, which were never exact
// either: a turn whose usage went unreported contributes no tokens, while a
// turn with reported usage but no rate keeps its tokens in the sums with its
// cost excluded. A partial turn whose model has no rate is unpriced, not
// partial -- partial_turns counts turns whose floor is IN the cost.

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/session_observer.hpp"
#include "minimal/net/body_pipe.hpp"
#include "minimal/plugins/plugin_storage.hpp"

namespace minimal::cost_tracker {

inline constexpr char kPluginName[] = "cost-tracker";
// The PluginStorage namespace every row of this plugin lives under.
inline constexpr char kStorageNamespace[] = "cost-tracker";

// Storage layout keys. A session's history is a head under
// "sessions/<session_id>" and sealed chunks under
// "turns/<session_id>/<gen>/<index>" (cost_store.hpp "SHAPE"); each
// fetched-rates snapshot the startup auto-refresh writes and RateTable's
// middle tiers read lives at "rates/fetched/<source name>" (FetchedRatesKey).
inline constexpr char kSessionKeyPrefix[] = "sessions/";
inline constexpr char kHistoryChunkKeyPrefix[] = "turns/";
inline constexpr char kFetchedRatesKeyPrefix[] = "rates/fetched/";

inline std::string FetchedRatesKey(const std::string& source_name) {
    return kFetchedRatesKeyPrefix + source_name;
}

// USD per million tokens. Absent fields are 0, which is correct for models
// without cache pricing -- it is also what a genuinely free tier looks like,
// but a free tier still reports usage, so "known" stays true. The distinction
// that matters is usage_reported below, not a zero rate.
struct Rate {
    double input_per_mtok = 0.0;
    double output_per_mtok = 0.0;
    double cache_read_per_mtok = 0.0;
    double cache_write_per_mtok = 0.0;
    // A LiteLLM or bundled entry's platform -- LiteLLM's litellm_provider,
    // the bundled table's "platform" -- which providers it may price
    // (Resolve, tier 3); empty there, it prices only records with no
    // provider. The other snapshots' entries leave it empty: their tier says
    // whom they price (openrouter: the openrouter platform; litellm-proxy:
    // its own gateway).
    std::string platform = {};
};

// Where a priced request went, as recorded with it.
struct PricedProvider {
    // The providers.json entry's name.
    std::string name;
    // Its url's host, lowercased, and port: 1..65535, the scheme's default
    // when the url names none (or none valid), 0 when neither says. Never the
    // url itself: no path, no user info is stored.
    std::string host;
    int port = 0;
    // The price the provider's own listing reported for the model (ListedRate),
    // as it stood when the call was made.
    std::optional<Rate> listed;
    // False for a record written before the provider was recorded: priced by
    // model id alone.
    bool recorded() const { return !name.empty() || !host.empty(); }
};

// A url's host (lowercased, an IPv6 literal without its brackets) and port.
struct UrlOrigin {
    std::string host;
    int port = 0;
    bool operator==(const UrlOrigin&) const = default;
};
UrlOrigin OriginOf(std::string_view url);

// The platform a provider's host is: the catalog name (LiteLLM's
// litellm_provider spelling) of a hosted API whose url is well known --
// openrouter.ai (and its subdomains) "openrouter", api.openai.com "openai",
// api.anthropic.com "anthropic", generativelanguage.googleapis.com "gemini",
// api.deepseek.com "deepseek", api.mistral.ai "mistral", api.x.ai "xai",
// api.groq.com "groq", api.z.ai "zai", api.moonshot.ai "moonshot". "" for
// any other host: no catalog describes it.
std::string ProviderPlatform(std::string_view host);

// The price a provider's listing row reports for its model, in the two shapes
// a listing is known to carry one: OpenRouter's `pricing` (per-token decimal
// strings; prompt and completion required) and LiteLLM's `model_info`
// (input_cost_per_token required; the rest default to 0, as for a
// litellm-proxy source). nullopt when the row reports neither.
std::optional<Rate> ListedRate(const nlohmann::json& row);

// The payload's provider, as a record keeps it.
PricedProvider PricedProviderOf(const agent::RequestProvider& provider);

// One turn's usage, normalized from the observer payload.
struct UsageRecord {
    std::int64_t input_tokens = 0;
    std::int64_t output_tokens = 0;
    std::int64_t cache_read_tokens = 0;
    std::int64_t cache_write_tokens = 0;
    // False when the backend reported all zeros: the turn happened but its
    // size is unknown, so it is EXCLUDED from cost and surfaced separately.
    bool usage_reported = true;
    // True when the counts above are a lower bound (an unreported round, or a
    // failed turn): priced, but the total it lands in is a floor.
    bool usage_partial = false;
};

struct TurnRecord {
    std::string model;  // empty only for a turn that failed before a request was built
    PricedProvider provider;
    std::int64_t at_unix_ms = 0;
    // Transcript bounds, from TurnSummary. -1 is the "unknown" sentinel: blobs
    // written before these fields existed decode without them, and a record
    // carrying the sentinel cannot be classified on rewind (kept, never cut).
    std::int64_t first_seq = -1;
    std::int64_t last_seq = -1;
    UsageRecord usage;
};

struct ModelTotals {
    std::string model;
    std::int64_t input_tokens = 0;
    std::int64_t output_tokens = 0;
    std::int64_t cache_read_tokens = 0;
    std::int64_t cache_write_tokens = 0;
    int turns = 0;
    // Turns of this model that could not be priced: unreported usage, or no
    // rate for the model id. Cost covers only the priced turns; this counter
    // is what keeps the report honest about the rest.
    int unpriced_turns = 0;
    // Turns priced from a lower-bound count (UsageRecord::usage_partial):
    // included in cost, which is then a floor.
    int partial_turns = 0;
    double cost = 0.0;
    bool cost_known = true;  // false when unpriced_turns or partial_turns > 0
};

struct SessionTotals {
    std::string session_id;
    std::string parent_session_id;
    std::vector<ModelTotals> models;  // sorted by model id
    double total_cost = 0.0;
    bool total_cost_known = true;
    int total_turns = 0;
    int unpriced_turns = 0;
    int partial_turns = 0;
};

double CostFor(const Rate& rate, const UsageRecord& usage);

// Aggregation is driven through a resolver rather than RateTable itself so
// the pure-logic tier can test it without a rate table or storage.
using RateResolver =
    std::function<std::optional<Rate>(const PricedProvider& provider, const std::string& model)>;

SessionTotals Aggregate(const std::string& session_id, const std::string& parent_session_id,
                        const std::vector<TurnRecord>& turns, const RateResolver& resolve);

// `resolve`, remembered per (provider, model) for one pass over many turns:
// a report prices thousands of turns of a handful of models, and each
// resolution locks the rate table. A hit allocates nothing. A record carrying
// its listing's price is resolved every time (that price is the record's
// own). Borrows `resolve`; one thread.
class RateMemo {
public:
    explicit RateMemo(const RateResolver& resolve) : resolve_(resolve) {}
    std::optional<Rate> operator()(const PricedProvider& provider, const std::string& model);

private:
    struct Entry {
        std::string name;
        std::string host;
        int port = 0;
        std::optional<Rate> rate;
    };
    const RateResolver& resolve_;
    std::map<std::string, std::vector<Entry>, std::less<>> by_model_;
};

// Aggregate's fold, one turn at a time: for a caller streaming turns -- a
// spend report over the whole store -- that must not hold them all to sum
// them. Aggregate(turns) is Add of each, then Finish.
class TotalsAccumulator {
public:
    // `rate` is the turn's resolved rate; only a reported turn's is read.
    void Add(const TurnRecord& turn, const std::optional<Rate>& rate);
    // Adds a total already folded: a roll-up sums its members' totals, so a
    // member shared by several roll-ups is folded once, not per roll-up.
    void Merge(const SessionTotals& totals);
    SessionTotals Finish(const std::string& session_id = {},
                         const std::string& parent_session_id = {}) const;

private:
    std::map<std::string, ModelTotals> by_model_;
};

// --- Rate sources -----------------------------------------------------------

// Our rate schema: {"input": 2.5, "output": 10.0, "cache_read": 1.25,
// "cache_write": 0} -- USD per million tokens -- plus, for a catalog's entry
// (the bundled table, a cached snapshot), its "platform". Non-number entries,
// rows with no usable input or output price, and non-object values are
// skipped rather than fatal: a hand-edited file with one
// bad row must not lose every other model's price.
std::map<std::string, Rate> ParseRateTable(const nlohmann::json& models_object);

// One entry of that schema, both ways; nullopt for a non-object, or one with
// neither a usable input nor output price (it prices nothing).
nlohmann::json RateToJson(const Rate& rate);
std::optional<Rate> RateFromJson(const nlohmann::json& entry);

// LiteLLM's model_prices_and_context_window.json is keyed by model id and
// prices per TOKEN (input_cost_per_token et al). Kept entries are those with
// numeric input and output costs; everything else (per-image, per-second,
// embedding-only) is skipped. Normalized to per-mtok on the way in. Each
// entry's litellm_provider is kept as its platform.
std::map<std::string, Rate> IngestLiteLlmPrices(const nlohmann::json& document);

// OpenRouter's /api/v1/models reply: {"data": [{"id": "vendor/model",
// "pricing": {"prompt": "0.00000015", "completion": "0.0000005", ...}}, ...]}.
// Prices are per-token USD as JSON STRINGS (a numeric value is accepted for
// tolerance). Kept entries are those with a string id and parseable prompt +
// completion; free tiers ("0") ingest as a genuine $0 rate. Normalized to
// per-mtok on the way in.
std::map<std::string, Rate> IngestOpenRouterPrices(const nlohmann::json& document);

// A LiteLLM proxy's /model/info reply: the catalog's per-token fields nested
// one level down under model_info, keyed by model_name (the proxy's alias --
// the wire id its clients send): {"data": [{"model_name": "glm-flash",
// "model_info": {"input_cost_per_token": 1.5e-07, ...}}, ...]}. Kept entries
// need only a usable INPUT cost -- output and cache prices may be absent (0):
// an internal gateway serving free models is the case this source exists
// for, and a zero rate from the meter itself is a known rate, not "unknown".
std::map<std::string, Rate> IngestLiteLlmProxyPrices(const nlohmann::json& document);

// The snapshot shapes a rate source can serve -- one Ingest* above each.
enum class RateFormat { kLiteLlm, kOpenRouter, kLiteLlmProxy };

// The config spelling: "litellm", "openrouter", "litellm-proxy".
const char* RateFormatName(RateFormat format);

std::map<std::string, Rate> IngestPrices(RateFormat format, const nlohmann::json& document);
// The same from the document's text, ingested as it is parsed: a catalog's
// DOM, several times its text, is never built whole. Throws as json::parse.
std::map<std::string, Rate> ParsePrices(RateFormat format, std::string_view text);
// The same from a download read as it arrives (BodyPipe), on the pipe's
// reader thread: the text is not held whole either. Throws as the above.
std::map<std::string, Rate> ParsePrices(RateFormat format, net::BodyPipe::Iterator first,
                                        net::BodyPipe::Iterator last);

struct FetchedRates {
    // ISO-8601 UTC, diagnostic only.
    std::string fetched_at;
    // Unix seconds, the machine-usable twin of fetched_at -- the staleness
    // gate the startup auto-refresh checks. 0 (a blob written before this
    // field existed) counts as stale, never fresh -- and so does a blob from
    // before entries kept their platform, so the next start refetches it.
    std::int64_t fetched_at_unix = 0;
    std::map<std::string, Rate> models;
};

// The cached snapshot's text, written model by model.
std::string FetchedToText(const FetchedRates& rates);
// nullopt when the blob is absent, malformed, or lacks the models object --
// a corrupt cache is re-fetchable state, not a crash. Read model by model.
std::optional<FetchedRates> FetchedFromJson(std::string_view json);

// One fetched tier: the snapshot's storage name, and what it describes -- its
// format, and its url (a litellm-proxy snapshot prices its own gateway).
struct FetchedTier {
    std::string name;
    RateFormat format = RateFormat::kLiteLlm;
    std::string url;
};

// Bundled/config rate tables as raw "models" objects -- what the files and the
// config slice hold; RateTable parses them once, at construction (the config
// tier is replaced later only by SetConfigRates).
// `fetched_sources` are the fetched tiers, highest priority first; their
// snapshots are read from storage by RefreshFetched.
struct RateSources {
    nlohmann::json bundled_models = nlohmann::json::object();
    nlohmann::json config_rates = nlohmann::json::object();
    std::vector<FetchedTier> fetched_sources;
};

// Resolution: the four steps at the top of this file.
// Thread-safe: /cost and the .rpc service read from command-pool and gRPC
// threads while the startup auto-refresh (and any on-demand fetch) swaps the
// fetched tables.
class RateTable {
public:
    explicit RateTable(RateSources sources, plugins::PluginStorage* storage);

    std::optional<Rate> Resolve(const PricedProvider& provider, const std::string& model) const;
    // Resolve, as Aggregate takes it; the table must outlive it.
    RateResolver Resolver() const {
        return [this](const PricedProvider& provider, const std::string& model) {
            return Resolve(provider, model);
        };
    }

    // Re-reads every fetched snapshot from storage and swaps them in. Called
    // at registration and after every fetch (the startup auto-refresh, the
    // .rpc refresh_rates method). A
    // missing or corrupt blob clears only THAT tier -- one corrupt snapshot
    // must not lose the others. A storage error keeps that tier's previous
    // prices and is logged: never thrown, since it runs in registration and
    // on the refresh worker, where a throw fails the plugin or terminates.
    void RefreshFetched();

    // The fetched tiers' snapshot headers (fetched_at, fetched_at_unix; no
    // models) as the last RefreshFetched read them, one per `names` entry --
    // nullopt for a tier with no snapshot. The whole answer is nullopt unless
    // `names` are this table's tiers in order: the startup refresh gate then
    // reads storage itself. Spares that gate a second parse of every cached
    // catalogue right after registration parsed them.
    std::optional<std::vector<std::optional<FetchedRates>>> FetchedHeaders(
        const std::vector<std::string>& names) const;

    // Replaces the config tier (the plugin's `rates`): a live reconfigure.
    // Costs are priced when reported, so it reprices past usage too.
    void SetConfigRates(const nlohmann::json& config_rates);

    // Bumped by every swap above: an unchanged generation prices every model
    // the same as before.
    std::uint64_t generation() const;

private:
    mutable std::mutex mu_;
    // Held across a whole RefreshFetched, read and swap: two overlapping
    // refreshes (the startup one, a refresh_rates call) would otherwise let
    // the one that read first swap its older snapshots in last. Readers
    // never take it.
    std::mutex refresh_mu_;
    std::uint64_t generation_ = 0;  // guarded by mu_
    std::map<std::string, Rate> bundled_;
    std::map<std::string, Rate> config_;
    const std::vector<std::string> fetched_sources_;  // the tiers' names
    const std::vector<RateFormat> fetched_formats_;   // parallel to fetched_sources_
    const std::vector<UrlOrigin> fetched_origins_;    // parallel to fetched_sources_
    std::vector<std::map<std::string, Rate>> fetched_;  // parallel to fetched_sources_
    // Parallel to fetched_sources_; headers only (models left empty).
    std::vector<std::optional<FetchedRates>> fetched_headers_;
    bool fetched_read_ = false;  // a RefreshFetched has run; guarded by mu_
    plugins::PluginStorage* storage_;  // borrowed; may be null
};

}  // namespace minimal::cost_tracker
