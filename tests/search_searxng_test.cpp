// search-searxng: SearXNG's JSON API as a tools-web search backend. The
// parser on its own (fixtures), and end to end through the host's web_search
// against a real loopback server -- the request it builds, the auth it sends,
// and what the model reads. One gated case talks to a live instance.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <variant>

#include <nlohmann/json.hpp>

#include "loopback_http_server.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/config/secrets.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "search_tool.hpp"
#include "searxng_backend.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "../plugins/server/search-searxng/policy.hpp"

using namespace minimal;
using namespace minimal::tools_web;
using Catch::Matchers::ContainsSubstring;
using minimal::test::HttpResponseOf;
using LoopbackServer = minimal::test::LoopbackHttpServer;

namespace {

const SearchBackend& Backend() {
    static const auto backend = search_searxng::MakeSearxngBackend();
    return *backend;
}

const plugins::ServiceRegistry* Services() {
    static const auto* services = [] {
        auto* registry = new plugins::ServiceRegistry();
        registry->Provide("tools-web.search.searxng", const_cast<SearchBackend*>(&Backend()));
        registry->Seal();
        return registry;
    }();
    return services;
}

std::string Fixture(const char* name) {
    const auto file = common::ReadFile(std::filesystem::path(MINIMAL_TESTS_DATA_DIR) /
                                       "search_backends" / name);
    REQUIRE(file.ok());
    return file.contents;
}

SearchResults Parsed(const std::string& body) {
    auto outcome = Backend().ParseResponse(200, {}, body);
    REQUIRE(std::holds_alternative<SearchResults>(outcome));
    return std::get<SearchResults>(std::move(outcome));
}

SearchRequest Built(const nlohmann::json& options, const std::string& key = "",
                    const std::string& url = "http://searx.local/search?format=json",
                    SearchQuery query = {"a b&c", 3}) {
    return Backend().BuildRequest(query, SearchEndpoint{url, key, options});
}

WebSettings Settings(const std::string& url, nlohmann::json options = nlohmann::json::object()) {
    WebSettings settings;
    settings.search_api_url = url;
    settings.search_backend = "searxng";
    settings.search_options = std::move(options);
    return settings;
}

tools::ToolResult Search(const WebSettings& settings) {
    tools::ToolContext ctx{common::DefaultLogger()};
    return MakeWebSearchTool(settings, net::HttpClient{}, Services())->execute({{"query", "q"}}, ctx);
}

// One web_search call against a SearXNG answering `body`.
tools::ToolResult SearchAgainst(const std::string& body) {
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", body)});
    return Search(Settings(server.url()));
}

}  // namespace

TEST_CASE("searxng: the docs-shaped answer parses into rows and a degraded note",
          "[search_searxng]") {
    const auto results = Parsed(Fixture("searxng_search_200.json"));
    REQUIRE(results.rows.size() == 2);
    CHECK(results.rows[0].title == "A guide to hybrid search");
    CHECK(results.rows[0].url == "https://example.com/hybrid-search");
    CHECK(results.rows[0].snippet ==
          "Hybrid search combines keyword-based retrieval with vector search.");
    CHECK(results.rows[1].snippet.empty());
    CHECK(results.degraded == "google (timeout)");
}

TEST_CASE("searxng: GET <url>?q=&count=, percent-encoded, after an existing query string",
          "[search_searxng]") {
    const auto request = Built(nlohmann::json::object());
    CHECK(request.method == SearchMethod::kGet);
    CHECK(request.url == "http://searx.local/search?format=json&q=a%20b%26c&count=3");
    // Keyless (a local SearXNG needs none): only the JSON answer is asked for.
    REQUIRE(request.headers.size() == 1);
    CHECK(request.headers[0].name == "Accept");
    CHECK(request.headers[0].value == "application/json");
    CHECK(Built(nlohmann::json::object(), "", "http://searx.local/search").url ==
          "http://searx.local/search?q=a%20b%26c&count=3");
}

TEST_CASE("searxng: the key as Bearer, or user:password as padded Basic", "[search_searxng]") {
    const auto header = [](const std::string& key, const char* auth) {
        const auto request = Built({{"auth", auth}}, key);
        REQUIRE(request.headers.size() == 2);
        CHECK(request.headers[1].name == "Authorization");
        return request.headers[1].value;
    };
    CHECK(header("k", "bearer") == "Bearer k");
    CHECK(Built(nlohmann::json::object(), "k").headers.at(1).value == "Bearer k");
    CHECK(header("alice:s3cret", "basic") == "Basic YWxpY2U6czNjcmV0");
    // Every padding length: 2, 1 and 0 '=' characters.
    CHECK(header("a:b", "basic") == "Basic YTpi");
    CHECK(header("ab:c", "basic") == "Basic YWI6Yw==");
    CHECK(header("abc:d", "basic") == "Basic YWJjOmQ=");

    // An empty user or password is half a credential: refused, unechoed.
    for (const char* half : {":pw", "user:", ":"}) {
        CAPTURE(half);
        CHECK_THROWS_WITH(Built({{"auth", "basic"}}, half),
                          ContainsSubstring("user:password, both non-empty"));
    }

    // Basic with no key would send no header at all; a key with no ':' is
    // not user:password -- and is never echoed.
    CHECK_THROWS_WITH(Built({{"auth", "basic"}}),
                      ContainsSubstring("search.options.auth: basic needs search.api_key"));
    CHECK_THROWS_WITH(Built({{"auth", "basic"}}, "nocolon"),
                      ContainsSubstring("search.api_key: basic auth needs the key as user:password"));
    try {
        (void)Built({{"auth", "basic"}}, "nocolon");
    } catch (const std::exception& error) {
        CHECK(std::string(error.what()).find("nocolon") == std::string::npos);
    }

    // A bearer token a header cannot carry: refused naming the setting,
    // unechoed. Basic's user:password is base64, so a space there is fine.
    for (const std::string& bad : {std::string("tok\r\nX-Evil: 1"), std::string("tok en"),
                                  std::string("tok\x7f")}) {
        try {
            (void)Built({{"auth", "bearer"}}, bad);
            FAIL("expected a refusal");
        } catch (const std::runtime_error& error) {
            CHECK(std::string(error.what()) ==
                  "search.api_key: the key holds whitespace or a control character");
        }
    }
    CHECK(header("alice:s3 cret", "basic") == "Basic YWxpY2U6czMgY3JldA==");
}

TEST_CASE("searxng: options.auth is bearer or basic, and nothing else is an option",
          "[search_searxng]") {
    const auto validate = [](const nlohmann::json& options) {
        config::Reader reader(options, "plugins.d/tools-web.json", "search.options");
        Backend().ValidateOptions(reader);
    };
    CHECK_NOTHROW(validate(nlohmann::json::object()));
    CHECK_NOTHROW(validate({{"auth", "basic"}}));
    CHECK_THROWS_WITH(validate({{"auth", "digest"}}), ContainsSubstring("search.options.auth"));
    CHECK_THROWS_WITH(validate({{"atuh", "basic"}}),
                      ContainsSubstring("search.options.atuh: unknown field"));
}

TEST_CASE("searxng: an error status is classified, and the body never echoed",
          "[search_searxng]") {
    const auto error = [](int status) {
        const auto outcome = Backend().ParseResponse(status, {}, R"({"detail":"SECRET BODY"})");
        REQUIRE(std::holds_alternative<SearchError>(outcome));
        const auto& failed = std::get<SearchError>(outcome);
        CHECK(failed.message.find("SECRET") == std::string::npos);
        return failed;
    };
    CHECK(error(401).kind == SearchErrorKind::kAuth);
    // A proxy's refused key -- or SearXNG's own 403, its JSON format off,
    // which the operator's hint names and the model's message does not.
    CHECK(error(403).kind == SearchErrorKind::kAuth);
    CHECK(error(403).message == "HTTP 403");
    CHECK_THAT(error(403).hint, ContainsSubstring("search.formats"));
    CHECK(error(402).kind == SearchErrorKind::kBilling);
    CHECK(error(429).kind == SearchErrorKind::kRate);
    CHECK(error(502).kind == SearchErrorKind::kServer);
    CHECK(error(502).message == "HTTP 502");
    CHECK(error(404).kind == SearchErrorKind::kBadRequest);

    // An HTML error page with a 200: not JSON, and not quoted either -- the
    // byte offset stands in for the text nlohmann would quote.
    const auto html = Backend().ParseResponse(200, {}, "<html>SECRET PAGE</html>");
    REQUIRE(std::holds_alternative<SearchError>(html));
    CHECK(std::get<SearchError>(html).kind == SearchErrorKind::kShape);
    CHECK(std::get<SearchError>(html).message == "HTTP 200 response was not JSON (at byte 1)");
    const auto truncated = Backend().ParseResponse(206, {}, R"({"results": [)");
    REQUIRE(std::holds_alternative<SearchError>(truncated));
    CHECK_THAT(std::get<SearchError>(truncated).message,
               Catch::Matchers::StartsWith("HTTP 206 response was not JSON (at byte "));

    // Nested past the parser's depth bound: a shape error, never a parse.
    const std::string deep = std::string(100000, '[') + std::string(100000, ']');
    const auto nested = Backend().ParseResponse(200, {}, deep);
    REQUIRE(std::holds_alternative<SearchError>(nested));
    CHECK(std::get<SearchError>(nested).kind == SearchErrorKind::kShape);
    CHECK(std::get<SearchError>(nested).message == "HTTP 200 response was not JSON (nested too deeply)");
}

// --- end to end, through web_search --------------------------------------------------

TEST_CASE("web_search over searxng: 'content' is the snippet; 'snippet' wins when both are present",
          "[search_searxng]") {
    const auto result = SearchAgainst(
        R"({"query":"test","number_of_results":2,"results":[
              {"title":"Searx","url":"https://example.com/a","content":"from content","engine":"ddg"},
              {"title":"Both","url":"https://example.com/b","content":"loser","snippet":"winner"}
            ]})");
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("from content") != std::string::npos);
    CHECK(result.content_text.find("winner") != std::string::npos);
    CHECK(result.content_text.find("loser") == std::string::npos);
}

TEST_CASE("web_search over searxng: a row with a wrong-typed field degrades, not fails the search",
          "[search_searxng]") {
    // Regression: result.value("snippet", "") throws nlohmann type_error.302
    // when the field is PRESENT but the wrong type (null instead of a
    // string) -- one malformed row used to take every good result down.
    const auto result = SearchAgainst(
        R"({"results":[
              {"title":"Good","url":"https://example.com/good","snippet":"fine"},
              {"title":"Bad","url":"https://example.com/bad","snippet":null},
              {"title":123,"url":"https://example.com/badtitle","snippet":"x"},
              "not an object"
            ]})");
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("Good") != std::string::npos);
    // The null-snippet row, kept: its URL line ends there (".../badtitle"
    // would match a bare "example.com/bad" too).
    CHECK(result.content_text.find("2. Bad\nhttps://example.com/bad\n\n") != std::string::npos);
    CHECK(result.content_text.find("example.com/badtitle") != std::string::npos);
}

TEST_CASE("web_search over searxng: an unexpected shape is a clear tool error",
          "[search_searxng]") {
    const auto result = SearchAgainst(R"({"unexpected": true})");
    CHECK(result.is_error);
    CHECK(result.content_text ==
          "web_search: the search API's answer was not understood (HTTP 200 response has no "
          "\"results\" array -- expected {\"results\": [{\"title\",\"url\",\"snippet\"}, ...]})");
}

TEST_CASE("web_search over searxng: unresponsive engines are named alongside the results",
          "[search_searxng]") {
    const auto result = SearchAgainst(
        R"({"results":[{"title":"Example","url":"https://example.com","content":"a page"}],
            "unresponsive_engines":[["duckduckgo","CAPTCHA"],["google","timeout"]]})");
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("Example") != std::string::npos);
    CHECK(result.content_text.find("[degraded: duckduckgo (CAPTCHA), google (timeout)]") !=
          std::string::npos);
}

TEST_CASE("web_search over searxng: zero results from a degraded backend is not a bare 'no results'",
          "[search_searxng]") {
    const auto result = SearchAgainst(
        R"({"results":[],"unresponsive_engines":[["duckduckgo","Suspended: CAPTCHA"]]})");
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("degraded") != std::string::npos);
    CHECK(result.content_text.find("duckduckgo (Suspended: CAPTCHA)") != std::string::npos);
    CHECK(result.content_text.find("retry later") != std::string::npos);
}

TEST_CASE("web_search over searxng: malformed unresponsive_engines entries are skipped, not fatal",
          "[search_searxng]") {
    const auto result = SearchAgainst(
        R"({"results":[{"title":"Example","url":"https://example.com"}],
            "unresponsive_engines":["bare", ["only-one"], [1, "x"], ["", "x"],
                                    ["a","b","c"], ["brave", null], ["bing", "timeout"]]})");
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("[degraded: bing (timeout)]") != std::string::npos);
    CHECK(result.content_text.find("brave") == std::string::npos);

    // Nothing usable at all: no note, and the empty case stays plain.
    CHECK(SearchAgainst(R"({"results":[],"unresponsive_engines":[["x"]]})").content_text ==
          "no results");
    CHECK(SearchAgainst(R"({"results":[],"unresponsive_engines":"timeout"})").content_text ==
          "no results");
}

TEST_CASE("web_search over searxng: without unresponsive_engines the output is unchanged",
          "[search_searxng]") {
    // An empty list is SearXNG's healthy answer.
    const auto plain = SearchAgainst(
        R"({"results":[{"title":"Example","url":"https://example.com","snippet":"a page"}]})");
    const auto healthy = SearchAgainst(
        R"({"results":[{"title":"Example","url":"https://example.com","snippet":"a page"}],
            "unresponsive_engines":[]})");
    CHECK(plain.content_text == "1. Example\nhttps://example.com\na page\n\n");
    CHECK(healthy.content_text == plain.content_text);
    CHECK(SearchAgainst(R"({"results":[]})").content_text == "no results");
}

TEST_CASE("web_search over searxng: the degraded note is bounded", "[search_searxng]") {
    using search_searxng::kDegradedMaxEngines;
    using search_searxng::kDegradedMaxFieldBytes;
    nlohmann::json engines = nlohmann::json::array();
    const std::size_t extra = 3;
    for (std::size_t i = 0; i < kDegradedMaxEngines + extra; ++i) {
        engines.push_back({"engine" + std::to_string(i), "timeout"});
    }
    // A long reason is cut to the field cap.
    engines[0][1] = std::string(kDegradedMaxFieldBytes * 4, 'r');
    const nlohmann::json body = {{"results", nlohmann::json::array()},
                                 {"unresponsive_engines", engines}};
    const auto result = SearchAgainst(body.dump());
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("engine" + std::to_string(kDegradedMaxEngines - 1)) !=
          std::string::npos);
    CHECK(result.content_text.find("engine" + std::to_string(kDegradedMaxEngines)) ==
          std::string::npos);
    CHECK(result.content_text.find("+" + std::to_string(extra) + " more") != std::string::npos);
    CHECK(result.content_text.find(std::string(kDegradedMaxFieldBytes, 'r') + ")") !=
          std::string::npos);
    CHECK(result.content_text.find(std::string(kDegradedMaxFieldBytes + 1, 'r')) ==
          std::string::npos);
}

TEST_CASE("web_search over searxng: basic auth reaches the API; a key with no ':' is refused unsent",
          "[search_searxng]") {
    // Basic credentials come from the secret store: a literal `alice:s3cret`
    // in the config reads as a typo'd `alice:` reference scheme and is refused.
    minimal::testing::TempDir dir;
    config::SecretResolver resolver{dir.path() / "secrets.json"};
    LoopbackServer server({HttpResponseOf(
        200, "OK", "application/json", R"({"results":[{"title":"T","url":"https://e.com"}]})")});
    const auto settings = [&](const std::string& value) {
        std::ofstream(dir.path() / "secrets.json")
            << nlohmann::json{{"searx", {{"value", value}}}}.dump();
        WebSettings out = Settings(server.url(), {{"auth", "basic"}});
        out.search_api_key = resolver.Bind("secret:searx", server.url());
        return out;
    };

    const auto ok = Search(settings("alice:s3cret"));
    CHECK_FALSE(ok.is_error);
    CHECK_THAT(server.requests().at(0), ContainsSubstring("Authorization: Basic YWxpY2U6czNjcmV0"));

    const auto bad = Search(settings("nocolon"));
    CHECK(bad.is_error);
    // The form the key needs is the operator's to read; the model learns
    // only that search is unavailable.
    CHECK_THAT(bad.content_text, ContainsSubstring("not available in this setup"));
    CHECK(bad.content_text.find("api_key") == std::string::npos);
    const auto prepared =
        PrepareSearch(Backend(), settings("nocolon"), SearchQuery{"q", 1});
    REQUIRE(std::holds_alternative<SearchFailure>(prepared));
    CHECK_THAT(std::get<SearchFailure>(prepared).message, ContainsSubstring("user:password"));
    for (const auto& text : {bad.content_text, std::get<SearchFailure>(prepared).message}) {
        CHECK(text.find("nocolon") == std::string::npos);   // the secret is never echoed
    }
    CHECK(server.requests().size() == 1);
}

TEST_CASE("web_search over searxng: the built plugins find each other, whatever their load order",
          "[search_searxng][plugin]") {
    // The real binding: tools-web's tool calls into the backend another .so
    // Provided, found by name once both have loaded.
    LoopbackServer server({HttpResponseOf(
        200, "OK", "application/json", R"({"results":[{"title":"T","url":"https://e.com"}]})")});
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    plugins::ServiceRegistry services;
    plugins::PluginLoader loader{
        plugins::HostRegistries{.tools = &tools, .providers = &providers, .services = &services}};
    const auto candidate = [](const char* name, nlohmann::json config) {
        common::PluginFileCandidate out;
        out.file = std::filesystem::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) / name /
                   (std::string(name) + ".so");
        out.provenance = common::PluginProvenance::Bundled;
        out.enabled = true;
        out.config = std::move(config);
        return out;
    };
    const auto records = loader.LoadAll(
        {candidate("tools-web", {{"search", {{"api_url", server.url()}, {"backend", "searxng"}}}}),
         candidate("search-searxng", nlohmann::json::object())});
    REQUIRE(records.size() == 2);
    for (const auto& record : records) {
        INFO(record.error);
        REQUIRE(record.error.empty());
    }
    services.Seal();
    CHECK(services.NamesWithPrefix("tools-web.search.") ==
          std::vector<std::string>{"tools-web.search.searxng"});

    const auto tool = tools.Find("web_search");
    REQUIRE(tool != nullptr);
    tools::ToolContext ctx{common::DefaultLogger()};
    const auto result = tool->execute({{"query", "q"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "1. T\nhttps://e.com\n\n");
}

namespace {

// Sets `name` (or, with nullptr, unsets it) for one scope, then restores it.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) old_ = old;
        if (value != nullptr) ::setenv(name, value, 1);
        else ::unsetenv(name);
    }
    ~ScopedEnv() {
        if (old_) ::setenv(name_.c_str(), old_->c_str(), 1);
        else ::unsetenv(name_.c_str());
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    std::string name_;
    std::optional<std::string> old_;
};

// What the live case runs against, from the same variables a SearXNG env
// file (and `/secret import`) uses; nullopt unless all three are set and
// hold more than whitespace. `basic` is user:password, handed to tools-web
// by env reference.
struct LiveSearxng {
    std::string api_url;  // <SEARXNG_URL>/search?format=json
    std::string basic;
};

std::optional<LiveSearxng> LiveSearxngFromEnv() {
    const auto get = [](const char* name) {
        const char* value = std::getenv(name);
        return std::string(value != nullptr ? value : "");
    };
    // An exported blank (" ", a stray newline) is no credential: the case
    // would send it to the real instance and fail instead of skipping.
    const auto blank = [](const std::string& value) {
        return std::all_of(value.begin(), value.end(),
                           [](char c) { return common::IsAsciiSpace(c); });
    };
    std::string url = get("SEARXNG_URL");
    const std::string user = get("SEARXNG_USER");
    const std::string password = get("SEARXNG_PASSWORD");
    if (blank(url) || blank(user) || blank(password)) return std::nullopt;
    while (!url.empty() && url.back() == '/') url.pop_back();
    // SearXNG picks its output by `format`; the URL may already be /search.
    if (!url.ends_with("/search")) url += "/search";
    return LiveSearxng{url + "?format=json", user + ":" + password};
}

}  // namespace

TEST_CASE("the live SearXNG case runs only with SEARXNG_URL, SEARXNG_USER and SEARXNG_PASSWORD",
          "[search_searxng]") {
    const char* kUrl = "SEARXNG_URL";
    const char* kUser = "SEARXNG_USER";
    const char* kPassword = "SEARXNG_PASSWORD";
    {
        ScopedEnv url(kUrl, nullptr);
        ScopedEnv user(kUser, nullptr);
        ScopedEnv password(kPassword, nullptr);
        CHECK_FALSE(LiveSearxngFromEnv().has_value());
    }
    // Any one missing, empty or blank: skipped. An exported empty or
    // whitespace-only variable is no credential, and the case would fail
    // instead of skipping.
    for (const char* absent : {kUrl, kUser, kPassword}) {
        for (const char* value : {static_cast<const char*>(nullptr), "", " ", "\t\n"}) {
            CAPTURE(absent, value == nullptr);
            ScopedEnv url(kUrl, "https://searx.example.com");
            ScopedEnv user(kUser, "fakeuser");
            ScopedEnv password(kPassword, "fakepassword");
            ScopedEnv missing(absent, value);
            CHECK_FALSE(LiveSearxngFromEnv().has_value());
        }
    }
    ScopedEnv url(kUrl, "https://searx.example.com/");
    ScopedEnv user(kUser, "fakeuser");
    ScopedEnv password(kPassword, "fake:pass word");
    const auto live = LiveSearxngFromEnv();
    REQUIRE(live.has_value());
    CHECK(live->api_url == "https://searx.example.com/search?format=json");
    CHECK(live->basic == "fakeuser:fake:pass word");
    ScopedEnv at_search(kUrl, "https://searx.example.com/searx/search");
    CHECK(LiveSearxngFromEnv()->api_url == "https://searx.example.com/searx/search?format=json");
}

// ONE search against a real SearXNG behind basic auth, through the built
// tools-web.so and search-searxng.so: no retry, nothing that probes the
// instance's limiter. The credentials reach tools-web as an env reference
// (env:SEARXNG_BASIC, set here from SEARXNG_USER and SEARXNG_PASSWORD) and
// never appear in a check, a message or the output.
TEST_CASE("live SearXNG web search answers one query through the built plugins",
          "[search_searxng][live]") {
    const auto live = LiveSearxngFromEnv();
    if (!live) SKIP("set SEARXNG_URL, SEARXNG_USER and SEARXNG_PASSWORD -- no live SearXNG to talk to");
    ScopedEnv basic("SEARXNG_BASIC", live->basic.c_str());

    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    plugins::ServiceRegistry services;
    plugins::PluginLoader loader{
        plugins::HostRegistries{.tools = &tools, .providers = &providers, .services = &services}};
    const auto candidate = [](const char* name, nlohmann::json config) {
        common::PluginFileCandidate out;
        out.file = std::filesystem::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) / name /
                   (std::string(name) + ".so");
        out.provenance = common::PluginProvenance::Bundled;
        out.enabled = true;
        out.config = std::move(config);
        return out;
    };
    const auto records = loader.LoadAll(
        {candidate("tools-web", {{"search", {{"api_url", live->api_url},
                                             {"backend", "searxng"},
                                             {"options", {{"auth", "basic"}}},
                                             {"api_key", "env:SEARXNG_BASIC"}}}}),
         candidate("search-searxng", nlohmann::json::object())});
    REQUIRE(records.size() == 2);
    for (const auto& record : records) {
        INFO(record.error);
        REQUIRE(record.error.empty());
    }
    services.Seal();

    const auto tool = tools.Find("web_search");
    REQUIRE(tool != nullptr);
    tools::ToolContext ctx{common::DefaultLogger()};
    const auto result = tool->execute({{"query", "minimal agent harness"}, {"max_results", 3}}, ctx);
    // Compared as positions, so a failure prints numbers, never the text.
    CHECK(result.content_text.find(live->basic) == std::string::npos);
    INFO(result.content_text);
    REQUIRE_FALSE(result.is_error);

    // 1-3 numbered rows ("N. title\nurl[\nsnippet]\n\n"), each with a URL.
    int rows = 0;
    std::size_t at = 0;
    while (true) {
        const std::string number = std::to_string(rows + 1) + ". ";
        if (result.content_text.compare(at, number.size(), number) != 0) break;
        const auto title_end = result.content_text.find('\n', at);
        REQUIRE(title_end != std::string::npos);
        const auto url_end = result.content_text.find('\n', title_end + 1);
        const std::string url = result.content_text.substr(title_end + 1, url_end - title_end - 1);
        CHECK((url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0));
        ++rows;
        const auto next = result.content_text.find("\n\n", title_end);
        if (next == std::string::npos) break;
        at = next + 2;
    }
    CHECK(rows >= 1);
    CHECK(rows <= 3);
}
