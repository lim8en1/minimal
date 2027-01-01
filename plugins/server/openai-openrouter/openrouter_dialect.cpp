#include "openrouter_dialect.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_set>

#include "minimal/common/utf8.hpp"
#include "minimal/llm/json_depth.hpp"
#include "policy.hpp"

namespace minimal::openai_openrouter {

namespace {

using nlohmann::json;

constexpr std::string_view kAppId = "app_id";

// OpenRouter app attribution (options.app_id: true). Every request on the
// entry -- chat and /models discovery alike -- carries the project's
// identity, so usage is credited to it on OpenRouter's app leaderboard.
// HTTP-Referer is the app's identity (without it no app page exists);
// X-OpenRouter-Title names it and X-OpenRouter-Categories files it in the
// marketplace. An explicit "headers" entry of the same name -- or of one of
// its aliases in Synthesized below (X-Title for the title), matched
// case-insensitively -- wins (the file's native-keys-always-win rule), so an
// operator can rebrand or point the referer elsewhere without losing the
// rest.
//
// Categories: the terminal client is a cli-agent, and the harness is
// general-purpose rather than coding-only, so personal-agent. Two is
// OpenRouter's per-request cap, and it MERGES each request's categories into
// the app's set with no header to withdraw one -- every category sent here is
// permanent, so add one only deliberately.
constexpr const char* kAppAttributionTitle = "minimal";
// The project site, not the repository: the referer is the app's identity, and
// OpenRouter shows the referer site's favicon as the app's icon -- github.com's
// could never be the project's own.
constexpr const char* kAppAttributionReferer = "https://lim8en1.github.io/minimal/";
constexpr const char* kAppAttributionCategories = "cli-agent,personal-agent";

// HTTP header names are case-insensitive (RFC 9110 §5.1): an operator's
// "x-openrouter-title" must suppress the synthesized one, not ride beside it.
bool HeaderNameEquals(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) {
        return std::tolower(x) == std::tolower(y);
    });
}

// Appends the attribution headers an explicit "headers" entry does not
// already cover. A synthesized header is suppressed by any of its names: the
// legacy X-Title still works on OpenRouter, so an operator who set it would
// otherwise send two competing titles.
void AppendAppAttribution(std::vector<std::pair<std::string, std::string>>& headers) {
    struct Synthesized {
        std::initializer_list<std::string_view> names;  // first is the one sent
        const char* value;
    };
    const Synthesized synthesized[] = {
        {{"HTTP-Referer"}, kAppAttributionReferer},
        {{"X-OpenRouter-Title", "X-Title"}, kAppAttributionTitle},
        {{"X-OpenRouter-Categories"}, kAppAttributionCategories},
    };
    for (const auto& header : synthesized) {
        const bool present = std::ranges::any_of(headers, [&](const auto& existing) {
            return std::ranges::any_of(header.names, [&](std::string_view name) {
                return HeaderNameEquals(existing.first, name);
            });
        });
        if (!present) headers.emplace_back(std::string(*header.names.begin()), header.value);
    }
}

// Prompt caching through OpenRouter: Anthropic-model caching is only reachable
// by marking message content parts with `cache_control`. OPT-IN per
// provider/model in providers.json ("parameters": {"cache_control": true})
// because OpenRouter's other upstreams cache automatically or reject unknown
// content-part fields.
bool CacheControlEnabled(const json& parameters) {
    if (!parameters.is_object() || !parameters.contains("cache_control")) return false;
    const json& value = parameters.at("cache_control");
    // Consumed either way, so a "true" string neither cached nor reached
    // the wire, unannounced: refused by name, as cache_ttl is.
    if (!value.is_boolean()) {
        throw std::invalid_argument("cache_control must be true or false (got " +
                                    value.dump(-1, ' ', false, json::error_handler_t::replace) +
                                    ")");
    }
    return value.get<bool>();
}

// Same key provider-anthropic consumes, for parity: "5m" (the default, key
// omitted) or "1h". Only read when caching is on -- off, the key is consumed
// and sent nowhere, so its value cannot matter.
std::string CacheTtl(const json& parameters) {
    if (parameters.is_object() && parameters.contains("cache_ttl")) {
        const json& value = parameters.at("cache_ttl");
        if (!value.is_string()) {
            throw std::invalid_argument("cache_ttl must be \"5m\" or \"1h\" (got " +
                                        value.dump(-1, ' ', false, json::error_handler_t::replace) +
                                        ")");
        }
        std::string ttl = value.get<std::string>();
        // Anthropic takes exactly these two; anything else reached the wire
        // verbatim and failed there as an opaque 400, or was silently
        // ignored. Fail here with a name instead, as provider-anthropic does.
        if (ttl != "5m" && ttl != "1h") {
            throw std::invalid_argument("cache_ttl must be \"5m\" or \"1h\" (got \"" + ttl + "\")");
        }
        return ttl;
    }
    return "";
}

// A JSON value as one line of text: strings verbatim, anything else dumped
// (invalid UTF-8 replaced, never thrown), line breaks flattened -- it is
// quoted into a one-line notice.
std::string OneLine(const json& value) {
    std::string text = value.is_string()
                           ? value.get<std::string>()
                           : value.dump(-1, ' ', false, json::error_handler_t::replace);
    for (char& c : text) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    return text;
}

// Cut at a character boundary: the message rides a protobuf string field,
// and half a UTF-8 sequence there is an invalid string, not a shorter one.
std::string Truncated(std::string text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) return text;
    text.resize(common::Utf8FloorToBoundary(text, max_bytes));
    text += " …[truncated]";
    return text;
}

std::string StringField(const json& node, const char* key) {
    if (!node.is_object()) return {};
    const auto it = node.find(key);
    if (it == node.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

// A positive integer field of `node` within T's range, or nullopt: a
// non-positive or fractional value is a misparse or a hostile entry, and
// storing it would make compaction fire every turn or cap every request at
// nothing.
template <typename T>
std::optional<T> PositiveField(const json& node, const char* field) {
    if (!node.is_object() || !node.contains(field) || !node.at(field).is_number_integer()) {
        return std::nullopt;
    }
    const std::int64_t value = node.at(field).get<std::int64_t>();
    if (value <= 0 || value > std::numeric_limits<T>::max()) return std::nullopt;
    return static_cast<T>(value);
}

}  // namespace

std::string SessionIdRoutingValue(const llm::ChatRequest& request) {
    if (request.session_id.empty()) return {};
    if (!request.parameters.is_object()) return request.session_id;
    const auto it = request.parameters.find("session_id");
    if (it == request.parameters.end()) return request.session_id;
    if (it->is_boolean()) return it->get<bool>() ? request.session_id : std::string{};
    // A string (or any other JSON value) passes through the parameters
    // verbatim as a STATIC routing key -- emitting the dynamic one too would
    // put duplicate keys on the wire.
    return {};
}

std::vector<std::string> OpenRouterDialect::OptionKeys() const { return {std::string(kAppId)}; }

void OpenRouterDialect::ValidateOptions(const json& options) const {
    // "app_id" suggests a string; a typo'd value must fail HERE, not surface
    // as an unexplained missing header on the wire.
    if (const auto it = options.find(std::string(kAppId)); it != options.end() && !it->is_boolean()) {
        throw std::invalid_argument("options.app_id: must be a boolean");
    }
}

void OpenRouterDialect::ExtraHeaders(const llm::ProviderConfig& config,
                                     std::vector<std::pair<std::string, std::string>>& headers) const {
    if (!config.options.is_object()) return;
    const auto it = config.options.find(std::string(kAppId));
    if (it != config.options.end() && it->is_boolean() && it->get<bool>()) {
        AppendAppAttribution(headers);
    }
}

bool OpenRouterDialect::ConsumesParameter(std::string_view key, const json& value) const {
    // The cache keys steer the markers and never reach the wire, the rule
    // provider-anthropic applies to cache_ttl; a boolean session_id toggles
    // the routing key (a string one is the key itself, and passes through).
    if (key == "cache_control" || key == "cache_ttl") return true;
    return key == "session_id" && value.is_boolean();
}

json OpenRouterDialect::ExtraBodyFields(const llm::ChatRequest& request) const {
    json fields = json::object();
    if (std::string session_id = SessionIdRoutingValue(request); !session_id.empty()) {
        fields["session_id"] = std::move(session_id);
    }
    return fields;
}

ext::provider_openai::CacheMarkers OpenRouterDialect::CacheMarking(
    const llm::ChatRequest& request) const {
    if (!CacheControlEnabled(request.parameters)) return {};
    return {true, true, CacheTtl(request.parameters)};
}

std::optional<ext::provider_openai::ReasoningPiece> OpenRouterDialect::ReadReasoning(
    const json& message_or_delta) const {
    // reasoning_details: what the upstream needs back to continue from its
    // own thinking (an encrypted blob, a signature), which the text alone
    // does not carry. Without it there is nothing of OpenRouter's to read,
    // and the host reads the text under either spelling.
    const auto details = message_or_delta.find("reasoning_details");
    if (details == message_or_delta.end() || !details->is_array() || details->empty()) {
        return std::nullopt;
    }
    ext::provider_openai::ReasoningPiece piece;
    piece.data = *details;
    // OpenRouter's normalized field, else the spelling a proxy in front may
    // use; present-but-null is no reasoning, and an empty one does not hide
    // the other's text.
    for (const char* key : {"reasoning", "reasoning_content"}) {
        const auto it = message_or_delta.find(key);
        if (it != message_or_delta.end() && it->is_string() &&
            !it->get_ref<const std::string&>().empty()) {
            piece.text = it->get<std::string>();
            break;
        }
    }
    return piece;
}

std::optional<std::string> MergeReasoningDetails(const std::vector<json>& pieces) {
    json merged = json::array();
    for (const auto& piece : pieces) {
        if (!piece.is_array()) continue;
        for (const auto& detail : piece) {
            if (!detail.is_object()) continue;
            if (!merged.empty()) {
                json& last = merged.back();
                if (last.value("type", json()) == detail.value("type", json()) &&
                    last.value("index", json()) == detail.value("index", json())) {
                    for (const auto& [key, value] : detail.items()) {
                        const bool streamed_text = key == "text" || key == "summary";
                        if (streamed_text && value.is_string() && last.contains(key) &&
                            last.at(key).is_string()) {
                            // In place: a copy per fragment was quadratic in
                            // the streamed text.
                            last.at(key).get_ref<std::string&>() +=
                                value.get_ref<const std::string&>();
                        } else if (!value.is_null()) {
                            last[key] = value;
                        }
                    }
                    continue;
                }
            }
            merged.push_back(detail);
        }
    }
    if (merged.empty()) return std::nullopt;
    return merged.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::optional<std::string> OpenRouterDialect::FoldReasoningData(const std::vector<json>& pieces) const {
    return MergeReasoningDetails(pieces);
}

ext::provider_openai::ReasoningReplay OpenRouterDialect::ReasoningOut(
    const std::vector<const llm::ThinkingBlock*>& blocks) const {
    ext::provider_openai::ReasoningReplay replay;
    replay.field = "reasoning";
    json details = json::array();
    for (const auto* block : blocks) {
        if (!block->provider_data) continue;
        // Our own output, but a stored row: a damaged one is skipped, never
        // a request that cannot be built.
        // Depth first: the parser recurses once per level.
        if (!llm::JsonDepthWithinLimit(*block->provider_data)) continue;
        const json parsed = json::parse(*block->provider_data, nullptr, /*allow_exceptions=*/false);
        if (!parsed.is_array()) continue;
        for (const auto& detail : parsed) details.push_back(detail);
    }
    if (!details.empty()) replay.extra["reasoning_details"] = std::move(details);
    return replay;
}

void OpenRouterDialect::EnrichError(const json& error,
                                    ext::provider_openai::ErrorFacts& facts) const {
    // OpenRouter's own message is often only "Provider returned error"; the
    // cause is in error.metadata -- which upstream failed and what it said.
    const auto metadata = error.find("metadata");
    if (metadata == error.end() || !metadata->is_object()) return;
    std::string detail;
    if (const std::string provider = StringField(*metadata, "provider_name"); !provider.empty()) {
        detail = "provider: " + Truncated(provider, kMaxUpstreamErrorBytes);
    }
    if (const auto raw = metadata->find("raw"); raw != metadata->end() && !raw->is_null()) {
        const std::string text = OneLine(*raw);
        if (!text.empty() && text != facts.message) {
            if (!detail.empty()) detail += "; ";
            detail += "upstream: " + Truncated(text, kMaxUpstreamErrorBytes);
        }
    }
    facts.upstream = std::move(detail);
}

std::optional<std::int64_t> OpenRouterDialect::ContextWindow(const json& row) const {
    return PositiveField<std::int64_t>(row, "context_length");
}

std::optional<int> OpenRouterDialect::OutputCap(const json& row) const {
    if (!row.contains("top_provider")) return std::nullopt;
    return PositiveField<int>(row.at("top_provider"), "max_completion_tokens");
}

std::optional<std::vector<std::string>> OpenRouterDialect::EffortLadder(const json& metadata) const {
    // The /models row's "reasoning" object: {"mandatory": true,
    // "supported_efforts": ["max","high","low"], ...}. Its presence is
    // OpenRouter's answer -- a ladder, or, without supported_efforts, a
    // reasoning toggle with no rungs to select -- so the metadata catalog is
    // not asked over it. No object: OpenRouter said nothing about reasoning.
    if (!metadata.is_object()) return std::nullopt;
    const auto reasoning = metadata.find("reasoning");
    if (reasoning == metadata.end() || !reasoning->is_object()) return std::nullopt;
    std::vector<std::string> ladder;
    const auto efforts = reasoning->find("supported_efforts");
    if (efforts == reasoning->end()) return ladder;  // a toggle: no rungs
    // A supported_efforts that is not a list of words says nothing usable:
    // no answer, so the metadata catalog is asked -- an empty ladder would be
    // a definite "no rungs" that silences it.
    if (!efforts->is_array()) return std::nullopt;
    // A set beside the list: a remote array of thousands of rungs costs one
    // pass, not a scan of the ladder per rung.
    std::unordered_set<std::string> seen;
    for (const auto& effort : *efforts) {
        // A malformed rung is dropped, never guessed at; a repeated one is
        // one variant.
        if (!effort.is_string() || effort.get_ref<const std::string&>().empty()) continue;
        const std::string& word = effort.get_ref<const std::string&>();
        if (seen.insert(word).second) ladder.push_back(word);
    }
    if (ladder.empty() && !efforts->empty()) return std::nullopt;  // every rung malformed
    return ladder;
}

}  // namespace minimal::openai_openrouter
