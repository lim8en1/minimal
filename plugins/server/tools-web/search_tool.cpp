#include "search_tool.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <limits>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

#include "policy.hpp"
#include "url_policy.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/common/utf8.hpp"

namespace minimal::tools_web {
namespace {

using tools::ToolCategory;
using tools::ToolContext;
using tools::ToolResult;
using tools::ToolSpec;

ToolResult Error(std::string message) { return ToolResult{true, std::move(message)}; }

// Like nlohmann's own `j.value(key, fallback)`, but never throws:
// `.value()` raises type_error.302 when the field is present with the WRONG
// type (a null "snippet" instead of a string), which -- since these fields
// come from a whole ARRAY of rows processed in one loop -- used to fail the
// entire search over one malformed row, taking every good result down with
// it, exactly the failure mode the surrounding comment already guards
// against for a non-object row.
std::string SafeString(const nlohmann::json& j, const char* key, std::string fallback) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

// SearXNG's `unresponsive_engines`: [[engine, reason], ...] for every engine
// that did not answer (timeout, CAPTCHA, suspended). Without it an all-engines
// failure reads as a bare "no results", and the model concludes nothing exists
// instead of that the backend could not look. Returns "" when the field is
// absent or lists nothing usable -- other backends never send it. Malformed
// entries are skipped, the same tolerance as a malformed result row.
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
        if (listed.size() >= kSearchDegradedMaxEngines) continue;
        std::string item = common::TruncateUtf8Bytes(engine, kSearchDegradedMaxFieldBytes);
        const auto reason = entry[1].get<std::string>();
        if (!reason.empty()) {
            item += " (" + common::TruncateUtf8Bytes(reason, kSearchDegradedMaxFieldBytes) + ")";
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
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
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

class WebSearchTool : public tools::Tool {
public:
    WebSearchTool(std::shared_ptr<const common::LiveValue<WebSettings>> live, net::HttpClient http)
        : live_(std::move(live)), http_(std::move(http)) {
        spec_.name = "web_search";
        // ReadOnly: it runs nothing locally. The network dimension
        // (network_access_required) is its gate -- as Execute it also
        // needed `execute: allow`, which allows bash, to run unprompted.
        spec_.category = ToolCategory::ReadOnly;
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            "Search the web; returns numbered results (title, URL, snippet). If a couple of "
            "reworded queries find nothing relevant, say so rather than citing weak results.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
              {{"query", {{"type", "string"}, {"description", "The search query"}}},
               {"max_results",
                {{"type", "integer"},
                 // No configured numbers: the definition must not change
                 // with the config. A capped request says so in the result.
                 {"description",
                  "How many results to return; a default applies when omitted, and a larger "
                  "request is capped (the result says so)."}}}}},
            {"required", nlohmann::json::array({"query"})}};
    }

    const ToolSpec& spec() const override { return spec_; }
    bool network_access_required() const override { return true; }
    std::vector<std::string> config_aliases() const override { return {"websearch"}; }
    bool accepts_pattern_rules() const override { return false; }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        const auto settings = live_->Get();
        // The plugin registers this tool only with a backend (search.api_url
        // is restart-only), so this is a guard, not a path the model should
        // meet -- and if it does, the operator's config is none of its business.
        if (settings->search_api_url.empty()) {
            return Error(
                "web_search is not available in this setup; use web_fetch on a known URL or "
                "tell the user.");
        }
        if (!input.contains("query") || !input.at("query").is_string()) {
            return Error("web_search: 'query' is required");
        }
        const std::string query = input.at("query").get<std::string>();

        int max_results = settings->search_default_max_results;
        if (input.contains("max_results") && !input.at("max_results").is_number_integer()) {
            // Rejected, not silently defaulted: a model that passed a string
            // ("5") would otherwise get the default count believing its
            // request had taken effect. Same posture as web_fetch's
            // max_bytes type check.
            return Error("web_search: 'max_results' must be an integer");
        }
        if (input.contains("max_results")) {
            // Same narrowing discipline as web_fetch's max_bytes: get<int>()
            // after only an is_number_integer check silently truncated (or
            // wrapped) a value outside int range before the clamp could run.
            const auto raw = input.at("max_results").get<std::int64_t>();
            if (raw < 1 || raw > std::numeric_limits<int>::max()) {
                return Error("web_search: 'max_results' is out of range");
            }
            max_results = static_cast<int>(raw);
        }
        const int requested = max_results;
        max_results = std::clamp(max_results, 1, settings->search_max_results);
        const std::string capped_note =
            requested > max_results ? "[asked for " + std::to_string(requested) +
                                          " results; capped at " + std::to_string(max_results) +
                                          "]\n"
                                    : "";

        if (ctx.is_cancelled && ctx.is_cancelled()) return Error("web_search: cancelled");

        const UrlCheck check = CheckUrl(settings->search_api_url, /*allow_private_hosts=*/true);
        // allow_private_hosts=true here: the search BACKEND is an operator's
        // own configured endpoint (often a local SearXNG instance), not a
        // URL the model chose -- unlike web_fetch, there is nothing to guard
        // the operator's own choice against. The scheme check still applies.
        if (!check.ok) return Error("web_search: refused (" + check.reason + ")");

        std::string url = settings->search_api_url;
        url += (url.find('?') == std::string::npos) ? '?' : '&';
        url += "q=" + PercentEncode(query) + "&count=" + std::to_string(max_results);

        net::HttpRequest request;
        request.url = url;
        request.request_timeout = std::chrono::milliseconds(settings->search_timeout_ms);
        if (settings->search_api_key.configured()) {
            try {
                request.headers.push_back(
                    {"Authorization", "Bearer " + settings->search_api_key.Get().value});
            } catch (const std::exception& error) {
                return Error(std::string("web_search: api key: ") + error.what());
            }
        }

        net::HttpResponse response;
        try {
            response = http_.Get(request);
        } catch (const net::HttpError& error) {
            return Error(std::string("web_search: ") + error.what());
        }
        if (!common::IsSuccessStatus(response.status)) {
            return Error("web_search: backend returned HTTP " + std::to_string(response.status));
        }

        nlohmann::json body;
        try {
            body = nlohmann::json::parse(response.body);
        } catch (const nlohmann::json::exception& error) {
            return Error(std::string("web_search: backend response was not JSON: ") + error.what());
        }
        if (!body.contains("results") || !body.at("results").is_array()) {
            return Error(
                "web_search: backend response has no \"results\" array -- expected "
                "{\"results\": [{\"title\",\"url\",\"snippet\"}, ...]}");
        }

        std::ostringstream out;
        int count = 0;
        for (const auto& result : body.at("results")) {
            if (count >= max_results) break;
            // Non-object elements are skipped, not fatal: the nlohmann
            // value() calls below would throw out of the tool and fail the
            // whole search over one malformed row, taking every good result
            // down with it.
            if (!result.is_object()) continue;
            const std::string title = SafeString(result, "title", "");
            const std::string result_url = SafeString(result, "url", "");
            // SearXNG names the snippet "content"; "snippet" wins when both are present.
            const std::string snippet = SafeString(result, "snippet", SafeString(result, "content", ""));
            if (result_url.empty()) continue;   // a result naming no URL is useless to the model
            out << (count + 1) << ". " << (title.empty() ? result_url : title) << "\n" << result_url;
            if (!snippet.empty()) out << "\n" << snippet;
            out << "\n\n";
            ++count;
        }
        const std::string degraded = DegradedEngines(body);
        if (count == 0) {
            if (degraded.empty()) return ToolResult{false, "no results"};
            return ToolResult{false, "no results -- search backend degraded: " + degraded +
                                         "; results may be missing, retry later"};
        }
        const std::string degraded_note =
            degraded.empty() ? "" : "[degraded: " + degraded + "]\n";
        return ToolResult{false, out.str() + capped_note + degraded_note};
    }

private:
    ToolSpec spec_;
    std::shared_ptr<const common::LiveValue<WebSettings>> live_;
    net::HttpClient http_;  // stateless -- see HttpClient's own contract
};

}  // namespace

std::unique_ptr<tools::Tool> MakeWebSearchTool(std::shared_ptr<const common::LiveValue<WebSettings>> live, net::HttpClient http) {
    return std::make_unique<WebSearchTool>(std::move(live), std::move(http));
}

std::unique_ptr<tools::Tool> MakeWebSearchTool(WebSettings settings, net::HttpClient http) {
    return MakeWebSearchTool(std::make_shared<common::LiveValue<WebSettings>>(std::move(settings)),
              std::move(http));
}

}  // namespace minimal::tools_web
