#include "ateve_backend.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/http_status.hpp"
#include "minimal/llm/json_depth.hpp"
#include "policy.hpp"

namespace minimal::search_ateve {
namespace {

using tools_web::SearchError;
using tools_web::SearchErrorKind;
using tools_web::SearchOutcome;
using tools_web::SearchResults;
using tools_web::SearchRow;

// The API's ceiling on max_results (api-reference/search.md: 1-100).
constexpr int kApiMaxResults = 100;  // NOLINT(readability-magic-numbers): Ateve's documented limit

// insufficient_credit (api-reference/search.md, "Errors").
constexpr int kHttpPaymentRequired = 402;  // NOLINT(readability-magic-numbers): RFC 9110
constexpr unsigned char kAsciiDelete = 0x7F;  // NOLINT(readability-magic-numbers): ASCII DEL

std::string SafeString(const nlohmann::json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return "";
    return it->get<std::string>();
}

// A value from the response that may be named in an error message: a short
// code made of [A-Za-z0-9_.-], else "". Anything else is the API's prose,
// and the body is never echoed (search_backend.hpp, issue #69).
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

std::string HeaderToken(const std::vector<net::HttpHeader>& headers, std::string_view name) {
    const auto value = net::FindHeaderCI(headers, name);
    return value ? Token(*value) : "";
}

// Which kind each documented status is (api-reference/search.md, "Errors").
SearchErrorKind KindOf(int status) {
    if (status == common::kHttpUnauthorized) return SearchErrorKind::kAuth;  // invalid_api_key
    // 402 insufficient_credit; 403 payment_required (a suspended team, a
    // payment review, and legacy credit failures).
    if (status == kHttpPaymentRequired || status == common::kHttpForbidden) {
        return SearchErrorKind::kBilling;
    }
    if (status == common::kHttpTooManyRequests) return SearchErrorKind::kRate;
    // 500 server_error, 502 service_unavailable, 504 timeout.
    if (common::IsServerErrorStatus(status)) return SearchErrorKind::kServer;
    // 400 and 415 invalid_parameter; 404, 405 and 409 are this request's too.
    if (status >= common::kHttpBadRequest && status < common::kHttpInternalServerError) {
        return SearchErrorKind::kBadRequest;
    }
    // A 1xx/3xx the client did not follow, or a status past 5xx: not an
    // answer this backend reads.
    return SearchErrorKind::kShape;
}

// A 2xx naming an error has no status to go by: its documented error.code
// says the kind, and an unknown one is not an answer this backend reads.
SearchErrorKind KindOfCode(std::string_view code) {
    if (code == "invalid_api_key") return SearchErrorKind::kAuth;
    if (code == "insufficient_credit" || code == "payment_required") return SearchErrorKind::kBilling;
    if (code == "rate_limit_exceeded") return SearchErrorKind::kRate;
    if (code == "invalid_parameter" || code == "not_found" || code == "method_not_allowed" ||
        code == "idempotency_in_progress") {
        return SearchErrorKind::kBadRequest;
    }
    if (code == "server_error" || code == "service_unavailable" || code == "timeout") {
        return SearchErrorKind::kServer;
    }
    return SearchErrorKind::kShape;
}

class AteveBackend final : public tools_web::SearchBackend {
public:
    void ValidateOptions(config::Reader& options) const override { options.Finish(); }

    tools_web::SearchRequest BuildRequest(const tools_web::SearchQuery& query,
                                          const tools_web::SearchEndpoint& endpoint) const override {
        if (endpoint.key.empty()) {
            throw std::runtime_error(
                "search.api_key: Ateve needs a key (sent as Authorization: Bearer)");
        }
        // A header value cannot carry one; refused here, naming the setting,
        // not by the HTTP client against the URL.
        if (std::any_of(endpoint.key.begin(), endpoint.key.end(), [](unsigned char c) {
                return c <= ' ' || c == kAsciiDelete;
            })) {
            throw std::runtime_error(
                "search.api_key: the key holds whitespace or a control character");
        }
        tools_web::SearchRequest request;
        request.method = tools_web::SearchMethod::kPost;
        request.url = endpoint.url;
        request.headers.push_back({"Authorization", "Bearer " + endpoint.key});
        request.headers.push_back({"Content-Type", "application/json"});
        request.headers.push_back({"Accept", "application/json"});
        request.headers.push_back({"User-Agent", "ateve-minimal/" MINIMAL_VERSION});
        request.body = nlohmann::json{{"query", query.query},
                                      {"max_results", std::min(query.max_results, kApiMaxResults)}}
                           .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        return request;
    }

    SearchOutcome ParseResponse(int status, const std::vector<net::HttpHeader>& headers,
                                std::string_view body) const override {
        // Depth first: the body is remote-authored, and the parser recurses
        // once per level. Too deep reads as not JSON.
        const auto parsed = llm::JsonDepthWithinLimit(body)
                                ? nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false)
                                : nlohmann::json(nlohmann::json::value_t::discarded);
        const std::string request_id = HeaderToken(headers, "X-Request-Id");
        const auto with_id = [&](std::string message) {
            if (!request_id.empty()) message += ", X-Request-Id: " + request_id;
            return message;
        };
        // An `error` object is an error whatever the status: a 2xx carrying
        // one (a gateway that failed after committing to the status) is not
        // a result set, with or without `results` beside it.
        const nlohmann::json* error = nullptr;
        if (parsed.is_object()) {
            const auto it = parsed.find("error");
            if (it != parsed.end() && it->is_object()) error = &*it;
        }
        if (!common::IsSuccessStatus(status) || error != nullptr) {
            std::string message = "HTTP " + std::to_string(status);
            const std::string code = error != nullptr ? Token(SafeString(*error, "code")) : "";
            if (error != nullptr) {
                if (!code.empty()) message += " " + code;
                if (const auto param = Token(SafeString(*error, "param")); !param.empty()) {
                    message += " (param " + param + ")";
                }
            }
            if (status == common::kHttpTooManyRequests) {
                if (const auto retry = HeaderToken(headers, "Retry-After"); !retry.empty()) {
                    message += ", Retry-After: " + retry;
                }
                if (const auto scope = HeaderToken(headers, "X-Ateve-Limit-Scope"); !scope.empty()) {
                    message += ", X-Ateve-Limit-Scope: " + scope;
                }
            }
            const SearchErrorKind kind =
                common::IsSuccessStatus(status) ? KindOfCode(code) : KindOf(status);
            return SearchError{kind, with_id(std::move(message))};
        }
        if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("results") ||
            !parsed.at("results").is_array()) {
            return SearchError{SearchErrorKind::kShape,
                               with_id("HTTP " + std::to_string(status) +
                                       " without a \"results\" array -- expected {\"results\": "
                                       "[{\"title\",\"url\",\"snippet\"}, ...]}")};
        }
        SearchResults results;
        for (const auto& row : parsed.at("results")) {
            if (!row.is_object()) continue;
            results.rows.push_back(
                SearchRow{SafeString(row, "title"), SafeString(row, "url"), SafeString(row, "snippet")});
        }
        return results;
    }
};

}  // namespace

std::unique_ptr<tools_web::SearchBackend> MakeAteveBackend() {
    return std::make_unique<AteveBackend>();
}

}  // namespace minimal::search_ateve
