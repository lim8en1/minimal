#include "search_tool.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <mutex>
#include <sstream>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "policy.hpp"
#include "url_policy.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/utf8.hpp"

namespace minimal::tools_web {
namespace {

using tools::ToolContext;
using tools::ToolResult;
using tools::ToolSpec;

ToolResult Error(std::string message) { return ToolResult{true, std::move(message)}; }

constexpr unsigned char kAsciiDelete = 0x7F;  // NOLINT(readability-magic-numbers): ASCII DEL
constexpr std::string_view kCutMark = " …";

// A backend's own text -- an error message, the degraded note -- and a
// result's remote-authored fields, on one line and bounded before they reach
// the model: the backend is a plugin, and the result is the host's. A newline
// in a title would also start a forged result. The cut mark counts toward the
// bound.
std::string Bounded(std::string text, std::size_t max_bytes = kMaxBackendTextBytes) {
    for (char& c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < ' ' || byte == kAsciiDelete) c = ' ';
    }
    if (text.size() > max_bytes) {
        text = common::TruncateUtf8Bytes(text, max_bytes - kCutMark.size()) +
               std::string(kCutMark);
    }
    return text;
}

// What the model should make of a classified failure: whether retrying can
// help, and whether it is the user's to fix.
const char* Lead(SearchErrorKind kind) {
    switch (kind) {
        case SearchErrorKind::kAuth:
            return "the search API refused the key -- tell the user";
        case SearchErrorKind::kBilling:
            return "the search API account cannot pay for searches -- tell the user";
        case SearchErrorKind::kRate:
            return "the search API is rate limiting -- retry later";
        case SearchErrorKind::kBadRequest:
            return "the search API refused the request";
        case SearchErrorKind::kServer:
            return "the search API failed -- retry later";
        case SearchErrorKind::kShape:
            break;
    }
    return "the search API's answer was not understood";
}

// The setting an operator looks at for each kind: a refused key or an unpaid
// account is the key's; anything else is about the API the URL names.
const char* FieldOf(SearchErrorKind kind) {
    return kind == SearchErrorKind::kAuth || kind == SearchErrorKind::kBilling ? "search.api_key"
                                                                                : "search.api_url";
}

// What the model makes of a transport failure. Not the transport's own words:
// curl's name the API's host and port, which are the operator's setting.
const char* TransportLead(net::HttpErrorKind kind) {
    switch (kind) {
        case net::HttpErrorKind::Timeout:
            return "the search API did not answer in time -- retry later";
        case net::HttpErrorKind::TlsHandshakeFailed:
        case net::HttpErrorKind::TlsCertificateError:
            return "the search API's TLS connection failed -- tell the user";
        case net::HttpErrorKind::LocalFailure:
            return "the search API's answer could not be read";
        case net::HttpErrorKind::ConnectFailed:
        case net::HttpErrorKind::TransferFailed:
        case net::HttpErrorKind::Cancelled:
            break;
    }
    return "the search API could not be reached -- retry later, or tell the user if it keeps "
           "failing";
}

// A failure the search could not get past before sending anything: the
// operator's config, so the model only learns that search is unavailable.
SearchFailure Unavailable(std::string field, std::string message) {
    return SearchFailure{std::move(field), std::move(message), kSearchUnavailable};
}

class WebSearchTool : public tools::Tool {
public:
    WebSearchTool(std::shared_ptr<const common::LiveValue<WebSettings>> live, net::HttpClient http,
                  const plugins::ServiceRegistry* services)
        : live_(std::move(live)), http_(std::move(http)), services_(services) {
        spec_.name = "web_search";
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            "Search the web; returns numbered results (title, URL, snippet). A failed search "
            "returns an error; retry only when it says to. If a couple of reworded queries find "
            "nothing relevant, say so rather than citing weak results.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
              {{"query", {{"type", "string"}, {"description", "The search query"}}},
               {"max_results",
                {{"type", "integer"},
                 // No configured numbers: the definition must not change
                 // with the config. A capped request says so in the result.
                 {"description",
                  "How many results to return. Omitted: a default. 0 or negative: an error. "
                  "Over the configured ceiling: capped, and the result says so."}}}}},
            {"required", nlohmann::json::array({"query"})}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const ToolSpec& spec() const override { return spec_; }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        const auto settings = live_->Get();
        // The plugin registers this tool only with a search.api_url (a
        // restart-only field), so this is a guard, not a path the model should
        // meet -- and if it does, the operator's config is none of its business.
        if (settings->search_api_url.empty()) {
            return Error("web_search: " + ctx.ResolveToolReferences(kSearchUnavailable));
        }
        if (!input.contains("query") || !input.at("query").is_string()) {
            return Error("web_search: 'query' is required");
        }
        const std::string query = input.at("query").get<std::string>();
        // The backends are promised a non-empty query (search_backend.hpp):
        // a blank one would go out as `q=` and be billed for nothing.
        if (std::all_of(query.begin(), query.end(), [](char c) { return common::IsAsciiSpace(c); })) {
            return Error("web_search: 'query' is empty");
        }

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

        const auto cancelled = [&ctx] { return ctx.is_cancelled && ctx.is_cancelled(); };
        if (cancelled()) return Error("web_search: cancelled");

        // A missing backend is a plugin left disabled or never installed:
        // the operator's to fix. Which ones are loaded is theirs to read.
        std::string problem;
        const SearchBackend* backend = FindSearchBackend(services_, settings->search_backend, problem);
        if (backend == nullptr) return Fail(ctx, Unavailable("search.backend", problem));

        const auto outcome =
            RunSearch(*backend, *settings, SearchQuery{query, max_results},
                      std::chrono::milliseconds(settings->search_timeout_ms), cancelled, http_);
        if (const auto* failure = std::get_if<SearchFailure>(&outcome)) {
            if (cancelled()) return Error("web_search: cancelled");
            return Fail(ctx, *failure);
        }
        const auto& results = std::get<SearchResults>(outcome);

        std::ostringstream out;
        int count = 0;
        for (const auto& row : results.rows) {
            if (count >= max_results) break;
            // A result naming no URL, or one no link is that long, is useless
            // to the model.
            if (row.url.empty() || row.url.size() > kMaxSearchUrlBytes) continue;
            const std::string url = Bounded(row.url, kMaxSearchUrlBytes);
            out << (count + 1) << ". "
                << (row.title.empty() ? url : Bounded(row.title, kMaxSearchRowTextBytes)) << "\n"
                << url;
            if (!row.snippet.empty()) out << "\n" << Bounded(row.snippet, kMaxSearchRowTextBytes);
            out << "\n\n";
            ++count;
        }
        const std::string& degraded = results.degraded;
        if (count == 0) {
            // A bare "no results" tells the model nothing exists; a degraded
            // backend could not look. The capped note too: the description
            // promises it, and the model should not retry the same oversized
            // count as a remedy.
            std::string none = degraded.empty()
                                   ? "no results"
                                   : "no results -- search backend degraded: " + degraded +
                                         "; results may be missing, retry later";
            if (!capped_note.empty()) none += "\n" + capped_note;
            return ToolResult{false, std::move(none)};
        }
        const std::string degraded_note =
            degraded.empty() ? "" : "[degraded: " + degraded + "]\n";
        return ToolResult{false, out.str() + capped_note + degraded_note};
    }

private:
    // The model gets the failure's own text; the operator gets the detail
    // in the server log -- once per distinct failure, not per call: a
    // config problem fails every search the same way until it is fixed.
    ToolResult Fail(const ToolContext& ctx, const SearchFailure& failure) {
        const std::string detail =
            (failure.field.empty() ? std::string("search") : failure.field) + ": " + failure.message;
        {
            std::lock_guard<std::mutex> lock(logged_mu_);
            if (detail != last_logged_) {
                last_logged_ = detail;
                ctx.logger.warn("tools-web: web_search failed: {}", detail);
            }
        }
        return Error("web_search: " + ctx.ResolveToolReferences(failure.model));
    }

    ToolSpec spec_;
    std::shared_ptr<const common::LiveValue<WebSettings>> live_;
    net::HttpClient http_;  // stateless -- see HttpClient's own contract
    const plugins::ServiceRegistry* services_;
    std::mutex logged_mu_;     // execute runs on several sessions' threads
    std::string last_logged_;  // the last failure logged, to log each once
};

}  // namespace

const SearchBackend* FindSearchBackend(const plugins::ServiceRegistry* services,
                                       const std::string& name, std::string& problem) {
    const std::string prefix(kSearchBackendServicePrefix);
    if (services != nullptr) {
        if (void* found = services->Find(prefix + name)) return static_cast<const SearchBackend*>(found);
    }
    std::string available;
    if (services != nullptr) {
        for (const auto& service : services->NamesWithPrefix(prefix)) {
            if (!available.empty()) available += ", ";
            available += service.substr(prefix.size());
        }
    }
    problem = "search backend '" + name + "' is not provided by any loaded plugin (available: " +
              (available.empty() ? "none" : available) + "; a backend is the search-<name> plugin)";
    return nullptr;
}

std::variant<SearchRequest, SearchFailure> PrepareSearch(const SearchBackend& backend,
                                                         const WebSettings& settings,
                                                         const SearchQuery& query) {
    try {
        config::Reader options(settings.search_options,
                               common::PluginConfigLabel(common::kPluginConfigDirName, "tools-web"),
                               "search.options");
        backend.ValidateOptions(options);
    } catch (const std::exception& error) {
        return Unavailable("search.options", Bounded(error.what()));
    }

    std::string key;
    if (settings.search_api_key.configured()) {
        try {
            key = settings.search_api_key.Get().value;
        } catch (const std::exception& error) {
            return Unavailable("search.api_key", Bounded(std::string("api key: ") + error.what()));
        }
    }

    SearchRequest request;
    try {
        request = backend.BuildRequest(
            query, SearchEndpoint{settings.search_api_url, key, settings.search_options});
    } catch (const std::exception& error) {
        // The message starts with the setting it is about (the contract): a
        // backend option, the URL, else the key.
        const std::string_view message = error.what();
        const char* field = message.starts_with("search.options")   ? "search.options"
                            : message.starts_with("search.api_url") ? "search.api_url"
                                                                    : "search.api_key";
        return Unavailable(field, Bounded(std::string(message)));
    }

    // allow_private_hosts=true: the search API is the operator's own
    // configured endpoint (often a local SearXNG instance), not a URL the
    // model chose -- unlike web_fetch, there is nothing to guard the
    // operator's choice against. The scheme check still applies.
    const UrlCheck check = CheckUrl(request.url, /*allow_private_hosts=*/true);
    if (!check.ok) {
        return Unavailable("search.api_url", Bounded("refused (" + check.reason + ")"));
    }
    // The permission model ruled on search.api_url's host, and the key is
    // bound to it: a request for another host -- or the same host over
    // another scheme or port, cleartext where the operator set https --
    // would go where nobody vouched for.
    const auto configured_origin = OriginOf(settings.search_api_url);
    if (!configured_origin) {
        return Unavailable("search.api_url", "not an http(s) URL with a host");
    }
    if (OriginOf(request.url) != configured_origin) {
        return Unavailable("search.backend",
                           Bounded("backend '" + settings.search_backend +
                                   "' built a request for another scheme, host or port than "
                                   "search.api_url's"));
    }
    return request;
}

std::variant<SearchResults, SearchFailure> RunSearch(const SearchBackend& backend,
                                                     const WebSettings& settings,
                                                     const SearchQuery& query,
                                                     std::chrono::milliseconds timeout,
                                                     const std::function<bool()>& should_abort,
                                                     const net::HttpClient& http) {
    auto prepared = PrepareSearch(backend, settings, query);
    if (auto* failure = std::get_if<SearchFailure>(&prepared)) return std::move(*failure);
    const auto& built = std::get<SearchRequest>(prepared);

    net::HttpRequest request;
    request.url = built.url;
    request.headers = built.headers;
    request.request_timeout = timeout;
    request.should_abort = should_abort;
    request.max_response_bytes = kMaxSearchResponseBytes;
    net::HttpResponse response;
    try {
        if (built.method == SearchMethod::kPost) {
            request.body = built.body;
            response = http.Post(request);
        } else {
            response = http.Get(request);
        }
    } catch (const net::HttpError& error) {
        if (error.kind() == net::HttpErrorKind::Cancelled) {
            return SearchFailure{"", "cancelled", "cancelled"};
        }
        return SearchFailure{"search.api_url", Bounded(error.what()), TransportLead(error.kind())};
    }

    SearchOutcome outcome;
    try {
        outcome = backend.ParseResponse(response.status, response.headers, response.body);
    } catch (...) {
        // The contract says it does not throw; a backend that does is a
        // plugin's bug, and must not take the tool call down with it.
        outcome = SearchError{SearchErrorKind::kShape,
                              "HTTP " + std::to_string(response.status) +
                                  "; the backend failed reading the response"};
    }
    if (auto* error = std::get_if<SearchError>(&outcome)) {
        // The API's own terms reach the model (a status, a code, Retry-After);
        // which backend spoke, and its advice about the setup, do not.
        const std::string lead = Lead(error->kind);
        const std::string said = Bounded(error->message);
        const std::string hint = error->hint.empty() ? "" : "; " + Bounded(error->hint);
        return SearchFailure{FieldOf(error->kind),
                             lead + " (" + settings.search_backend + ": " + said + hint + ")",
                             lead + " (" + said + ")"};
    }
    auto results = std::get<SearchResults>(std::move(outcome));
    results.degraded = Bounded(std::move(results.degraded));
    return results;
}

std::unique_ptr<tools::Tool> MakeWebSearchTool(
    std::shared_ptr<const common::LiveValue<WebSettings>> live, net::HttpClient http,
    const plugins::ServiceRegistry* services) {
    return std::make_unique<WebSearchTool>(std::move(live), std::move(http), services);
}

std::unique_ptr<tools::Tool> MakeWebSearchTool(WebSettings settings, net::HttpClient http,
                                               const plugins::ServiceRegistry* services) {
    return MakeWebSearchTool(std::make_shared<common::LiveValue<WebSettings>>(std::move(settings)),
                             std::move(http), services);
}

}  // namespace minimal::tools_web
