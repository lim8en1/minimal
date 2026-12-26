// Model catalog tests (track N): the registry rules, and ParseModelList
// against canned bodies in the shapes the three covered backends actually
// serve. The transport half of OpenAiModelCatalog is one HttpClient GET --
// framed by the loopback http_client tests, and exercised end to end (real
// backend, real URL build, real parse) by model_catalog_live_test.cpp when
// MINIMAL_LLM_BASE_URL points at a running OpenAI-shaped server.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <memory>

#include "loopback_http_server.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/policy.hpp"
#include "openai_model_catalog.hpp"
#include "openai_variant_params.hpp"

using minimal::llm::DiscoveredModel;
using minimal::llm::ModelCatalogRegistry;
using minimal::provider_openai::MergeModelInfo;
using minimal::provider_openai::OpenAiModelCatalog;
using minimal::provider_openai::ParseModelInfo;
using minimal::provider_openai::ParseModelList;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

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

TEST_CASE("ParseModelList and ParseModelInfo refuse nesting past the JSON depth limit",
          "[model_catalog]") {
    // A remote's catalog body: nesting deep enough to overflow the parser is
    // refused before parsing, the chat path's guard.
    const std::size_t depth = minimal::llm::kMaxJsonDepth + 1;
    const std::string deep = R"({"data":[)" + std::string(depth, '[') + std::string(depth, ']') +
                             "]}";
    CHECK_THROWS_WITH(ParseModelList(deep), "model list: response exceeds the JSON nesting limit");
    CHECK_THROWS_WITH(ParseModelInfo(deep), "model info: response exceeds the JSON nesting limit");
}

TEST_CASE("ParseModelList reads OpenRouter's context_length and keeps metadata",
          "[model_catalog]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "deepseek/deepseek-r1", "context_length": 163840,
         "top_provider": {"max_completion_tokens": 65536, "context_length": 163840,
                          "is_moderated": true},
         "pricing": {"prompt": "0.0000005"}, "quantization": "fp8"}
    ]})");

    REQUIRE(models.size() == 1);
    CHECK(models[0].id == "deepseek/deepseek-r1");
    REQUIRE(models[0].context_window_tokens.has_value());
    CHECK(*models[0].context_window_tokens == 163840);
    // The backend's own output cap, where it reports one.
    REQUIRE(models[0].max_tokens.has_value());
    CHECK(*models[0].max_tokens == 65536);
    // Opaque to core, free for a future consumer: everything but the id.
    CHECK(models[0].metadata.at("pricing").at("prompt") == "0.0000005");
    CHECK(models[0].metadata.at("quantization") == "fp8");
    CHECK_FALSE(models[0].metadata.contains("id"));
}

TEST_CASE("ParseModelList degrades a missing output cap to nullopt", "[model_catalog]") {
    // top_provider is OpenRouter-shaped; a plain OpenAI-shape /models body (and
    // an OpenRouter entry without the field, or with a non-positive one) must
    // yield no cap rather than a fabricated or poisoned one. "fractional-cap"
    // is a regression case: 65536.5 used to pass is_number() and get<T>()
    // silently truncated it instead of treating it as a misparse.
    const auto models = ParseModelList(R"({"data":[
        {"id": "no-top-provider", "context_length": 8192},
        {"id": "empty-top-provider", "top_provider": {}, "context_length": 8192},
        {"id": "no-cap-field", "top_provider": {"is_moderated": false}},
        {"id": "garbage-cap", "top_provider": {"max_completion_tokens": "lots"}},
        {"id": "zero-cap", "top_provider": {"max_completion_tokens": 0}},
        {"id": "negative-cap", "top_provider": {"max_completion_tokens": -5}},
        {"id": "fractional-cap", "top_provider": {"max_completion_tokens": 65536.5}}
    ]})");

    REQUIRE(models.size() == 7);
    for (const auto& model : models) {
        CHECK_FALSE(model.max_tokens.has_value());
    }
}

// --- ParseModelList: llama.cpp shape -----------------------------------------

TEST_CASE("ParseModelList reads llama.cpp's meta.n_ctx_train", "[model_catalog]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "qwen2.5-coder-32b-instruct",
         "meta": {"n_ctx_train": 32768, "n_params": 32760256128}}
    ]})");

    REQUIRE(models.size() == 1);
    CHECK(models[0].id == "qwen2.5-coder-32b-instruct");
    REQUIRE(models[0].context_window_tokens.has_value());
    CHECK(*models[0].context_window_tokens == 32768);
    CHECK(models[0].metadata.at("meta").at("n_params") == 32760256128);
}

// --- ParseModelList: vLLM shape ----------------------------------------------

TEST_CASE("ParseModelList reads vLLM's max_model_len", "[model_catalog]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "Qwen/Qwen3-32B", "max_model_len": 40960, "object": "model"}
    ]})");

    REQUIRE(models.size() == 1);
    CHECK(models[0].id == "Qwen/Qwen3-32B");
    REQUIRE(models[0].context_window_tokens.has_value());
    CHECK(*models[0].context_window_tokens == 40960);
}

// --- ParseModelList: LiteLLM-gateway shape -----------------------------------

TEST_CASE("ParseModelList reads a LiteLLM gateway's max_input_tokens/max_output_tokens",
          "[model_catalog]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "glm-5.3-flash", "object": "model", "owned_by": "openai",
         "max_input_tokens": 1050000, "max_output_tokens": 131100}
    ]})");

    REQUIRE(models.size() == 1);
    REQUIRE(models[0].context_window_tokens.has_value());
    CHECK(*models[0].context_window_tokens == 1050000);
    REQUIRE(models[0].max_tokens.has_value());
    CHECK(*models[0].max_tokens == 131100);
}

TEST_CASE("ParseModelList prefers a named window over max_input_tokens", "[model_catalog]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "both", "context_length": 16384, "max_input_tokens": 999999}
    ]})");
    REQUIRE(models.size() == 1);
    CHECK(*models[0].context_window_tokens == 16384);
}

TEST_CASE("ParseModelList refuses a non-positive or fractional max_output_tokens",
          "[model_catalog]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "neg", "max_output_tokens": 0},
        {"id": "frac", "max_output_tokens": 4096.5}
    ]})");
    REQUIRE(models.size() == 2);
    CHECK_FALSE(models[0].max_tokens.has_value());
    CHECK_FALSE(models[1].max_tokens.has_value());
}

// --- ParseModelList: degradation and refusal ---------------------------------

TEST_CASE("ParseModelList degrades a missing window to nullopt, never a guess",
          "[model_catalog][invariant]") {
    // A model without any window field must not fabricate one: the alternative
    // is compaction firing against a made-up number.
    // Regression: "context_length": 131072.9 used to pass is_number() and
    // get<int64_t>() silently truncated it to 131072 instead of treating a
    // fractional value the same as any other misparse.
    const auto models = ParseModelList(R"({"data":[
        {"id": "bare"},
        {"id": "bad-window", "context_length": "unknown"},
        {"id": "null-window", "context_length": null},
        {"id": "fractional-window", "context_length": 131072.9}
    ]})");

    REQUIRE(models.size() == 4);
    for (const auto& model : models) {
        CHECK_FALSE(model.context_window_tokens.has_value());
    }
}

TEST_CASE("ParseModelList keeps a windowed model beside an unwindowed one",
          "[model_catalog]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "no-window"},
        {"id": "windowed", "context_length": 8192}
    ]})");

    REQUIRE(models.size() == 2);
    CHECK_FALSE(models[0].context_window_tokens.has_value());
    CHECK(*models[1].context_window_tokens == 8192);
}

TEST_CASE("ParseModelList skips entries without a usable id", "[model_catalog]") {
    // One malformed row must not take every good model down with it -- but an
    // id-less entry cannot be addressed as <provider>/<model>, so it is skipped
    // rather than served.
    const auto models = ParseModelList(R"({"data":[
        {"context_length": 4096},
        {"id": "", "context_length": 4096},
        {"id": 42},
        {},
        {"id": "good", "context_length": 4096}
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

// --- AdvertisedEfforts: the reasoning-ladder reader --------------------------

TEST_CASE("AdvertisedEfforts reads OpenRouter's reasoning.supported_efforts",
          "[model_catalog][variants]") {
    // glm-5.3-flash's live shape (fetched 2025-09-15): full reasoning object.
    const auto efforts = minimal::llm::AdvertisedEfforts(nlohmann::json::parse(
        R"({"reasoning": {"mandatory": true, "default_enabled": true,
                           "supported_efforts": ["max", "high", "low"]}})"));
    REQUIRE(efforts.size() == 3);
    CHECK(efforts[0] == "max");
    CHECK(efforts[1] == "high");
    CHECK(efforts[2] == "low");
}

TEST_CASE("AdvertisedEfforts: a toggle-only reasoning object is no ladder",
          "[model_catalog][variants]") {
    // 102 of 443 live OpenRouter entries carry {"mandatory": ...} with no
    // supported_efforts -- reasoning exists, effort does not.
    CHECK(minimal::llm::AdvertisedEfforts(
              nlohmann::json::parse(R"({"reasoning": {"mandatory": false}})"))
              .empty());
    CHECK(minimal::llm::AdvertisedEfforts(nlohmann::json::parse(
              R"({"reasoning": {"mandatory": false, "default_enabled": true}})"))
              .empty());
}

TEST_CASE("AdvertisedEfforts reads models.dev's normalized reasoning_options",
          "[model_catalog][variants]") {
    // The shape a Models.dev-style catalog plugin would feed (the convention
    // is already in the deferred table); effort and budget records mix.
    const auto efforts = minimal::llm::AdvertisedEfforts(nlohmann::json::parse(
        R"({"reasoning_options": [{"type": "toggle"},
                                   {"type": "budget_tokens", "min": 1024},
                                   {"type": "effort", "values": ["low", "medium", "high"]}]})"));
    REQUIRE(efforts.size() == 3);
    CHECK(efforts[0] == "low");
    CHECK(efforts[2] == "high");
}

TEST_CASE("AdvertisedEfforts degrades every malformed shape to empty",
          "[model_catalog][variants][invariant]") {
    // The MaxCompletionTokens posture: a hostile or foreign metadata body
    // yields "no variants", never a guess.
    CHECK(minimal::llm::AdvertisedEfforts(nlohmann::json::object()).empty());
    CHECK(minimal::llm::AdvertisedEfforts(nlohmann::json::parse(R"({"reasoning": "yes"})")).empty());
    CHECK(minimal::llm::AdvertisedEfforts(nlohmann::json::parse(R"({"reasoning": null})")).empty());
    CHECK(minimal::llm::AdvertisedEfforts(
              nlohmann::json::parse(R"({"reasoning": {"supported_efforts": "high"}})"))
              .empty());
    CHECK(minimal::llm::AdvertisedEfforts(
              nlohmann::json::parse(R"({"reasoning": {"supported_efforts": [1, 2]}})"))
              .empty());
    CHECK(minimal::llm::AdvertisedEfforts(
              nlohmann::json::parse(R"({"reasoning": {"supported_efforts": []}})"))
              .empty());
    CHECK(minimal::llm::AdvertisedEfforts(
              nlohmann::json::parse(R"({"reasoning_options": "low"})"))
              .empty());
}

TEST_CASE("provider-openai reads a LiteLLM /model/info row as the ladder", "[model_catalog][variants]") {
    // The backend's own shape: read by its plugin, not core (core reads only
    // the cross-provider catalogs, and must not see this one at all).
    const minimal::provider_openai::OpenAiVariantParams params;
    const auto efforts = [&params](const char* info) {
        return params
            .AdvertisedEfforts(nlohmann::json{{"model_info", nlohmann::json::parse(info)}})
            .value_or(std::vector<std::string>{"<not ours>"});
    };
    // supports_reasoning grants the standard ladder...
    CHECK(efforts(R"({"supports_reasoning": true})") ==
          std::vector<std::string>{"low", "medium", "high"});
    // ...the per-level flags add the model-specific rungs or withdraw one...
    CHECK(efforts(R"({"supports_reasoning": true, "supports_xhigh_reasoning_effort": true,
                      "supports_none_reasoning_effort": true,
                      "supports_medium_reasoning_effort": false})") ==
          std::vector<std::string>{"none", "low", "high", "xhigh"});
    // ...an explicit false is no ladder...
    CHECK(efforts(R"({"supports_reasoning": false, "supports_xhigh_reasoning_effort": true})").empty());
    // ...and a row with no boolean supports_reasoning (null: LiteLLM's "no
    // data") is not this backend's answer, so core's cross-provider reader
    // still runs for the model.
    CHECK(efforts(R"({"supports_reasoning": null, "supports_low_reasoning_effort": null})") ==
          std::vector<std::string>{"<not ours>"});
    CHECK(efforts(R"({"supports_xhigh_reasoning_effort": true})") ==
          std::vector<std::string>{"<not ours>"});
    CHECK(efforts(R"({"supports_reasoning": "yes"})") == std::vector<std::string>{"<not ours>"});
    CHECK_FALSE(params.AdvertisedEfforts(nlohmann::json::parse(R"({"model_info": [1]})")));
    CHECK(minimal::llm::AdvertisedEfforts(
              nlohmann::json{{"model_info", {{"supports_reasoning", true}}}})
              .empty());
}

TEST_CASE("provider-openai sends an advertised rung verbatim, the rest the generic way",
          "[model_catalog][variants]") {
    // Regression: @none sent "minimal" (which the model may not take) and
    // @xhigh/@max sent "high" -- duplicates of @high under other names.
    const minimal::provider_openai::OpenAiVariantParams params;
    const nlohmann::json metadata = {{"model_info", {{"supports_reasoning", true},
                                                     {"supports_none_reasoning_effort", true},
                                                     {"supports_xhigh_reasoning_effort", true}}}};
    CHECK(params.DeriveParameters("none", std::nullopt, metadata)->first ==
          nlohmann::json{{"reasoning_effort", "none"}});
    CHECK(params.DeriveParameters("xhigh", std::nullopt, metadata)->first ==
          nlohmann::json{{"reasoning_effort", "xhigh"}});
    CHECK_FALSE(params.DeriveParameters("max", std::nullopt, metadata));   // not advertised
    CHECK_FALSE(params.DeriveParameters("high", std::nullopt, nlohmann::json::object()));
}

// --- /model/info: the LiteLLM-proxy enrichment --------------------------------

TEST_CASE("ParseModelInfo keys each row's model_info by model_name", "[model_catalog]") {
    const auto info = ParseModelInfo(R"({"data":[
        {"model_name": "reasoner", "model_info": {"supports_reasoning": true,
                                                  "input_cost_per_token": 3e-06}},
        {"model_info": {"supports_reasoning": true}},
        {"model_name": "", "model_info": {}},
        {"model_name": 42, "model_info": {}},
        {"model_name": "no-info"},
        "junk"
    ]})");
    REQUIRE(info.size() == 1);
    CHECK(info.at("reasoner").at("input_cost_per_token") == 3e-06);

    CHECK_THROWS_AS(ParseModelInfo("not json"), std::runtime_error);
    CHECK_THROWS_AS(ParseModelInfo(R"({"object": "list"})"), std::runtime_error);
    CHECK_THROWS_AS(ParseModelInfo(R"({"data": 42})"), std::runtime_error);
}

TEST_CASE("MergeModelInfo enriches listed ids only, the listing's numbers standing",
          "[model_catalog]") {
    auto models = ParseModelList(R"({"data":[
        {"id": "listed", "max_input_tokens": 1050000},
        {"id": "bare", "max_model_len": 4096}
    ]})");
    auto info = ParseModelInfo(R"({"data":[
        {"model_name": "listed", "model_info": {"supports_reasoning": true,
                                                "max_input_tokens": 1}},
        {"model_name": "not-listed", "model_info": {"supports_reasoning": true}}
    ]})");

    CHECK(MergeModelInfo(models, std::move(info)) == 1);
    REQUIRE(models.size() == 2);
    CHECK(*models[0].context_window_tokens == 1050000);
    CHECK(models[0].metadata.at("model_info").at("supports_reasoning") == true);
    CHECK(minimal::provider_openai::OpenAiVariantParams().AdvertisedEfforts(models[0].metadata)->size() ==
          3);
    CHECK_FALSE(models[1].metadata.contains("model_info"));
}

TEST_CASE("MergeModelInfo fills the window and cap the listing left out", "[model_catalog]") {
    // Without the gap-fill, compaction stayed off for a model whose window
    // the /model/info row had in hand.
    auto models = ParseModelList(R"({"data":[{"id": "gap"}, {"id": "full", "max_model_len": 4096}]})");
    auto info = ParseModelInfo(R"({"data":[
        {"model_name": "gap", "model_info": {"max_input_tokens": 200000, "max_output_tokens": 64000}},
        {"model_name": "full", "model_info": {"max_input_tokens": 1, "max_output_tokens": 8}},
        {"model_name": "gap", "model_info": {"max_input_tokens": 5}}
    ]})");
    CHECK(MergeModelInfo(models, std::move(info)) == 2);
    REQUIRE(models[0].context_window_tokens.has_value());
    CHECK(*models[0].context_window_tokens == 200000);   // the first row of a repeated name stands
    CHECK(models[0].max_tokens == 64000);
    CHECK(*models[1].context_window_tokens == 4096);     // the listing's own number stands
    CHECK(models[1].max_tokens == 8);                    // ...but a gap it left is filled
}

namespace {

constexpr const char* kGatewayModels =
    R"({"data":[{"id": "reasoner", "max_input_tokens": 200000, "max_output_tokens": 64000}]})";
constexpr const char* kGatewayInfo =
    R"({"data":[{"model_name": "reasoner", "model_info": {"supports_reasoning": true}}]})";

minimal::llm::ProviderConfig GatewayConfig(const LoopbackHttpServer& server, bool model_info) {
    minimal::llm::ProviderConfig config;
    config.base_url = server.url("/v1/");
    if (model_info) config.dialect = "litellm";  // the dialect that fetches /model/info
    config.headers.push_back({"x-gateway-tenant", "t1"});
    return config;
}

}  // namespace

TEST_CASE("OpenAiModelCatalog: model_info adds a second GET whose rows ride the metadata",
          "[model_catalog]") {
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", kGatewayModels),
                               HttpResponseOf(200, "OK", "application/json", kGatewayInfo)});
    const auto models =
        OpenAiModelCatalog(minimal::net::HttpClient{}).List(GatewayConfig(server, true));

    REQUIRE(models.size() == 1);
    CHECK(models[0].metadata.at("model_info").at("supports_reasoning") == true);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].find("GET /v1/models ") != std::string::npos);
    CHECK(requests[1].find("GET /v1/model/info ") != std::string::npos);
    // The connection's own headers reach the info GET too.
    CHECK(requests[1].find("x-gateway-tenant: t1") != std::string::npos);
}

TEST_CASE("OpenAiModelCatalog: a failed /model/info leaves the listing standing",
          "[model_catalog]") {
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", kGatewayModels),
                               HttpResponseOf(404, "Not Found", "application/json",
                                              R"({"detail": "Not Found"})")});
    const auto models =
        OpenAiModelCatalog(minimal::net::HttpClient{}).List(GatewayConfig(server, true));
    REQUIRE(models.size() == 1);
    CHECK(*models[0].context_window_tokens == 200000);
    CHECK_FALSE(models[0].metadata.contains("model_info"));
}

TEST_CASE("OpenAiModelCatalog: without model_info there is one GET", "[model_catalog]") {
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", kGatewayModels)});
    const auto models =
        OpenAiModelCatalog(minimal::net::HttpClient{}).List(GatewayConfig(server, false));
    REQUIRE(models.size() == 1);
    CHECK(server.requests().size() == 1);
}
