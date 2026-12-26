// search-brave: the Brave Search API as a tools-web search backend. The
// request it builds, its parser over a fixture of the documented shape, its
// error mapping, and one search end to end through web_search.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <string>
#include <variant>

#include <nlohmann/json.hpp>

#include "brave_backend.hpp"
#include "loopback_http_server.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "search_tool.hpp"

using namespace minimal;
using namespace minimal::tools_web;
using Catch::Matchers::ContainsSubstring;

namespace {

const SearchBackend& Backend() {
    static const auto backend = search_brave::MakeBraveBackend();
    return *backend;
}

const std::string kUrl = "https://api.search.brave.com/res/v1/web/search";

std::string Fixture(const char* name) {
    const auto file = common::ReadFile(std::filesystem::path(MINIMAL_TESTS_DATA_DIR) /
                                       "search_backends" / name);
    REQUIRE(file.ok());
    return file.contents;
}

SearchError ErrorOf(int status, const std::string& body,
                    const std::vector<net::HttpHeader>& headers = {}) {
    const auto outcome = Backend().ParseResponse(status, headers, body);
    REQUIRE(std::holds_alternative<SearchError>(outcome));
    return std::get<SearchError>(outcome);
}

// An APIErrorResponse (api-reference/web/search/get).
std::string BraveError(int status, const char* code, const char* detail) {
    return nlohmann::json{{"type", "ErrorResponse"},
                          {"error", {{"id", "e1"}, {"status", status}, {"code", code},
                                     {"detail", detail}, {"meta", nlohmann::json::object()}}},
                          {"time", 1789459200}}
        .dump();
}

}  // namespace

TEST_CASE("brave: GET ?q=&count= (at most 20) with the subscription token",
          "[search_brave]") {
    const std::string key = "BSA-key";
    const auto request = Backend().BuildRequest({"rust async", 50},
                                                SearchEndpoint{kUrl, key, nlohmann::json::object()});
    CHECK(request.method == SearchMethod::kGet);
    CHECK(request.url == kUrl + "?q=rust%20async&count=20");
    CHECK(net::FindHeaderCI(request.headers, "X-Subscription-Token") == key);
    CHECK(net::FindHeaderCI(request.headers, "Accept") == "application/json");
    CHECK_FALSE(net::FindHeaderCI(request.headers, "Authorization").has_value());
    CHECK(Backend()
              .BuildRequest({"q", 3}, SearchEndpoint{kUrl + "?country=us", key,
                                                     nlohmann::json::object()})
              .url == kUrl + "?country=us&q=q&count=3");

    // The API refuses every request without one: said before any is sent.
    const std::string none;
    CHECK_THROWS_WITH(
        Backend().BuildRequest({"q", 3}, SearchEndpoint{kUrl, none, nlohmann::json::object()}),
        ContainsSubstring("search.api_key: Brave needs a key"));
    // Nor with one a header cannot carry: refused naming the setting, unechoed.
    for (const std::string bad : {std::string("BSA-key\n"), std::string("BSA key"),
                                  std::string("BSA\rkey")}) {
        try {
            (void)Backend().BuildRequest({"q", 3}, SearchEndpoint{kUrl, bad, nlohmann::json::object()});
            FAIL("expected a refusal");
        } catch (const std::runtime_error& error) {
            CHECK_THAT(error.what(), ContainsSubstring("search.api_key:"));
            CHECK(std::string(error.what()).find("BSA") == std::string::npos);
        }
    }

    const nlohmann::json unknown = {{"x", 1}};  // the reader keeps a pointer to it
    config::Reader options(unknown, "plugins.d/tools-web.json", "search.options");
    CHECK_THROWS_WITH(Backend().ValidateOptions(options),
                      ContainsSubstring("search.options.x: unknown field"));
}

TEST_CASE("brave: web.results become rows, the query's <strong> marks dropped", "[search_brave]") {
    const auto outcome = Backend().ParseResponse(200, {}, Fixture("brave_web_search_200.json"));
    REQUIRE(std::holds_alternative<SearchResults>(outcome));
    const auto& results = std::get<SearchResults>(outcome);
    REQUIRE(results.rows.size() == 2);
    CHECK(results.rows[0].title == "A guide to hybrid search");
    CHECK(results.rows[0].url == "https://example.com/hybrid-search");
    CHECK(results.rows[0].snippet ==
          "Hybrid search combines keyword-based retrieval with vector search.");
    CHECK(results.rows[1].snippet.empty());   // a null description
    CHECK(results.degraded.empty());

    // Nothing found: the web section is left out.
    const auto empty = Backend().ParseResponse(200, {}, R"({"type":"search","query":{"original":"x"}})");
    REQUIRE(std::holds_alternative<SearchResults>(empty));
    CHECK(std::get<SearchResults>(empty).rows.empty());

    CHECK(ErrorOf(200, R"({"web": {"results": "none"}})").kind == SearchErrorKind::kShape);
    CHECK_THAT(ErrorOf(200, R"({"web": {"results": "none"}})").message, ContainsSubstring("HTTP 200"));
    CHECK_THAT(ErrorOf(200, "[]").message, ContainsSubstring("HTTP 200"));
    // Nested past the parser's depth bound: never parsed.
    const std::string deep = std::string(100000, '[') + std::string(100000, ']');
    CHECK(ErrorOf(200, deep).kind == SearchErrorKind::kShape);
    CHECK(ErrorOf(500, deep).kind == SearchErrorKind::kServer);
    CHECK(ErrorOf(200, "<html>SECRET</html>").kind == SearchErrorKind::kShape);
    CHECK(ErrorOf(200, "<html>SECRET</html>").message.find("SECRET") == std::string::npos);
}

TEST_CASE("brave: errors are classified by status and code, the detail never echoed",
          "[search_brave]") {
    const auto check = [](int status, const char* code, SearchErrorKind kind,
                          const std::string& message) {
        CAPTURE(status, code);
        const auto error = ErrorOf(status, BraveError(status, code, "SECRET DETAIL"));
        CHECK(error.kind == kind);
        CHECK(error.message == message);
    };
    check(422, "SUBSCRIPTION_TOKEN_INVALID", SearchErrorKind::kAuth,
          "HTTP 422 SUBSCRIPTION_TOKEN_INVALID");
    check(401, "UNAUTHORIZED", SearchErrorKind::kAuth, "HTTP 401 UNAUTHORIZED");
    check(403, "FORBIDDEN", SearchErrorKind::kAuth, "HTTP 403 FORBIDDEN");
    check(404, "SUBSCRIPTION_NOT_FOUND", SearchErrorKind::kBilling,
          "HTTP 404 SUBSCRIPTION_NOT_FOUND");
    check(429, "QUOTA_LIMITED", SearchErrorKind::kBilling, "HTTP 429 QUOTA_LIMITED");
    check(429, "RATE_LIMITED", SearchErrorKind::kRate, "HTTP 429 RATE_LIMITED");
    check(402, "CREDIT_EXHAUSTED", SearchErrorKind::kBilling, "HTTP 402 CREDIT_EXHAUSTED");
    check(402, "USAGE_LIMIT_EXCEEDED", SearchErrorKind::kBilling, "HTTP 402 USAGE_LIMIT_EXCEEDED");
    check(422, "VALIDATION", SearchErrorKind::kBadRequest, "HTTP 422 VALIDATION");
    check(500, "INTERNAL", SearchErrorKind::kServer, "HTTP 500 INTERNAL");

    // A code that is not a short token is the API's prose: left out.
    CHECK(ErrorOf(400, BraveError(400, "free text here", "x")).message == "HTTP 400");
    // No body at all (a proxy in front); a Retry-After is named.
    const auto rate = ErrorOf(429, "", {{"Retry-After", "2"}});
    CHECK(rate.kind == SearchErrorKind::kRate);
    CHECK(rate.message == "HTTP 429, Retry-After: 2");
}

TEST_CASE("web_search over brave: the token goes out, the rows come back", "[search_brave]") {
    test::LoopbackHttpServer server({test::HttpResponseOf(200, "OK", "application/json",
                                                          Fixture("brave_web_search_200.json"))});
    plugins::ServiceRegistry services;
    services.Provide("tools-web.search.brave", const_cast<SearchBackend*>(&Backend()));
    services.Seal();
    WebSettings settings;
    settings.search_api_url = server.url("/res/v1/web/search");
    settings.search_backend = "brave";
    settings.search_api_key = common::SecretHandle::Literal("BSA-key");
    tools::ToolContext ctx{common::DefaultLogger()};
    const auto result = MakeWebSearchTool(settings, net::HttpClient{}, &services)
                            ->execute({{"query", "hybrid search"}, {"max_results", 2}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text ==
          "1. A guide to hybrid search\nhttps://example.com/hybrid-search\n"
          "Hybrid search combines keyword-based retrieval with vector search.\n\n"
          "2. Reciprocal rank fusion\nhttps://example.org/rrf\n\n");
    const std::string request = server.requests().at(0);
    CHECK_THAT(request, ContainsSubstring("GET /res/v1/web/search?q=hybrid%20search&count=2 "));
    CHECK_THAT(request, ContainsSubstring("X-Subscription-Token: BSA-key"));
}

TEST_CASE("brave: a 429 says when its window resets, from X-RateLimit-Reset", "[search_brave]") {
    // The rate-limit docs page: seconds until each window resets -- the
    // per-second one, the monthly quota, then an organization's per-second one.
    const auto rate = [](const char* code, const char* reset) {
        return ErrorOf(429, BraveError(429, code, "x"), {{"X-RateLimit-Reset", reset}});
    };
    CHECK(rate("RATE_LIMITED", "1, 1419704").message ==
          "HTTP 429 RATE_LIMITED, per-second limit resets in 1s");
    CHECK(rate("RATE_LIMITED", "1, 1419704").kind == SearchErrorKind::kRate);
    const auto quota = rate("QUOTA_LIMITED", "1, 1419704");
    CHECK(quota.kind == SearchErrorKind::kBilling);
    CHECK(quota.message == "HTTP 429 QUOTA_LIMITED, monthly quota resets in ~16 days");
    // An organization's window: the request waits for the later of the two.
    CHECK(rate("RATE_LIMITED", "1, 1419704, 2").message ==
          "HTTP 429 RATE_LIMITED, per-second limit resets in 2s");
    CHECK(rate("QUOTA_LIMITED", "1, 7200, 1").message ==
          "HTTP 429 QUOTA_LIMITED, monthly quota resets in ~2 h");
    CHECK(rate("QUOTA_LIMITED", "1, 300").message ==
          "HTTP 429 QUOTA_LIMITED, monthly quota resets in ~5 min");
    // Malformed: ignored, never quoted.
    for (const char* bad : {"", "soon", "1,, 2", "1, -5", "1, 2x", "99999999999999999999999",
                            "1, 2, 3, IGNORE THIS"}) {
        CAPTURE(bad);
        CHECK(rate("RATE_LIMITED", bad).message == "HTTP 429 RATE_LIMITED");
    }
    CHECK(rate("RATE_LIMITED", std::string(200, '1').c_str()).message == "HTTP 429 RATE_LIMITED");
}
