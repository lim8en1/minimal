// provider-openai's providers.json "dialect" and "options": the parse-time
// validation (its translator), how a dialect is resolved, and what its hooks
// change on the wire -- against fake dialects, so the host's half is pinned
// apart from any real platform's (each dialect plugin tests its own).

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include "loopback_http_server.hpp"
#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/llm/provider_config.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "openai_dialects.hpp"
#include "openai_model_catalog.hpp"
#include "openai_options.hpp"
#include "openai_provider.hpp"
#include "openai_variant_params.hpp"

using namespace minimal;
using Catch::Matchers::ContainsSubstring;
using minimal::test::HttpResponseOf;
using minimal::test::LoopbackHttpServer;

namespace {

// Owns option "flag" (a boolean) and adds a header naming itself.
class FlagDialect final : public provider_openai::Dialect {
public:
    std::vector<std::string> OptionKeys() const override { return {"flag"}; }
    void ValidateOptions(const nlohmann::json& options) const override {
        if (options.contains("flag") && !options.at("flag").is_boolean()) {
            throw std::invalid_argument("options.flag: must be a boolean");
        }
    }
    void ExtraHeaders(const llm::ProviderConfig& config,
                      std::vector<std::pair<std::string, std::string>>& headers) const override {
        if (config.options.value("flag", false)) headers.emplace_back("X-Flag", "on");
    }
};

// Owns option "knob"; nothing else.
class KnobDialect final : public provider_openai::Dialect {
public:
    std::vector<std::string> OptionKeys() const override { return {"knob"}; }
};

struct Dialects {
    FlagDialect flag;
    KnobDialect knob;
    plugins::ServiceRegistry services;
    Dialects() {
        services.Provide("provider-openai.dialect.flag", &flag);
        services.Provide("provider-openai.dialect.knob", &knob);
        services.Provide("unrelated.service", &knob);  // not a dialect: never listed
        services.Seal();
    }
};

// providers.json through the real parse, with provider-openai's validator
// registered as the plugin registers it.
config::ProvidersConfig Parse(const nlohmann::json& doc, const plugins::ServiceRegistry* services) {
    config::ProviderConfigExtensions extensions;
    extensions.AddTranslator(std::make_shared<provider_openai::OpenAiEntryValidator>(services));
    return config::ParseProvidersConfig(doc, {}, &extensions);
}

nlohmann::json Entry(const nlohmann::json& extra) {
    nlohmann::json entry = {{"backend", "openai"},
                            {"url", "http://localhost:8000/v1"},
                            {"models", {{"glm", nlohmann::json::object()}}}};
    for (const auto& [key, value] : extra.items()) entry[key] = value;
    return {{"providers", {{"local", entry}}}};
}

llm::ProviderConfig ConfigOf(const nlohmann::json& doc, const plugins::ServiceRegistry* services) {
    const auto config = Parse(doc, services);
    const auto model = config.Resolve(config::ModelRef{"local", "glm"});
    REQUIRE(model != nullptr);
    return model->provider;
}

}  // namespace

TEST_CASE("an openai entry's options parse against the host and the selected dialect",
          "[openai_options]") {
    Dialects dialects;
    const auto plain = ConfigOf(Entry({{"options", {{"max_tokens_field", "max_completion_tokens"}}}}),
                                &dialects.services);
    CHECK(plain.dialect.empty());
    CHECK(provider_openai::MaxTokensField(plain) == "max_completion_tokens");

    const auto flagged =
        ConfigOf(Entry({{"dialect", "flag"}, {"options", {{"flag", true}}}}), &dialects.services);
    CHECK(flagged.dialect == "flag");
    CHECK(provider_openai::MaxTokensField(flagged) == "max_tokens");  // the default
    CHECK(provider_openai::ReplaysReasoning(flagged));                 // the default
    CHECK_FALSE(provider_openai::ReplaysReasoning(
        ConfigOf(Entry({{"options", {{"reasoning_replay", false}}}}), &dialects.services)));
    // A "//" key is a comment, in options as in every config file.
    CHECK_NOTHROW(ConfigOf(Entry({{"options", {{"//", "why"}}}}), &dialects.services));
}

TEST_CASE("an openai entry's unknown option is a parse error naming the entry",
          "[openai_options]") {
    Dialects dialects;
    const auto fails_with = [&](const nlohmann::json& extra, const char* needle) {
        CAPTURE(extra.dump());
        try {
            (void)Parse(Entry(extra), &dialects.services);
            FAIL("expected a parse error");
        } catch (const std::exception& error) {
            const std::string message = error.what();
            CHECK_THAT(message, ContainsSubstring("provider 'local'"));
            CHECK_THAT(message, ContainsSubstring(needle));
        }
    };
    fails_with({{"options", {{"max_token_field", "max_tokens"}}}},
               "options.max_token_field: unknown option (known for this entry: max_tokens_field, "
               "reasoning_replay)");
    fails_with({{"options", {{"max_tokens_field", "max_completions_tokens"}}}},
               "options.max_tokens_field: must be");
    fails_with({{"options", {{"max_tokens_field", 5}}}}, "options.max_tokens_field: must be");
    // An option of a dialect the entry did not select is refused, naming the
    // dialect that owns it.
    fails_with({{"options", {{"flag", true}}}},
               "options.flag: is an option of the flag dialect; set \"dialect\": \"flag\"");
    fails_with({{"dialect", "knob"}, {"options", {{"flag", true}}}},
               "options.flag: is an option of the flag dialect");
    // The dialect checks its own values; the host names the entry.
    fails_with({{"dialect", "flag"}, {"options", {{"flag", "yes"}}}},
               "options.flag: must be a boolean");
    fails_with({{"dialect", "flag"}, {"options", {{"cache", true}}}},
               "known for this entry: max_tokens_field, reasoning_replay, flag");
    fails_with({{"options", {{"reasoning_replay", "no"}}}}, "options.reasoning_replay: must be a boolean");
}

TEST_CASE("a dialect no loaded plugin provides parses, and fails where the entry is used",
          "[openai_options]") {
    Dialects dialects;
    // Not a parse error: the plugin may be disabled on purpose. Its options
    // cannot be checked without it; the host's own still are.
    const auto config = ConfigOf(Entry({{"dialect", "vllm"}, {"options", {{"anything", 1}}}}),
                                 &dialects.services);
    CHECK(config.dialect == "vllm");
    CHECK_THROWS_WITH(
        (void)Parse(Entry({{"dialect", "vllm"}, {"options", {{"max_tokens_field", 5}}}}),
                    &dialects.services),
        ContainsSubstring("options.max_tokens_field: must be"));

    const auto names_the_loaded = ContainsSubstring(
        "dialect 'vllm' is not provided by any loaded plugin (available: flag, knob;");
    CHECK_THROWS_WITH(provider_openai::ResolveDialect(&dialects.services, "vllm"), names_the_loaded);
    // The catalog fails the listing before any request.
    llm::ProviderConfig unreachable = config;
    unreachable.base_url = "http://127.0.0.1:1/v1";
    CHECK_THROWS_WITH(
        provider_openai::OpenAiModelCatalog(net::HttpClient{}, &dialects.services).List(unreachable),
        names_the_loaded);
    // No registry at all: nothing is loaded.
    CHECK_THROWS_WITH(provider_openai::ResolveDialect(nullptr, "vllm"),
                      ContainsSubstring("(available: none;"));
    CHECK(provider_openai::AvailableDialects(&dialects.services) ==
          std::vector<std::string>{"flag", "knob"});
    // "" is the built-in plain protocol, whatever is loaded.
    CHECK(&provider_openai::ResolveDialect(nullptr, "") == &provider_openai::GenericDialect());
    CHECK(provider_openai::FindDialect(&dialects.services, "flag") == &dialects.flag);
}

TEST_CASE("the openai validator leaves other backends' entries to them", "[openai_options]") {
    nlohmann::json entry = {{"backend", "anthropic"},
                            {"options", {{"anything", true}}},
                            {"dialect", "whatever"}};
    CHECK_NOTHROW(provider_openai::ValidateOpenAiEntry(entry, "provider 'a'", nullptr));
    // Shapes core rejects are core's to name: no second, different message.
    nlohmann::json odd = {{"backend", "openai"}, {"dialect", 5}, {"options", "x"}};
    CHECK_NOTHROW(provider_openai::ValidateOpenAiEntry(odd, "provider 'o'", nullptr));
}

TEST_CASE("a dialect's headers ride every request surface, chat and discovery",
          "[openai_options]") {
    Dialects dialects;
    const auto config =
        ConfigOf(Entry({{"dialect", "flag"}, {"options", {{"flag", true}}}}), &dialects.services);
    const auto headers = provider_openai::EntryHeaders(config, dialects.flag);
    CHECK(std::map<std::string, std::string>(headers.begin(), headers.end()) ==
          std::map<std::string, std::string>{{"X-Flag", "on"}});
    // The generic dialect adds nothing to the entry's own headers.
    CHECK(provider_openai::EntryHeaders(config, provider_openai::GenericDialect()).empty());

    LoopbackHttpServer server(
        {HttpResponseOf(200, "OK", "application/json", R"({"data":[{"id":"glm"}]})"),
         HttpResponseOf(200, "OK", "application/json",
                        R"({"id":"c","model":"glm","choices":[{"message":{"role":"assistant",)"
                        R"("content":"ok"},"finish_reason":"stop"}]})")});
    llm::ProviderConfig live = config;
    live.base_url = server.url("/v1");
    const auto models =
        provider_openai::OpenAiModelCatalog(net::HttpClient{}, &dialects.services).List(live);
    REQUIRE(models.size() == 1);
    // Listed through a dialect: the model says which, for the variant params.
    CHECK(models[0].metadata.at("provider-openai.dialect") == "flag");
    std::vector<llm::Message> messages{llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}}};
    llm::ChatRequest request;
    request.model = "glm";
    request.messages = messages;
    (void)provider_openai::OpenAiProvider(live, dialects.flag).Complete(request);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    for (const auto& sent : requests) CHECK_THAT(sent, ContainsSubstring("X-Flag: on"));
}

namespace {

// Advertises a fixed ladder for any model listed through it.
class LadderDialect final : public provider_openai::Dialect {
public:
    std::optional<std::vector<std::string>> EffortLadder(const nlohmann::json&) const override {
        return std::vector<std::string>{"none", "high", "xhigh"};
    }
};

}  // namespace

TEST_CASE("the variant params read the ladder of the dialect a model was listed through",
          "[openai_options][variants]") {
    LadderDialect ladder;
    plugins::ServiceRegistry services;
    services.Provide("provider-openai.dialect.ladder", &ladder);
    services.Seal();
    const provider_openai::OpenAiVariantParams variants(&services);

    const nlohmann::json listed = {{"provider-openai.dialect", "ladder"}};
    CHECK(variants.AdvertisedEfforts(listed) == std::vector<std::string>{"none", "high", "xhigh"});
    // An advertised rung goes out verbatim; anything else is core's mapping.
    llm::ProviderConfig entry;
    entry.dialect = "ladder";
    const auto xhigh = variants.DeriveParameters("xhigh", std::nullopt, listed, entry);
    REQUIRE(xhigh.has_value());
    CHECK(xhigh->first == nlohmann::json{{"reasoning_effort", "xhigh"}});
    CHECK_FALSE(variants.DeriveParameters("low", std::nullopt, listed, entry).has_value());
    // The entry's dialect spells the rungs, not the metadata's stamp: an
    // entry without one keeps core's mapping whatever the stamp names.
    CHECK_FALSE(variants.DeriveParameters("xhigh", std::nullopt, listed, {}).has_value());

    // Listed without a dialect, or through one no longer loaded: not ours.
    CHECK_FALSE(variants.AdvertisedEfforts(nlohmann::json::object()).has_value());
    CHECK_FALSE(variants.AdvertisedEfforts({{"provider-openai.dialect", "gone"}}).has_value());
    CHECK_FALSE(variants.AdvertisedEfforts(nlohmann::json::array()).has_value());
}

TEST_CASE("a selected dialect rules on its options even when the entry sets none",
          "[openai_options]") {
    // Owns a required option: its absence is the dialect's to refuse, at
    // parse time, not a request's to discover.
    class Required final : public provider_openai::Dialect {
    public:
        std::vector<std::string> OptionKeys() const override { return {"region"}; }
        void ValidateOptions(const nlohmann::json& options) const override {
            if (!options.contains("region")) throw std::invalid_argument("options.region: required");
        }
    };
    Required required;
    plugins::ServiceRegistry services;
    services.Provide("provider-openai.dialect.required", &required);
    services.Seal();
    for (const auto& extra : {nlohmann::json{{"dialect", "required"}},
                              nlohmann::json{{"dialect", "required"}, {"options", nlohmann::json::object()}},
                              nlohmann::json{{"dialect", "required"},
                                             {"options", {{"reasoning_replay", true}}}}}) {
        CAPTURE(extra.dump());
        CHECK_THROWS_WITH(Parse(Entry(extra), &services),
                          ContainsSubstring("provider 'local'") &&
                              ContainsSubstring("options.region: required"));
    }
    CHECK_NOTHROW(Parse(Entry({{"dialect", "required"}, {"options", {{"region", "eu"}}}}), &services));
}

TEST_CASE("a dialect core refuses is core's to name, not an option error", "[openai_options]") {
    // `"dialect": 5` or "" with a dialect-owned option: the fix is the
    // dialect, and core says so; the validator must not first tell the user
    // to set a dialect they already tried to.
    Dialects dialects;
    for (const auto& dialect : {nlohmann::json(5), nlohmann::json("")}) {
        CAPTURE(dialect.dump());
        const nlohmann::json entry = {{"backend", "openai"}, {"dialect", dialect},
                                      {"options", {{"flag", true}}}};
        CHECK_NOTHROW(provider_openai::ValidateOpenAiEntry(entry, "provider 'o'", &dialects.services));
        CHECK_THROWS_WITH(Parse(Entry({{"dialect", dialect}, {"options", {{"flag", true}}}}),
                                &dialects.services),
                          ContainsSubstring("dialect"));
    }
}

TEST_CASE("a listing row cannot pick the dialect its model is read through",
          "[openai_options][variants]") {
    // The member is the host's stamp. A dialect-less entry's backend sending
    // it would otherwise steer the variant params to a dialect's ladder.
    Dialects dialects;
    LoopbackHttpServer server({HttpResponseOf(
        200, "OK", "application/json",
        R"({"data":[{"id":"glm","provider-openai.dialect":"flag","model_info":{}}]})")});
    llm::ProviderConfig plain;
    plain.base_url = server.url("/v1");
    const auto models =
        provider_openai::OpenAiModelCatalog(net::HttpClient{}, &dialects.services).List(plain);
    REQUIRE(models.size() == 1);
    CHECK_FALSE(models[0].metadata.contains("provider-openai.dialect"));
    // The parse alone drops it too, whoever calls it.
    const auto parsed = provider_openai::ParseModelList(
        R"({"data":[{"id":"glm","provider-openai.dialect":"flag","model_info":{}}]})");
    REQUIRE(parsed.size() == 1);
    CHECK_FALSE(parsed[0].metadata.contains("provider-openai.dialect"));
    CHECK(parsed[0].metadata.contains("model_info"));
}

TEST_CASE("a static model's metadata cannot pick the dialect its model is read through",
          "[openai_options][variants]") {
    // Review (SP m96): an entry without a dialect kept an operator-written
    // stamp, so the variant params read a dialect's ladder for a model whose
    // requests no dialect spells.
    const nlohmann::json written = {{"provider-openai.dialect", "flag"}, {"kept", 1}};
    nlohmann::json plain = {{"backend", "openai"}, {"models", {{"glm", {{"metadata", written}}}}}};
    provider_openai::StampDialect(plain);
    CHECK(plain["models"]["glm"]["metadata"] == nlohmann::json{{"kept", 1}});
    // With a dialect, the entry's own stands over whatever was written.
    nlohmann::json knob = plain;
    knob["dialect"] = "knob";
    knob["models"]["glm"]["metadata"] = written;
    provider_openai::StampDialect(knob);
    CHECK(knob["models"]["glm"]["metadata"]["provider-openai.dialect"] == "knob");
    // No metadata, or a null one, stays as written without a dialect (core
    // rules on null); another backend's entry is never touched.
    nlohmann::json bare = {
        {"backend", "openai"},
        {"models", {{"a", nlohmann::json::object()}, {"b", {{"metadata", nullptr}}}}}};
    const nlohmann::json bare_before = bare;
    provider_openai::StampDialect(bare);
    CHECK(bare == bare_before);
    nlohmann::json other = {{"backend", "anthropic"}, {"dialect", "knob"},
                            {"models", {{"glm", {{"metadata", written}}}}}};
    const nlohmann::json other_before = other;
    provider_openai::StampDialect(other);
    CHECK(other == other_before);
}

namespace {

class LineSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> lines;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        lines.emplace_back(msg.payload.data(), msg.payload.size());
    }
    void flush_() override {}
};

// The warning lines one parse logs.
std::vector<std::string> WarningsOf(const nlohmann::json& doc, const plugins::ServiceRegistry* services) {
    auto sink = std::make_shared<LineSink>();
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    try {
        (void)Parse(doc, services);
    } catch (...) {
        spdlog::set_default_logger(previous);
        throw;
    }
    spdlog::set_default_logger(previous);
    return sink->lines;
}

// Consumes what the openrouter dialect consumes.
class ConsumingDialect final : public provider_openai::Dialect {
public:
    bool ConsumesParameter(std::string_view key, const nlohmann::json& value) const override {
        return key == "cache_control" || key == "cache_ttl" ||
               (key == "session_id" && value.is_boolean());
    }
};

}  // namespace

TEST_CASE("a dialect-less discovering entry is warned that its models may get no window",
          "[openai_options]") {
    Dialects dialects;
    const auto discovering = WarningsOf(Entry({{"discover", true}}), &dialects.services);
    REQUIRE(discovering.size() == 1);
    CHECK_THAT(discovering[0], ContainsSubstring("provider 'local'") &&
                                   ContainsSubstring("\"discover\": true with no \"dialect\"") &&
                                   ContainsSubstring("set \"dialect\""));
    // Not without discovery, not with a dialect, and not when the entry sets
    // its own window.
    CHECK(WarningsOf(Entry(nlohmann::json::object()), &dialects.services).empty());
    CHECK(WarningsOf(Entry({{"discover", true}, {"dialect", "flag"}}), &dialects.services).empty());
    CHECK(WarningsOf(Entry({{"discover", true}, {"context_window_tokens", 8192}}), &dialects.services)
              .empty());
}

TEST_CASE("openrouter-dialect parameters on another dialect's entry are warned as sent as-is",
          "[openai_options]") {
    Dialects dialects;
    const auto plain = WarningsOf(
        Entry({{"parameters", {{"cache_control", true}, {"temperature", 0.2}}},
               {"models", {{"glm", {{"parameters", {{"session_id", false}, {"cache_control", true}}}}}}}}),
        &dialects.services);
    REQUIRE(plain.size() == 1);  // once per entry, each key named once
    CHECK_THAT(plain[0], ContainsSubstring("provider 'local'") &&
                             ContainsSubstring("parameters cache_control, session_id are keys of "
                                               "the openrouter dialect") &&
                             ContainsSubstring("sent as-is"));
    // A string session_id is a routing key every dialect passes through.
    CHECK(WarningsOf(Entry({{"parameters", {{"session_id", "sticky"}}}}), &dialects.services).empty());

    // A dialect that consumes them: nothing to say.
    ConsumingDialect consuming;
    plugins::ServiceRegistry services;
    services.Provide("provider-openai.dialect.openrouter", &consuming);
    services.Seal();
    CHECK(WarningsOf(Entry({{"dialect", "openrouter"}, {"parameters", {{"cache_ttl", "1h"}}}}),
                     &services)
              .empty());
}

TEST_CASE("an option two loaded dialects own names both", "[openai_options]") {
    KnobDialect first;
    KnobDialect second;
    plugins::ServiceRegistry services;
    services.Provide("provider-openai.dialect.alpha", &first);
    services.Provide("provider-openai.dialect.beta", &second);
    services.Seal();
    CHECK_THROWS_WITH(Parse(Entry({{"options", {{"knob", 1}}}}), &services),
                      ContainsSubstring("options.knob: is an option of the alpha, beta dialects"));
}

namespace {

class ThrowingHeaders final : public provider_openai::Dialect {
public:
    void ExtraHeaders(const llm::ProviderConfig&,
                      std::vector<std::pair<std::string, std::string>>&) const override {
        throw std::runtime_error("no headers");
    }
};

}  // namespace

TEST_CASE("a dialect's header hook that throws is a classified request error on every surface",
          "[openai_options]") {
    // Regression: the model listing let it out raw, while the chat path
    // classified it; both read the headers here.
    const ThrowingHeaders dialect;
    try {
        (void)provider_openai::EntryHeaders(llm::ProviderConfig{}, dialect);
        FAIL("expected an LlmError");
    } catch (const llm::LlmError& error) {
        CHECK(error.category() == llm::LlmErrorCategory::RequestError);
    }
}
