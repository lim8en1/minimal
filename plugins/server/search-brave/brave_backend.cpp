#include "brave_backend.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "key_form.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/llm/json_depth.hpp"
#include "policy.hpp"

namespace minimal::search_brave {
namespace {

using tools_web::SearchError;
using tools_web::SearchErrorKind;
using tools_web::SearchOutcome;
using tools_web::SearchResults;
using tools_web::SearchRow;

// The API's own ceiling on `count` (api-reference/web/search/get: 1-20).
constexpr int kApiMaxCount = 20;  // NOLINT(readability-magic-numbers): Brave's documented limit

// Brave's error codes for a status that alone is ambiguous
// (api-reference/web/search/get, "Responses").
constexpr std::string_view kTokenInvalid = "SUBSCRIPTION_TOKEN_INVALID";  // 422: the key
constexpr std::string_view kNoPlan = "SUBSCRIPTION_NOT_FOUND";            // 404: no plan
constexpr std::string_view kQuotaLimited = "QUOTA_LIMITED";               // 429: the plan's quota
constexpr int kHttpPaymentRequired = 402;        // NOLINT(readability-magic-numbers): RFC 9110
constexpr int kHttpNotFound = 404;               // NOLINT(readability-magic-numbers): RFC 9110
constexpr int kHttpUnprocessableContent = 422;   // NOLINT(readability-magic-numbers): RFC 9110

// NOLINTBEGIN(readability-magic-numbers): units of time
constexpr std::uint64_t kSecondsPerMinute = 60;
constexpr std::uint64_t kSecondsPerHour = 60 * kSecondsPerMinute;
constexpr std::uint64_t kSecondsPerDay = 24 * kSecondsPerHour;
// NOLINTEND(readability-magic-numbers)

std::string SafeString(const nlohmann::json& row, const char* key) {
    const auto it = row.find(key);
    if (it == row.end() || !it->is_string()) return "";
    return it->get<std::string>();
}

// A value from the response that may be named in an error message: a short
// code made of [A-Za-z0-9_.-], else "". Anything else is the API's prose,
// and the body is never echoed (search_backend.hpp).
std::string Token(std::string_view text) {
    if (text.empty() || text.size() > kMaxTokenBytes) return "";
    // ASCII by hand: std::isalnum follows the locale, under which a byte
    // >= 0x80 may count as a letter.
    const bool plain = std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               c == '_' || c == '-' || c == '.';
    });
    return plain ? std::string(text) : "";
}

// X-RateLimit-Reset (the rate-limit docs page): seconds until each window
// resets, comma-separated -- the per-second window, the monthly quota, and
// with an organization limit its per-second window. nullopt for anything
// else: a malformed header is ignored, never quoted.
struct Resets {
    std::uint64_t per_second = 0;
    std::uint64_t monthly = 0;
    bool has_monthly = false;
};

std::optional<Resets> ParseResets(std::string_view header) {
    if (header.empty() || header.size() > kMaxRateLimitHeaderBytes) return std::nullopt;
    std::vector<std::uint64_t> values;
    while (true) {
        const auto comma = header.find(',');
        std::string_view item = header.substr(0, comma);
        while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
        while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
        std::uint64_t value = 0;
        const auto [end, error] = std::from_chars(item.data(), item.data() + item.size(), value);
        if (item.empty() || error != std::errc() || end != item.data() + item.size()) {
            return std::nullopt;
        }
        values.push_back(value);
        if (comma == std::string_view::npos) break;
        header.remove_prefix(comma + 1);
    }
    Resets resets;
    resets.per_second = values[0];
    if (values.size() > 1) {
        resets.monthly = values[1];
        resets.has_monthly = true;
    }
    // The organization's per-second window: a request waits for the later.
    if (values.size() > 2) resets.per_second = std::max(resets.per_second, values[2]);
    return resets;
}

// "1s", "~5 min", "~3 h", "~16 days": how long, not when to the second.
std::string Duration(std::uint64_t seconds) {
    if (seconds < kSecondsPerMinute) return std::to_string(seconds) + "s";
    if (seconds < kSecondsPerHour) return "~" + std::to_string(seconds / kSecondsPerMinute) + " min";
    if (seconds < kSecondsPerDay) return "~" + std::to_string(seconds / kSecondsPerHour) + " h";
    return "~" + std::to_string(seconds / kSecondsPerDay) + " days";
}

// Brave marks the query's words in a description with <strong>; the model
// reads text.
// One pass, copying the spans between tags: an erase per tag moved the rest
// of the text each time, quadratic in the tag count.
std::string Unmarked(const std::string& text) {
    static constexpr std::string_view kOpen = "<strong>";
    static constexpr std::string_view kClose = "</strong>";
    std::string out;
    out.reserve(text.size());
    std::size_t from = 0;
    for (auto at = text.find('<'); at != std::string::npos; at = text.find('<', at)) {
        const std::string_view rest = std::string_view(text).substr(at);
        const std::size_t tag = rest.starts_with(kOpen)    ? kOpen.size()
                                : rest.starts_with(kClose) ? kClose.size()
                                                           : 0;
        if (tag == 0) {
            ++at;
            continue;
        }
        out.append(text, from, at - from);
        at += tag;
        from = at;
    }
    out.append(text, from);
    return out;
}

std::string PercentEncode(std::string_view text) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (const unsigned char c : text) {
        // ASCII by hand: std::isalnum follows the locale, under which a byte
        // >= 0x80 may count as a letter and go out unencoded.
        const bool unreserved = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                                (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.' ||
                                c == '~';
        if (unreserved) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            // NOLINTNEXTLINE(readability-magic-numbers): a byte's two nibbles
            out += kHex[c >> 4];
            out += kHex[c & 0x0F];  // NOLINT(readability-magic-numbers)
        }
    }
    return out;
}

class BraveBackend final : public tools_web::SearchBackend {
public:
    void ValidateOptions(config::Reader& options) const override { options.Finish(); }

    tools_web::SearchRequest BuildRequest(const tools_web::SearchQuery& query,
                                          const tools_web::SearchEndpoint& endpoint) const override {
        if (endpoint.key.empty()) {
            throw std::runtime_error(
                "search.api_key: Brave needs a key (sent as X-Subscription-Token)");
        }
        // A header value cannot carry one; refused here, naming the setting,
        // not by the HTTP client against the URL.
        if (!HeaderSafeKey(endpoint.key)) {
            throw std::runtime_error(
                "search.api_key: the key holds whitespace or a control character");
        }
        tools_web::SearchRequest request;
        request.url = endpoint.url;
        request.url += endpoint.url.find('?') == std::string::npos ? '?' : '&';
        request.url += "q=" + PercentEncode(query.query) + "&count=" +
                       std::to_string(std::min(query.max_results, kApiMaxCount));
        request.headers.push_back({"Accept", "application/json"});
        request.headers.push_back({"X-Subscription-Token", endpoint.key});
        return request;
    }

    SearchOutcome ParseResponse(int status, const std::vector<net::HttpHeader>& headers,
                                std::string_view body) const override {
        // Depth first: the body is remote-authored, and the parser recurses
        // once per level. Too deep reads as not JSON.
        const auto parsed = llm::JsonDepthWithinLimit(body)
                                ? nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false)
                                : nlohmann::json(nlohmann::json::value_t::discarded);
        if (!common::IsSuccessStatus(status)) return Failed(status, parsed, headers);
        const std::string http = "HTTP " + std::to_string(status);
        if (parsed.is_discarded() || !parsed.is_object()) {
            return SearchError{SearchErrorKind::kShape, http + " response was not a JSON object"};
        }
        // An ErrorResponse under a success status (a gateway that failed
        // after committing to it) is not "nothing matched".
        if (const auto error = parsed.find("error"); error != parsed.end() && error->is_object()) {
            return Failed(status, parsed, headers);
        }
        SearchResults results;
        // No web section: nothing matched (the API leaves out what it has
        // nothing for).
        const auto web = parsed.find("web");
        if (web == parsed.end()) return results;
        if (!web->is_object() || !web->contains("results") || !web->at("results").is_array()) {
            return SearchError{SearchErrorKind::kShape,
                               http + " response has no \"web.results\" array -- expected "
                               "{\"web\": {\"results\": [{\"title\",\"url\",\"description\"}, ...]}}"};
        }
        for (const auto& row : web->at("results")) {
            if (!row.is_object()) continue;
            results.rows.push_back(SearchRow{Unmarked(SafeString(row, "title")),
                                             SafeString(row, "url"),
                                             Unmarked(SafeString(row, "description"))});
        }
        return results;
    }

private:
    static SearchError Failed(int status, const nlohmann::json& parsed,
                              const std::vector<net::HttpHeader>& headers) {
        std::string code;
        // error.id: "a unique identifier for this particular occurrence of the
        // problem" (api-reference/web/search/get) -- Brave's request id. The
        // reference documents no request-id response header.
        std::string id;
        if (parsed.is_object()) {
            const auto error = parsed.find("error");
            if (error != parsed.end() && error->is_object()) {
                code = Token(SafeString(*error, "code"));
                id = Token(SafeString(*error, "id"));
            }
        }
        // Brave's codes (api-reference/web/search/get; the rate-limit docs
        // page): 402 CREDIT_EXHAUSTED and USAGE_LIMIT_EXCEEDED are both money,
        // and a 429 is the per-second limit unless it is the monthly quota. A
        // success status naming an error is no answer this backend reads.
        SearchErrorKind kind = common::IsSuccessStatus(status) ? SearchErrorKind::kShape
                                                               : SearchErrorKind::kBadRequest;
        const bool quota = status == common::kHttpTooManyRequests && code == kQuotaLimited;
        if (status == common::kHttpUnauthorized || status == common::kHttpForbidden ||
            (status == kHttpUnprocessableContent && code == kTokenInvalid)) {
            kind = SearchErrorKind::kAuth;
        } else if (status == kHttpPaymentRequired || (status == kHttpNotFound && code == kNoPlan) ||
                   quota) {
            kind = SearchErrorKind::kBilling;
        } else if (status == common::kHttpTooManyRequests) {
            kind = SearchErrorKind::kRate;
        } else if (common::IsServerErrorStatus(status)) {
            kind = SearchErrorKind::kServer;
        }
        std::string message = "HTTP " + std::to_string(status);
        if (!code.empty()) message += " " + code;
        if (const auto retry = net::FindHeaderCI(headers, "Retry-After")) {
            if (const auto value = Token(*retry); !value.empty()) message += ", Retry-After: " + value;
        }
        if (status == common::kHttpTooManyRequests) {
            const auto header = net::FindHeaderCI(headers, "X-RateLimit-Reset");
            if (const auto resets = header ? ParseResets(*header) : std::nullopt) {
                if (quota && resets->has_monthly) {
                    message += ", monthly quota resets in " + Duration(resets->monthly);
                } else if (!quota) {
                    message += ", per-second limit resets in " + Duration(resets->per_second);
                }
            }
        }
        if (!id.empty()) message += ", error.id: " + id;
        return {kind, message};
    }
};

}  // namespace

std::unique_ptr<tools_web::SearchBackend> MakeBraveBackend() {
    return std::make_unique<BraveBackend>();
}

}  // namespace minimal::search_brave
