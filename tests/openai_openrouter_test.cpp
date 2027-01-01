// openai-openrouter: OpenRouter's dialect of provider-openai, through the
// host's real request builder, parsers, error classifier and catalog.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "loopback_http_server.hpp"
#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/llm/provider_config.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai-openrouter/openrouter_dialect.hpp"
#include "openai-openrouter/policy.hpp"
#include "openai_error_mapping.hpp"
#include "openai_model_catalog.hpp"
#include "openai_options.hpp"
#include "openai_provider.hpp"
#include "openai_request.hpp"
#include "openai_response.hpp"
#include "openai_stream_reassembler.hpp"
#include "openai_variant_params.hpp"

using namespace minimal;
using Catch::Matchers::ContainsSubstring;
using minimal::openai_openrouter::OpenRouterDialect;
using minimal::openai_openrouter::SessionIdRoutingValue;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

namespace {

const OpenRouterDialect kDialect;

// ChatRequest BORROWS its messages: the pair keeps them alive together.
struct Fixture {
    std::vector<llm::Message> messages;
    llm::ChatRequest request;

    explicit Fixture(std::vector<llm::Message> m) : messages(std::move(m)) {
        request.messages = messages;
        request.model = "anthropic/claude-sonnet-5.5";
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
};

std::vector<llm::Message> Hi() { return {llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}}; }

std::string Body(const llm::ChatRequest& request) {
    return provider_openai::BuildRequestBody(request, /*stream=*/false, "max_tokens", kDialect);
}

std::size_t Occurrences(const std::string& text, const std::string& needle) {
    std::size_t count = 0;
    for (std::size_t pos = text.find(needle); pos != std::string::npos;
         pos = text.find(needle, pos + 1)) {
        ++count;
    }
    return count;
}

// The registry with this dialect Provided, as the plugin does.
struct Loaded {
    OpenRouterDialect dialect;
    plugins::ServiceRegistry services;
    Loaded() {
        services.Provide("provider-openai.dialect.openrouter", &dialect);
        services.Seal();
    }
};

config::ProvidersConfig Parse(const nlohmann::json& doc, const plugins::ServiceRegistry* services) {
    config::ProviderConfigExtensions extensions;
    extensions.AddTranslator(std::make_shared<provider_openai::OpenAiEntryValidator>(services));
    return config::ParseProvidersConfig(doc, {}, &extensions);
}

nlohmann::json Entry(const nlohmann::json& extra) {
    nlohmann::json entry = {{"backend", "openai"},
                            {"url", "https://openrouter.ai/api/v1"},
                            {"dialect", "openrouter"},
                            {"models", {{"glm", nlohmann::json::object()}}}};
    for (const auto& [key, value] : extra.items()) entry[key] = value;
    return {{"providers", {{"router", entry}}}};
}

llm::ProviderConfig ConfigOf(const nlohmann::json& doc, const plugins::ServiceRegistry* services) {
    const auto config = Parse(doc, services);
    const auto model = config.Resolve(config::ModelRef{"router", "glm"});
    REQUIRE(model != nullptr);
    return model->provider;
}

std::map<std::string, std::string> HeaderMap(const llm::ProviderConfig& config) {
    const auto headers = provider_openai::EntryHeaders(config, kDialect);
    return {headers.begin(), headers.end()};
}

const std::map<std::string, std::string> kAttribution = {
    {"HTTP-Referer", "https://lim8en1.github.io/minimal/"},
    {"X-OpenRouter-Title", "minimal"},
    {"X-OpenRouter-Categories", "cli-agent,personal-agent"},
};

}  // namespace

// --- options and attribution ---------------------------------------------------

TEST_CASE("openrouter: app_id is its option, a boolean", "[openai_openrouter]") {
    Loaded loaded;
    CHECK_NOTHROW(ConfigOf(Entry({{"options", {{"app_id", true}}}}), &loaded.services));
    CHECK_THROWS_WITH(Parse(Entry({{"options", {{"app_id", "minimal"}}}}), &loaded.services),
                      ContainsSubstring("provider 'router': options.app_id: must be a boolean"));
    // Without the dialect selected, the host names the dialect that owns it.
    nlohmann::json plain = Entry({{"options", {{"app_id", true}}}});
    plain["providers"]["router"].erase("dialect");
    CHECK_THROWS_WITH(Parse(plain, &loaded.services),
                      ContainsSubstring("options.app_id: is an option of the openrouter dialect"));
}

TEST_CASE("openrouter: app_id adds the attribution headers on every request surface",
          "[openai_openrouter][attribution]") {
    Loaded loaded;
    const auto config = ConfigOf(Entry({{"options", {{"app_id", true}}}}), &loaded.services);
    CHECK(HeaderMap(config) == kAttribution);
    // The entry's own connection carries nothing extra: the headers are the
    // dialect's, added per request.
    CHECK(config.headers.empty());

    // Chat and discovery both send them.
    LoopbackHttpServer server(
        {HttpResponseOf(200, "OK", "application/json", R"({"data":[{"id":"glm"}]})"),
         HttpResponseOf(200, "OK", "application/json",
                        R"({"id":"c","model":"glm","choices":[{"message":{"role":"assistant",)"
                        R"("content":"ok"},"finish_reason":"stop"}]})")});
    llm::ProviderConfig live = config;
    live.base_url = server.url("/v1");
    (void)provider_openai::OpenAiModelCatalog(net::HttpClient{}, &loaded.services).List(live);
    Fixture fixture(Hi());
    (void)provider_openai::OpenAiProvider(live, loaded.dialect).Complete(fixture.request);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    for (const auto& sent : requests) {
        CHECK_THAT(sent, ContainsSubstring("HTTP-Referer: https://lim8en1.github.io/minimal/"));
        CHECK_THAT(sent, ContainsSubstring("X-OpenRouter-Title: minimal"));
        CHECK_THAT(sent, ContainsSubstring("X-OpenRouter-Categories: cli-agent,personal-agent"));
    }
}

TEST_CASE("openrouter: explicit headers win over the app_id attribution, per name",
          "[openai_openrouter][attribution]") {
    // The native-keys-always-win rule: an operator who sets their own title
    // (rebranding) keeps it and still receives the other synthesized headers.
    // Header names are case-insensitive, and the legacy X-Title counts as the
    // title too -- either must suppress ours rather than send two titles.
    Loaded loaded;
    for (const char* title_name : {"X-OpenRouter-Title", "x-openrouter-title", "X-Title"}) {
        CAPTURE(title_name);
        const auto config = ConfigOf(Entry({{"options", {{"app_id", true}}},
                                            {"headers", {{title_name, "my-own-app"}}}}),
                                     &loaded.services);
        CHECK(HeaderMap(config) == std::map<std::string, std::string>{
                                       {title_name, "my-own-app"},
                                       {"HTTP-Referer", "https://lim8en1.github.io/minimal/"},
                                       {"X-OpenRouter-Categories", "cli-agent,personal-agent"},
                                   });
    }
}

TEST_CASE("openrouter: app_id false or absent adds nothing", "[openai_openrouter][attribution]") {
    Loaded loaded;
    CHECK(HeaderMap(ConfigOf(Entry({{"options", {{"app_id", false}}}}), &loaded.services)).empty());
    CHECK(HeaderMap(ConfigOf(Entry(nlohmann::json::object()), &loaded.services)).empty());
}

// --- session routing -------------------------------------------------------------

TEST_CASE("openrouter: session_id rides the body by default (sticky routing)",
          "[openai_openrouter][session]") {
    Fixture fixture(Hi());
    fixture.request.session_id = "01ABCDEF";
    CHECK(nlohmann::json::parse(Body(fixture.request))["session_id"] == "01ABCDEF");

    // No id (tests, direct provider users): nothing.
    Fixture none(Hi());
    CHECK_FALSE(nlohmann::json::parse(Body(none.request)).contains("session_id"));
}

TEST_CASE("openrouter: session_id false in parameters opts out, boolean never leaks",
          "[openai_openrouter][session]") {
    Fixture off(Hi());
    off.request.session_id = "01ABCDEF";
    off.request.parameters = {{"session_id", false}};
    CHECK(Body(off.request).find("session_id") == std::string::npos);

    // Explicit true is the same as absent: dynamic value on, boolean consumed.
    Fixture on(Hi());
    on.request.session_id = "01ABCDEF";
    on.request.parameters = {{"session_id", true}};
    const std::string text = Body(on.request);
    CHECK(nlohmann::json::parse(text)["session_id"] == "01ABCDEF");
    CHECK(Occurrences(text, "\"session_id\"") == 1);
}

TEST_CASE("openrouter: a string session_id passes through verbatim as a static key",
          "[openai_openrouter][session]") {
    // The static form outranks (and suppresses) the dynamic per-session one:
    // emitting both would put duplicate keys on the wire.
    Fixture fixture(Hi());
    fixture.request.session_id = "01ABCDEF";
    fixture.request.parameters = {{"session_id", "my-static-key"}};
    const std::string text = Body(fixture.request);
    CHECK(Occurrences(text, "\"session_id\"") == 1);
    CHECK(nlohmann::json::parse(text)["session_id"] == "my-static-key");
}

TEST_CASE("openrouter: SessionIdRoutingValue's parameters contract", "[openai_openrouter][session]") {
    llm::ChatRequest absent;
    absent.session_id = "01ABCDEF";
    CHECK(SessionIdRoutingValue(absent) == "01ABCDEF");

    llm::ChatRequest empty;
    CHECK(SessionIdRoutingValue(empty).empty());

    llm::ChatRequest off;
    off.session_id = "01ABCDEF";
    off.parameters = {{"session_id", false}};
    CHECK(SessionIdRoutingValue(off).empty());

    llm::ChatRequest on;
    on.session_id = "01ABCDEF";
    on.parameters = {{"session_id", true}};
    CHECK(SessionIdRoutingValue(on) == "01ABCDEF");

    llm::ChatRequest stat;
    stat.session_id = "01ABCDEF";
    stat.parameters = {{"session_id", "my-static-key"}};
    CHECK(SessionIdRoutingValue(stat).empty());
}

// --- prompt caching ----------------------------------------------------------------

TEST_CASE("openrouter: cache_control off is the plain body", "[openai_openrouter][cache]") {
    Fixture fixture(Hi());
    fixture.request.system = "you are a bot";
    const nlohmann::json body = nlohmann::json::parse(Body(fixture.request));
    REQUIRE(body["messages"].size() == 2);
    CHECK(body["messages"][0]["content"].is_string());
    CHECK(body["messages"][1]["content"].is_string());
    CHECK(body.dump().find("cache_control") == std::string::npos);
}

TEST_CASE("openrouter: cache_control marks system and tail; the keys are consumed",
          "[openai_openrouter][cache][invariant]") {
    Fixture fixture(Hi());
    fixture.request.system = "sys";
    fixture.request.parameters = {{"cache_control", true}, {"cache_ttl", "1h"}};
    const std::string text = Body(fixture.request);
    const nlohmann::json body = nlohmann::json::parse(text);
    // Only the builder's own cache_control output (inside message content).
    CHECK_FALSE(body.contains("cache_control"));
    CHECK(text.find("\"cache_ttl\"") == std::string::npos);
    CHECK(body["messages"][0]["content"][0]["cache_control"] ==
          nlohmann::json({{"type", "ephemeral"}, {"ttl", "1h"}}));
    CHECK(body["messages"][1]["content"][0]["cache_control"]["ttl"] == "1h");

    // The default ttl is the backend's: no ttl key.
    Fixture default_ttl(Hi());
    default_ttl.request.system = "sys";
    default_ttl.request.parameters = {{"cache_control", true}};
    CHECK(nlohmann::json::parse(Body(default_ttl.request))["messages"][0]["content"][0]
              ["cache_control"] == nlohmann::json({{"type", "ephemeral"}}));

    // The other accepted spelling goes out as written.
    Fixture five(Hi());
    five.request.system = "sys";
    five.request.parameters = {{"cache_control", true}, {"cache_ttl", "5m"}};
    CHECK(nlohmann::json::parse(Body(five.request))["messages"][0]["content"][0]["cache_control"] ==
          nlohmann::json({{"type", "ephemeral"}, {"ttl", "5m"}}));
}

TEST_CASE("openrouter: a cache_control that is not a boolean fails naming it",
          "[openai_openrouter][cache]") {
    // Regression: consumed and read as off, it neither cached nor warned.
    Fixture fixture(Hi());
    fixture.request.parameters = {{"cache_control", "true"}};
    CHECK_THROWS_WITH(Body(fixture.request), ContainsSubstring("cache_control"));
}

TEST_CASE("openrouter: a cache_ttl other than 5m/1h fails naming it, when caching is on",
          "[openai_openrouter][cache]") {
    Fixture fixture(Hi());
    fixture.request.parameters = {{"cache_control", true}, {"cache_ttl", "1hr"}};
    CHECK_THROWS_WITH(Body(fixture.request), ContainsSubstring("\"1hr\""));
    // Any type: a number or a null is no TTL either.
    fixture.request.parameters = {{"cache_control", true}, {"cache_ttl", 60}};
    CHECK_THROWS_WITH(Body(fixture.request), ContainsSubstring("cache_ttl"));
    fixture.request.parameters = {{"cache_control", true}, {"cache_ttl", nullptr}};
    CHECK_THROWS_WITH(Body(fixture.request), ContainsSubstring("cache_ttl"));
    // Caching off: the key is consumed and sent nowhere, so it cannot matter.
    fixture.request.parameters = {{"cache_ttl", "1hr"}};
    CHECK_NOTHROW(Body(fixture.request));
}

// --- reasoning --------------------------------------------------------------------

TEST_CASE("openrouter: the reasoning spelling, streamed and not; null tolerated",
          "[openai_openrouter][reasoning]") {
    auto body = nlohmann::json::parse(R"({
        "id": "c", "model": "m",
        "choices": [{"finish_reason": "stop", "message": {"role": "assistant",
            "reasoning": "hmm", "content": "ok"}}]
    })");
    const llm::ChatResponse response = provider_openai::ParseNonStreamingResponse(body, kDialect);
    REQUIRE(response.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(response.content[0]).text == "hmm");

    provider_openai::OpenAiStreamReassembler reassembler(kDialect);
    const llm::StreamEventSink sink = [](const llm::StreamEvent&) { return true; };
    CHECK_NOTHROW(reassembler.FeedFrame(
        R"({"id":"c","model":"m","choices":[{"delta":{"reasoning":null}}]})", sink));
    REQUIRE(reassembler.FeedFrame(R"({"choices":[{"delta":{"reasoning":"think"}}]})", sink));
    REQUIRE(reassembler.FeedFrame(R"({"choices":[{"delta":{},"finish_reason":"stop"}]})", sink));
    const llm::ChatResponse streamed = reassembler.Finalize();
    REQUIRE(streamed.content.size() == 1);
    CHECK(std::get<llm::ThinkingBlock>(streamed.content[0]).text == "think");

    // A proxy in front spelling it reasoning_content is read as on any entry.
    const llm::ChatResponse content_spelling = provider_openai::ParseNonStreamingResponse(
        nlohmann::json::parse(R"({"id": "c", "model": "m", "choices": [{"finish_reason": "stop",
            "message": {"role": "assistant", "reasoning_content": "via proxy", "content": "ok"}}]})"),
        kDialect);
    REQUIRE(content_spelling.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(content_spelling.content[0]).text == "via proxy");
    const llm::ChatResponse with_details = provider_openai::ParseNonStreamingResponse(
        nlohmann::json::parse(R"({"id": "c", "model": "m", "choices": [{"finish_reason": "stop",
            "message": {"role": "assistant", "reasoning_content": "beside details",
            "reasoning_details": [{"type": "reasoning.text", "text": "x", "index": 0}],
            "content": "ok"}}]})"),
        kDialect);
    REQUIRE(with_details.content.size() == 2);
    const auto& thinking = std::get<llm::ThinkingBlock>(with_details.content[0]);
    CHECK(thinking.text == "beside details");
    CHECK(thinking.provider_data.has_value());
    // An empty `reasoning` does not hide the other spelling's text.
    const llm::ChatResponse empty_reasoning = provider_openai::ParseNonStreamingResponse(
        nlohmann::json::parse(R"({"id": "c", "model": "m", "choices": [{"finish_reason": "stop",
            "message": {"role": "assistant", "reasoning": "", "reasoning_content": "kept",
            "reasoning_details": [{"type": "reasoning.text", "text": "x", "index": 0}],
            "content": "ok"}}]})"),
        kDialect);
    REQUIRE(empty_reasoning.content.size() == 2);
    CHECK(std::get<llm::ThinkingBlock>(empty_reasoning.content[0]).text == "kept");
}

// --- errors -----------------------------------------------------------------------

TEST_CASE("openrouter: the upstream detail rides the message, bounded",
          "[openai_openrouter][errors][invariant]") {
    // OpenRouter's own message is often only "Provider returned error"; the
    // cause is in error.metadata. Dropped, the user could not tell a dead
    // provider from a bad request.
    const llm::LlmError error = provider_openai::ClassifyHttpFailure(
        502,
        R"({"error":{"code":502,"message":"Provider returned error","metadata":{"provider_name":"Chutes","raw":"{\"detail\":\"model overloaded\"}"}}})",
        {}, kDialect);
    const std::string message = error.what();
    CHECK(message.find("Provider returned error") == 0);
    CHECK(message.find("provider: Chutes") != std::string::npos);
    CHECK(message.find(R"(upstream: {"detail":"model overloaded"})") != std::string::npos);

    // A raw object is quoted as JSON, on one line.
    const llm::LlmError object_raw = provider_openai::ClassifyErrorEventData(
        R"({"error":{"message":"m","metadata":{"raw":{"error":"a\nb"}}}})", kDialect);
    CHECK(std::string(object_raw.what()).find(R"(upstream: {"error":"a\nb"})") != std::string::npos);

    // A raw that only repeats the message adds nothing.
    CHECK(std::string(provider_openai::ClassifyErrorEventData(
                          R"({"error":{"message":"same","metadata":{"raw":"same"}}})", kDialect)
                          .what()) == "same");

    // Bounded: a whole upstream body does not ride into a one-line notice.
    const std::string huge(openai_openrouter::kMaxUpstreamErrorBytes * 4, 'x');
    const llm::LlmError capped = provider_openai::ClassifyHttpFailure(
        500, R"({"error":{"message":"m","metadata":{"raw":")" + huge + "\"}}}", {}, kDialect);
    const std::string capped_message = capped.what();
    CHECK(capped_message.find("…[truncated]") != std::string::npos);
    CHECK(capped_message.size() < openai_openrouter::kMaxUpstreamErrorBytes + 100);
}

TEST_CASE("openrouter: the upstream's name cannot break the message's line",
          "[openai_openrouter][errors]") {
    const std::string message = provider_openai::ClassifyErrorEventData(
        R"({"error":{"message":"m","metadata":{"provider_name":"A\nfake line\u001b[31m"}}})",
        kDialect).what();
    CHECK(message.find('\n') == std::string::npos);
    CHECK(message.find('\x1b') == std::string::npos);
    CHECK(message.find("provider: A fake line") != std::string::npos);
}

TEST_CASE("openrouter: a mid-stream error chunk names the upstream, a 200 body too",
          "[openai_openrouter][errors][invariant]") {
    provider_openai::OpenAiStreamReassembler reassembler(kDialect);
    const llm::StreamEventSink sink = [](const llm::StreamEvent&) { return true; };
    REQUIRE(reassembler.FeedFrame(
        R"({"id":"c1","model":"m","choices":[{"delta":{"content":"partial"},"finish_reason":null}]})",
        sink));
    try {
        reassembler.FeedFrame(
            R"({"id":"c1","object":"chat.completion.chunk","model":"m","provider":"openai",)"
            R"("error":{"code":502,"message":"Provider disconnected unexpectedly",)"
            R"("metadata":{"provider_name":"Upstream","raw":"connection reset"}},)"
            R"("choices":[{"index":0,"delta":{"content":""},"finish_reason":"error"}]})",
            sink);
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::ServerError);
        CHECK(std::string(error.what()) ==
              "Provider disconnected unexpectedly (provider: Upstream; upstream: connection reset)");
    }

    try {
        provider_openai::ParseNonStreamingResponse(
            nlohmann::json::parse(
                R"({"error":{"message":"Rate limit exceeded","code":429,"metadata":{"provider_name":"X"}}})"),
            kDialect);
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::RateLimit);
        CHECK(std::string(error.what()) == "Rate limit exceeded (provider: X)");
    }
}

// --- catalog ------------------------------------------------------------------------

TEST_CASE("openrouter: the catalog reads context_length and the top provider's cap",
          "[openai_openrouter][catalog]") {
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "deepseek/deepseek-r1", "context_length": 163840,
         "top_provider": {"max_completion_tokens": 65536, "context_length": 163840,
                          "is_moderated": true},
         "pricing": {"prompt": "0.0000005"}}
    ]})", kDialect);
    REQUIRE(models.size() == 1);
    CHECK(models[0].context_window_tokens == 163840);
    CHECK(models[0].max_tokens == 65536);
    CHECK(models[0].metadata.at("pricing").at("prompt") == "0.0000005");
}

TEST_CASE("openrouter: a missing, non-positive or fractional window or cap is absent",
          "[openai_openrouter][catalog][invariant]") {
    // Never a guessed or poisoned number: 131072.9 and 65536.5 used to pass
    // is_number() and get<T>() silently truncated them.
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "no-top-provider"},
        {"id": "empty-top-provider", "top_provider": {}},
        {"id": "garbage", "context_length": "unknown", "top_provider": {"max_completion_tokens": "lots"}},
        {"id": "null", "context_length": null, "top_provider": null},
        {"id": "zero", "context_length": 0, "top_provider": {"max_completion_tokens": 0}},
        {"id": "negative", "context_length": -5, "top_provider": {"max_completion_tokens": -5}},
        {"id": "fractional", "context_length": 131072.9,
         "top_provider": {"max_completion_tokens": 65536.5}}
    ]})", kDialect);
    REQUIRE(models.size() == 7);
    for (const auto& model : models) {
        CAPTURE(model.id);
        CHECK_FALSE(model.context_window_tokens.has_value());
        CHECK_FALSE(model.max_tokens.has_value());
    }
}

// --- the effort ladder: reasoning.supported_efforts ----------------------------

TEST_CASE("openrouter: a listed row's reasoning.supported_efforts is its ladder",
          "[openai_openrouter][catalog][variants]") {
    // glm-5.3-flash's live shape (fetched 2025-09-15): full reasoning object,
    // through the host's real listing parser.
    const auto models = provider_openai::ParseModelList(R"({"data":[
        {"id": "z-ai/glm-5.3-flash",
         "reasoning": {"mandatory": true, "default_enabled": true,
                       "supported_efforts": ["max", "high", "low"]}}
    ]})", kDialect);
    REQUIRE(models.size() == 1);
    const auto ladder = kDialect.EffortLadder(models[0].metadata);
    REQUIRE(ladder.has_value());
    CHECK(*ladder == std::vector<std::string>{"max", "high", "low"});
}

TEST_CASE("openrouter: a toggle-only reasoning object is an answer with no ladder",
          "[openai_openrouter][catalog][variants]") {
    // 102 of 443 live entries carry {"mandatory": ...} with no
    // supported_efforts -- reasoning exists, effort does not. OpenRouter has
    // said so: the metadata catalog is not asked over it.
    for (const char* row : {R"({"reasoning": {"mandatory": false}})",
                            R"({"reasoning": {"mandatory": false, "default_enabled": true}})",
                            R"({"reasoning": {"supported_efforts": []}})"}) {
        CAPTURE(row);
        const auto ladder = kDialect.EffortLadder(nlohmann::json::parse(row));
        REQUIRE(ladder.has_value());
        CHECK(ladder->empty());
    }
}

TEST_CASE("openrouter: no reasoning object says nothing; malformed rungs are dropped",
          "[openai_openrouter][catalog][variants][invariant]") {
    // Nothing of OpenRouter's: the metadata catalog's ladder may apply.
    for (const char* row : {R"({})", R"({"reasoning": "yes"})", R"({"reasoning": null})",
                            R"({"reasoning_options": [{"type": "effort", "values": ["low"]}]})"}) {
        CAPTURE(row);
        CHECK_FALSE(kDialect.EffortLadder(nlohmann::json::parse(row)).has_value());
    }
    CHECK_FALSE(kDialect.EffortLadder(nlohmann::json::array()).has_value());
    // A hostile or foreign supported_efforts yields no rung of its own, and
    // no answer either: the metadata catalog's ladder may apply, where an
    // empty ladder would have said "no rungs" over it.
    for (const char* row : {R"({"reasoning": {"supported_efforts": "high"}})",
                            R"({"reasoning": {"supported_efforts": [1, 2, ""]}})"}) {
        CAPTURE(row);
        CHECK_FALSE(kDialect.EffortLadder(nlohmann::json::parse(row)).has_value());
    }
    const auto mixed = kDialect.EffortLadder(nlohmann::json::parse(
        R"({"reasoning": {"supported_efforts": ["high", 3, "low", "high"]}})"));
    REQUIRE(mixed.has_value());
    CHECK(*mixed == std::vector<std::string>{"high", "low"});  // a repeat is one rung
}

TEST_CASE("openrouter: provider-openai reads the ladder through the dialect and sends a rung verbatim",
          "[openai_openrouter][variants]") {
    OpenRouterDialect dialect;
    plugins::ServiceRegistry services;
    services.Provide("provider-openai.dialect.openrouter", &dialect);
    services.Seal();
    const provider_openai::OpenAiVariantParams variants(&services);
    const nlohmann::json listed = {
        {"provider-openai.dialect", "openrouter"},
        {"reasoning", {{"supported_efforts", {"max", "high", "low"}}}}};
    CHECK(variants.AdvertisedEfforts(listed) == std::vector<std::string>{"max", "high", "low"});
    // An advertised rung is OpenRouter's own word for the model: sent as is,
    // where core's generic mapping would have folded max to high.
    llm::ProviderConfig entry;
    entry.dialect = "openrouter";
    const auto max = variants.DeriveParameters("max", std::nullopt, listed, entry);
    REQUIRE(max.has_value());
    CHECK(max->first == nlohmann::json{{"reasoning_effort", "max"}});
    // A rung the row does not list is core's generic mapping.
    CHECK_FALSE(variants.DeriveParameters("medium", std::nullopt, listed, entry).has_value());
}
