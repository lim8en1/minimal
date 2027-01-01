#include "cost_model.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <functional>
#include <string>
#include <utility>

#include "minimal/common/logger.hpp"

namespace minimal::cost_tracker {
namespace {

constexpr const char* kInputKey = "input";
constexpr const char* kOutputKey = "output";
constexpr const char* kCacheReadKey = "cache_read";
constexpr const char* kCacheWriteKey = "cache_write";
constexpr const char* kPlatformKey = "platform";
constexpr const char* kLiteLlmPlatform = "litellm_provider";

// A cached snapshot's format: 2 keeps each entry's platform. An older blob
// decodes as stale, so the next start refetches it with them.
constexpr int kFetchedSchema = 2;  // NOLINT(readability-magic-numbers): a format version
constexpr const char* kSchemaKey = "schema";

// The schemes' default ports (RFC 9110 sections 4.2.1 and 4.2.2).
constexpr int kHttpPort = 80;    // NOLINT(readability-magic-numbers): RFC 9110
constexpr int kHttpsPort = 443;  // NOLINT(readability-magic-numbers): RFC 9110
// A TCP port is 16 bits; 0 names none.
constexpr int kMinPort = 1;      // NOLINT(readability-magic-numbers): a 16-bit TCP port
constexpr int kMaxPort = 65535;  // NOLINT(readability-magic-numbers): a 16-bit TCP port

constexpr const char* kLiteLlmInput = "input_cost_per_token";
constexpr const char* kLiteLlmOutput = "output_cost_per_token";
constexpr const char* kLiteLlmCacheRead = "cache_read_input_token_cost";
constexpr const char* kLiteLlmCacheWrite = "cache_creation_input_token_cost";

constexpr double kTokensPerMtok = 1e6;  // NOLINT(readability-magic-numbers): prices are per million

std::optional<double> PositiveNumber(const nlohmann::json& entry, const char* key) {
    const auto it = entry.find(key);
    if (it == entry.end() || !it->is_number()) return std::nullopt;
    const double value = it->get<double>();
    // Negative pricing is a hand-edit error, not a discount; a non-finite
    // value (inf/nan from an out-of-range float literal) is corruption.
    // Both are treated as absent -- CostFor would otherwise produce an
    // infected total that renders as $inf or $nan.
    if (!(value >= 0.0) || !std::isfinite(value)) return std::nullopt;
    return value;
}

constexpr const char* kOpenRouterPrompt = "prompt";
constexpr const char* kOpenRouterCompletion = "completion";
constexpr const char* kOpenRouterCacheRead = "input_cache_read";
constexpr const char* kOpenRouterCacheWrite = "input_cache_write";

// OpenRouter prices every field as a STRING of a decimal ("0.00000015");
// a JSON number is accepted too, for tolerance against a format drift.
// Same reject rules as PositiveNumber: negative, non-finite, or (for the
// string form) anything not fully consumed as one decimal number.
std::optional<double> OpenRouterPrice(const nlohmann::json& pricing, const char* key) {
    const auto it = pricing.find(key);
    if (it == pricing.end()) return std::nullopt;
    double value = 0.0;
    if (it->is_number()) {
        value = it->get<double>();
    } else if (it->is_string()) {
        const std::string text = it->get<std::string>();
        try {
            std::size_t consumed = 0;
            value = std::stod(text, &consumed);
            if (consumed != text.size()) return std::nullopt;
        } catch (const std::exception&) {
            return std::nullopt;
        }
    } else {
        return std::nullopt;
    }
    if (!(value >= 0.0) || !std::isfinite(value)) return std::nullopt;
    return value;
}

}  // namespace

namespace {

// A count below zero is a backend's anomaly, never a refund: one negative
// field beside a positive one would subtract from the bill. The stored
// decode clamps the same way; live usage arrives as the backend sent it.
double Tokens(std::int64_t count) { return static_cast<double>(std::max<std::int64_t>(count, 0)); }

}  // namespace

double CostFor(const Rate& rate, const UsageRecord& usage) {
    if (!usage.usage_reported) return 0.0;
    const double in = Tokens(usage.input_tokens) / kTokensPerMtok * rate.input_per_mtok;
    const double out = Tokens(usage.output_tokens) / kTokensPerMtok * rate.output_per_mtok;
    const double cr = Tokens(usage.cache_read_tokens) / kTokensPerMtok * rate.cache_read_per_mtok;
    const double cw =
        Tokens(usage.cache_write_tokens) / kTokensPerMtok * rate.cache_write_per_mtok;
    return in + out + cr + cw;
}

std::optional<Rate> RateMemo::operator()(const PricedProvider& provider,
                                         const std::string& model) {
    if (provider.listed) return resolve_(provider, model);
    auto& entries = by_model_[model];
    for (const auto& entry : entries) {
        if (entry.port == provider.port && entry.name == provider.name &&
            entry.host == provider.host) {
            return entry.rate;
        }
    }
    entries.push_back({provider.name, provider.host, provider.port, resolve_(provider, model)});
    return entries.back().rate;
}

void TotalsAccumulator::Add(const TurnRecord& turn, const std::optional<Rate>& rate) {
    auto& totals = by_model_[turn.model];
    totals.model = turn.model;
    ++totals.turns;
    if (!turn.usage.usage_reported) {
        // The turn happened; its size is simply unknown (the zero-usage
        // proxy gap). Counted, never priced.
        ++totals.unpriced_turns;
        totals.cost_known = false;
        return;
    }
    // Clamped as CostFor clamps: the sums match the price.
    totals.input_tokens += std::max<std::int64_t>(turn.usage.input_tokens, 0);
    totals.output_tokens += std::max<std::int64_t>(turn.usage.output_tokens, 0);
    totals.cache_read_tokens += std::max<std::int64_t>(turn.usage.cache_read_tokens, 0);
    totals.cache_write_tokens += std::max<std::int64_t>(turn.usage.cache_write_tokens, 0);
    if (!rate) {
        ++totals.unpriced_turns;
        totals.cost_known = false;
        return;
    }
    totals.cost += CostFor(*rate, turn.usage);
    if (turn.usage.usage_partial) {
        // Real dollars, but not all of them: counted, and the total says
        // it is a floor.
        ++totals.partial_turns;
        totals.cost_known = false;
    }
}

void TotalsAccumulator::Merge(const SessionTotals& totals) {
    for (const auto& row : totals.models) {
        auto& into = by_model_[row.model];
        into.model = row.model;
        into.input_tokens += row.input_tokens;
        into.output_tokens += row.output_tokens;
        into.cache_read_tokens += row.cache_read_tokens;
        into.cache_write_tokens += row.cache_write_tokens;
        into.turns += row.turns;
        into.unpriced_turns += row.unpriced_turns;
        into.partial_turns += row.partial_turns;
        into.cost += row.cost;
        if (!row.cost_known) into.cost_known = false;
    }
}

SessionTotals TotalsAccumulator::Finish(const std::string& session_id,
                                        const std::string& parent_session_id) const {
    SessionTotals result;
    result.session_id = session_id;
    result.parent_session_id = parent_session_id;
    result.models.reserve(by_model_.size());
    // std::map iteration is already model-sorted.
    for (const auto& [model, totals] : by_model_) {
        result.total_cost += totals.cost;
        if (!totals.cost_known) result.total_cost_known = false;
        result.total_turns += totals.turns;
        result.unpriced_turns += totals.unpriced_turns;
        result.partial_turns += totals.partial_turns;
        result.models.push_back(totals);
    }
    return result;
}

SessionTotals Aggregate(const std::string& session_id, const std::string& parent_session_id,
                        const std::vector<TurnRecord>& turns, const RateResolver& resolve) {
    TotalsAccumulator totals;
    RateMemo rate(resolve);
    for (const auto& turn : turns) {
        // Resolved only for a turn that can be priced: an unreported one
        // never reaches the rate.
        totals.Add(turn, turn.usage.usage_reported ? rate(turn.provider, turn.model)
                                                   : std::nullopt);
    }
    return totals.Finish(session_id, parent_session_id);
}

std::optional<Rate> RateFromJson(const nlohmann::json& entry) {
    if (!entry.is_object()) return std::nullopt;
    Rate rate;
    // Every field optional -- a cache-free model carries only input/output --
    // but not all of them: a row with neither a usable input nor output price
    // ({"imput": 2.5}, a note) prices nothing, and taken as a rate it priced
    // the model as free with its cost "known".
    const auto input = PositiveNumber(entry, kInputKey);
    const auto output = PositiveNumber(entry, kOutputKey);
    if (!input && !output) return std::nullopt;
    if (input) rate.input_per_mtok = *input;
    if (output) rate.output_per_mtok = *output;
    if (const auto v = PositiveNumber(entry, kCacheReadKey)) rate.cache_read_per_mtok = *v;
    if (const auto v = PositiveNumber(entry, kCacheWriteKey)) rate.cache_write_per_mtok = *v;
    if (const auto platform = entry.find(kPlatformKey);
        platform != entry.end() && platform->is_string()) {
        rate.platform = platform->get<std::string>();
    }
    return rate;
}

nlohmann::json RateToJson(const Rate& rate) {
    nlohmann::json entry = {
        {kInputKey, rate.input_per_mtok},
        {kOutputKey, rate.output_per_mtok},
        {kCacheReadKey, rate.cache_read_per_mtok},
        {kCacheWriteKey, rate.cache_write_per_mtok},
    };
    if (!rate.platform.empty()) entry[kPlatformKey] = rate.platform;
    return entry;
}

std::map<std::string, Rate> ParseRateTable(const nlohmann::json& models_object) {
    std::map<std::string, Rate> rates;
    if (!models_object.is_object()) return rates;
    for (auto it = models_object.begin(); it != models_object.end(); ++it) {
        if (auto rate = RateFromJson(it.value())) rates.emplace(it.key(), std::move(*rate));
    }
    return rates;
}

namespace {

// A remote's per-token price scaled to per-mtok: checked finite AFTER the
// scaling, since a finite price near the double's limit overflows there,
// and an infinite rate would turn every total it touches into +inf.
std::optional<double> PerMtok(std::optional<double> per_token) {
    if (!per_token) return std::nullopt;
    const double scaled = *per_token * kTokensPerMtok;
    if (!std::isfinite(scaled)) return std::nullopt;
    return scaled;
}

// One entry in LiteLLM's per-token field schema, shared by the catalog and the
// proxy's /model/info. nullopt when the entry is not a text-chat price: no
// usable input cost, or (when `require_output`) no usable output cost.
std::optional<Rate> LiteLlmEntryRate(const nlohmann::json& entry, bool require_output) {
    const auto in = PerMtok(PositiveNumber(entry, kLiteLlmInput));
    const auto out = PerMtok(PositiveNumber(entry, kLiteLlmOutput));
    if (!in || (require_output && !out)) return std::nullopt;
    Rate rate;
    rate.input_per_mtok = *in;
    if (out) rate.output_per_mtok = *out;
    if (const auto v = PerMtok(PositiveNumber(entry, kLiteLlmCacheRead))) {
        rate.cache_read_per_mtok = *v;
    }
    if (const auto v = PerMtok(PositiveNumber(entry, kLiteLlmCacheWrite))) {
        rate.cache_write_per_mtok = *v;
    }
    return rate;
}

// One OpenRouter-shaped `pricing` object. Same both-fields rule as LiteLLM:
// a row without a usable pair of per-token prices is not a text-chat price.
std::optional<Rate> OpenRouterRowRate(const nlohmann::json& pricing) {
    if (!pricing.is_object()) return std::nullopt;
    const auto in = PerMtok(OpenRouterPrice(pricing, kOpenRouterPrompt));
    const auto out = PerMtok(OpenRouterPrice(pricing, kOpenRouterCompletion));
    if (!in || !out) return std::nullopt;
    Rate rate;
    rate.input_per_mtok = *in;
    rate.output_per_mtok = *out;
    if (const auto v = PerMtok(OpenRouterPrice(pricing, kOpenRouterCacheRead))) {
        rate.cache_read_per_mtok = *v;
    }
    if (const auto v = PerMtok(OpenRouterPrice(pricing, kOpenRouterCacheWrite))) {
        rate.cache_write_per_mtok = *v;
    }
    return rate;
}

}  // namespace

UrlOrigin OriginOf(std::string_view url) {
    UrlOrigin origin;
    std::string scheme;
    if (const auto end = url.find("://"); end != std::string_view::npos) {
        scheme = std::string(url.substr(0, end));
        for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        url.remove_prefix(end + 3);
    }
    url = url.substr(0, url.find_first_of("/?#"));
    if (const auto at = url.rfind('@'); at != std::string_view::npos) url.remove_prefix(at + 1);
    std::string_view port;
    if (url.starts_with('[')) {
        const auto close = url.find(']');
        if (close == std::string_view::npos) return {};
        const std::string_view rest = url.substr(close + 1);
        if (rest.starts_with(':')) port = rest.substr(1);
        url = url.substr(1, close - 1);
    } else if (const auto colon = url.find(':'); colon != std::string_view::npos) {
        port = url.substr(colon + 1);
        url = url.substr(0, colon);
    }
    origin.host = std::string(url);
    for (char& c : origin.host) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    // A fully qualified name ("api.openai.com.") is the same host.
    if (origin.host.ends_with('.')) origin.host.pop_back();
    // A port that is not one (":-1", ":99999", ":80abc") is no port: the
    // scheme's default, as for none -- the request could not go anywhere else.
    int value = 0;
    if (const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), value);
        !port.empty() && error == std::errc() && end == port.data() + port.size() &&
        value >= kMinPort && value <= kMaxPort) {
        origin.port = value;
    } else if (scheme == "https") {
        origin.port = kHttpsPort;
    } else if (scheme == "http") {
        origin.port = kHttpPort;
    }
    return origin;
}

std::string ProviderPlatform(std::string_view host) {
    // Each host is the platform's own API, and its name is LiteLLM's
    // litellm_provider for it -- the spelling a catalog entry names its
    // platform in. A gateway or a self-hosted server is none of these.
    static constexpr std::pair<std::string_view, std::string_view> kHosts[] = {
        {"openrouter.ai", "openrouter"},
        {"api.openai.com", "openai"},
        {"api.anthropic.com", "anthropic"},
        {"generativelanguage.googleapis.com", "gemini"},
        {"api.deepseek.com", "deepseek"},
        {"api.mistral.ai", "mistral"},
        {"api.x.ai", "xai"},
        {"api.groq.com", "groq"},
        {"api.z.ai", "zai"},
        {"api.moonshot.ai", "moonshot"},
    };
    for (const auto& [known, platform] : kHosts) {
        if (host == known) return std::string(platform);
    }
    // OpenRouter serves its API from subdomains too.
    if (host.ends_with(".openrouter.ai")) return "openrouter";
    return {};
}

std::optional<Rate> ListedRate(const nlohmann::json& row) {
    if (!row.is_object()) return std::nullopt;
    if (const auto pricing = row.find("pricing"); pricing != row.end()) {
        if (auto rate = OpenRouterRowRate(*pricing)) return rate;
    }
    if (const auto info = row.find("model_info"); info != row.end() && info->is_object()) {
        return LiteLlmEntryRate(*info, /*require_output=*/false);
    }
    return std::nullopt;
}

PricedProvider PricedProviderOf(const agent::RequestProvider& provider) {
    PricedProvider priced;
    priced.name = provider.name;
    UrlOrigin origin = OriginOf(provider.url);
    priced.host = std::move(origin.host);
    priced.port = origin.port;
    if (provider.listing) priced.listed = ListedRate(*provider.listing);
    return priced;
}

namespace {

constexpr const char* kListKey = "data";  // OpenRouter's and the proxy's rows

// One LiteLLM catalog entry's price. Its metadata keys ("sample_spec", etc.)
// carry no per-token costs and fall out of the has-both-costs filter.
std::optional<Rate> LiteLlmCatalogRate(const nlohmann::json& entry) {
    if (!entry.is_object()) return std::nullopt;
    auto rate = LiteLlmEntryRate(entry, /*require_output=*/true);
    if (!rate) return std::nullopt;
    if (const auto platform = entry.find(kLiteLlmPlatform);
        platform != entry.end() && platform->is_string()) {
        rate->platform = platform->get<std::string>();
    }
    return rate;
}

using PricedRow = std::optional<std::pair<std::string, Rate>>;

// One row of a proxy's /model/info: its model_name and price.
PricedRow LiteLlmProxyRow(const nlohmann::json& entry) {
    if (!entry.is_object()) return std::nullopt;
    const auto name = entry.find("model_name");
    if (name == entry.end() || !name->is_string() || name->get<std::string>().empty()) {
        return std::nullopt;
    }
    const auto info = entry.find("model_info");
    if (info == entry.end() || !info->is_object()) return std::nullopt;
    const auto rate = LiteLlmEntryRate(*info, /*require_output=*/false);
    if (!rate) return std::nullopt;
    return std::make_pair(name->get<std::string>(), *rate);
}

// One row of OpenRouter's /api/v1/models: its id and price.
PricedRow OpenRouterRow(const nlohmann::json& entry) {
    if (!entry.is_object()) return std::nullopt;
    const auto id = entry.find("id");
    if (id == entry.end() || !id->is_string() || id->get<std::string>().empty()) {
        return std::nullopt;
    }
    const auto pricing = entry.find("pricing");
    if (pricing == entry.end()) return std::nullopt;
    auto rate = OpenRouterRowRate(*pricing);
    if (!rate) return std::nullopt;
    return std::make_pair(id->get<std::string>(), std::move(*rate));
}

// The rows of a document's list, in order; the first row naming a model
// prices it.
std::map<std::string, Rate> IngestRows(const nlohmann::json& document,
                                       PricedRow (*row_of)(const nlohmann::json&)) {
    std::map<std::string, Rate> rates;
    if (!document.is_object()) return rates;
    const auto rows = document.find(kListKey);
    if (rows == document.end() || !rows->is_array()) return rates;
    for (const auto& entry : *rows) {
        if (auto row = row_of(entry)) rates.emplace(std::move(row->first), std::move(row->second));
    }
    return rates;
}

// Where a rates document keeps its entries: the root object's members (a
// LiteLLM catalog), the elements of its list array (OpenRouter's and the
// proxy's "data"), or the members of its list object (a cached snapshot's
// "models").
enum class Entries { kRootMembers, kListRows, kListMembers };

// One entry's model and price, or nullopt. `key`: its member name, empty for
// a row.
using EntryRate = PricedRow (*)(const std::string& key, const nlohmann::json& entry);

// A rates document parsed entry by entry, as a json::parse callback: each
// entry is priced once complete and then dropped, so a document of the
// expected shape is never held whole -- its DOM is several times its text.
// Named twice, a member (an entry, or the list itself) is the second, as in
// a DOM; a model two rows name, the first row's, as the DOM ingestion has it.
class RatesReader {
public:
    RatesReader(Entries where, const char* list, EntryRate rate_of)
        : where_(where), list_(list), rate_of_(rate_of) {}

    bool operator()(int depth, nlohmann::json::parse_event_t event, nlohmann::json& parsed) {
        using Event = nlohmann::json::parse_event_t;
        switch (event) {
            case Event::object_start:
            case Event::array_start:
                if (depth == 0) root_object_ = event == Event::object_start;
                if (depth == 1 && where_ != Entries::kRootMembers) {
                    const Event list_start =
                        where_ == Entries::kListRows ? Event::array_start : Event::object_start;
                    in_list_ = root_object_ && key_ == list_ && event == list_start;
                }
                return true;
            case Event::key:
                if (depth == 1) {
                    key_ = parsed.get<std::string>();
                    in_list_ = false;
                    if (where_ == Entries::kRootMembers) {
                        rates_.erase(key_);
                    } else if (key_ == list_) {
                        rates_.clear();
                    }
                } else if (depth == 2 && in_list_) {
                    name_ = parsed.get<std::string>();
                    rates_.erase(name_);
                }
                return true;
            case Event::object_end: {
                const bool root_members = where_ == Entries::kRootMembers;
                if (depth != (root_members ? 1 : 2)) return true;
                // An object where an entry would be, outside the entries
                // (a root array's, another member's): read by nothing.
                if (!(root_members ? root_object_ : in_list_)) return false;
                if (auto row = rate_of_(root_members ? key_ : name_, parsed)) {
                    rates_.emplace(std::move(row->first), std::move(row->second));
                }
                return false;
            }
            default: return true;
        }
    }

    std::map<std::string, Rate> Take() { return std::move(rates_); }

private:
    const Entries where_;
    const char* const list_;
    const EntryRate rate_of_;
    bool root_object_ = false;
    bool in_list_ = false;  // inside the root's list
    std::string key_;       // the root member being parsed
    std::string name_;      // the list member being parsed
    std::map<std::string, Rate> rates_;
};

// `text`'s entries -- json::parse's arguments: a string, or a BodyPipe's
// iterators -- priced as it is parsed; `rest`, what is left of it.
template <typename... Text>
std::map<std::string, Rate> ParseEntries(Entries where, const char* list, EntryRate rate_of,
                                         nlohmann::json& rest, Text... text) {
    RatesReader reader(where, list, rate_of);
    rest = nlohmann::json::parse(text..., std::ref(reader));
    return reader.Take();
}

PricedRow LiteLlmCatalogEntry(const std::string& key, const nlohmann::json& entry) {
    auto rate = LiteLlmCatalogRate(entry);
    if (!rate) return std::nullopt;
    return std::make_pair(key, std::move(*rate));
}

PricedRow OpenRouterEntry(const std::string&, const nlohmann::json& entry) {
    return OpenRouterRow(entry);
}

PricedRow LiteLlmProxyEntry(const std::string&, const nlohmann::json& entry) {
    return LiteLlmProxyRow(entry);
}

PricedRow SnapshotEntry(const std::string& key, const nlohmann::json& entry) {
    auto rate = RateFromJson(entry);
    if (!rate) return std::nullopt;
    return std::make_pair(key, std::move(*rate));
}

std::string Dump(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace

std::map<std::string, Rate> IngestLiteLlmPrices(const nlohmann::json& document) {
    std::map<std::string, Rate> rates;
    if (!document.is_object()) return rates;
    for (auto it = document.begin(); it != document.end(); ++it) {
        if (auto rate = LiteLlmCatalogRate(it.value())) rates.emplace(it.key(), std::move(*rate));
    }
    return rates;
}

std::map<std::string, Rate> IngestLiteLlmProxyPrices(const nlohmann::json& document) {
    return IngestRows(document, LiteLlmProxyRow);
}

std::map<std::string, Rate> IngestOpenRouterPrices(const nlohmann::json& document) {
    return IngestRows(document, OpenRouterRow);
}

const char* RateFormatName(RateFormat format) {
    switch (format) {
        case RateFormat::kLiteLlm: return "litellm";
        case RateFormat::kOpenRouter: return "openrouter";
        case RateFormat::kLiteLlmProxy: return "litellm-proxy";
    }
    return "";
}

std::map<std::string, Rate> IngestPrices(RateFormat format, const nlohmann::json& document) {
    switch (format) {
        case RateFormat::kLiteLlm: return IngestLiteLlmPrices(document);
        case RateFormat::kOpenRouter: return IngestOpenRouterPrices(document);
        case RateFormat::kLiteLlmProxy: return IngestLiteLlmProxyPrices(document);
    }
    return {};
}

namespace {

template <typename... Text>
std::map<std::string, Rate> PricesOf(RateFormat format, Text... text) {
    nlohmann::json rest;  // nothing ingestion reads
    switch (format) {
        case RateFormat::kLiteLlm:
            return ParseEntries(Entries::kRootMembers, nullptr, LiteLlmCatalogEntry, rest, text...);
        case RateFormat::kOpenRouter:
            return ParseEntries(Entries::kListRows, kListKey, OpenRouterEntry, rest, text...);
        case RateFormat::kLiteLlmProxy:
            return ParseEntries(Entries::kListRows, kListKey, LiteLlmProxyEntry, rest, text...);
    }
    return {};
}

}  // namespace

std::map<std::string, Rate> ParsePrices(RateFormat format, std::string_view text) {
    return PricesOf(format, text);
}

std::map<std::string, Rate> ParsePrices(RateFormat format, net::BodyPipe::Iterator first,
                                        net::BodyPipe::Iterator last) {
    return PricesOf(format, first, last);
}

std::string FetchedToText(const FetchedRates& rates) {
    // The header, then the models one at a time: the snapshot whole, as a
    // DOM, is several times its text. A model id is the remote's bytes:
    // replaced, rather than one stray byte failing the whole snapshot.
    std::string text = Dump(nlohmann::json{{kSchemaKey, kFetchedSchema},
                                           {"fetched_at", rates.fetched_at},
                                           {"fetched_at_unix", rates.fetched_at_unix}});
    text.pop_back();  // the closing brace: the models member follows
    text += R"(,"models":{)";
    bool first = true;
    for (const auto& [model, rate] : rates.models) {
        if (!first) text += ',';
        first = false;
        text += Dump(nlohmann::json(model));
        text += ':';
        text += Dump(RateToJson(rate));
    }
    text += "}}";
    return text;
}

std::optional<FetchedRates> FetchedFromJson(std::string_view json) {
    // The models read as they are parsed: a catalog's DOM is several times
    // its text.
    nlohmann::json document;
    std::map<std::string, Rate> models;
    try {
        models = ParseEntries(Entries::kListMembers, "models", SnapshotEntry, document, json);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!document.is_object()) return std::nullopt;
    const auto listed = document.find("models");
    if (listed == document.end() || !listed->is_object()) return std::nullopt;
    FetchedRates rates;
    if (const auto at = document.find("fetched_at"); at != document.end() && at->is_string()) {
        rates.fetched_at = at->get<std::string>();
    }
    // Tolerant of absence: blobs written before the field existed decode with
    // the struct's 0, which every staleness consumer treats as stale.
    if (const auto at = document.find("fetched_at_unix");
        at != document.end() && at->is_number_integer()) {
        rates.fetched_at_unix = at->get<std::int64_t>();
    }
    const auto schema = document.find(kSchemaKey);
    if (schema == document.end() || !schema->is_number_integer() ||
        schema->get<std::int64_t>() < kFetchedSchema) {
        rates.fetched_at_unix = 0;
    }
    rates.models = std::move(models);
    return rates;
}

namespace {

template <typename T, typename Of>
std::vector<T> Each(const std::vector<FetchedTier>& tiers, Of of) {
    std::vector<T> out;
    out.reserve(tiers.size());
    for (const auto& tier : tiers) out.push_back(of(tier));
    return out;
}

// A catalog's entry for `model` on `platform`: under the model id, else under
// LiteLLM's "<platform>/<model>" spelling -- and only an entry naming that
// platform. Exact keys, nothing fuzzy.
const Rate* CatalogEntry(const std::map<std::string, Rate>& catalog, const std::string& model,
                         const std::string& platform) {
    for (const std::string& key : {model, platform + "/" + model}) {
        if (const auto it = catalog.find(key); it != catalog.end() && it->second.platform == platform) {
            return &it->second;
        }
    }
    return nullptr;
}

}  // namespace

RateTable::RateTable(RateSources sources, plugins::PluginStorage* storage)
    : bundled_(ParseRateTable(sources.bundled_models)),
      config_(ParseRateTable(sources.config_rates)),
      fetched_sources_(Each<std::string>(sources.fetched_sources,
                                         [](const FetchedTier& tier) { return tier.name; })),
      fetched_formats_(Each<RateFormat>(sources.fetched_sources,
                                        [](const FetchedTier& tier) { return tier.format; })),
      fetched_origins_(Each<UrlOrigin>(sources.fetched_sources,
                                       [](const FetchedTier& tier) { return OriginOf(tier.url); })),
      fetched_(fetched_sources_.size()),
      fetched_headers_(fetched_sources_.size()),
      storage_(storage) {}

void RateTable::SetConfigRates(const nlohmann::json& config_rates) {
    auto parsed = ParseRateTable(config_rates);
    std::lock_guard<std::mutex> lock(mu_);
    config_ = std::move(parsed);
    ++generation_;
}

std::uint64_t RateTable::generation() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return generation_;
}

void RateTable::RefreshFetched() {
    const std::lock_guard<std::mutex> refresh(refresh_mu_);
    std::vector<std::map<std::string, Rate>> fetched(fetched_sources_.size());
    std::vector<std::optional<FetchedRates>> headers(fetched_sources_.size());
    std::vector<bool> unread(fetched_sources_.size(), false);
    if (storage_ != nullptr) {
        // Namespace is this plugin's own, so the blobs are unreachable from
        // outside; the keys are the ones the rates fetch writes. Each tier
        // decodes independently: one corrupt snapshot must not lose the others.
        for (std::size_t i = 0; i < fetched_sources_.size(); ++i) {
            std::optional<std::string> blob;
            try {
                blob = storage_->Get(kStorageNamespace, FetchedRatesKey(fetched_sources_[i]));
            } catch (const std::exception& error) {
                common::DefaultLogger().warn(
                    "cost-tracker: reading the cached {} prices failed; keeping the previous "
                    "ones: {}",
                    fetched_sources_[i], error.what());
                unread[i] = true;
                continue;
            }
            if (!blob) continue;
            if (auto rates = FetchedFromJson(*blob)) {
                fetched[i] = std::move(rates->models);
                rates->models.clear();
                headers[i] = std::move(rates);
            }
        }
    }
    {
        const std::lock_guard<std::mutex> lock(mu_);
        for (std::size_t i = 0; i < unread.size(); ++i) {
            if (!unread[i]) continue;
            fetched[i] = std::move(fetched_[i]);
            headers[i] = std::move(fetched_headers_[i]);
        }
        fetched_ = std::move(fetched);
        fetched_headers_ = std::move(headers);
        fetched_read_ = true;
        ++generation_;
    }
}

std::optional<std::vector<std::optional<FetchedRates>>> RateTable::FetchedHeaders(
    const std::vector<std::string>& names) const {
    const std::lock_guard<std::mutex> lock(mu_);
    if (!fetched_read_ || names != fetched_sources_) return std::nullopt;
    return fetched_headers_;
}

std::optional<Rate> RateTable::Resolve(const PricedProvider& provider,
                                       const std::string& model) const {
    const std::lock_guard<std::mutex> lock(mu_);
    // 1. The operator's price: this provider's own, then the model's.
    if (!provider.name.empty()) {
        if (const auto it = config_.find(provider.name + "/" + model); it != config_.end()) {
            return it->second;
        }
    }
    if (const auto it = config_.find(model); it != config_.end()) return it->second;
    if (!provider.recorded()) {
        // A record from before providers were recorded: by model id alone,
        // any snapshot in list order, then the shipped table.
        for (const auto& tier : fetched_) {
            if (const auto it = tier.find(model); it != tier.end()) return it->second;
        }
        if (const auto it = bundled_.find(model); it != bundled_.end()) return it->second;
        return std::nullopt;
    }
    // 2. What the provider itself reported.
    if (provider.listed) return provider.listed;
    // 3. A catalog that describes this provider -- in list order, then the
    // shipped table. Nothing else: no catalog guesses at a provider it does
    // not describe.
    const std::string platform = ProviderPlatform(provider.host);
    for (std::size_t i = 0; i < fetched_.size(); ++i) {
        const auto& tier = fetched_[i];
        switch (fetched_formats_[i]) {
            case RateFormat::kOpenRouter:
                if (platform != "openrouter") break;
                if (const auto it = tier.find(model); it != tier.end()) return it->second;
                break;
            case RateFormat::kLiteLlm:
                if (platform.empty()) break;
                if (const Rate* rate = CatalogEntry(tier, model, platform)) return *rate;
                break;
            case RateFormat::kLiteLlmProxy:
                // The gateway's own meter: only for calls made through it.
                if (provider.host.empty() ||
                    fetched_origins_[i] != UrlOrigin{provider.host, provider.port}) {
                    break;
                }
                if (const auto it = tier.find(model); it != tier.end()) return it->second;
                break;
        }
    }
    if (!platform.empty()) {
        if (const Rate* rate = CatalogEntry(bundled_, model, platform)) return *rate;
    }
    return std::nullopt;
}

}  // namespace minimal::cost_tracker
