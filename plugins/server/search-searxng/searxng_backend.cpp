#include "searxng_backend.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/http_status.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/llm/json_depth.hpp"
#include "policy.hpp"

namespace minimal::search_searxng {
namespace {

using tools_web::SearchError;
using tools_web::SearchErrorKind;
using tools_web::SearchOutcome;
using tools_web::SearchResults;
using tools_web::SearchRow;

constexpr int kHttpPaymentRequired = 402;  // NOLINT(readability-magic-numbers): RFC 9110
constexpr unsigned char kAsciiDelete = 0x7F;  // NOLINT(readability-magic-numbers): ASCII DEL

// A field of one result row as a string, or `fallback` when it is absent or
// of another type: one malformed row (a null "snippet") must not fail the
// whole search, taking every good result down with it.
std::string SafeString(const nlohmann::json& row, const char* key, std::string fallback) {
    const auto it = row.find(key);
    if (it == row.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

// SearXNG's `unresponsive_engines`: [[engine, reason], ...] for every engine
// that did not answer (timeout, CAPTCHA, suspended). Without it an all-engines
// failure reads as a bare "no results", and the model concludes nothing exists
// instead of that the backend could not look. Returns "" when the field is
// absent or lists nothing usable. Malformed entries are skipped, the same
// tolerance as a malformed result row.
std::string DegradedEngines(const nlohmann::json& body) {
    const auto it = body.find("unresponsive_engines");
    if (it == body.end() || !it->is_array()) return "";
    std::vector<std::string> listed;
    std::size_t total = 0;
    for (const auto& entry : *it) {
        if (!entry.is_array() || entry.size() != 2 || !entry[0].is_string() ||
            !entry[1].is_string()) {
            continue;
        }
        const auto engine = entry[0].get<std::string>();
        if (engine.empty()) continue;
        ++total;
        if (listed.size() >= kDegradedMaxEngines) continue;
        std::string item = common::TruncateUtf8Bytes(engine, kDegradedMaxFieldBytes);
        const auto reason = entry[1].get<std::string>();
        if (!reason.empty()) {
            item += " (" + common::TruncateUtf8Bytes(reason, kDegradedMaxFieldBytes) + ")";
        }
        listed.push_back(std::move(item));
    }
    std::string out;
    for (const auto& item : listed) {
        if (!out.empty()) out += ", ";
        out += item;
    }
    if (total > listed.size()) out += ", +" + std::to_string(total - listed.size()) + " more";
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

// RFC 4648 with padding, the encoding Basic auth's credentials take.
std::string Base64(std::string_view in) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    // NOLINTBEGIN(readability-magic-numbers): 3 bytes -> 4 sextets
    for (; i + 2 < in.size(); i += 3) {
        const auto n = (static_cast<unsigned>(static_cast<unsigned char>(in[i])) << 16) |
                       (static_cast<unsigned>(static_cast<unsigned char>(in[i + 1])) << 8) |
                       static_cast<unsigned>(static_cast<unsigned char>(in[i + 2]));
        out += kAlphabet[(n >> 18) & 0x3F];
        out += kAlphabet[(n >> 12) & 0x3F];
        out += kAlphabet[(n >> 6) & 0x3F];
        out += kAlphabet[n & 0x3F];
    }
    if (const std::size_t rest = in.size() - i; rest > 0) {
        auto n = static_cast<unsigned>(static_cast<unsigned char>(in[i])) << 16;
        if (rest == 2) n |= static_cast<unsigned>(static_cast<unsigned char>(in[i + 1])) << 8;
        out += kAlphabet[(n >> 18) & 0x3F];
        out += kAlphabet[(n >> 12) & 0x3F];
        out += rest == 2 ? kAlphabet[(n >> 6) & 0x3F] : '=';
        out += '=';
    }
    // NOLINTEND(readability-magic-numbers)
    return out;
}

bool IsBasic(const nlohmann::json& options) { return options.value("auth", "") == "basic"; }

class SearxngBackend final : public tools_web::SearchBackend {
public:
    void ValidateOptions(config::Reader& options) const override {
        (void)options.Enum("auth", "bearer", {"bearer", "basic"});
        options.Finish();
    }

    tools_web::SearchRequest BuildRequest(const tools_web::SearchQuery& query,
                                          const tools_web::SearchEndpoint& endpoint) const override {
        tools_web::SearchRequest request;
        request.url = endpoint.url;
        request.url += endpoint.url.find('?') == std::string::npos ? '?' : '&';
        request.url += "q=" + PercentEncode(query.query) + "&count=" +
                       std::to_string(query.max_results);
        // The JSON answer, asked for: a proxy or a JSON-shaped API in front
        // that negotiates on Accept would otherwise answer HTML.
        request.headers.push_back({"Accept", "application/json"});
        if (IsBasic(endpoint.options)) {
            // Basic with no key would send no header at all: the setting
            // saying one thing and the requests another.
            if (endpoint.key.empty()) {
                throw std::runtime_error(
                    "search.options.auth: basic needs search.api_key (a user:password reference)");
            }
            // Checked per request, not at load: the secret is read per use,
            // and its value must never appear in the message. An empty user
            // or password is a half-written reference, refused here rather
            // than as a proxy's 401.
            const auto colon = endpoint.key.find(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 == endpoint.key.size()) {
                throw std::runtime_error(
                    "search.api_key: basic auth needs the key as user:password, both non-empty");
            }
            request.headers.push_back({"Authorization", "Basic " + Base64(endpoint.key)});
        } else if (!endpoint.key.empty()) {
            // A header value cannot carry one; refused here, naming the
            // setting, not by the HTTP client against the URL. (Basic's
            // user:password is base64: any byte goes.)
            if (std::any_of(endpoint.key.begin(), endpoint.key.end(), [](unsigned char c) {
                    return c <= ' ' || c == kAsciiDelete;
                })) {
                throw std::runtime_error(
                    "search.api_key: the key holds whitespace or a control character");
            }
            request.headers.push_back({"Authorization", "Bearer " + endpoint.key});
        }
        return request;
    }

    SearchOutcome ParseResponse(int status, const std::vector<net::HttpHeader>& /*headers*/,
                                std::string_view body) const override {
        if (!common::IsSuccessStatus(status)) return Failed(status);
        // The status leads: a 200 HTML page and a 204 are different faults.
        const std::string http = "HTTP " + std::to_string(status);
        // Depth first: the body is remote-authored, and the parser recurses
        // once per level.
        if (!llm::JsonDepthWithinLimit(body)) {
            return SearchError{SearchErrorKind::kShape,
                               http + " response was not JSON (nested too deeply)"};
        }
        nlohmann::json parsed;
        try {
            parsed = nlohmann::json::parse(body);
        } catch (const nlohmann::json::parse_error& error) {
            // Not error.what(): it quotes the bytes it choked on.
            return SearchError{SearchErrorKind::kShape, http + " response was not JSON (at byte " +
                                                            std::to_string(error.byte) + ")"};
        } catch (const nlohmann::json::exception&) {
            return SearchError{SearchErrorKind::kShape, http + " response was not JSON"};
        }
        if (!parsed.is_object() || !parsed.contains("results") || !parsed.at("results").is_array()) {
            return SearchError{SearchErrorKind::kShape,
                               http + " response has no \"results\" array -- expected "
                                      "{\"results\": [{\"title\",\"url\",\"snippet\"}, ...]}"};
        }
        SearchResults results;
        for (const auto& row : parsed.at("results")) {
            if (!row.is_object()) continue;
            // SearXNG names the snippet "content"; "snippet" wins when both
            // are present.
            results.rows.push_back(SearchRow{
                SafeString(row, "title", ""), SafeString(row, "url", ""),
                SafeString(row, "snippet", SafeString(row, "content", ""))});
        }
        results.degraded = DegradedEngines(parsed);
        return results;
    }

private:
    // SearXNG itself answers few errors; the rest is a reverse proxy's, and
    // there a 401/403 is the key and a 402 the account.
    static SearchError Failed(int status) {
        const std::string http = "HTTP " + std::to_string(status);
        if (status == common::kHttpUnauthorized) return {SearchErrorKind::kAuth, http};
        // SearXNG's own 403 is its JSON format being off -- every query
        // fails until settings.yml allows it -- so the hint says both. A
        // hint, not the message: SearXNG's config is the operator's.
        if (status == common::kHttpForbidden) {
            return {SearchErrorKind::kAuth, http,
                    "a proxy refusing the key, or SearXNG itself while search.formats in its "
                    "settings.yml lacks json"};
        }
        if (status == kHttpPaymentRequired) return {SearchErrorKind::kBilling, http};
        if (status == common::kHttpTooManyRequests) return {SearchErrorKind::kRate, http};
        if (common::IsServerErrorStatus(status)) return {SearchErrorKind::kServer, http};
        return {SearchErrorKind::kBadRequest, http};
    }
};

}  // namespace

std::unique_ptr<tools_web::SearchBackend> MakeSearxngBackend() {
    return std::make_unique<SearxngBackend>();
}

}  // namespace minimal::search_searxng
