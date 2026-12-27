#pragma once

// The contract a web_search backend implements: one search API's wire shape
// (SearXNG, Brave, Ateve, ...), plugged into tools-web's generic web_search.
//
// The host owns everything that is the same for every API: the tool's schema
// and description, input validation and clamping, cancellation, the URL
// scheme check, the timeout and the HTTP transfer, the key (bound to
// search.api_url's host, read per search), row formatting and the capped and
// degraded notes, and the permission host. A backend only translates: a query
// into a request, and a response into rows or a classified error.
//
// A backend plugin builds with `minimal_add_plugin(... USES tools-web)` and
// Provides its SearchBackend as "tools-web.search.<name>"
// (kSearchBackendServicePrefix + name) from minimal_plugin_register_services.
// The operator selects it with plugins.d/tools-web.json "search.backend":
// "<name>"; its own settings are the "search.options" object. The host
// resolves the name lazily, per search, so load order does not matter.
//
// Abstract and header-only (docs/EXTENSIBILITY.md §2.2): the object lives in
// the backend's .so, reached only through virtual calls. Every method is
// const and may run on several threads at once.

#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/config_reader.hpp"
#include "minimal/net/http_client.hpp"

namespace minimal::tools_web {

inline constexpr std::string_view kSearchBackendServicePrefix = "tools-web.search.";

// What the model asked for, validated and clamped by the host: a non-empty
// query, 1 <= max_results <= the configured ceiling.
struct SearchQuery {
    std::string query;
    int max_results = 1;
};

// Where and as whom: search.api_url verbatim, the key read from
// search.api_key now ("" when none is configured), and search.options
// (an object; empty when unset), already accepted by ValidateOptions.
struct SearchEndpoint {
    const std::string& url;
    const std::string& key;
    const nlohmann::json& options;
};

enum class SearchMethod { kGet, kPost };

// One HTTP request. The host adds the timeout and cancellation and sends it
// as is: headers are the backend's (auth, Accept, Content-Type), the body is
// sent only for kPost.
struct SearchRequest {
    SearchMethod method = SearchMethod::kGet;
    std::string url;
    std::vector<net::HttpHeader> headers;
    std::string body;
};

// One result. The host skips a row with no url and shows the url in place of
// an empty title; the backend passes values through as the API sent them,
// less markup the API adds for display (Brave's <strong> highlights).
struct SearchRow {
    std::string title;
    std::string url;
    std::string snippet;
};

struct SearchResults {
    std::vector<SearchRow> rows;  // in the API's order; the host keeps the first max_results
    // The API answered but says it could not search fully (SearXNG engines
    // that timed out): a short phrase the host shows as "[degraded: ...]",
    // and in place of a bare "no results". "" when the answer is complete.
    // The host flattens it to one line and caps it, as it does `message`.
    std::string degraded;
};

// Why a search failed, so the host can tell the model what to do about it.
enum class SearchErrorKind {
    kAuth,        // the key is missing, wrong or revoked
    kBilling,     // the account is out of credit, unpaid or suspended
    kRate,        // too many requests: retry later
    kBadRequest,  // the API refused this request (a parameter, the query)
    kServer,      // the API failed on its side: retry later
    kShape,       // a success status, but not a response this backend reads
};

// `message` says what happened in the API's own terms -- the HTTP status, its
// error code, a request id (a response header, or the error body's own id
// field) or Retry-After when it sent them. Never the
// response body, or any text copied from it beyond such short codes: a body
// is the API's to word, can be large or hostile, and is not the model's to
// read (tools-web issue #69). The model reads `message`, so it names no
// setting, config file or secret either: what the operator should look at
// goes in `hint`, which only the server log and the config check show.
struct SearchError {
    // A constructor, not an aggregate: most errors carry no hint.
    SearchError() = default;
    SearchError(SearchErrorKind kind, std::string message, std::string hint = {})
        : kind(kind), message(std::move(message)), hint(std::move(hint)) {}

    SearchErrorKind kind = SearchErrorKind::kShape;
    std::string message;
    std::string hint;  // "" when the status says it all
};

using SearchOutcome = std::variant<SearchResults, SearchError>;

class SearchBackend {
public:
    virtual ~SearchBackend() = default;

    // Reads search.options through `options` (a cursor over that object,
    // path "search.options") and calls its Finish(): an unknown or malformed
    // option throws config::ConfigError naming the field. Called before every
    // search and by the config check, never at plugin load -- the backend
    // may load after tools-web.
    virtual void ValidateOptions(config::Reader& options) const = 0;

    // The request for `query`. Throws std::runtime_error when this endpoint
    // cannot make one -- a key the API requires is missing, or has the wrong
    // form -- with a message that starts with the setting it is about
    // ("search.api_key: ...", "search.options.auth: ...", "search.api_url:
    // ...") and never quotes the key. The message is the operator's (the
    // config check, the server log); the model is told only that search is
    // not available. The host refuses a request whose scheme, host or port differs
    // from search.api_url's: the permission and the key's binding are for
    // that endpoint only.
    virtual SearchRequest BuildRequest(const SearchQuery& query,
                                       const SearchEndpoint& endpoint) const = 0;

    // The API's answer, whatever its status (the host has handled only
    // transport failures). Must not throw (a throw is reported as a shape
    // error), and parses the body only after llm::JsonDepthWithinLimit: the
    // body is remote-authored, and the parser recurses once per level.
    virtual SearchOutcome ParseResponse(int status, const std::vector<net::HttpHeader>& headers,
                                        std::string_view body) const = 0;
};

}  // namespace minimal::tools_web
