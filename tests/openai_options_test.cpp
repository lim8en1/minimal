// provider-openai's providers.json "dialect" and "options": the parse-time
// validation (its translator) and what each value changes on the wire.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "loopback_http_server.hpp"
#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/net/http_client.hpp"
#include "openai_model_catalog.hpp"
#include "openai_options.hpp"
#include "openai_provider.hpp"

using namespace minimal;
using Catch::Matchers::ContainsSubstring;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

namespace {

// providers.json through the real parse, with provider-openai's validator
// registered as the plugin registers it.
config::ProvidersConfig Parse(const nlohmann::json& doc) {
    config::ProviderConfigExtensions extensions;
    extensions.AddTranslator(std::make_shared<provider_openai::OpenAiEntryValidator>());
    return config::ParseProvidersConfig(doc, {}, &extensions);
}

nlohmann::json Entry(const nlohmann::json& extra) {
    nlohmann::json entry = {{"backend", "openai"},
                            {"url", "https://openrouter.ai/api/v1"},
                            {"models", {{"glm", nlohmann::json::object()}}}};
    for (const auto& [key, value] : extra.items()) entry[key] = value;
    return {{"providers", {{"router", entry}}}};
}

llm::ProviderConfig ConfigOf(const nlohmann::json& doc) {
    const auto config = Parse(doc);
    const auto model = config.Resolve(config::ModelRef{"router", "glm"});
    REQUIRE(model != nullptr);
    return model->provider;
}

std::map<std::string, std::string> HeaderMap(const llm::ProviderConfig& config) {
    const auto headers = provider_openai::EntryHeaders(config);
    return {headers.begin(), headers.end()};
}

const std::map<std::string, std::string> kAttribution = {
    {"HTTP-Referer", "https://lim8en1.github.io/minimal/"},
    {"X-OpenRouter-Title", "minimal"},
    {"X-OpenRouter-Categories", "cli-agent,personal-agent"},
};

}  // namespace

TEST_CASE("an openai entry's known dialects and options parse", "[openai_options]") {
    const auto plain = ConfigOf(Entry({{"options", {{"max_tokens_field", "max_completion_tokens"}}}}));
    CHECK(plain.dialect.empty());
    CHECK(provider_openai::MaxTokensField(plain) == "max_completion_tokens");

    const auto router =
        ConfigOf(Entry({{"dialect", "openrouter"}, {"options", {{"app_id", true}}}}));
    CHECK(router.dialect == "openrouter");
    CHECK(provider_openai::MaxTokensField(router) == "max_tokens");  // the default

    CHECK(ConfigOf(Entry({{"dialect", "litellm"}})).dialect == "litellm");
    // A "//" key is a comment, in options as in every config file.
    CHECK_NOTHROW(ConfigOf(Entry({{"options", {{"//", "why"}}}})));
}

TEST_CASE("an openai entry's unknown dialect or option is a parse error naming the entry",
          "[openai_options]") {
    const auto fails_with = [](const nlohmann::json& extra, const char* needle) {
        CAPTURE(extra.dump());
        try {
            (void)Parse(Entry(extra));
            FAIL("expected a parse error");
        } catch (const std::exception& error) {
            const std::string message = error.what();
            CHECK_THAT(message, ContainsSubstring("provider 'router'"));
            CHECK_THAT(message, ContainsSubstring(needle));
        }
    };
    fails_with({{"dialect", "vllm"}}, "dialect 'vllm' is not one the openai backend knows "
                                      "(available: litellm, openrouter");
    fails_with({{"options", {{"max_token_field", "max_tokens"}}}},
               "options.max_token_field: unknown option (known for this entry: max_tokens_field)");
    fails_with({{"options", {{"max_tokens_field", "max_completions_tokens"}}}},
               "options.max_tokens_field: must be");
    fails_with({{"options", {{"max_tokens_field", 5}}}}, "options.max_tokens_field: must be");
    // An option of a dialect the entry did not select is refused, not ignored.
    fails_with({{"options", {{"app_id", true}}}}, "options.app_id: is an option of the openrouter "
                                                  "dialect");
    fails_with({{"dialect", "litellm"}, {"options", {{"app_id", true}}}},
               "options.app_id: is an option of the openrouter dialect");
    // "app_id" suggests a string; a typo'd value fails here, not as a missing
    // header on the wire.
    fails_with({{"dialect", "openrouter"}, {"options", {{"app_id", "minimal"}}}},
               "options.app_id: must be a boolean");
    fails_with({{"dialect", "openrouter"}, {"options", {{"cache", true}}}},
               "known for this entry: max_tokens_field, app_id");
}

TEST_CASE("the openai validator leaves other backends' entries to them", "[openai_options]") {
    nlohmann::json entry = {{"backend", "anthropic"},
                            {"options", {{"anything", true}}},
                            {"dialect", "whatever"}};
    CHECK_NOTHROW(provider_openai::ValidateOpenAiEntry(entry, "provider 'a'"));
    // Shapes core rejects are core's to name: no second, different message.
    nlohmann::json odd = {{"backend", "openai"}, {"dialect", 5}, {"options", "x"}};
    CHECK_NOTHROW(provider_openai::ValidateOpenAiEntry(odd, "provider 'o'"));
}

TEST_CASE("openrouter's app_id adds the attribution headers on every request surface",
          "[openai_options][attribution]") {
    const auto config =
        ConfigOf(Entry({{"dialect", "openrouter"}, {"options", {{"app_id", true}}}}));
    CHECK(HeaderMap(config) == kAttribution);
    // The entry's own connection carries nothing extra: the headers are the
    // plugin's, added per request.
    CHECK(config.headers.empty());

    // Chat and discovery both send them.
    LoopbackHttpServer server(
        {HttpResponseOf(200, "OK", "application/json", R"({"data":[{"id":"glm"}]})"),
         HttpResponseOf(200, "OK", "application/json",
                        R"({"id":"c","model":"glm","choices":[{"message":{"role":"assistant",)"
                        R"("content":"ok"},"finish_reason":"stop"}]})")});
    llm::ProviderConfig live = config;
    live.base_url = server.url("/v1");
    (void)provider_openai::OpenAiModelCatalog(net::HttpClient{}).List(live);
    std::vector<llm::Message> messages{llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}};
    llm::ChatRequest request;
    request.model = "glm";
    request.messages = messages;
    (void)provider_openai::OpenAiProvider(live).Complete(request);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    for (const auto& sent : requests) {
        CHECK_THAT(sent, ContainsSubstring("HTTP-Referer: https://lim8en1.github.io/minimal/"));
        CHECK_THAT(sent, ContainsSubstring("X-OpenRouter-Title: minimal"));
        CHECK_THAT(sent, ContainsSubstring("X-OpenRouter-Categories: cli-agent,personal-agent"));
    }
}

TEST_CASE("explicit headers win over the app_id attribution, per name",
          "[openai_options][attribution]") {
    // The native-keys-always-win rule: an operator who sets their own title
    // (rebranding) keeps it and still receives the other synthesized headers.
    // Header names are case-insensitive, and the legacy X-Title counts as the
    // title too -- either must suppress ours rather than send two titles.
    for (const char* title_name : {"X-OpenRouter-Title", "x-openrouter-title", "X-Title"}) {
        CAPTURE(title_name);
        const auto config = ConfigOf(Entry({{"dialect", "openrouter"},
                                            {"options", {{"app_id", true}}},
                                            {"headers", {{title_name, "my-own-app"}}}}));
        CHECK(HeaderMap(config) == std::map<std::string, std::string>{
                                       {title_name, "my-own-app"},
                                       {"HTTP-Referer", "https://lim8en1.github.io/minimal/"},
                                       {"X-OpenRouter-Categories", "cli-agent,personal-agent"},
                                   });
    }
}

TEST_CASE("app_id false, absent, or without the openrouter dialect adds nothing",
          "[openai_options][attribution]") {
    CHECK(HeaderMap(ConfigOf(Entry({{"dialect", "openrouter"}, {"options", {{"app_id", false}}}})))
              .empty());
    CHECK(HeaderMap(ConfigOf(Entry({{"dialect", "openrouter"}}))).empty());
    // Built by hand, past the validator: the dialect decides, not the key.
    llm::ProviderConfig stray;
    stray.options = {{"app_id", true}};
    CHECK(HeaderMap(stray).empty());
}

TEST_CASE("the litellm dialect turns on the /model/info fetch", "[openai_options]") {
    CHECK(provider_openai::FetchesModelInfo(ConfigOf(Entry({{"dialect", "litellm"}}))));
    CHECK_FALSE(provider_openai::FetchesModelInfo(ConfigOf(Entry({{"dialect", "openrouter"}}))));
    CHECK_FALSE(provider_openai::FetchesModelInfo(ConfigOf(Entry(nlohmann::json::object()))));
}
