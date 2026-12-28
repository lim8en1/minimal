// Model catalog tests (track N): the registry rules, and ParseModelList
// against canned bodies -- the plain protocol here, each platform's shape in
// its dialect plugin's tests. The transport half of OpenAiModelCatalog is one HttpClient GET --
// framed by the loopback http_client tests, and exercised end to end (real
// backend, real URL build, real parse) by model_catalog_live_test.cpp when
// MINIMAL_LLM_BASE_URL points at a running OpenAI-shaped server.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <memory>
#include <optional>

#include "deadline.hpp"
#include "loopback_http_server.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/policy.hpp"
#include "openai_model_catalog.hpp"
#include "minimal/plugins/service_registry.hpp"

using minimal::llm::DiscoveredModel;
using minimal::llm::ModelCatalogRegistry;
using minimal::provider_openai::OpenAiModelCatalog;
using minimal::provider_openai::ParseModelList;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;
using minimal::test::SilentHttpServer;

// --- The registry ------------------------------------------------------------

namespace {

struct FakeCatalog : minimal::llm::ModelCatalog {
    std::vector<DiscoveredModel> List(const minimal::llm::ProviderConfig&) const override {
        return {{"fake", 1234, nlohmann::json::object(), std::nullopt}};
    }
};

}  // namespace

TEST_CASE("ModelCatalogRegistry keys on the provider kind string", "[model_catalog]") {
    ModelCatalogRegistry registry;
    auto catalog = std::make_shared<FakeCatalog>();

    CHECK(registry.Find("openai") == nullptr);  // no catalog registered yet
    CHECK_FALSE(registry.Has("openai"));
    CHECK(registry.kinds().empty());

    CHECK(registry.Register("openai", catalog));
    CHECK(registry.Find("openai") == catalog.get());
    CHECK(registry.Has("openai"));

    // Same kind string as the provider factory registry: one `backend` value
    // selects both how to chat and how to list.
    CHECK_FALSE(registry.Register("openai", catalog));  // collision refused
    CHECK(registry.Find("openai") == catalog.get());    // first wins

    // Sorted, so diagnostics are deterministic.
    CHECK(registry.Register("anthropic", catalog));
    CHECK(registry.kinds() == std::vector<std::string>{"anthropic", "openai"});

    // A null catalog is a registration that did not happen.
    CHECK_FALSE(registry.Register("null", nullptr));
}

TEST_CASE(
    "ModelCatalogRegistry attributes a collision to both plugins, like ProviderFactoryRegistry",
    "[model_catalog][regression]") {
    // The bug: ModelCatalogRegistry's Register bool return was the whole
    // seam -- no SetAttribution/collisions(), unlike its sibling
    // ProviderFactoryRegistry. The loader could only diagnose a duplicate
    // kind via a before/after kinds() diff per plugin, which cannot see a
    // LOSING registration at all: a losing plugin's Register() silently
    // no-ops, so its own kinds_after equals its kinds_before, and the diff
    // never even runs for the kind it tried to claim. The operator got
    // silent first-wins with no diagnostic naming the second plugin.
    ModelCatalogRegistry registry;
    auto catalog = std::make_shared<FakeCatalog>();

    registry.SetAttribution("plugin-a");
    CHECK(registry.Register("openai", catalog));
    registry.ClearAttribution();

    registry.SetAttribution("plugin-b");
    CHECK_FALSE(registry.Register("openai", catalog));  // collision, refused
    registry.ClearAttribution();

    REQUIRE(registry.collisions().size() == 1);
    CHECK(registry.collisions()[0].kind == "openai");
    CHECK(registry.collisions()[0].first_plugin == "plugin-a");
    CHECK(registry.collisions()[0].second_plugin == "plugin-b");
}

// --- ParseModelList: OpenRouter shape ----------------------------------------

TEST_CASE("ParseModelList refuses nesting past the JSON depth limit", "[model_catalog]") {
    // A remote's catalog body: nesting deep enough to overflow the parser is
    // refused before parsing, the chat path's guard.
    const std::size_t depth = minimal::llm::kMaxJsonDepth + 1;
    const std::string deep = R"({"data":[)" + std::string(depth, '[') + std::string(depth, ']') +
                             "]}";
    CHECK_THROWS_WITH(ParseModelList(deep), "model list: response exceeds the JSON nesting limit");
}

TEST_CASE("ParseModelList keeps every row's metadata but the id", "[model_catalog]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "gpt-x", "object": "model", "owned_by": "openai",
         "pricing": {"prompt": "0.0000005"}, "quantization": "fp8"}
    ]})");

    REQUIRE(models.size() == 1);
    CHECK(models[0].id == "gpt-x");
    // Opaque to core, free for a future consumer: everything but the id.
    CHECK(models[0].metadata.at("pricing").at("prompt") == "0.0000005");
    CHECK(models[0].metadata.at("quantization") == "fp8");
    CHECK_FALSE(models[0].metadata.contains("id"));
}

TEST_CASE("ParseModelList: the plain protocol reads no platform's window or cap",
          "[model_catalog][invariant]") {
    // OpenAI's own rows carry neither; every spelling below is a platform's,
    // read by its dialect. Never a guessed number.
    const auto models = ParseModelList(R"({"data":[
        {"id": "a", "context_length": 8192, "top_provider": {"max_completion_tokens": 4096}},
        {"id": "b", "max_model_len": 4096},
        {"id": "c", "meta": {"n_ctx_train": 32768}},
        {"id": "d", "max_input_tokens": 1000, "max_output_tokens": 100}
    ]})");
    REQUIRE(models.size() == 4);
    for (const auto& model : models) {
        CHECK_FALSE(model.context_window_tokens.has_value());
        CHECK_FALSE(model.max_tokens.has_value());
    }
}

namespace {

// Reads "window"/"cap" off each row, and fetches <url>/extras to tag models.
class RowDialect final : public minimal::provider_openai::Dialect {
public:
    std::optional<std::int64_t> ContextWindow(const nlohmann::json& row) const override {
        if (!row.contains("window")) return std::nullopt;
        return row.at("window").get<std::int64_t>();
    }
    std::optional<int> OutputCap(const nlohmann::json& row) const override {
        if (!row.contains("cap")) return std::nullopt;
        return row.at("cap").get<int>();
    }
    void EnrichCatalog(const minimal::llm::ProviderConfig&, std::vector<DiscoveredModel>& models,
                       const minimal::ext::provider_openai::CatalogFetch& fetch) const override {
        const auto extras = nlohmann::json::parse(fetch("extras"));
        for (auto& model : models) model.metadata["extra"] = extras.value(model.id, "");
    }
};

}  // namespace

TEST_CASE("ParseModelList takes the window and cap from the dialect", "[model_catalog]") {
    const RowDialect dialect;
    const auto models = ParseModelList(R"({"data":[
        {"id": "windowed", "window": 8192, "cap": 1024},
        {"id": "bare"}
    ]})", dialect);
    REQUIRE(models.size() == 2);
    CHECK(models[0].context_window_tokens == 8192);
    CHECK(models[0].max_tokens == 1024);
    CHECK_FALSE(models[1].context_window_tokens.has_value());
    CHECK_FALSE(models[1].max_tokens.has_value());
}

TEST_CASE("ParseModelList skips entries without a usable id", "[model_catalog]") {
    // One malformed row must not take every good model down with it -- but an
    // id-less entry cannot be addressed as <provider>/<model>, so it is skipped
    // rather than served.
    const auto models = ParseModelList(R"({"data":[
        {"object": "model"},
        {"id": ""},
        {"id": 42},
        {},
        {"id": "good"}
    ]})");

    REQUIRE(models.size() == 1);
    CHECK(models[0].id == "good");
}

TEST_CASE("ParseModelList refuses bodies that are not a model list", "[model_catalog]") {
    // Refusal, not a partial list served as complete: the caller negative-caches
    // the failure, and a silent empty list would read as "backend serves
    // nothing".
    CHECK_THROWS_AS(ParseModelList("not json at all"), std::runtime_error);
    CHECK_THROWS_AS(ParseModelList(R"([{"id": "x"}])"), std::runtime_error);
    CHECK_THROWS_AS(ParseModelList(R"({"object": "list"})"), std::runtime_error);
    CHECK_THROWS_AS(ParseModelList(R"({"data": {"id": "x"}})"), std::runtime_error);
}

TEST_CASE("OpenAiModelCatalog: a dialect's enrichment fetches with the entry's headers",
          "[model_catalog]") {
    RowDialect dialect;
    minimal::plugins::ServiceRegistry services;
    services.Provide("provider-openai.dialect.rows", &dialect);
    services.Seal();
    LoopbackHttpServer server(
        {HttpResponseOf(200, "OK", "application/json", R"({"data":[{"id": "m", "window": 100}]})"),
         HttpResponseOf(200, "OK", "application/json", R"({"m": "tagged"})")});
    minimal::llm::ProviderConfig config;
    config.base_url = server.url("/v1/");
    config.dialect = "rows";
    config.headers.push_back({"x-gateway-tenant", "t1"});

    const auto models = OpenAiModelCatalog(minimal::net::HttpClient{}, &services).List(config);

    REQUIRE(models.size() == 1);
    CHECK(models[0].context_window_tokens == 100);
    CHECK(models[0].metadata.at("extra") == "tagged");
    CHECK(models[0].metadata.at("provider-openai.dialect") == "rows");
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].find("GET /v1/models ") != std::string::npos);
    CHECK(requests[1].find("GET /v1/extras ") != std::string::npos);
    // The connection's own headers reach the dialect's GET too.
    CHECK(requests[1].find("x-gateway-tenant: t1") != std::string::npos);
}

TEST_CASE("OpenAiModelCatalog: the plain protocol is one GET and tags nothing",
          "[model_catalog]") {
    LoopbackHttpServer server(
        {HttpResponseOf(200, "OK", "application/json", R"({"data":[{"id": "m"}]})")});
    minimal::llm::ProviderConfig config;
    config.base_url = server.url("/v1/");
    const auto models = OpenAiModelCatalog(minimal::net::HttpClient{}, nullptr).List(config);
    REQUIRE(models.size() == 1);
    CHECK_FALSE(models[0].metadata.contains("provider-openai.dialect"));
    CHECK(server.requests().size() == 1);
}

TEST_CASE("OpenAiModelCatalog: a listing in flight stops when the server shuts down",
          "[model_catalog][shutdown]") {
    // The exit joins a discovery refresh before the plugins go: a listing
    // left to its transport timeout held the exit that long. It is a pending
    // task (core.pending_tasks, from the services), and stops at the exit's
    // cancel: the transfer ends Cancelled, never by its timeout.
    using namespace std::chrono_literals;
    struct Fixture {
        SilentHttpServer server;
        minimal::lifetime::PendingTasks tasks;
        minimal::plugins::ServiceRegistry services;
    };
    const auto fixture = std::make_shared<Fixture>();
    fixture->services.Provide(
        minimal::lifetime::kPendingTaskServiceName,
        static_cast<minimal::lifetime::PendingTaskService*>(&fixture->tasks));
    fixture->services.Seal();
    auto listing = minimal::testing::RunInBackground([fixture] {
        minimal::llm::ProviderConfig config;
        config.base_url = fixture->server.url("/v1/");
        try {
            (void)OpenAiModelCatalog(minimal::net::HttpClient{}, &fixture->services).List(config);
        } catch (const minimal::net::HttpError& error) {
            return std::optional<minimal::net::HttpErrorKind>(error.kind());
        }
        return std::optional<minimal::net::HttpErrorKind>();
    });
    REQUIRE(fixture->server.AcceptRequest(60s));
    CHECK(fixture->tasks.Count() == 1);  // pending while it runs
    fixture->tasks.CancelAll();
    REQUIRE(listing.WaitFor(60s));
    const auto kind = listing.Get();
    REQUIRE(kind.has_value());
    CHECK(*kind == minimal::net::HttpErrorKind::Cancelled);
    CHECK(fixture->tasks.Count() == 0);
}

TEST_CASE("ListIfChanged revalidates the listing: a 304 skips the parse and the enrichment",
          "[model_catalog][conditional]") {
    // A dialect whose enrichment fetches (<url>/extras): a full listing is
    // two GETs, so a 304 that skipped the enrichment is one.
    RowDialect dialect;
    minimal::plugins::ServiceRegistry services;
    services.Provide("provider-openai.dialect.rows", &dialect);
    services.Seal();
    LoopbackHttpServer server(
        {HttpResponseOf(200, "OK", "application/json", R"({"data":[{"id": "m"}]})",
                        {"ETag: \"list-1\""}),
         HttpResponseOf(200, "OK", "application/json", R"({"m": "tagged"})"),
         HttpResponseOf(304, "Not Modified", "", "", {"ETag: \"list-1\""})});
    minimal::llm::ProviderConfig config;
    config.base_url = server.url("/v1/");
    config.dialect = "rows";
    const OpenAiModelCatalog catalog(minimal::net::HttpClient{}, &services);

    const auto first = catalog.ListIfChanged(config, {});
    CHECK_FALSE(first.not_modified);
    REQUIRE(first.models.size() == 1);
    CHECK(first.models[0].metadata.at("extra") == "tagged");
    CHECK(first.validators.etag == "\"list-1\"");
    REQUIRE(server.requests().size() == 2);  // the listing and its enrichment

    const auto second = catalog.ListIfChanged(config, first.validators);
    CHECK(second.not_modified);
    CHECK(second.models.empty());
    const auto requests = server.requests();
    REQUIRE(requests.size() == 3);  // the 304 alone: no enrichment fetch after it
    CHECK(requests[2].find("GET /v1/models ") != std::string::npos);
    CHECK(requests[2].find("If-None-Match: \"list-1\"") != std::string::npos);
}

TEST_CASE("ListIfChanged carries Last-Modified, and with nothing stored asks unconditionally",
          "[model_catalog][conditional]") {
    LoopbackHttpServer server(
        {HttpResponseOf(200, "OK", "application/json", R"({"data":[{"id": "m"}]})",
                        {"Last-Modified: Mon, 28 Dec 2026 00:00:00 GMT"}),
         HttpResponseOf(304, "Not Modified", "", "")});
    minimal::llm::ProviderConfig config;
    config.base_url = server.url("/v1/");
    const OpenAiModelCatalog catalog(minimal::net::HttpClient{}, nullptr);

    const auto first = catalog.ListIfChanged(config, {});
    CHECK(first.validators.etag.empty());
    CHECK(first.validators.last_modified == "Mon, 28 Dec 2026 00:00:00 GMT");
    const auto second = catalog.ListIfChanged(config, first.validators);
    CHECK(second.not_modified);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    // Nothing stored: no conditional header at all.
    CHECK(requests[0].find("If-None-Match") == std::string::npos);
    CHECK(requests[0].find("If-Modified-Since") == std::string::npos);
    CHECK(requests[1].find("If-Modified-Since: Mon, 28 Dec 2026 00:00:00 GMT") !=
          std::string::npos);
    CHECK(requests[1].find("If-None-Match") == std::string::npos);
}
