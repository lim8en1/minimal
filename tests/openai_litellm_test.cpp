// openai-litellm: a LiteLLM proxy's dialect of provider-openai -- the
// /model/info enrichment, its effort ladder and its error shape, through the
// host's real catalog, variant params and error classifier.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "loopback_http_server.hpp"
#include "minimal/llm/json_policy.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/policy.hpp"
#include "minimal/llm/provider_config.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai-litellm/litellm_dialect.hpp"
#include "openai_error_mapping.hpp"
#include "openai_model_catalog.hpp"
#include "openai_variant_params.hpp"

using namespace minimal;
using minimal::openai_litellm::LiteLlmDialect;
using minimal::openai_litellm::MergeModelInfo;
using minimal::openai_litellm::ParseModelInfo;
using minimal::provider_openai::OpenAiModelCatalog;
using minimal::provider_openai::ParseModelList;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

namespace {

const LiteLlmDialect kDialect;

struct Loaded {
    LiteLlmDialect dialect;
    plugins::ServiceRegistry services;
    Loaded() {
        services.Provide("provider-openai.dialect.litellm", &dialect);
        services.Seal();
    }
};

}  // namespace

// --- the listing -------------------------------------------------------------------

TEST_CASE("litellm: the listing's max_input_tokens/max_output_tokens", "[openai_litellm]") {
    const auto models = ParseModelList(R"({"data":[
        {"id": "glm-5.3-flash", "object": "model", "owned_by": "openai",
         "max_input_tokens": 1050000, "max_output_tokens": 131100},
        {"id": "neg", "max_input_tokens": 0, "max_output_tokens": 0},
        {"id": "frac", "max_input_tokens": 8192.5, "max_output_tokens": 4096.5}
    ]})", kDialect);

    REQUIRE(models.size() == 3);
    CHECK(models[0].context_window_tokens == 1050000);
    CHECK(models[0].max_tokens == 131100);
    for (std::size_t i = 1; i < models.size(); ++i) {
        CHECK_FALSE(models[i].context_window_tokens.has_value());
        CHECK_FALSE(models[i].max_tokens.has_value());
    }
}

// --- /model/info -------------------------------------------------------------------

TEST_CASE("litellm: ParseModelInfo keys each row's model_info by model_name", "[openai_litellm]") {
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
    // A remote's body: nesting past the limit is refused before parsing.
    const std::size_t depth = llm::kMaxJsonDepth + 1;
    const std::string deep = R"({"data":[)" + std::string(depth, '[') + std::string(depth, ']') +
                             "]}";
    CHECK_THROWS_WITH(ParseModelInfo(deep), "model info: response exceeds the JSON nesting limit");
}

TEST_CASE("litellm: MergeModelInfo enriches listed ids only, the listing's numbers standing",
          "[openai_litellm]") {
    auto models = ParseModelList(R"({"data":[
        {"id": "listed", "max_input_tokens": 1050000},
        {"id": "bare"}
    ]})", kDialect);
    auto info = ParseModelInfo(R"({"data":[
        {"model_name": "listed", "model_info": {"supports_reasoning": true,
                                                "max_input_tokens": 1}},
        {"model_name": "not-listed", "model_info": {"supports_reasoning": true}}
    ]})");

    CHECK(MergeModelInfo(models, std::move(info)) == 1);
    REQUIRE(models.size() == 2);
    CHECK(*models[0].context_window_tokens == 1050000);
    CHECK(models[0].metadata.at("model_info").at("supports_reasoning") == true);
    CHECK(kDialect.EffortLadder(models[0].metadata)->size() == 3);
    CHECK_FALSE(models[1].metadata.contains("model_info"));
}

TEST_CASE("litellm: MergeModelInfo fills the window and cap the listing left out",
          "[openai_litellm]") {
    // Without the gap-fill, compaction stayed off for a model whose window
    // the /model/info row had in hand.
    auto models = ParseModelList(
        R"({"data":[{"id": "gap"}, {"id": "full", "max_input_tokens": 4096}]})", kDialect);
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

llm::ProviderConfig GatewayConfig(const LoopbackHttpServer& server) {
    llm::ProviderConfig config;
    config.base_url = server.url("/v1/");
    config.dialect = "litellm";
    config.headers.push_back({"x-gateway-tenant", "t1"});
    return config;
}

}  // namespace

TEST_CASE("litellm: discovery's second GET, whose rows ride the metadata and give the ladder",
          "[openai_litellm][variants]") {
    Loaded loaded;
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", kGatewayModels),
                               HttpResponseOf(200, "OK", "application/json", kGatewayInfo)});
    const auto models =
        OpenAiModelCatalog(net::HttpClient{}, &loaded.services).List(GatewayConfig(server));

    REQUIRE(models.size() == 1);
    CHECK(models[0].metadata.at("model_info").at("supports_reasoning") == true);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].find("GET /v1/models ") != std::string::npos);
    CHECK(requests[1].find("GET /v1/model/info ") != std::string::npos);
    // The connection's own headers reach the info GET too.
    CHECK(requests[1].find("x-gateway-tenant: t1") != std::string::npos);

    // provider-openai's variant params find this dialect through the model.
    const provider_openai::OpenAiVariantParams variants(&loaded.services);
    CHECK(variants.AdvertisedEfforts(models[0].metadata) ==
          std::vector<std::string>{"low", "medium", "high"});
}

TEST_CASE("litellm: a failed /model/info leaves the listing standing", "[openai_litellm]") {
    Loaded loaded;
    LoopbackHttpServer server({HttpResponseOf(200, "OK", "application/json", kGatewayModels),
                               HttpResponseOf(404, "Not Found", "application/json",
                                              R"({"detail": "Not Found"})")});
    const auto models =
        OpenAiModelCatalog(net::HttpClient{}, &loaded.services).List(GatewayConfig(server));
    REQUIRE(models.size() == 1);
    CHECK(*models[0].context_window_tokens == 200000);
    CHECK_FALSE(models[0].metadata.contains("model_info"));
}

// --- the effort ladder ---------------------------------------------------------------

TEST_CASE("litellm: a /model/info row is the ladder", "[openai_litellm][variants]") {
    const auto efforts = [](const char* info) {
        return kDialect.EffortLadder(nlohmann::json{{"model_info", nlohmann::json::parse(info)}})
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
    // data") is not this backend's answer, so a metadata catalog's ladder
    // still applies to the model.
    CHECK(efforts(R"({"supports_reasoning": null, "supports_low_reasoning_effort": null})") ==
          std::vector<std::string>{"<not ours>"});
    CHECK(efforts(R"({"supports_xhigh_reasoning_effort": true})") ==
          std::vector<std::string>{"<not ours>"});
    CHECK(efforts(R"({"supports_reasoning": "yes"})") == std::vector<std::string>{"<not ours>"});
    CHECK_FALSE(kDialect.EffortLadder(nlohmann::json::parse(R"({"model_info": [1]})")));
}

TEST_CASE("litellm: an advertised rung is sent verbatim, the rest the generic way",
          "[openai_litellm][variants]") {
    // Regression: @none sent "minimal" (which the model may not take) and
    // @xhigh/@max sent "high" -- duplicates of @high under other names.
    Loaded loaded;
    const provider_openai::OpenAiVariantParams params(&loaded.services);
    const nlohmann::json metadata = {{"provider-openai.dialect", "litellm"},
                                     {"model_info", {{"supports_reasoning", true},
                                                     {"supports_none_reasoning_effort", true},
                                                     {"supports_xhigh_reasoning_effort", true}}}};
    llm::ProviderConfig entry;
    entry.dialect = "litellm";
    CHECK(params.DeriveParameters("none", std::nullopt, metadata, entry)->first ==
          nlohmann::json{{"reasoning_effort", "none"}});
    CHECK(params.DeriveParameters("xhigh", std::nullopt, metadata, entry)->first ==
          nlohmann::json{{"reasoning_effort", "xhigh"}});
    CHECK_FALSE(params.DeriveParameters("max", std::nullopt, metadata, entry));  // not advertised
    CHECK_FALSE(params.DeriveParameters("high", std::nullopt, nlohmann::json::object(), entry));
}

TEST_CASE("litellm: a response schema rides beside tools, the upstream's to refuse",
          "[openai_litellm][response_schema]") {
    CHECK(kDialect.StructuredOutputs() == minimal::llm::ResponseSchemaSupport::kWithTools);
}
