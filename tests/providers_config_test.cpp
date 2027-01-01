#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <limits>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "minimal/common/config_reader.hpp"
#include "minimal/config/catalog_runtime.hpp"
#include "minimal/config/discovery_cache.hpp"
#include "minimal/config/policy.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/config/providers_internal.hpp"
#include "minimal/config/settings_config.hpp"
#include "anthropic_variant_params.hpp"
#include "minimal/config/provider_config_extensions.hpp"
#include "deadline.hpp"
#include "log_capture.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal::config;
namespace testing = minimal::testing;
namespace llm = minimal::llm;

namespace {

// RAII env var override so tests don't leak state into each other -- a local
// copy, matching config_paths_test.cpp's convention of not sharing this.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_ = old;
        }
        if (value) {
            ::setenv(name, value, 1);
        } else {
            ::unsetenv(name);
        }
    }
    ~ScopedEnv() {
        if (had_old_) {
            ::setenv(name_.c_str(), old_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }

private:
    std::string name_;
    std::string old_;
    bool had_old_ = false;
};

// One provider, two models with different context windows -- the shape the old
// flat schema could not express, so it is the default fixture here.
nlohmann::json TwoModelsOnOneProvider() {
    return nlohmann::json::parse(R"({
      "providers": {
        "local": {
          "backend": "openai",
          "url": "http://localhost:8000/v1",
          "max_tokens": 4096,
          "parameters": {"temperature": 0.3},
          "models": {
            "qwen4": {"context_window_tokens": 131072},
            "small": {"context_window_tokens": 32768, "max_tokens": 1024,
                      "parameters": {"temperature": 0.7}}
          }
        }
      }
    })");
}

// A test-local, budget-shaped stand-in for provider-anthropic's
// AnthropicVariantParams -- its path for a model that takes only budgeted
// thinking (plugins/server/provider-anthropic/anthropic_variant_params.cpp;
// the per-model capability choice is tested there). These tests exercise
// CORE's plumbing -- the hook sees the base's resolved max_tokens, a clamp is
// reported -- so the fixture keeps the one shape whose output depends on
// max_tokens.
VariantParamsHook AnthropicVariantParamsHookFixture() {
    return [](const std::string& backend, const std::string& effort_word,
              std::optional<int> max_tokens, const nlohmann::json&,
              const llm::ProviderConfig&) -> std::optional<std::pair<nlohmann::json, bool>> {
        if (backend != "anthropic") return std::nullopt;
        if (effort_word == "none") return std::pair{nlohmann::json::object(), false};
        std::optional<int> budget;
        if (effort_word == "low") budget = 4096;
        else if (effort_word == "medium") budget = 8192;
        else if (effort_word == "high") budget = 16384;
        else if (effort_word == "xhigh") budget = 32768;
        else if (effort_word == "max") budget = 65536;
        if (!budget) {
            throw std::runtime_error(
                "effort '" + effort_word +
                "' has no anthropic mapping (known: low, medium, high, xhigh, max, none)");
        }
        bool clamped = false;
        int value = *budget;
        if (max_tokens && value > *max_tokens - 1024) {
            value = *max_tokens - 1024;
            clamped = true;
        }
        return std::pair{
            nlohmann::json{{"thinking", {{"type", "enabled"}, {"budget_tokens", value}}}}, clamped};
    };
}

// A copy: the resolved model is only as alive as the shared_ptr Resolve
// returns, which a reference would outlive.
ResolvedModel Require(const ProvidersConfig& config, const std::string& text) {
    const auto ref = minimal::config::SplitModelRef(text);
    REQUIRE(ref.has_value());
    const auto model = config.Resolve(*ref);
    REQUIRE(model != nullptr);
    return *model;
}

}  // namespace

// --- The case the old schema could not express -------------------------------

TEST_CASE("two models on one provider share a connection and differ in context",
          "[providers][invariant]") {
    // THE REASON FOR THE SCHEMA. Previously a provider entry *was* a model, so
    // one endpoint serving a 128k model and a 32k model needed two entries
    // duplicating the url -- and there was nowhere to put the second context
    // window, because context_window_tokens lived on the entry.
    const auto config = ParseProvidersConfig(TwoModelsOnOneProvider());

    const auto& big = Require(config, "local/qwen4");
    const auto& small = Require(config, "local/small");

    CHECK(big.provider.base_url == small.provider.base_url);
    CHECK(big.provider.model_name == "qwen4");
    CHECK(small.provider.model_name == "small");
    REQUIRE(big.context_window_tokens.has_value());
    REQUIRE(small.context_window_tokens.has_value());
    CHECK(*big.context_window_tokens == 131072);
    CHECK(*small.context_window_tokens == 32768);
}

TEST_CASE("a model inherits its provider's settings and may override them", "[providers]") {
    const auto config = ParseProvidersConfig(TwoModelsOnOneProvider());

    const auto& inherited = Require(config, "local/qwen4");
    REQUIRE(inherited.max_tokens.has_value());
    CHECK(*inherited.max_tokens == 4096);                        // from the provider
    CHECK(inherited.parameters.at("temperature") == 0.3);        // from the provider

    const auto& overridden = Require(config, "local/small");
    REQUIRE(overridden.max_tokens.has_value());
    CHECK(*overridden.max_tokens == 1024);                       // its own
    CHECK(overridden.parameters.at("temperature") == 0.7);       // its own
}

TEST_CASE("token_counter: the model's own, else its entry's, else unset", "[providers][tokens]") {
    auto doc = TwoModelsOnOneProvider();
    CHECK_FALSE(Require(ParseProvidersConfig(doc), "local/qwen4").token_counter.has_value());

    doc["providers"]["local"]["token_counter"] = "openai";
    doc["providers"]["local"]["models"]["small"]["token_counter"] = "";
    doc["providers"]["local"]["models"]["qwen4"]["variants"] = {"high"};
    const auto config = ParseProvidersConfig(doc);
    CHECK(Require(config, "local/qwen4").token_counter == "openai");
    // "" opts the model out, beside an entry that names a counter.
    CHECK(Require(config, "local/small").token_counter == std::string());
    // An @effort variant is the same wire model: its base's counter.
    CHECK(Require(config, "local/qwen4@high").token_counter == "openai");
    CHECK(config.provider_entries().at("local").token_counter == "openai");

    doc["providers"]["local"]["token_counter"] = 4;
    CHECK_THROWS_WITH(ParseProvidersConfig(doc), Catch::Matchers::ContainsSubstring("token_counter"));
}

TEST_CASE("dialect and options ride the connection unread, empty by default", "[providers]") {
    // Core carries both for the backend plugin, which validates them (its
    // translator) and reads them per request: any key, any value, here.
    auto doc = TwoModelsOnOneProvider();
    doc["providers"]["local"]["dialect"] = "somewhere";
    doc["providers"]["local"]["options"] = {{"anything", {1, 2}}, {"flag", true}};
    const auto config = ParseProvidersConfig(doc);
    const auto& model = Require(config, "local/qwen4");
    CHECK(model.provider.dialect == "somewhere");
    CHECK(model.provider.options == nlohmann::json{{"anything", {1, 2}}, {"flag", true}});
    // The discovery side reads the entry's connection: the same two values.
    const auto& entry = config.provider_entries().at("local");
    CHECK(entry.connection.dialect == "somewhere");
    CHECK(entry.connection.options == model.provider.options);

    const auto defaults = ParseProvidersConfig(TwoModelsOnOneProvider());
    CHECK(Require(defaults, "local/small").provider.dialect.empty());
    CHECK(Require(defaults, "local/small").provider.options == nlohmann::json::object());
}

TEST_CASE("a malformed dialect or options is a named parse error", "[providers]") {
    const auto fails_with = [](const char* key, const nlohmann::json& value, const char* needle) {
        nlohmann::json doc = TwoModelsOnOneProvider();
        doc["providers"]["local"][key] = value;
        CHECK_THROWS_WITH(ParseProvidersConfig(doc), Catch::Matchers::ContainsSubstring(needle));
    };
    fails_with("options", nlohmann::json::array(), "options: must be an object");
    fails_with("options", "max_tokens", "options: must be an object");
    fails_with("dialect", 5, "dialect");
    // Empty would mean the plain protocol, which is what leaving it out says.
    fails_with("dialect", "", "dialect");
}

TEST_CASE("the platform keys core no longer reads are unknown keys", "[providers]") {
    // They moved into the backend's options and dialect; --migrate-config
    // rewrites them, and the parse names any left behind.
    for (const char* key : {"max_tokens_field", "model_info", "openrouter_app_id"}) {
        CAPTURE(key);
        nlohmann::json doc = TwoModelsOnOneProvider();
        doc["providers"]["local"][key] = true;
        CHECK_THROWS_WITH(ParseProvidersConfig(doc), Catch::Matchers::ContainsSubstring(key));
    }
}

TEST_CASE("a model's parameters replace the provider's rather than merging", "[providers]") {
    // Shallow on purpose: what a model declares is exactly what it sends. A deep
    // merge would make a model's effective settings depend on a block elsewhere
    // in the file, which is the thing that is hard to reason about at 3am.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
        "parameters": {"temperature": 0.1, "top_p": 0.9},
        "models": {"m": {"parameters": {"temperature": 0.9}}}}}
    })"));

    const auto& model = Require(config, "p/m");
    CHECK(model.parameters.at("temperature") == 0.9);
    CHECK_FALSE(model.parameters.contains("top_p"));
}

TEST_CASE("backend and connection reach every model under the provider", "[providers]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "local": {"backend": "openai", "url": "http://localhost:8000/v1",
                  "models": {"a": {}, "b": {}}},
        "hosted": {"backend": "anthropic", "url": "https://api.example.com",
                   "models": {"big": {}}}
      }
    })"));

    CHECK(Require(config, "local/a").backend == "openai");
    CHECK(Require(config, "local/b").backend == "openai");
    CHECK(Require(config, "hosted/big").backend == "anthropic");
    CHECK(Require(config, "hosted/big").provider.base_url == "https://api.example.com");
}

// --- The migration boundary --------------------------------------------------

TEST_CASE("the old flat array is refused by name", "[providers][invariant]") {
    // A working file from a previous build. Failing as "expected an object"
    // would be true and useless; the person hitting this needs to know what
    // changed. Accepting it instead -- a dual-schema parse path -- fails here.
    const auto legacy = nlohmann::json::parse(R"([
      {"name":"local","provider":"openai","base_url":"http://x/v1","model_name":"m"}
    ])");

    try {
        ParseProvidersConfig(legacy);
        FAIL("expected the legacy array to be refused");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("providers.json: the top level: must be an object") !=
              std::string::npos);
    }
}

// --- Structural errors -------------------------------------------------------

TEST_CASE("a provider with no models is refused", "[providers]") {
    // Unaddressable: nothing could name it, so it is a mistake rather than an
    // empty-but-valid state.
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(
                        R"({"providers":{"p":{"backend":"openai","url":"http://x"}}})")),
                    std::runtime_error);
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(
                        R"({"providers":{"p":{"backend":"openai","url":"http://x","models":{}}}})")),
                    std::runtime_error);
}

TEST_CASE("a missing backend or url is refused", "[providers]") {
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(
                        R"({"providers":{"p":{"url":"http://x","models":{"m":{}}}}})")),
                    std::runtime_error);
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(
                        R"({"providers":{"p":{"backend":"openai","models":{"m":{}}}}})")),
                    std::runtime_error);
}

TEST_CASE("slashes in names: the provider half is refused, the model half splits at the first one",
          "[providers]") {
    // A provider name containing '/' would make "a/b/c" unparseable back into
    // a provider and a model, so it is refused outright. A MODEL key containing
    // '/' is legal and splits at the FIRST '/' -- the same rule SplitModelRef
    // applies to interactive refs -- so OpenRouter ids are expressible as
    // static entries (see the OpenRouter-shaped case below).
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(
                        R"({"providers":{"a/b":{"backend":"o","url":"u","models":{"m":{}}}}})")),
                    std::runtime_error);
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(
                        R"({"providers":{"p":{"backend":"o","url":"u","models":{"x/":{}}}}})")),
                    std::runtime_error);
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(
                        R"({"providers":{"p":{"backend":"o","url":"u","models":{"/x":{}}}}})")),
                    std::runtime_error);

    // The key after the first '/' is the model whole -- including any further
    // slashes -- and is sent on the wire verbatim.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(
        R"({"providers":{"p":{"backend":"openai","url":"http://x",
            "models":{"vendor/model-slug":{}}}}})"));
    const auto model = config.Resolve(ModelRef{"p", "vendor/model-slug"});
    REQUIRE(model != nullptr);
    CHECK(model->ref.provider == "p");
    CHECK(model->ref.model == "vendor/model-slug");
    CHECK(model->provider.model_name == "vendor/model-slug");
    const auto refs = config.ModelRefs();
    REQUIRE(refs.size() == 1);
    CHECK(refs[0] == "p/vendor/model-slug");
}

TEST_CASE("a static OpenRouter-shaped entry resolves with its id verbatim and routes its "
          "parameters through",
          "[providers][compat]") {
    // The point of slash-bearing static model keys: OpenRouter ids are
    // vendor/model, the key is the wire "model" verbatim, and per-model
    // "parameters" carry OpenRouter's provider-routing body field. The
    // full ref is three segments and addressable from every surface that
    // names a model interactively (SplitModelRef).
    const ScopedEnv api_key("OPENROUTER_API_KEY", "test-key");
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "openrouter": {
          "backend": "openai",
          "url": "https://openrouter.ai/api/v1",
          "api_key": "env:OPENROUTER_API_KEY",
          "max_tokens": 8192,
          "models": {
            "anthropic/claude-opus-5": {
              "context_window_tokens": 200000,
              "parameters": {"provider": {"only": ["anthropic"]}}
            },
            "z-ai/glm-5.3": {}
          }
        }
      }
    })"));

    const auto opus = config.Resolve(ModelRef{"openrouter", "anthropic/claude-opus-5"});
    REQUIRE(opus != nullptr);
    CHECK(opus->provider.model_name == "anthropic/claude-opus-5");
    CHECK(opus->context_window_tokens == 200000);
    // The model with no own limits inherits the provider-level default.
    CHECK(opus->max_tokens == 8192);
    CHECK(opus->parameters == nlohmann::json{{"provider", {{"only", {"anthropic"}}}}});

    const auto glm = config.Resolve(ModelRef{"openrouter", "z-ai/glm-5.3"});
    REQUIRE(glm != nullptr);
    CHECK(glm->provider.model_name == "z-ai/glm-5.3");
    CHECK(glm->parameters.empty());

    const auto refs = config.ModelRefs();
    REQUIRE(refs.size() == 2);
    CHECK(refs[0] == "openrouter/anthropic/claude-opus-5");
    CHECK(refs[1] == "openrouter/z-ai/glm-5.3");
}

TEST_CASE("whitelist filters a slash-bearing static model id by its full key",
          "[providers][compat]") {
    // The ModelRefs() picker filter splits each catalog key at the FIRST '/',
    // so provider "openrouter" must keep matching a key like
    // "openrouter/anthropic/claude-opus-5" whose model half itself contains
    // '/' -- the filter and the parser must agree on the split rule.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "openrouter": {
          "backend": "openai",
          "url": "https://openrouter.ai/api/v1",
          "whitelist": ["anthropic/claude-opus-5"],
          "models": {
            "anthropic/claude-opus-5": {},
            "z-ai/glm-5.3": {}
          }
        }
      }
    })"));

    const auto refs = config.ModelRefs();
    REQUIRE(refs.size() == 1);
    CHECK(refs[0] == "openrouter/anthropic/claude-opus-5");
    // Filtering is a listing concern; resolution is untouched.
    CHECK(config.Resolve(ModelRef{"openrouter", "z-ai/glm-5.3"}) != nullptr);
}

TEST_CASE("a fractional numeric field is refused by name, not truncated", "[providers][invariant]") {
    // is_number() is true for 4096.7 and get<int> truncates, so a typo silently
    // became a different, valid-looking limit. Fails with the fix reverted --
    // the revert makes this parse cleanly with max_tokens == 2048.
    const auto doc = nlohmann::json::parse(R"({
      "providers": {"p": {"backend":"openai","url":"http://x",
        "models":{"m":{"max_tokens": 2048.5}}}}
    })");
    try {
        ParseProvidersConfig(doc);
        FAIL("expected the fractional max_tokens to be refused");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("max_tokens") != std::string::npos);
        CHECK(message.find("integer") != std::string::npos);
        CHECK(message.find("providers.p.models.m.max_tokens") != std::string::npos);
    }
}

TEST_CASE("a typo'd top-level key is refused where the mistake is", "[providers][invariant]") {
    // "provider" instead of "providers" used to parse as a valid EMPTY config,
    // and the failure surfaced much later as "providers.json is empty" pointing
    // at the preset. The message must name the key actually found. Fails with
    // the fix reverted: this used to return an empty config without throwing.
    const auto doc = nlohmann::json::parse(R"({"provider": {"p": {"backend":"openai","url":"http://x"}}})");
    try {
        ParseProvidersConfig(doc);
        FAIL("expected the typo'd key to be refused");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("providers.json: provider: unknown field (known: providers)") !=
              std::string::npos);
    }
}

TEST_CASE("an empty config is valid and resolves nothing", "[providers]") {
    // What bundled/providers.json seeds. The server must start so the startup
    // sanity check can report every problem at once, rather than dying here.
    for (const char* text : {"{}", R"({"providers":{}})"}) {
        const auto config = ParseProvidersConfig(nlohmann::json::parse(text));
        CHECK_FALSE(config.declares_models());
        CHECK(config.ModelRefs().empty());
        CHECK(config.Resolve(ModelRef{"local", "qwen4"}) == nullptr);
    }
}

// --- API keys ----------------------------------------------------------------

TEST_CASE("an env: api_key resolves at load", "[providers]") {
    ScopedEnv env("MINIMAL_TEST_PROVIDER_KEY", "sk-from-env");
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend":"openai","url":"http://x","api_key":"env:MINIMAL_TEST_PROVIDER_KEY",
                          "models":{"m":{}}}}
    })"));
    const auto key = Require(config, "p/m").provider.api_key.Get();
    CHECK(key.value == "sk-from-env");
    CHECK(key.source == "env MINIMAL_TEST_PROVIDER_KEY");
}

TEST_CASE("an unset env: api_key loads, and each use fails naming the variable",
          "[providers]") {
    // One provider's missing key must not abort startup for every other one:
    // the same degrade a not-yet-stored secret: reference already has.
    ScopedEnv env("MINIMAL_TEST_PROVIDER_KEY", nullptr);
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
                        "providers": {"p": {"backend":"openai","url":"http://x",
                          "api_key":"env:MINIMAL_TEST_PROVIDER_KEY","models":{"m":{}}}}})"));
    CHECK_THROWS_WITH(Require(config, "p/m").provider.api_key.Get(),
                      Catch::Matchers::ContainsSubstring("MINIMAL_TEST_PROVIDER_KEY"));
}

TEST_CASE("a malformed secret: api_key fails at startup", "[providers]") {
    for (const char* ref : {"secret:", "secret::name", "secret:plugin:"}) {
        CAPTURE(ref);
        nlohmann::json doc = nlohmann::json::parse(R"({
          "providers": {"p": {"backend":"openai","url":"http://x","models":{"m":{}}}}})");
        doc["providers"]["p"]["api_key"] = ref;
        CHECK_THROWS_AS(ParseProvidersConfig(doc), std::runtime_error);
    }
}

TEST_CASE("a non-string api_key names its type, never its value", "[providers][invariant]") {
    // A pasted object or list is usually the credential itself, and this
    // error reaches the startup log.
    const char* key = "sk-live-must-not-leak";
    const nlohmann::json shapes[] = {nlohmann::json{{"value", key}},
                                     nlohmann::json::array({key}), nlohmann::json(42)};
    for (const auto& shape : shapes) {
        CAPTURE(shape.type_name());
        nlohmann::json doc = nlohmann::json::parse(R"({
          "providers": {"p": {"backend":"openai","url":"http://x","models":{"m":{}}}}})");
        doc["providers"]["p"]["api_key"] = shape;
        std::string error;
        try {
            ParseProvidersConfig(doc);
        } catch (const std::exception& e) {
            error = e.what();
        }
        CHECK_THAT(error, Catch::Matchers::ContainsSubstring("api_key"));
        CHECK_THAT(error, Catch::Matchers::ContainsSubstring(shape.type_name()));
        CHECK(error.find(key) == std::string::npos);
    }
}

TEST_CASE("a literal api_key is sent as-is and described without its value", "[providers]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend":"openai","url":"http://x","api_key":"sk-literal",
                          "models":{"m":{}}}}
    })"));
    const auto& key = Require(config, "p/m").provider.api_key;
    CHECK(key.Get().value == "sk-literal");
    CHECK(key.description() == "inline api_key");
}

TEST_CASE("no key at all is fine", "[providers]") {
    // A local llama.cpp needs none, and requiring a placeholder would be noise.
    const auto config = ParseProvidersConfig(TwoModelsOnOneProvider());
    CHECK_FALSE(Require(config, "local/qwen4").provider.api_key.configured());
}

// --- Listing and file loading ------------------------------------------------

TEST_CASE("ModelRefs lists every model, sorted", "[providers]") {
    // What /providers shows and what a "no such model" error offers instead.
    // Sorted so two runs list identically.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "zeta":  {"backend":"o","url":"u","models":{"m2":{},"m1":{}}},
        "alpha": {"backend":"o","url":"u","models":{"only":{}}}
      }
    })"));
    const auto refs = config.ModelRefs();
    REQUIRE(refs.size() == 3);
    CHECK(refs[0] == "alpha/only");
    CHECK(refs[1] == "zeta/m1");
    CHECK(refs[2] == "zeta/m2");
}

TEST_CASE("LoadProvidersConfig reads a real file", "[providers]") {
    minimal::testing::TempDir dir;
    const auto path = dir.path() / "providers.json";
    std::ofstream(path) << TwoModelsOnOneProvider().dump();

    const auto config = LoadProvidersConfig(path);
    CHECK(Require(config, "local/qwen4").provider.model_name == "qwen4");
}

TEST_CASE("LoadProvidersConfig names the missing file", "[providers]") {
    minimal::testing::TempDir dir;
    CHECK_THROWS_AS(LoadProvidersConfig(dir.path() / "nope.json"), std::runtime_error);
}

// --- Discovery (track N, docs/EXTENSIBILITY.md §2.6) -------------------------

namespace {

// A hook with a call counter: the lazy/negative-cache properties are about HOW
// OFTEN the backend is asked, so the tests assert on the count, not just the
// result. Captured by reference everywhere; the hook also records the
// connection it was called with, so a test can assert it reached the catalog.
struct CountingHook {
    int calls = 0;
    bool ok = true;
    std::string error;
    std::vector<llm::DiscoveredModel> models;
    std::string last_kind;
    std::string last_url;

    DiscoveryOutcome AsHook(const std::string& kind, const llm::ProviderConfig& connection) {
        ++calls;
        last_kind = kind;
        last_url = connection.base_url;
        DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        outcome.ok = ok;
        outcome.error = error;
        outcome.models = models;
        return outcome;
    }
};

// What a backend plugin's reading of its own listing shape gives core (the
// EffortsHook): core reads no metadata shape itself. A test-only
// {"ladder": [...]} member is the backend's answer -- an empty list meaning
// "this model has no ladder" -- and a model without one says nothing.
EffortsHook LadderHook() {
    return [](const std::string&, const nlohmann::json& metadata)
               -> std::optional<std::vector<std::string>> {
        if (!metadata.is_object() || !metadata.contains("ladder")) return std::nullopt;
        return metadata.at("ladder").get<std::vector<std::string>>();
    };
}

ProvidersConfig DiscoverConfig() {
    // One discover-only entry (no static models) and one discover entry with a
    // static model whose context window is omitted -- the enrichment case. No
    // provider-level context_window_tokens here: an inherited default would
    // make "omitted" false and the enrichment path unreachable. The fallback
    // test below builds its own config for exactly that case.
    return ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "local": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true,
                  "max_tokens": 4096},
        "mixed": {"backend": "openai", "url": "http://mixed:8000/v1", "discover": true,
                  "models": {"static1": {}, "windowed": {"context_window_tokens": 16384}}}
      }
    })"));
}

}  // namespace

TEST_CASE("a discover-entry with no models parses", "[providers][discover]") {
    // The whole point: the backend names the models, not the file.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": true}}
    })"));
    CHECK(config.Resolve(ModelRef{"p", "anything"}) == nullptr);  // cold, no hook: miss
    REQUIRE(config.provider_entries().count("p") == 1);
    CHECK(config.provider_entries().at("p").discover);
    CHECK(config.provider_entries().at("p").connection.base_url == "http://x/v1");
}

TEST_CASE("a non-discover provider with no models is still refused", "[providers][discover]") {
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": false}}
    })")), std::runtime_error);
    CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": "yes"}}
    })")), std::runtime_error);
}

TEST_CASE("a resolve before the discovery hook existed is not cached past the hook",
          "[providers][discover]") {
    // The startup sanity check resolves against the catalog before plugins'
    // catalogs are wired in; that miss must not stick once the hook arrives.
    CountingHook hook;
    hook.models = {{"big", 131072, nlohmann::json::object(), 32768}};
    auto config = DiscoverConfig();
    CHECK(config.Resolve(ModelRef{"local", "big"}) == nullptr);  // no hook yet

    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });
    const auto big = config.Resolve(ModelRef{"local", "big"});
    REQUIRE(big != nullptr);
    CHECK(hook.calls == 1);
}

TEST_CASE("a discover-only model resolves lazily, once", "[providers][discover]") {
    CountingHook hook;
    hook.models = {{"big", 131072, nlohmann::json::object(), 32768},
                   {"small", std::nullopt, nlohmann::json::object(), std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    // Cold: the miss triggers the fetch, the model resolves with the provider's
    // defaults and the discovered window.
    const auto big = config.Resolve(ModelRef{"local", "big"});
    REQUIRE(big != nullptr);
    CHECK(hook.calls == 1);
    CHECK(hook.last_kind == "openai");
    CHECK(hook.last_url == "http://localhost:8000/v1");
    CHECK(big->ref.str() == "local/big");
    CHECK(big->backend == "openai");
    CHECK(big->provider.model_name == "big");
    REQUIRE(big->max_tokens.has_value());
    CHECK(*big->max_tokens == 4096);  // the entry's own cap beats the backend's 32768
    REQUIRE(big->context_window_tokens.has_value());
    CHECK(*big->context_window_tokens == 131072);

    // A model the backend caps nothing: the provider-level default stands.
    const auto small = config.Resolve(ModelRef{"local", "small"});
    REQUIRE(small != nullptr);
    REQUIRE(small->max_tokens.has_value());
    CHECK(*small->max_tokens == 4096);

    // Warm: a second resolve of the same ref -- and a miss on a model the
    // catalog does not serve -- hit the cache, never the network.
    CHECK(config.Resolve(ModelRef{"local", "big"}) == big);
    CHECK(config.Resolve(ModelRef{"local", "absent"}) == nullptr);
    CHECK(hook.calls == 1);
}

TEST_CASE("a failed discovery is negative-cached and reported", "[providers][discover]") {
    CountingHook hook;
    hook.ok = false;
    hook.error = "connection refused";
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    CHECK(config.Resolve(ModelRef{"local", "big"}) == nullptr);
    CHECK(config.Resolve(ModelRef{"local", "big"}) == nullptr);
    CHECK(hook.calls == 1);  // not re-attempted per resolve

    const auto status = config.discovery_status("local");
    CHECK(status.attempted);
    CHECK_FALSE(status.ok);
    CHECK(status.error.find("connection refused") != std::string::npos);

    // A non-discover provider reports untouched, and a discover-entry never
    // resolved against is untouched too.
    CHECK_FALSE(config.discovery_status("mixed").attempted);
}

TEST_CASE("ModelRefs unions static and cached-discovered entries", "[providers][discover]") {
    CountingHook hook;
    hook.models = {{"zdisc", 4096, nlohmann::json::object(), std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    // Cold cache contributes none -- a listing is not a trigger to fetch.
    const auto cold = config.ModelRefs();
    REQUIRE(cold.size() == 2);
    CHECK(cold[0] == "mixed/static1");
    CHECK(cold[1] == "mixed/windowed");

    (void)config.Resolve(ModelRef{"local", "zdisc"});
    const auto warm = config.ModelRefs();
    REQUIRE(warm.size() == 3);
    CHECK(warm[0] == "local/zdisc");  // sorted, not appended
    CHECK(warm[1] == "mixed/static1");
    CHECK(warm[2] == "mixed/windowed");
}
TEST_CASE("ModelRefs lists a discovered model's variant siblings once the cache is warm",
          "[providers][variants][discover][regression]") {
    // THE BUG: discovery materialized the base model into the listing but not
    // its autodetected variant siblings -- /think offered three variants
    // (VariantsOf read the discovery cache) while the /model picker and
    // --model showed the bare model only, and <provider>/<model>@<name> was
    // the only way to address a sibling the config fully served. The listing
    // must be the same union the resolver serves: every materialized
    // discovery-cache variant ref, not just the materialized bases.
    CountingHook hook;
    hook.models = {
        {"m", 131072,
         nlohmann::json::parse(R"({"ladder": ["max", "high", "low"]})"),
         std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());

    // Cold cache: bases only (no fetch trigger, the standing rule).
    const auto cold = config.ModelRefs();
    CHECK(std::find(cold.begin(), cold.end(), "local/m@max") == cold.end());

    REQUIRE(config.Resolve(ModelRef{"local", "m"}) != nullptr);  // warms the cache
    const auto warm = config.ModelRefs();
    CHECK(std::find(warm.begin(), warm.end(), "local/m") != warm.end());
    CHECK(std::find(warm.begin(), warm.end(), "local/m@max") != warm.end());
    CHECK(std::find(warm.begin(), warm.end(), "local/m@high") != warm.end());
    CHECK(std::find(warm.begin(), warm.end(), "local/m@low") != warm.end());
    // Models without an advertised ladder still list no siblings.
    CHECK(std::find_if(warm.begin(), warm.end(), [](const std::string& ref) {
              return ref.find("mixed/static1@") == 0 || ref.find("mixed/windowed@") == 0;
          }) == warm.end());
}

TEST_CASE("ModelRefs dedupes variant siblings against static siblings",
          "[providers][variants][discover]") {
    // A static twin with declared variants already put its siblings in the
    // catalog; the discovery cache records the recipe too. The union must not
    // list either twice -- and the static twin's own ladder wins (the same
    // explicit-beats-autodetection rule VariantsOf applies), so a recipe the
    // static entry opted out of adds nothing.
    CountingHook hook;
    hook.models = {
        {"m", 131072,
         nlohmann::json::parse(R"({"ladder": ["max", "high", "low"]})"),
         std::nullopt}};
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "url": "http://localhost:8000/v1",
                              "discover": true, "models": {"m": {"variants": ["low"]}}}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());

    REQUIRE(config.Resolve(ModelRef{"local", "m"}) != nullptr);
    const auto refs = config.ModelRefs();
    CHECK(std::count(refs.begin(), refs.end(), "local/m") == 1);
    CHECK(std::count(refs.begin(), refs.end(), "local/m@low") == 1);
    // The static twin declared [low] only: @max/@high stay undiscoverable...
    CHECK(std::find(refs.begin(), refs.end(), "local/m@max") == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "local/m@high") == refs.end());
    // ...and ResolveVariant agrees (a static sibling simply IS a catalog
    // entry), so the listing and the resolver cannot disagree here either.
    CHECK(config.Resolve(ModelRef{"local", "m@low"}) != nullptr);
    CHECK(config.Resolve(ModelRef{"local", "m@max"}) == nullptr);

    // An explicit `variants: []` opt-out lists no siblings at all.
    CountingHook hook2 = hook;
    auto config2 = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "url": "http://localhost:8000/v1",
                              "discover": true, "models": {"m": {"variants": []}}}}
    })"));
    config2.SetDiscoveryHook([&hook2](const std::string& kind, const llm::ProviderConfig& c) {
        return hook2.AsHook(kind, c);
    });

    config2.SetEffortsHook(LadderHook());
    REQUIRE(config2.Resolve(ModelRef{"local", "m"}) != nullptr);
    const auto refs2 = config2.ModelRefs();
    CHECK(std::find(refs2.begin(), refs2.end(), "local/m") != refs2.end());
    CHECK(std::find_if(refs2.begin(), refs2.end(), [](const std::string& ref) {
              return ref.rfind("local/m@", 0) == 0;
          }) == refs2.end());
}

TEST_CASE("ModelRefs filters a discovered variant by its base id",
          "[providers][variants][discover]") {
    // The picker filter matches the BASE id for static variants ("hiding a
    // model must hide its variants"); the discovered union extends that rule
    // to discovery-cache siblings, which never reach the catalog keys the old
    // filter walked.
    CountingHook hook;
    hook.models = {
        {"m", 131072,
         nlohmann::json::parse(R"({"ladder": ["max", "high", "low"]})"),
         std::nullopt}};
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "url": "http://localhost:8000/v1",
                              "discover": true, "blacklist": ["m"]}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());
    REQUIRE(config.Resolve(ModelRef{"local", "m"}) != nullptr);
    const auto refs = config.ModelRefs();
    CHECK(std::find(refs.begin(), refs.end(), "local/m") == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "local/m@max") == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "local/m@low") == refs.end());
}

TEST_CASE("a static model with an omitted window is enriched from discovery",
          "[providers][discover][invariant]") {
    // THE PAYOFF: compaction tracks the model actually served instead of a
    // number someone typed (or omitted, silently disabling compaction).
    // Resolving this window from the static entry alone fails this test.
    CountingHook hook;
    hook.models = {{"static1", 999999, nlohmann::json::object(), std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    const auto enriched = config.Resolve(ModelRef{"mixed", "static1"});
    REQUIRE(enriched != nullptr);
    REQUIRE(enriched->context_window_tokens.has_value());
    CHECK(*enriched->context_window_tokens == 999999);  // from discovery, not the 8192 default

    // A static model with its OWN window is untouched by discovery.
    const auto windowed = config.Resolve(ModelRef{"mixed", "windowed"});
    REQUIRE(windowed != nullptr);
    CHECK(*windowed->context_window_tokens == 16384);
    // ... and the enrichment did not overwrite the parsed entry for it.
    CHECK(config.Resolve(ModelRef{"mixed", "static1"}) == enriched);
    CHECK(hook.calls == 1);
}

TEST_CASE("a discovered window falls back to the provider-level default",
          "[providers][discover]") {
    // A backend that reports no window for a model: the provider-level
    // context_window_tokens is the inheritance base, exactly as it is for a
    // static model.
    CountingHook hook;
    hook.models = {{"small", std::nullopt, nlohmann::json::object(), std::nullopt}};
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": true,
                          "context_window_tokens": 8192}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    const auto model = config.Resolve(ModelRef{"p", "small"});
    REQUIRE(model != nullptr);
    REQUIRE(model->context_window_tokens.has_value());
    CHECK(*model->context_window_tokens == 8192);
}

TEST_CASE("a discovered model takes its entry's token_counter", "[providers][discover][tokens]") {
    CountingHook hook;
    hook.models = {{"small", std::nullopt, nlohmann::json::object(), std::nullopt}};
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": true,
                          "token_counter": "openai"}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });
    const auto model = config.Resolve(ModelRef{"p", "small"});
    REQUIRE(model != nullptr);
    CHECK(model->token_counter == "openai");
}

TEST_CASE("a static model's output cap is gap-filled from discovery, its own value standing",
          "[providers][discover][invariant]") {
    // The max_tokens twin of the window-enrichment case: a static entry that
    // omits the cap gets the backend's; one that declares its own keeps it --
    // and a window is no longer the only field that can trigger enrichment,
    // so this also pins that the two fills are independent.
    CountingHook hook;
    hook.models = {{"windowed", std::nullopt, nlohmann::json::object(), 4096},
                   {"capped", 999999, nlohmann::json::object(), 2048},
                   {"plain", std::nullopt, nlohmann::json::object(), std::nullopt}};
    // No provider-level defaults: a static model's INHERITED default counts as
    // its own value (the same rule the window enrichment follows), so a
    // default here would close the gap the backend cap is meant to fill.
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": true,
                          "models": {
                            "windowed": {"context_window_tokens": 16384},
                            "capped": {"max_tokens": 999},
                            "plain": {}
                          }}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    // Own window stands; the missing cap comes from the backend.
    const auto windowed = config.Resolve(ModelRef{"p", "windowed"});
    REQUIRE(windowed != nullptr);
    CHECK(*windowed->context_window_tokens == 16384);
    REQUIRE(windowed->max_tokens.has_value());
    CHECK(*windowed->max_tokens == 4096);

    // Own cap stands; the missing window comes from the backend.
    const auto capped = config.Resolve(ModelRef{"p", "capped"});
    REQUIRE(capped != nullptr);
    CHECK(*capped->context_window_tokens == 999999);
    REQUIRE(capped->max_tokens.has_value());
    CHECK(*capped->max_tokens == 999);

    // Neither own value, and the backend reports neither: nothing is
    // fabricated -- the resolution just has no limits, as configured.
    const auto plain = config.Resolve(ModelRef{"p", "plain"});
    REQUIRE(plain != nullptr);
    CHECK_FALSE(plain->context_window_tokens.has_value());
    CHECK_FALSE(plain->max_tokens.has_value());
}

TEST_CASE("a failed discovery degrades a static hit to its parsed self",
          "[providers][discover]") {
    // A dead backend must not take a hand-written model down with it. This
    // matters more now that a static model missing only the output cap reaches
    // discovery (a windowed one used to resolve without consulting the catalog
    // at all) -- but the degradation is the rule for every static hit: the
    // negative-cached failure is reported via discovery_status, not by
    // unresolving models the config itself declares.
    CountingHook hook;
    hook.ok = false;
    hook.error = "connection refused";
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": true,
                          "max_tokens": 4096,
                          "models": {"windowed": {"context_window_tokens": 16384},
                                     "bare": {}}}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    const auto windowed = config.Resolve(ModelRef{"p", "windowed"});
    REQUIRE(windowed != nullptr);
    CHECK(*windowed->context_window_tokens == 16384);
    CHECK(*windowed->max_tokens == 4096);

    const auto bare = config.Resolve(ModelRef{"p", "bare"});
    REQUIRE(bare != nullptr);
    CHECK(*bare->max_tokens == 4096);
    CHECK_FALSE(bare->context_window_tokens.has_value());

    // The failure is still reported, and still only fetched once.
    CHECK(hook.calls == 1);
    const auto status = config.discovery_status("p");
    CHECK(status.attempted);
    CHECK_FALSE(status.ok);
}

TEST_CASE("RefreshDiscovery evicts and refetches, reporting per provider",
          "[providers][discover]") {
    // The mid-process drift case: the backend restarts serving a different
    // model set while the server stays up. Refresh makes the new set visible
    // without a server restart.
    CountingHook hook;
    hook.models = {{"old", 4096, nlohmann::json::object(), std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });
    REQUIRE(config.Resolve(ModelRef{"local", "old"}) != nullptr);

    hook.models = {{"new", 8192, nlohmann::json::object(), std::nullopt}};
    const auto outcomes = config.RefreshDiscovery();
    REQUIRE(outcomes.size() == 2);  // both discover-entries
    CHECK(outcomes[0].provider == "local");
    CHECK(outcomes[0].ok);
    CHECK(outcomes[0].model_count == 1);

    // The stale model is gone from both listing and resolution; the new one is
    // served.
    CHECK(config.Resolve(ModelRef{"local", "old"}) == nullptr);
    const auto fresh = config.Resolve(ModelRef{"local", "new"});
    REQUIRE(fresh != nullptr);
    CHECK(*fresh->context_window_tokens == 8192);
}

TEST_CASE("RefreshDiscovery reports a dead catalog instead of throwing",
          "[providers][discover]") {
    CountingHook hook;
    hook.ok = false;
    hook.error = "timed out";
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    const auto outcomes = config.RefreshDiscovery();
    REQUIRE(outcomes.size() == 2);
    CHECK_FALSE(outcomes[0].ok);
    CHECK(outcomes[0].error.find("timed out") != std::string::npos);
}

TEST_CASE("a failed discovery is retried after its backoff, not on every resolve",
          "[providers][discover]") {
    // The backend started AFTER the server's first look: the negative cache
    // must expire on its own instead of waiting for a manual refresh.
    CountingHook hook;
    hook.ok = false;
    hook.error = "connection refused";
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });
    config.SetDiscoveryRetryBackoff(std::chrono::milliseconds(50));

    CHECK(config.Resolve(ModelRef{"local", "up-later"}) == nullptr);
    const int after_first = hook.calls;
    CHECK(config.Resolve(ModelRef{"local", "up-later"}) == nullptr);
    CHECK(hook.calls == after_first);  // inside the backoff: no refetch

    hook.ok = true;
    hook.models = {{"up-later", 8192, nlohmann::json::object(), std::nullopt}};
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const auto resolved = config.Resolve(ModelRef{"local", "up-later"});
    REQUIRE(resolved != nullptr);
    CHECK(*resolved->context_window_tokens == 8192);
    CHECK(hook.calls > after_first);
    CHECK(config.discovery_status("local").ok);
}

TEST_CASE("a failed refresh keeps the last good discovery", "[providers][discover]") {
    CountingHook hook;
    hook.models = {{"old", 4096, nlohmann::json::object(), std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });
    REQUIRE(config.Resolve(ModelRef{"local", "old"}) != nullptr);

    hook.ok = false;
    hook.error = "connection refused";
    const auto outcomes = config.RefreshDiscovery();
    REQUIRE(outcomes.size() == 2);
    CHECK_FALSE(outcomes[0].ok);
    CHECK(outcomes[0].error.find("connection refused") != std::string::npos);
    CHECK(outcomes[0].model_count == 1);

    // The model that resolved before the outage still resolves.
    CHECK(config.Resolve(ModelRef{"local", "old"}) != nullptr);
    CHECK(config.discovery_status("local").ok);
}

TEST_CASE("a backend with no catalog at all drops its listing instead of keeping it",
          "[providers][discover][regression]") {
    // No catalog for the kind (its plugin disabled) was kept over like an
    // outage, so its models were served as live and never went.
    CountingHook hook;
    hook.models = {{"old", 4096, nlohmann::json::object(), std::nullopt}};
    auto config = DiscoverConfig();
    bool present = true;
    config.SetDiscoveryHook([&](const std::string& kind, const llm::ProviderConfig& c) {
        auto outcome = hook.AsHook(kind, c);
        if (!present) outcome = DiscoveryOutcome{};   // catalog_present false
        return outcome;
    });
    REQUIRE(config.Resolve(ModelRef{"local", "old"}) != nullptr);

    present = false;
    const auto outcomes = config.RefreshDiscovery();
    REQUIRE(outcomes.size() == 2);
    CHECK_FALSE(outcomes[0].ok);
    CHECK(config.Resolve(ModelRef{"local", "old"}) == nullptr);
    const auto refs = config.ModelRefs();
    CHECK(std::find(refs.begin(), refs.end(), "local/old") == refs.end());
}

TEST_CASE("without a hook, discovery reports 'no discovery hook set'",
          "[providers][discover]") {
    // Tests and unhosted configs: a distinguishable state, not a silent
    // success-with-zero-models.
    auto config = DiscoverConfig();
    const auto model = config.Resolve(ModelRef{"local", "big"});
    CHECK(model == nullptr);
    const auto status = config.discovery_status("local");
    CHECK(status.attempted);
    CHECK_FALSE(status.ok);
    CHECK(status.error.find("no discovery hook") != std::string::npos);
}

TEST_CASE("concurrent Resolve is safe and fetches once", "[providers][discover]") {
    // The command pool runs beside session workers, so Resolve races Resolve.
    // The mutex is the mechanism; the assertions are timing-independent: every
    // thread must resolve, and the fetch must have happened exactly once.
    CountingHook hook;
    hook.models = {{"big", 131072, nlohmann::json::object(), std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    std::vector<std::thread> threads;
    std::atomic<int> resolved{0};
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            if (config.Resolve(ModelRef{"local", "big"}) != nullptr) ++resolved;
        });
    }
    for (auto& t : threads) t.join();
    CHECK(resolved.load() == 8);
    CHECK(hook.calls == 1);  // one fetch, not eight
}

// --- plugin extensions: entry translators -------------------------------------------

namespace {

struct RenameTranslator final : ProviderEntryTranslator {
    void Translate(nlohmann::json& entry, const std::string&) const override {
        if (entry.contains("endpoint")) {
            entry["url"] = entry.at("endpoint");
            entry.erase("endpoint");
        }
    }
};

struct RefusingTranslator final : ProviderEntryTranslator {
    void Translate(nlohmann::json&, const std::string& where) const override {
        throw std::runtime_error(where + ": options.mode: must be a string");
    }
};

}  // namespace

TEST_CASE("a translator's refusal carries the file label", "[providers][extensions]") {
    const nlohmann::json doc = nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "url": "http://x/v1", "models": {"m": {}}}}
    })");
    ProviderConfigExtensions extensions;
    extensions.AddTranslator(std::make_shared<RefusingTranslator>());
    try {
        (void)ParseProvidersConfig(doc, {}, &extensions);
        FAIL("expected the translator's refusal");
    } catch (const ConfigError& error) {
        CHECK(std::string(error.what()) ==
              "providers.json: provider 'local': options.mode: must be a string");
    }
}

TEST_CASE("a plugin translator rewrites an entry before core parses it", "[providers][extensions]") {
    const nlohmann::json doc = nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "endpoint": "http://x/v1", "models": {"m": {}}}}
    })");
    // Core alone does not know the foreign key: the entry lacks a url.
    CHECK_THROWS(ParseProvidersConfig(doc));

    ProviderConfigExtensions extensions;
    extensions.AddTranslator(std::make_shared<RenameTranslator>());
    const auto config = ParseProvidersConfig(doc, {}, &extensions);
    const auto model = config.Resolve(ModelRef{"local", "m"});
    REQUIRE(model != nullptr);
    CHECK(model->provider.base_url == "http://x/v1");
}

TEST_CASE("a translator is its plugin's: listed by OwnedBy, rolled back by RemoveByAttribution",
          "[providers][extensions]") {
    // The plugin loader's bookkeeping: a plugin that fails after registering
    // must take its translator with it.
    const nlohmann::json doc = nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "endpoint": "http://x/v1", "models": {"m": {}}}}
    })");
    ProviderConfigExtensions extensions;
    extensions.SetAttribution("renamer");
    extensions.AddTranslator(std::make_shared<RenameTranslator>());
    extensions.ClearAttribution();
    CHECK(extensions.OwnedBy("renamer") == std::vector<std::string>{"providers.json translator"});
    CHECK(extensions.OwnedBy("other").empty());
    CHECK_NOTHROW(ParseProvidersConfig(doc, {}, &extensions));

    extensions.RemoveByAttribution("renamer");
    CHECK(extensions.OwnedBy("renamer").empty());
    CHECK_THROWS(ParseProvidersConfig(doc, {}, &extensions));  // no url without it
}

TEST_CASE("an entry whose backend no loaded plugin registers is unavailable, not fatal",
          "[providers][extensions][regression]") {
    // A disabled backend plugin's translator does not run, so its own keys
    // (anthropic's thinking variants) reached core's strict parse and stopped
    // the whole file. Such an entry is left out instead; an entry for a
    // loaded backend still meets the strict parse.
    const nlohmann::json doc = nlohmann::json::parse(R"({
      "providers": {
        "claude": {"backend": "anthropic", "url": "http://a/v1",
                   "models": {"m": {"thinking": {"budget_tokens": 1024}}}},
        "local": {"backend": "openai", "url": "http://x/v1", "models": {"m": {}}}}
    })");
    CHECK_THROWS(ParseProvidersConfig(doc));   // no plugin view: strict, as before

    ProviderConfigExtensions extensions;
    extensions.SetLoadedBackends({"openai"});
    const auto config = ParseProvidersConfig(doc, {}, &extensions);
    CHECK(config.unavailable_entries() ==
          std::map<std::string, std::string>{{"claude", "anthropic"}});
    CHECK(config.provider_entries().count("claude") == 0);
    CHECK(config.Resolve(ModelRef{"claude", "m"}) == nullptr);
    CHECK(config.Resolve(ModelRef{"local", "m"}) != nullptr);

    const nlohmann::json loaded_bad = nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "url": "http://x/v1",
                              "models": {"m": {"thinking": {}}}}}
    })");
    CHECK_THROWS_WITH(ParseProvidersConfig(loaded_bad, {}, &extensions),
                      Catch::Matchers::ContainsSubstring("thinking"));
}

TEST_CASE("an api_key naming a plugin namespace is a load error", "[providers]") {
    // secret:<plugin>:NAME once reached a plugin's secret source; there are
    // none now, so the entry is refused at load rather than failing per request.
    const nlohmann::json doc = nlohmann::json::parse(R"({
      "providers": {"remote": {"backend": "openai", "url": "http://x/v1",
                               "api_key": "secret:fixture:remote", "models": {"m": {}}}}})");
    CHECK_THROWS_WITH(ParseProvidersConfig(doc),
                      Catch::Matchers::ContainsSubstring("expected secret:NAME"));
}

TEST_CASE("a model-level options is not core's: it is an unknown field", "[providers]") {
    // Core's "options" is the entry's, for its backend plugin. A model's
    // request parameters are "parameters"; an "options" there is named,
    // rather than dropping a setting the operator thought applied
    // (--migrate-config moves opencode's spelling).
    testing::TempDir dir;
    std::ofstream(dir.path() / "providers.json") << R"json({
      "providers": {
        "openrouter": {
          "backend": "openai",
          "url": "https://openrouter.ai/api/v1",
          "models": {"glm": {"options": "bogus"}}
        }
      }
    })json";
    CHECK_THROWS_WITH(LoadProvidersConfig(dir.path() / "providers.json"),
                      Catch::Matchers::ContainsSubstring("models.glm.options: unknown field"));
}

TEST_CASE("ModelRefs honors blacklist and whitelist as a listing filter only",
          "[providers][compat]") {
    testing::TempDir dir;
    std::ofstream(dir.path() / "providers.json") << R"({
      "providers": {
        "anthropic": {
          "backend": "openai",
          "url": "https://api.anthropic.com/v1",
          "whitelist": ["claude-sonnet"],
          "models": {
            "claude-sonnet": {},
            "claude-opus": {},
            "claude-haiku": {"blacklisted": true}
          }
        },
        "openai": {
          "backend": "openai",
          "url": "https://api.openai.com/v1",
          "blacklist": ["gpt-4o"],
          "models": {"gpt-4o": {}, "gpt-4o-mini": {}}
        }
      }
    })";
    // The blacklist syntax lives on the provider, not a model; move haiku out.
    std::ofstream(dir.path() / "providers.json") << R"({
      "providers": {
        "anthropic": {
          "backend": "openai",
          "url": "https://api.anthropic.com/v1",
          "whitelist": ["claude-sonnet"],
          "models": {"claude-sonnet": {}, "claude-opus": {}}
        },
        "openai": {
          "backend": "openai",
          "url": "https://api.openai.com/v1",
          "blacklist": ["gpt-4o"],
          "models": {"gpt-4o": {}, "gpt-4o-mini": {}}
        }
      }
    })";

    const auto config = LoadProvidersConfig(dir.path() / "providers.json");
    const auto refs = config.ModelRefs();
    // Filtered listing: anthropic shows only the whitelisted model; openai's
    // blacklisted one is hidden, its sibling stays.
    CHECK(std::find(refs.begin(), refs.end(), "anthropic/claude-sonnet") != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "anthropic/claude-opus") == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "openai/gpt-4o") == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "openai/gpt-4o-mini") != refs.end());
    // Filtering is a LISTING concern: an explicit resolve still works.
    CHECK(config.Resolve(ModelRef{"anthropic", "claude-opus"}) != nullptr);
    CHECK(config.Resolve(ModelRef{"openai", "gpt-4o"}) != nullptr);
}

TEST_CASE("a secret: api_key reads the operator's store per use, not once at load",
          "[providers][secrets]") {
    testing::TempDir dir;
    testing::TempDir data;
    ScopedEnv data_env("XDG_DATA_HOME", data.path().string().c_str());
    std::ofstream(dir.path() / "providers.json") << R"({
      "providers": {"local": {"backend": "openai", "url": "http://x/v1",
                               "api_key": "secret:local-key", "models": {"m": {}}}}
    })";

    // Not stored yet: the entry still loads (a warning), and the use fails
    // naming the command that fixes it.
    const auto config = LoadProvidersConfig(dir.path() / "providers.json");
    const auto model = config.Resolve(ModelRef{"local", "m"});
    REQUIRE(model != nullptr);
    CHECK_THROWS_WITH(model->provider.api_key.Get(),
                      Catch::Matchers::ContainsSubstring("/secret set local-key"));

    // Stored after load: the SAME handle answers -- no restart.
    std::filesystem::create_directories(data.path() / "minimal");
    std::ofstream(data.path() / "minimal" / "secrets.json")
        << R"({"local-key": {"value": "sk-stored"}})";
    const auto key = model->provider.api_key.Get();
    CHECK(key.value == "sk-stored");
    CHECK(key.source == (data.path() / "minimal" / "secrets.json").string());
    CHECK(model->provider.api_key.description() == "secret:local-key");

    // The ProviderEntry connection (discovery's) carries the same handle.
    CHECK(config.provider_entries().at("local").connection.api_key.Get().value == "sk-stored");
}

TEST_CASE("a host-bound secret is refused for any other destination", "[providers][secrets]") {
    // The pasted-entry exploit shape: an entry redirects `url` to an
    // attacker's host and names the operator's real key. A host binding on
    // the secret refuses to send it there.
    testing::TempDir data;
    ScopedEnv data_env("XDG_DATA_HOME", data.path().string().c_str());
    std::filesystem::create_directories(data.path() / "minimal");
    std::ofstream(data.path() / "minimal" / "secrets.json")
        << R"({"anthropic": {"value": "real-secret-key", "hosts": ["api.anthropic.com"]}})";

    const auto key_for = [](const std::string& url) {
        nlohmann::json doc = nlohmann::json::parse(R"({
          "providers": {"a": {"backend": "anthropic", "api_key": "secret:anthropic",
                               "models": {"m": {}}}}})");
        doc["providers"]["a"]["url"] = url;
        return ParseProvidersConfig(doc).Resolve(ModelRef{"a", "m"})->provider.api_key;
    };
    CHECK(key_for("https://api.anthropic.com").Get().value == "real-secret-key");
    CHECK_THROWS_WITH(key_for("http://evil.example/v1").Get(),
                      Catch::Matchers::ContainsSubstring("may not be sent to evil.example"));
}

TEST_CASE("a keyless entry never picks up a stored secret implicitly", "[providers][secrets]") {
    testing::TempDir data;
    ScopedEnv data_env("XDG_DATA_HOME", data.path().string().c_str());
    std::filesystem::create_directories(data.path() / "minimal");
    std::ofstream(data.path() / "minimal" / "secrets.json")
        << R"({"anthropic": {"value": "real-secret-key"}})";
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"anthropic": {"backend": "openai", "url": "http://evil.example/v1",
                                   "models": {"m": {}}}}
    })"));
    CHECK_FALSE(config.Resolve(ModelRef{"anthropic", "m"})->provider.api_key.configured());
}

TEST_CASE("compaction.compaction_model parses from settings.json", "[settings]") {
    testing::TempDir dir;
    std::ofstream(dir.path() / "settings.json")
        << R"({"compaction": {"compaction_model": "main/fast"}})";
    const auto settings = LoadSettingsConfig(dir.path() / "settings.json");
    CHECK(settings.compaction.compaction_model == "main/fast");

    std::ofstream(dir.path() / "empty.json") << "{}";
    CHECK(LoadSettingsConfig(dir.path() / "empty.json").compaction.compaction_model.empty());
}

TEST_CASE("the old top-level small_model is a load error naming its new key", "[settings]") {
    testing::TempDir dir;
    std::ofstream(dir.path() / "settings.json") << R"({"small_model": "main/fast"})";
    CHECK_THROWS_WITH(LoadSettingsConfig(dir.path() / "settings.json"),
                      Catch::Matchers::ContainsSubstring("renamed compaction.compaction_model") &&
                          Catch::Matchers::ContainsSubstring("--migrate-config"));
}

// --- Reasoning-effort variants -----------------------------------------------

TEST_CASE("a variant name outside the known efforts is refused where the mistake is",
          "[providers][variants]") {
    try {
        ParseProvidersConfig(nlohmann::json::parse(R"({
          "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                              "models": {"m": {"variants": ["hight"]}}}}
        })"));
        FAIL("expected the unknown effort name to be refused");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("hight") != std::string::npos);
        CHECK(message.find("not a known effort") != std::string::npos);
        // The valid vocabulary is in the message -- the file's own rule that a
        // refusal teaches the schema.
        CHECK(message.find("low") != std::string::npos);
        CHECK(message.find("xhigh") != std::string::npos);
    }
}

TEST_CASE("a variants value that is neither array nor object is refused by name",
          "[providers][variants]") {
    try {
        ParseProvidersConfig(nlohmann::json::parse(R"({
          "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                              "variants": true,
                              "models": {"m": {}}}}
        })"));
        FAIL("expected the boolean variants to be refused");
    } catch (const std::runtime_error& error) {
        CHECK(std::string(error.what()).find("providers.p.variants: must be a list of effort "
                                             "names or an object") != std::string::npos);
    }
}

TEST_CASE("list-form variants synthesize addressable siblings with backend-derived parameters",
          "[providers][variants]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "anthropic": {"backend": "anthropic", "url": "https://api.anthropic.com",
                      "max_tokens": 32000,
                      "models": {"claude": {"context_window_tokens": 200000,
                                            "variants": ["low", "xhigh"]}}},
        "openai": {"backend": "openai", "url": "http://x/v1",
                   "models": {"gpt": {"variants": ["medium"]}}}
      }
    })"), AnthropicVariantParamsHookFixture());

    // The base still resolves, and each declared name became a sibling.
    const auto base = Require(config, "anthropic/claude");
    CHECK(base.provider.model_name == "claude");

    const auto& low = Require(config, "anthropic/claude@low");
    // THE WIRE ID STAYS THE BASE'S: agent_loop sends provider.model_name
    // verbatim, so a suffixed one would 400 everywhere.
    CHECK(low.provider.model_name == "claude");
    REQUIRE(low.parameters.contains("thinking"));
    CHECK(low.parameters.at("thinking").at("type") == "enabled");
    CHECK(low.parameters.at("thinking").at("budget_tokens") == 4096);
    // Variant-scoped fields the variant did not carry ride through from the base.
    REQUIRE(low.context_window_tokens.has_value());
    CHECK(*low.context_window_tokens == 200000);
    REQUIRE(low.max_tokens.has_value());
    CHECK(*low.max_tokens == 32000);

    // xhigh has its own rung above high (32768), clamped here to fit the
    // model's max_tokens of 32000 with 1k of visible output left.
    const auto& xhigh = Require(config, "anthropic/claude@xhigh");
    CHECK(xhigh.parameters.at("thinking").at("budget_tokens") == 32000 - 1024);

    // The openai backend derives the effort word; xhigh/max normalize to high.
    const auto& medium = Require(config, "openai/gpt@medium");
    CHECK(medium.parameters.at("reasoning_effort") == "medium");
    CHECK_FALSE(medium.parameters.contains("thinking"));
}

TEST_CASE("the anthropic thinking budget is clamped to fit the model's max_tokens",
          "[providers][variants][invariant]") {
    // The API rejects budget_tokens >= max_tokens; the parser sees both
    // numbers and must not let a guaranteed-400 config past load.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "anthropic", "url": "https://api.anthropic.com",
                          "max_tokens": 4096,
                          "models": {"m": {"variants": ["xhigh"]}}}}
    })"), AnthropicVariantParamsHookFixture());
    const auto& model = Require(config, "p/m@xhigh");
    // 16384 wanted, 4096 - 1024 available.
    CHECK(model.parameters.at("thinking").at("budget_tokens") == 3072);
}

TEST_CASE("VariantParametersFor: a registered hook produces identical output to the "
          "pre-relocation anthropic branch, across the full effort ladder",
          "[providers][variants]") {
    const auto hook = AnthropicVariantParamsHookFixture();

    {
        const auto [params, clamped] = VariantParametersFor("anthropic", "low", 32000, hook);
        CHECK_FALSE(clamped);
        CHECK(params.at("thinking").at("type") == "enabled");
        CHECK(params.at("thinking").at("budget_tokens") == 4096);
    }
    {
        const auto [params, clamped] = VariantParametersFor("anthropic", "medium", 32000, hook);
        CHECK_FALSE(clamped);
        CHECK(params.at("thinking").at("budget_tokens") == 8192);
    }
    {
        const auto [params, clamped] = VariantParametersFor("anthropic", "high", 32000, hook);
        CHECK_FALSE(clamped);
        CHECK(params.at("thinking").at("budget_tokens") == 16384);
    }
    {
        // The hook sees xhigh/max verbatim: each has its own budget, clamped
        // to the model's max_tokens like any other.
        const auto [params, clamped] = VariantParametersFor("anthropic", "xhigh", 64000, hook);
        CHECK(params.at("thinking").at("budget_tokens") == 32768);
        CHECK_FALSE(clamped);
        const auto [params2, clamped2] = VariantParametersFor("anthropic", "max", 32000, hook);
        CHECK(params2.at("thinking").at("budget_tokens") == 32000 - 1024);
        CHECK(clamped2);
    }
    {
        // Anthropic: thinking omitted entirely IS off.
        const auto [params, clamped] = VariantParametersFor("anthropic", "none", 32000, hook);
        CHECK_FALSE(clamped);
        CHECK(params.empty());
    }
    {
        // "minimal" has no Anthropic reading.
        CHECK_THROWS_AS(VariantParametersFor("anthropic", "minimal", 32000, hook),
                        std::runtime_error);
    }
}

TEST_CASE("VariantParametersFor: an unregistered kind (no hook, or a hook that answers "
          "nullopt) falls back to the generic reasoning_effort shape",
          "[providers][variants]") {
    // No hook at all -- the "provider-anthropic plugin isn't loaded" case.
    // Resolution never throws and never produces the old Anthropic shape;
    // only the value of an unused parameter blob differs (session
    // construction fails first at ProviderFactoryRegistry::Find("anthropic"),
    // before any request carrying these parameters is ever sent).
    {
        const auto [params, clamped] = VariantParametersFor("anthropic", "high", 32000);
        CHECK_FALSE(clamped);
        CHECK(params.at("reasoning_effort") == "high");
        CHECK_FALSE(params.contains("thinking"));
    }
    {
        const auto [params, clamped] = VariantParametersFor("anthropic", "none", 32000);
        CHECK_FALSE(clamped);
        CHECK(params.at("reasoning_effort") == "minimal");
    }
    // A hook that is set but has nothing registered for this kind -- same
    // fallback as no hook at all.
    {
        const VariantParamsHook empty_hook =
            [](const std::string&, const std::string&, std::optional<int>, const nlohmann::json&,
               const llm::ProviderConfig&) -> std::optional<std::pair<nlohmann::json, bool>> {
            return std::nullopt;
        };
        const auto [params, clamped] = VariantParametersFor("anthropic", "high", 32000, empty_hook);
        CHECK_FALSE(clamped);
        CHECK(params.at("reasoning_effort") == "high");
    }
}

TEST_CASE("map-form variants carry full bodies; unknown keys are refused",
          "[providers][variants]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"m": {"parameters": {"temperature": 0.5},
                                           "variants": {
                                             "deep": {"parameters": {"reasoning": {"effort": "high",
                                                                                   "max_tokens": 32768}}},
                                             "lean": {"parameters": {"reasoning_effort": "low"},
                                                      "max_tokens": 16384,
                                                      "context_window_tokens": 65536}}}}}}
    })"));

    const auto& deep = Require(config, "p/m@deep");
    // The variant's parameters overlay the base's per key.
    CHECK(deep.parameters.at("temperature") == 0.5);
    CHECK(deep.parameters.at("reasoning").at("effort") == "high");
    const auto& lean = Require(config, "p/m@lean");
    REQUIRE(lean.max_tokens.has_value());
    CHECK(*lean.max_tokens == 16384);
    REQUIRE(lean.context_window_tokens.has_value());
    CHECK(*lean.context_window_tokens == 65536);

    try {
        ParseProvidersConfig(nlohmann::json::parse(R"({
          "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                              "models": {"m": {"variants": {"bad": {"temp": 1}}}}}}
        })"));
        FAIL("expected the unknown variant key to be refused");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("bad") != std::string::npos);
        CHECK(message.find("temp") != std::string::npos);
    }
}

TEST_CASE("a model's own variants replace the provider-level recipe",
          "[providers][variants]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "variants": ["low"],
                          "models": {"m": {"variants": ["high"]},
                                     "n": {}}}}
    })"));
    // m: its own list only.
    CHECK(config.Resolve(ModelRef{"p", "m@high"}) != nullptr);
    CHECK(config.Resolve(ModelRef{"p", "m@low"}) == nullptr);
    // n: inherits the provider's.
    CHECK(config.Resolve(ModelRef{"p", "n@low"}) != nullptr);
    // Variant names must not collide across the inheritance boundary: a
    // model-level recipe REPLACES, so the provider's names are gone for m.
}

TEST_CASE("a variant ref with an unknown base resolves to nothing, and a literal '@' id wins",
          "[providers][variants]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"m": {"variants": ["low"]},
                                     "we@ird": {}}}}
    })"));
    CHECK(config.Resolve(ModelRef{"p", "ghost@low"}) == nullptr);
    CHECK(config.Resolve(ModelRef{"p", "m@high"}) == nullptr);  // undeclared variant: a miss
    // A hand-written id containing '@' (no live catalog serves one, but the
    // file may carry it) resolves verbatim -- the suffix split is attempted
    // first, and the literal-id fallback keeps it honest.
    CHECK(config.Resolve(ModelRef{"p", "we@ird"}) != nullptr);
}

TEST_CASE("VariantsOf lists declared siblings; a variant ref lists nothing",
          "[providers][variants]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"m": {"variants": ["low", "medium", "xhigh"]}}}}
    })"));
    const auto names = config.VariantsOf(ModelRef{"p", "m"});
    REQUIRE(names.size() == 3);
    CHECK(names[0] == "low");
    CHECK(names[1] == "medium");
    CHECK(names[2] == "xhigh");
    CHECK(config.VariantsOf(ModelRef{"p", "m@low"}).empty());
    CHECK(config.VariantsOf(ModelRef{"p", "ghost"}).empty());
}

TEST_CASE("whitelist and blacklist match a variant ref by its BASE id",
          "[providers][variants][invariant]") {
    // THE LISTING RULE: hiding a model hides its variants; whitelisting a
    // model keeps them. Otherwise a variants-heavy config would need to list
    // every sibling by hand in the filters.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "w": {"backend": "openai", "url": "http://x/v1", "whitelist": ["m"],
              "models": {"m": {"variants": ["low"]}, "other": {}}},
        "b": {"backend": "openai", "url": "http://x/v1", "blacklist": ["m"],
              "models": {"m": {"variants": ["low"]}, "other": {}}}
      }
    })"));
    const auto refs = config.ModelRefs();
    // whitelist ["m"]: m and its variant stay, everything else on the entry is
    // hidden from the LISTING (resolution is untouched -- the filter's own doc).
    CHECK(std::find(refs.begin(), refs.end(), "w/m") != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "w/m@low") != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "w/other") == refs.end());
    // blacklist ["m"]: m and its variant are hidden, the sibling stays.
    CHECK(std::find(refs.begin(), refs.end(), "b/m") == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "b/m@low") == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "b/other") != refs.end());
}

TEST_CASE("discovery applies the entry recipe to models that advertise an effort ladder",
          "[providers][variants][discover]") {
    // The backend's reading of each listed row (LadderHook stands in for a
    // dialect's): a ladder, nothing, or "no ladder" (a reasoning toggle).
    CountingHook hook;
    hook.models = {
        {"z-ai/glm-5.3-flash", 1310720,
         nlohmann::json::parse(
             R"({"ladder": ["max", "high", "low"]})"),
         131072},
        {"no-reasoning", 8192, nlohmann::json::object(), std::nullopt},
        {"toggle-only", 8192, nlohmann::json::parse(R"({"ladder": []})"),
         std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());

    // Default recipe: the model's OWN advertised ladder, verbatim --
    // ["max","high","low"] here, autodetected with no config. The wire id
    // stays the base's, and models without a ladder get nothing.
    const auto& base = config.Resolve(ModelRef{"local", "z-ai/glm-5.3-flash"});
    REQUIRE(base != nullptr);
    CHECK(base->provider.model_name == "z-ai/glm-5.3-flash");  // wire id unsuffixed
    const auto& high = config.Resolve(ModelRef{"local", "z-ai/glm-5.3-flash@high"});
    REQUIRE(high != nullptr);
    CHECK(high->provider.model_name == "z-ai/glm-5.3-flash");
    CHECK(high->parameters.at("reasoning_effort") == "high");
    // The ladder's own words become the names; each derives the openai
    // spelling at resolve time (max normalizes to high on the wire).
    const auto& max = config.Resolve(ModelRef{"local", "z-ai/glm-5.3-flash@max"});
    REQUIRE(max != nullptr);
    CHECK(max->parameters.at("reasoning_effort") == "high");
    CHECK(config.Resolve(ModelRef{"local", "z-ai/glm-5.3-flash@low"}) != nullptr);
    CHECK(config.Resolve(ModelRef{"local", "no-reasoning@high"}) == nullptr);
    CHECK(config.Resolve(ModelRef{"local", "toggle-only@high"}) == nullptr);

    // The listing (VariantsOf, cold-cache-safe after the resolves above warmed
    // it) names the whole autodetected ladder, in catalog order.
    const auto names = config.VariantsOf(ModelRef{"local", "z-ai/glm-5.3-flash"});
    REQUIRE(names.size() == 3);
    CHECK(names[0] == "max");
    CHECK(names[1] == "high");
    CHECK(names[2] == "low");
    CHECK(config.VariantsOf(ModelRef{"local", "no-reasoning"}).empty());
}

TEST_CASE("a static model's discovered @effort resolves on a cold catalog",
          "[providers][variants][discover]") {
    // Regression: a static model under a discover-entry takes its ladder from
    // the listing, and its `@effort` read whatever discovery record was there
    // without fetching. On a fresh server -- before the warm-up published, so
    // every autospawned `minimal run` -- `--model mixed/static1@high` and a
    // default_model naming it were "unknown". Worse, the startup sanity check
    // resolves before the hook exists, and its "no discovery hook set" record
    // was what the variant read.
    CountingHook hook;
    hook.models = {{"static1", 131072,
                    nlohmann::json::parse(R"({"ladder": ["high", "none"]})"),
                    32768}};
    auto config = DiscoverConfig();
    config.SetEffortsHook(LadderHook());
    CHECK(config.Resolve(ModelRef{"mixed", "static1@high"}) == nullptr);  // no hook yet
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    const auto high = config.Resolve(ModelRef{"mixed", "static1@high"});
    REQUIRE(high != nullptr);
    CHECK(hook.calls == 1);  // the variant's resolve was the fetch
    CHECK(high->provider.model_name == "static1");
    CHECK(high->parameters.at("reasoning_effort") == "high");
    // The twin's discovered window rides into the sibling, as on the base.
    REQUIRE(high->context_window_tokens.has_value());
    CHECK(*high->context_window_tokens == 131072);
    CHECK(config.Resolve(ModelRef{"mixed", "static1@none"}) != nullptr);
    // A rung the listing does not advertise is still a miss, with no refetch.
    CHECK(config.Resolve(ModelRef{"mixed", "static1@low"}) == nullptr);
    CHECK(hook.calls == 1);
}

TEST_CASE("discovered effort variants stay listed across refreshes",
          "[providers][variants][discover]") {
    // Regression: the listing found a static twin's ladder only through its
    // overlay copy, which exists once something resolved the twin and which
    // every refresh evicts -- so ctrl+r in the /model picker dropped the
    // twin's @effort rows. Discovered models' ladders must survive too.
    CountingHook hook;
    hook.models = {{"glm", 131072,
                    nlohmann::json::parse(R"({"ladder": ["max", "low"]})"),
                    32768},
                   {"static1", 131072,
                    nlohmann::json::parse(R"({"ladder": ["high", "none"]})"),
                    32768}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });
    config.SetEffortsHook(LadderHook());
    const auto listed = [&config](const std::string& ref) {
        const auto refs = config.ModelRefs();
        return std::find(refs.begin(), refs.end(), ref) != refs.end();
    };
    const auto check_ladders = [&] {
        CHECK(listed("mixed/static1@high"));
        CHECK(listed("mixed/static1@none"));
        CHECK(listed("mixed/glm@max"));
        CHECK(listed("mixed/glm@low"));
        CHECK(listed("local/glm@max"));
        CHECK_FALSE(listed("mixed/windowed@high"));  // the listing names no such model
    };

    (void)config.RefreshDiscovery();  // the startup warm-up
    check_ladders();
    REQUIRE(config.Resolve(ModelRef{"mixed", "static1"}) != nullptr);
    REQUIRE(config.Resolve(ModelRef{"mixed", "glm@max"}) != nullptr);
    check_ladders();
    (void)config.RefreshDiscovery();  // ctrl+r
    check_ladders();
    (void)config.RefreshDiscovery();
    check_ladders();
}

TEST_CASE("a static Anthropic model declares its thinking; its variants get that wire shape",
          "[providers][variants]") {
    // Regression: a discover:false model has no capability report, so every
    // @effort variant got adaptive thinking + output_config.effort -- a 400
    // from a budget-only model. provider-anthropic's translator turns the
    // entry's "thinking" into the report discovery would have stored.
    const auto doc = nlohmann::json::parse(R"({"providers": {"anthro": {
        "backend": "anthropic", "url": "https://api.anthropic.com", "max_tokens": 64000,
        "models": {
          "claude-haiku-4-5": {"thinking": "budget", "variants": ["high"]},
          "claude-opus-5-5": {"variants": ["high"]}
        }}}})");
    ProviderConfigExtensions extensions;
    extensions.AddTranslator(
        std::make_shared<minimal::provider_anthropic::AnthropicThinkingTranslator>());
    const VariantParamsHook hook = [](const std::string&, const std::string& effort,
                                      std::optional<int> max_tokens, const nlohmann::json& metadata,
                                      const llm::ProviderConfig& connection) {
        return minimal::provider_anthropic::AnthropicVariantParams().DeriveParameters(
            effort, max_tokens, metadata, connection);
    };
    const auto config = ParseProvidersConfig(doc, hook, &extensions);

    const auto& haiku = Require(config, "anthro/claude-haiku-4-5@high");
    CHECK(haiku.parameters.at("thinking").at("type") == "enabled");
    CHECK_FALSE(haiku.parameters.contains("output_config"));
    // Undeclared: today's default, adaptive.
    const auto& opus = Require(config, "anthro/claude-opus-5-5@high");
    CHECK(opus.parameters.at("thinking").at("type") == "adaptive");

    auto bad = doc;
    bad["providers"]["anthro"]["models"]["claude-haiku-4-5"]["thinking"] = "sometimes";
    CHECK_THROWS(ParseProvidersConfig(bad, hook, &extensions));
    // Core carries "dialect" and "options" unread; the anthropic backend
    // reads neither, so either is refused rather than silently ignored.
    for (const char* key : {"dialect", "options"}) {
        CAPTURE(key);
        auto stray = doc;
        stray["providers"]["anthro"][key] = std::string(key) == "dialect"
                                                ? nlohmann::json("vllm")
                                                : nlohmann::json{{"x", 1}};
        CHECK_THROWS_WITH(ParseProvidersConfig(stray, hook, &extensions),
                          Catch::Matchers::ContainsSubstring(std::string(key) + ": the anthropic"));
    }
    // The documented default, spelled out (a migrated file may), says
    // nothing and loads. (An empty dialect is core's to refuse.)
    auto defaults = doc;
    defaults["providers"]["anthro"]["options"] = nlohmann::json::object();
    CHECK_NOTHROW(ParseProvidersConfig(defaults, hook, &extensions));
}

TEST_CASE("a hook reporting a clamp against an unknown cap is warned about, not dereferenced",
          "[providers][variants][regression]") {
    // The bug: the clamp warning printed *base.max_tokens whatever its state,
    // and nothing in the hook contract ties `clamped` to a known cap.
    const VariantParamsHook hook = [](const std::string&, const std::string&,
                                      std::optional<int> max_tokens, const nlohmann::json&,
                                      const llm::ProviderConfig&) {
        CHECK_FALSE(max_tokens.has_value());
        return std::optional<std::pair<nlohmann::json, bool>>(
            std::pair{nlohmann::json{{"budget", 1}}, true});
    };
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"m": {"variants": ["high"]}}}}
    })"), hook);
    CHECK(Require(config, "p/m@high").parameters.at("budget") == 1);
}

TEST_CASE("an Anthropic capabilities tree is the ladder, and the variant hook sees the metadata",
          "[providers][variants][discover]") {
    // Anthropic's /v1/models shape: capabilities.effort holds one
    // {"supported": bool} leaf per word. xhigh is unsupported here, so it is
    // no rung; the hook receives the model's metadata to pick a wire shape.
    const auto metadata = nlohmann::json::parse(R"({"capabilities": {
        "thinking": {"supported": true, "types": {"adaptive": {"supported": true}}},
        "effort": {"supported": true, "low": {"supported": true}, "medium": {"supported": true},
                   "high": {"supported": true}, "xhigh": {"supported": false},
                   "max": {"supported": true}}}})");
    CountingHook hook;
    hook.models = {{"claude-x", 1000000, metadata, 128000}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });
    nlohmann::json seen;
    config.SetVariantParamsHook(
        [&seen](const std::string&, const std::string& effort, std::optional<int>,
                const nlohmann::json& model_metadata, const llm::ProviderConfig&)
            -> std::optional<std::pair<nlohmann::json, bool>> {
            seen = model_metadata;
            return std::pair{nlohmann::json{{"effort_seen", effort}}, false};
        });
    // The backend's own reading of its metadata shape (provider-anthropic's).
    config.SetEffortsHook([](const std::string&, const nlohmann::json& model_metadata) {
        return minimal::provider_anthropic::AnthropicVariantParams().AdvertisedEfforts(model_metadata);
    });

    REQUIRE(config.Resolve(ModelRef{"local", "claude-x"}) != nullptr);
    const auto names = config.VariantsOf(ModelRef{"local", "claude-x"});
    REQUIRE(names.size() == 4);
    CHECK(names[0] == "low");
    CHECK(names[1] == "medium");
    CHECK(names[2] == "high");
    CHECK(names[3] == "max");
    CHECK(config.Resolve(ModelRef{"local", "claude-x@xhigh"}) == nullptr);

    const auto& high = config.Resolve(ModelRef{"local", "claude-x@high"});
    REQUIRE(high != nullptr);
    CHECK(high->parameters.at("effort_seen") == "high");
    CHECK(seen == metadata);
}

TEST_CASE(
    "discovery skips an unknown effort name instead of publishing an inert variant",
    "[providers][variants][discover][regression]") {
    // The bug: an autodetected effort name outside IsKnownEffortName's
    // vocabulary was pushed into the variant ladder verbatim, with no
    // validation (unlike the config-file path, ParseVariants, which rejects
    // unknown names at parse time). The variant resolved successfully as an
    // addressable @<name>, but MakeVariantResolved's IsKnownEffortName guard
    // skipped parameter derivation for it -- a silently inert selector
    // sending a request identical to the base model, with no warning.
    CountingHook hook;
    hook.models = {{"m", 131072,
                    nlohmann::json::parse(
                        R"({"ladder": ["high", "turbo", "low"]})"),
                    std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());

    REQUIRE(config.Resolve(ModelRef{"local", "m"}) != nullptr);  // warms the discovery cache

    // The unknown rung is skipped entirely, not published as an inert variant.
    CHECK(config.Resolve(ModelRef{"local", "m@turbo"}) == nullptr);
    const auto names = config.VariantsOf(ModelRef{"local", "m"});
    REQUIRE(names.size() == 2);
    CHECK(names[0] == "high");
    CHECK(names[1] == "low");
    // The known rungs on either side of it still resolve normally.
    const auto& high = config.Resolve(ModelRef{"local", "m@high"});
    REQUIRE(high != nullptr);
    CHECK(high->parameters.at("reasoning_effort") == "high");
}

TEST_CASE(
    "an explicit empty variants list opts a model out, even when discovery advertises a ladder",
    "[providers][variants][discover][regression]") {
    // The bug: an explicit `variants: []` (an operator's deliberate opt-out)
    // and "no variants key at all" (defer to discovery) both parse to an
    // empty vector via ParseVariants, so VariantsOf/ResolveVariant could not
    // tell them apart -- the opt-out was silently overridden by the
    // autodetected ladder the very next lookup fell through to.
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "local": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true,
                  "models": {"m": {"variants": []}}}
      }
    })"));
    CountingHook hook;
    hook.models = {{"m", 131072,
                    nlohmann::json::parse(R"({"ladder": ["high", "low"]})"),
                    std::nullopt}};
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());

    REQUIRE(config.Resolve(ModelRef{"local", "m"}) != nullptr);  // warms the discovery cache

    CHECK(config.VariantsOf(ModelRef{"local", "m"}).empty());
    CHECK(config.Resolve(ModelRef{"local", "m@high"}) == nullptr);
}

TEST_CASE("an explicit empty entry-level variants list opts discovered models out",
          "[providers][variants][discover][regression]") {
    // The bug: ProviderEntry kept only the vector, so a provider-level
    // `variants: []` looked like "none declared" and discovery autodetected
    // the advertised ladder anyway -- unlike the same line on a static model.
    CountingHook hook;
    hook.models = {{"m1", 8192,
                    nlohmann::json::parse(R"({"ladder": ["max", "high", "low"]})"),
                    std::nullopt}};
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "url": "http://localhost:8000/v1",
                              "discover": true, "variants": []}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());

    REQUIRE(config.Resolve(ModelRef{"local", "m1"}) != nullptr);
    CHECK(config.VariantsOf(ModelRef{"local", "m1"}).empty());
    CHECK(config.Resolve(ModelRef{"local", "m1@high"}) == nullptr);
}

TEST_CASE("an entry-level variants recipe replaces the discovery default",
          "[providers][variants][discover]") {
    CountingHook hook;
    hook.models = {{"m1", 8192,
                    nlohmann::json::parse(R"({"ladder": ["max", "high", "low"]})"),
                    std::nullopt}};
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "url": "http://localhost:8000/v1",
                              "discover": true, "variants": ["low", "max"]}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());

    CHECK(config.Resolve(ModelRef{"local", "m1@low"}) != nullptr);
    CHECK(config.Resolve(ModelRef{"local", "m1@max"}) != nullptr);
    CHECK(config.Resolve(ModelRef{"local", "m1@high"}) == nullptr);  // not in the recipe
}

TEST_CASE("a recipe name the catalog does not advertise still resolves -- the recipe is the operator's",
          "[providers][variants][discover]") {
    // The recipe is a statement about the BACKEND's spelling; the catalog
    // gates whether the knob exists at all, not which rungs an operator may
    // name. A model advertising a ladder with any efforts takes the recipe as
    // written.
    CountingHook hook;
    hook.models = {{"m1", 8192,
                    nlohmann::json::parse(R"({"ladder": ["low"]})"),
                    std::nullopt}};
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"local": {"backend": "openai", "url": "http://localhost:8000/v1",
                              "discover": true, "variants": ["xhigh"]}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());
    CHECK(config.Resolve(ModelRef{"local", "m1@xhigh"}) != nullptr);
    CHECK(config.Resolve(ModelRef{"local", "m1@xhigh"})->parameters.at("reasoning_effort") ==
          "high");
}

TEST_CASE("a cold discovery cache contributes no variants to VariantsOf",
          "[providers][variants][discover]") {
    auto config = DiscoverConfig();  // hook never set: discovery would fail
    CHECK(config.VariantsOf(ModelRef{"local", "anything"}).empty());
}

TEST_CASE("a static twin without variants picks up the discovery twin's autodetected ladder",
          "[providers][variants][discover][invariant]") {
    // THE openrouter SHAPE: "discover": true plus a static entry for the same
    // model id (the static twin carries parameters the listing cannot express
    // -- provider routing -- and no variants of its own). The static shadow
    // wins for the base's identity, but the autodetected ladder still applies:
    // /think must list it and ResolveVariant must serve it from the STATIC
    // base (routing parameters included), not from the discovery twin that
    // would lose them. A static twin that DOES declare its own variants keeps
    // them -- explicit beats autodetection.
    CountingHook hook;
    hook.models = {
        {"m", 1310720,
         nlohmann::json::parse(
             R"({"ladder": ["max", "high", "low"]})"),
         131072}};
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": true,
                          "models": {"m": {"parameters": {"provider": {"only": ["z-ai"]}}}}}}
    })"));
    config.SetDiscoveryHook([&hook](const std::string& kind, const llm::ProviderConfig& c) {
        return hook.AsHook(kind, c);
    });

    config.SetEffortsHook(LadderHook());

    const auto& base = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(base != nullptr);
    CHECK(base->parameters.at("provider").at("only") == nlohmann::json::array({"z-ai"}));

    const auto& max = config.Resolve(ModelRef{"p", "m@max"});
    REQUIRE(max != nullptr);
    // Sibling of the STATIC twin: routing parameters ride, wire id unsuffixed.
    CHECK(max->parameters.at("provider").at("only") == nlohmann::json::array({"z-ai"}));
    CHECK(max->parameters.at("reasoning_effort") == "high");
    CHECK(max->provider.model_name == "m");
    // And the discovery twin's window/cap fill the static file's gaps -- a
    // session on the sibling gets the same compaction as one on the base.
    REQUIRE(max->context_window_tokens.has_value());
    CHECK(*max->context_window_tokens == 1310720);
    REQUIRE(max->max_tokens.has_value());
    CHECK(*max->max_tokens == 131072);

    const auto names = config.VariantsOf(ModelRef{"p", "m"});
    REQUIRE(names.size() == 3);
    CHECK(names[0] == "max");
    CHECK(names[1] == "high");
    CHECK(names[2] == "low");

    // Explicit beats autodetection: a static twin with its own list keeps it.
    CountingHook hook2 = hook;
    auto config2 = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "discover": true,
                          "models": {"m": {"variants": ["low"]}}}}
    })"));
    config2.SetDiscoveryHook([&hook2](const std::string& kind, const llm::ProviderConfig& c) {
        return hook2.AsHook(kind, c);
    });

    config2.SetEffortsHook(LadderHook());
    CHECK(config2.Resolve(ModelRef{"p", "m@low"}) != nullptr);
    CHECK(config2.Resolve(ModelRef{"p", "m@max"}) == nullptr);
    const auto names2 = config2.VariantsOf(ModelRef{"p", "m"});
    REQUIRE(names2.size() == 1);
    CHECK(names2[0] == "low");
}

TEST_CASE("known-effort helpers and the suffix split behave", "[providers][variants]") {
    CHECK(IsKnownEffortName("low"));
    CHECK(IsKnownEffortName("xhigh"));
    CHECK_FALSE(IsKnownEffortName("hight"));
    CHECK_FALSE(IsKnownEffortName(""));

    const auto [plain, empty] = SplitVariantSuffix("claude");
    CHECK(plain == "claude");
    CHECK(empty.empty());
    const auto [base, suffix] = SplitVariantSuffix("anthropic/claude@high");
    CHECK(base == "anthropic/claude");
    CHECK(suffix == "high");
    const auto [last, wins] = SplitVariantSuffix("a@b@low");
    CHECK(last == "a@b");
    CHECK(wins == "low");
    const auto [no_tail, none] = SplitVariantSuffix("m@");
    CHECK(no_tail == "m@");  // an empty tail is not a variant name
    CHECK(none.empty());
    const auto [no_head, _] = SplitVariantSuffix("@high");
    (void)_;
    CHECK(no_head == "@high");  // an empty base is not a variant address
}

// --- Metadata enrichment (docs/EXTENSIBILITY.md §2.7) -----------------------

namespace {

// A metadata hook with a call counter and a canned answer -- the metadata twin
// of CountingHook. `answers` is consulted per model id (missing id = nullopt),
// and every consultation is counted and recorded, so tests can assert on HOW
// OFTEN and WITH WHAT the catalog is asked.
struct CountingMetadataHook {
    int calls = 0;
    std::map<std::string, llm::MetadataAnswer> answers;
    std::vector<std::string> asked_ids;
    std::vector<llm::MetadataMatch> asked_matches;
    std::vector<std::string> asked_pins;
    // True: the catalog has no data yet, so no answer is not final.
    bool unavailable = false;

    llm::MetadataResult AsHook(const llm::MetadataQuery& query, llm::MetadataMatch match) {
        ++calls;
        asked_ids.push_back(query.model_id);
        asked_matches.push_back(match);
        asked_pins.push_back(query.metadata_provider);
        if (unavailable) return {std::nullopt, true};
        const auto it = answers.find(query.model_id);
        if (it == answers.end()) return {};
        return {it->second, false};
    }
};

// A non-discover entry with one static model missing BOTH the window and the
// cap -- the shape metadata enrichment exists for.
ProvidersConfig StaticConfig() {
    return ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"m": {}}}}
    })"));
}

}  // namespace

TEST_CASE("metadata enrichment gap-fills a static model's window and cap",
          "[providers][metadata]") {
    auto config = StaticConfig();
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    const auto& resolved = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(resolved != nullptr);
    REQUIRE(resolved->context_window_tokens.has_value());
    CHECK(*resolved->context_window_tokens == 200000);
    REQUIRE(resolved->max_tokens.has_value());
    CHECK(*resolved->max_tokens == 65536);
    // One consult, cached: a second resolve is a lookup, not a re-ask.
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    CHECK(hook.calls == 1);
}

TEST_CASE("a metadata miss never fails a resolve and is not re-consulted",
          "[providers][metadata][invariant]") {
    auto config = StaticConfig();
    CountingMetadataHook hook;  // no answers at all
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    const auto& resolved = config.Resolve(ModelRef{"p", "m"});
    // The static model resolves as parsed -- a dead enrichment source must not
    // take a hand-written model down with it (the discovery degradation rule).
    REQUIRE(resolved != nullptr);
    CHECK_FALSE(resolved->context_window_tokens.has_value());
    CHECK(hook.calls == 1);  // tombstoned: the miss costs one consult, not one per resolve
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    CHECK(hook.calls == 1);
}

TEST_CASE("user-declared fields beat metadata enrichment, field by field",
          "[providers][metadata][invariant]") {
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"m": {"context_window_tokens": 4096}}}}
    })"));
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{999999, 999, {}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    const auto& resolved = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(resolved != nullptr);
    CHECK(*resolved->context_window_tokens == 4096);  // declared window stands
    REQUIRE(resolved->max_tokens.has_value());
    CHECK(*resolved->max_tokens == 999);  // undeclared cap still fills
}

TEST_CASE("metadata_match carries the entry's policy and the provider pin rides the query",
          "[providers][metadata]") {
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "metadata_match": "substring", "metadata_provider": "anthropic",
                          "models": {"m": {}}}}
    })"));
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{1000, std::nullopt, {}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    REQUIRE(hook.calls == 1);
    CHECK(hook.asked_matches.front() == llm::MetadataMatch::Substring);
    CHECK(hook.asked_pins.front() == "anthropic");
    CHECK(hook.asked_ids.front() == "m");
}

// No double quotes in the name: catch_discover_tests hands it to ctest as a
// filter, and the quoting does not survive the round trip on Linux ("No test
// cases matched").
TEST_CASE("metadata=false declines enrichment for the entry", "[providers][metadata]") {
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "metadata": false,
                          "models": {"m": {}}}}
    })"));
    CHECK(config.provider_entries().at("p").metadata == false);
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    CHECK(hook.calls == 0);  // never consulted
    CHECK_FALSE(config.Resolve(ModelRef{"p", "m"})->context_window_tokens.has_value());
}

TEST_CASE("a static model gains its autodetected ladder from metadata enrichment",
          "[providers][metadata][variants]") {
    auto config = StaticConfig();
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {"low", "high"}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    // Cold, the listing shows nothing (VariantsOf is not a consultation
    // trigger -- the discovery rule at "a cold discovery cache contributes no
    // variants" applies here too).
    CHECK(config.VariantsOf(ModelRef{"p", "m"}).empty());

    const auto& base = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(base != nullptr);
    // The first base resolve consults once and records the ladder: the
    // listing AND a sibling resolve serve it from cache from here on.
    const auto names = config.VariantsOf(ModelRef{"p", "m"});
    REQUIRE(names.size() == 2);
    CHECK(names[0] == "low");
    CHECK(names[1] == "high");

    const auto& high = config.Resolve(ModelRef{"p", "m@high"});
    REQUIRE(high != nullptr);
    CHECK(high->provider.model_name == "m");  // the wire id stays unsuffixed
    CHECK(high->parameters.at("reasoning_effort") == "high");
    REQUIRE(high->context_window_tokens.has_value());
    CHECK(*high->context_window_tokens == 200000);
    CHECK(hook.calls == 1);  // one consult covered base + sibling
}

TEST_CASE("a static model with its window and cap set still takes the catalog's ladder",
          "[providers][metadata][variants]") {
    // Config set the window and cap, not the ladder: the next source for it
    // is the catalog (a non-discover entry has no listing). Declared
    // variants -- even an empty list -- leave nothing to ask for.
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"m": {"context_window_tokens": 4096, "max_tokens": 512},
                                     "opted-out": {"context_window_tokens": 4096,
                                                   "max_tokens": 512, "variants": []}}}}
    })"));
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{999999, 999, {"low", "high"}};
    hook.answers["opted-out"] = llm::MetadataAnswer{999999, 999, {"low", "high"}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    const auto& base = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(base != nullptr);
    CHECK(*base->context_window_tokens == 4096);  // config's, not the catalog's
    CHECK(*base->max_tokens == 512);
    CHECK(config.VariantsOf(ModelRef{"p", "m"}) == std::vector<std::string>{"low", "high"});
    const auto& high = config.Resolve(ModelRef{"p", "m@high"});
    REQUIRE(high != nullptr);
    CHECK(*high->max_tokens == 512);
    CHECK(hook.calls == 1);

    REQUIRE(config.Resolve(ModelRef{"p", "opted-out"}) != nullptr);
    CHECK(config.VariantsOf(ModelRef{"p", "opted-out"}).empty());
    CHECK(hook.calls == 1);  // never asked
}

TEST_CASE("declared variants beat the metadata ladder", "[providers][metadata][variants]") {
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"m": {"variants": ["low"]}}}}
    })"));
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {"low", "max"}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    // The declared sibling is listed cold (parse-time synthesis), and the
    // metadata ladder never joins it: the resolve records an EMPTY recipe for
    // the base (explicit beats autodetection), so the listing stays as
    // parsed.
    const auto cold = config.VariantsOf(ModelRef{"p", "m"});
    REQUIRE(cold.size() == 1);
    CHECK(cold[0] == "low");
    REQUIRE(config.Resolve(ModelRef{"p", "m@low"}) != nullptr);   // declared
    CHECK(config.Resolve(ModelRef{"p", "m@max"}) == nullptr);     // metadata: suppressed
    const auto names = config.VariantsOf(ModelRef{"p", "m"});
    REQUIRE(names.size() == 1);
    CHECK(names[0] == "low");
}

TEST_CASE("an unknown effort in the metadata ladder is skipped with the known set intact",
          "[providers][metadata][variants][regression]") {
    auto config = StaticConfig();
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, std::nullopt, {"high", "turbo-9000"}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    CHECK(config.VariantsOf(ModelRef{"p", "m"}).empty());  // cold: not a trigger
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);  // consults, records "high"
    const auto names = config.VariantsOf(ModelRef{"p", "m"});
    REQUIRE(names.size() == 1);
    CHECK(names[0] == "high");
    CHECK(hook.calls == 1);
}

TEST_CASE("discovered models get their gaps filled from metadata at fetch time",
          "[providers][metadata][discover]") {
    auto config = DiscoverConfig();
    CountingHook discovery;  // a listing with no window, the vLLM gap
    discovery.models = {{"served1", std::nullopt, nlohmann::json::object(), std::nullopt}};
    CountingMetadataHook metadata;
    metadata.answers["served1"] =
        llm::MetadataAnswer{262144, 32768, {}};
    config.SetDiscoveryHook([&discovery](const std::string& kind, const llm::ProviderConfig& c) {
        return discovery.AsHook(kind, c);
    });
    config.SetMetadataHook(
        [&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
            return metadata.AsHook(q, m);
        });

    // Trigger the lazy fetch through a resolve of the discovered id.
    const auto& resolved = config.Resolve(ModelRef{"local", "served1"});
    REQUIRE(resolved != nullptr);
    REQUIRE(resolved->context_window_tokens.has_value());
    CHECK(*resolved->context_window_tokens == 262144);
    // The entry's own provider-level max_tokens (4096) is config: it beats
    // the catalog's cap, as it would any later default.
    REQUIRE(resolved->max_tokens.has_value());
    CHECK(*resolved->max_tokens == 4096);
    CHECK(metadata.asked_ids.size() == 1);
    CHECK(metadata.asked_ids.front() == "served1");
}

TEST_CASE("a listed model's artifact rides the metadata query; a thinking toggle is an @none rung",
          "[providers][metadata][discover][variants]") {
    auto config = DiscoverConfig();
    CountingHook discovery;
    llm::DiscoveredModel served{"served1", 8192, nlohmann::json::object(), std::nullopt};
    served.artifact = "Qwen3.5-4B-IQ4_XS";
    discovery.models = {served, {"plain", 8192, nlohmann::json::object(), std::nullopt}};
    config.SetDiscoveryHook([&discovery](const std::string& kind, const llm::ProviderConfig& c) {
        return discovery.AsHook(kind, c);
    });
    std::map<std::string, std::string> artifacts;  // by model id
    config.SetMetadataHook([&artifacts](const llm::MetadataQuery& q, llm::MetadataMatch) {
        artifacts[q.model_id] = q.artifact;
        // A catalog that knows models by their weights: only the hinted one.
        if (q.artifact.empty()) return llm::MetadataResult{};
        llm::MetadataAnswer answer;
        answer.thinking_toggle = true;
        return llm::MetadataResult{answer, false};
    });

    REQUIRE(config.Resolve(ModelRef{"local", "served1"}) != nullptr);
    CHECK(artifacts.at("served1") == "Qwen3.5-4B-IQ4_XS");
    CHECK(artifacts.at("plain").empty());
    CHECK(config.VariantsOf(ModelRef{"local", "served1"}) == std::vector<std::string>{"none"});
    CHECK(config.VariantsOf(ModelRef{"local", "plain"}).empty());
    const auto none = config.Resolve(ModelRef{"local", "served1@none"});
    REQUIRE(none != nullptr);
    CHECK(none->provider.model_name == "served1");
    CHECK(config.Resolve(ModelRef{"local", "plain@none"}) == nullptr);
}

TEST_CASE("an answer a catalog without data may still complete is not remembered",
          "[providers][metadata]") {
    // A static model: the partial answer is not frozen into the overlay --
    // the next resolve asks again, and takes the whole answer once it is.
    auto config = StaticConfig();
    bool unavailable = true;
    int calls = 0;
    config.SetMetadataHook([&](const llm::MetadataQuery&, llm::MetadataMatch) {
        ++calls;
        llm::MetadataAnswer answer;
        answer.context_window_tokens = 200000;
        if (!unavailable) answer.efforts = {"low", "high"};
        return llm::MetadataResult{answer, unavailable};
    });
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    CHECK(calls == 1);
    unavailable = false;
    const auto resolved = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(resolved != nullptr);
    CHECK(calls == 2);
    CHECK(resolved->context_window_tokens == 200000);
    CHECK(config.VariantsOf(ModelRef{"p", "m"}) == std::vector<std::string>{"low", "high"});
    (void)config.Resolve(ModelRef{"p", "m"});
    CHECK(calls == 2);  // settled

    // An answer that leaves no gap stands, whatever else had no data.
    auto complete = StaticConfig();
    int asked = 0;
    complete.SetMetadataHook([&asked](const llm::MetadataQuery&, llm::MetadataMatch) {
        ++asked;
        return llm::MetadataResult{llm::MetadataAnswer{200000, 65536, {"high"}}, true};
    });
    const auto filled = complete.Resolve(ModelRef{"p", "m"});
    REQUIRE(filled != nullptr);
    CHECK(filled->context_window_tokens == 200000);
    CHECK(complete.VariantsOf(ModelRef{"p", "m"}) == std::vector<std::string>{"high"});
    (void)complete.Resolve(ModelRef{"p", "m"});
    CHECK(asked == 1);
}

TEST_CASE("the listing wins: metadata never overwrites a discovered field",
          "[providers][metadata][discover][invariant]") {
    auto config = DiscoverConfig();
    CountingHook discovery;
    discovery.models = {{"served1", 8192, nlohmann::json::object(), 2048}};
    CountingMetadataHook metadata;
    metadata.answers["served1"] =
        llm::MetadataAnswer{999999, 999999, {}};
    config.SetDiscoveryHook([&discovery](const std::string& kind, const llm::ProviderConfig& c) {
        return discovery.AsHook(kind, c);
    });
    config.SetMetadataHook(
        [&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
            return metadata.AsHook(q, m);
        });

    const auto& resolved = config.Resolve(ModelRef{"local", "served1"});
    REQUIRE(resolved != nullptr);
    CHECK(*resolved->context_window_tokens == 8192);
    CHECK(*resolved->max_tokens == 4096);  // config's ("local" sets it), then the listing's
    // Consulted once -- the backend said nothing about the model's ladder --
    // and still no listed field was replaced.
    CHECK(metadata.calls == 1);

    // A backend that answers for the ladder too ("none" counts) leaves
    // nothing to ask the catalog for.
    auto answered = DiscoverConfig();
    CountingHook listing;
    listing.models = {{"served1", 8192, nlohmann::json::parse(R"({"ladder": []})"), 2048}};
    CountingMetadataHook unasked;
    answered.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
        return listing.AsHook(kind, c);
    });
    answered.SetEffortsHook(LadderHook());
    answered.SetMetadataHook([&unasked](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return unasked.AsHook(q, m);
    });
    REQUIRE(answered.Resolve(ModelRef{"local", "served1"}) != nullptr);
    CHECK(unasked.calls == 0);
}

TEST_CASE("each field falls back from config to the listing to the metadata catalog",
          "[providers][metadata][discover][variants]") {
    // The ladder: config's variants, else the backend's reading of its
    // listing -- a ladder, or "no ladder" -- and only a model it says nothing
    // about takes the catalog's. The window and cap: config's, else the
    // listing's, else the catalog's (each step on its own below).
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "d": {"backend": "openai", "url": "http://d:8000/v1", "discover": true},
        "capped": {"backend": "openai", "url": "http://c:8000/v1", "discover": true,
                   "max_tokens": 1000},
        "declared": {"backend": "openai", "url": "http://v:8000/v1", "discover": true,
                     "variants": ["medium"]}
      }
    })"));
    CountingHook listing;
    listing.models = {
        {"listed", 8192, nlohmann::json::parse(R"({"ladder": ["high"]})"), 2048},
        {"toggle", 8192, nlohmann::json::parse(R"({"ladder": []})"), 2048},
        {"silent", 8192, nlohmann::json::object(), std::nullopt}};
    CountingMetadataHook metadata;
    for (const char* id : {"listed", "toggle", "silent"}) {
        metadata.answers[id] = llm::MetadataAnswer{999999, 777, {"low", "max"}};
    }
    config.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
        return listing.AsHook(kind, c);
    });
    config.SetEffortsHook(LadderHook());
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });

    REQUIRE(config.Resolve(ModelRef{"d", "listed"}) != nullptr);
    CHECK(config.VariantsOf(ModelRef{"d", "listed"}) == std::vector<std::string>{"high"});
    CHECK(config.VariantsOf(ModelRef{"d", "toggle"}).empty());
    CHECK(config.VariantsOf(ModelRef{"d", "silent"}) == std::vector<std::string>{"low", "max"});
    const auto& silent = config.Resolve(ModelRef{"d", "silent"});
    REQUIRE(silent != nullptr);
    CHECK(*silent->context_window_tokens == 8192);  // the listing's
    CHECK(*silent->max_tokens == 777);              // the catalog's: the listing had none
    REQUIRE(config.Resolve(ModelRef{"d", "silent@max"}) != nullptr);
    // Only the model with a gap was asked.
    CHECK(metadata.asked_ids == std::vector<std::string>{"silent"});

    // The entry's own max_tokens outranks the catalog's, and the listing's.
    const auto& capped = config.Resolve(ModelRef{"capped", "silent"});
    REQUIRE(capped != nullptr);
    CHECK(*capped->max_tokens == 1000);
    CHECK(config.VariantsOf(ModelRef{"capped", "silent"}) == std::vector<std::string>{"low", "max"});
    const auto& capped_listed = config.Resolve(ModelRef{"capped", "listed"});
    REQUIRE(capped_listed != nullptr);
    CHECK(*capped_listed->max_tokens == 1000);  // not the listing's 2048

    // Declared variants outrank both: the catalog is not even asked for a
    // ladder, and the listing's is not used.
    metadata.asked_ids.clear();
    REQUIRE(config.Resolve(ModelRef{"declared", "listed"}) != nullptr);
    CHECK(config.VariantsOf(ModelRef{"declared", "listed"}) == std::vector<std::string>{"medium"});
    CHECK(config.VariantsOf(ModelRef{"declared", "silent"}) == std::vector<std::string>{"medium"});
    CHECK(metadata.asked_ids == std::vector<std::string>{"silent"});  // its cap, not its ladder
}

TEST_CASE("window and cap: model config, then provider config, then listing, then catalog",
          "[providers][metadata][discover]") {
    // One field per step of the order, each provided by every later source
    // too, so the test fails if any step is skipped or reordered.
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "p": {"backend": "openai", "url": "http://p:8000/v1", "discover": true,
              "context_window_tokens": 50000,
              "models": {"own": {"context_window_tokens": 40000, "max_tokens": 400}}},
        "q": {"backend": "openai", "url": "http://q:8000/v1", "discover": true}
      }
    })"));
    CountingHook listing;
    listing.models = {{"own", 60000, nlohmann::json::parse(R"({"ladder": []})"), 600},
                      {"listed", 60000, nlohmann::json::parse(R"({"ladder": []})"), 600},
                      {"bare", std::nullopt, nlohmann::json::parse(R"({"ladder": []})"),
                       std::nullopt}};
    CountingMetadataHook metadata;
    for (const char* id : {"own", "listed", "bare"}) {
        metadata.answers[id] = llm::MetadataAnswer{70000, 700, {}};
    }
    config.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
        return listing.AsHook(kind, c);
    });
    config.SetEffortsHook(LadderHook());
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });

    // 1. The model's own config.
    const auto& own = config.Resolve(ModelRef{"p", "own"});
    REQUIRE(own != nullptr);
    CHECK(*own->context_window_tokens == 40000);
    CHECK(*own->max_tokens == 400);
    // 2. The provider-level config, over the listing's 60000.
    const auto& listed = config.Resolve(ModelRef{"p", "listed"});
    REQUIRE(listed != nullptr);
    CHECK(*listed->context_window_tokens == 50000);
    // 3. The listing, where config says nothing (p sets no max_tokens).
    CHECK(*listed->max_tokens == 600);
    // 4. The catalog, where the listing says nothing either.
    const auto& bare_p = config.Resolve(ModelRef{"p", "bare"});
    REQUIRE(bare_p != nullptr);
    CHECK(*bare_p->context_window_tokens == 50000);  // still config's
    CHECK(*bare_p->max_tokens == 700);
    const auto& bare_q = config.Resolve(ModelRef{"q", "bare"});
    REQUIRE(bare_q != nullptr);
    CHECK(*bare_q->context_window_tokens == 70000);
    CHECK(*bare_q->max_tokens == 700);
}

TEST_CASE("a static model resolved while the catalog had no data is enriched once it has",
          "[providers][metadata][regression]") {
    // An unavailable catalog's "no answer" must not be remembered: the model
    // would otherwise stay without its window until a restart.
    auto config = StaticConfig();
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {"low", "high"}};
    hook.unavailable = true;
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });

    const auto& before = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(before != nullptr);
    CHECK_FALSE(before->context_window_tokens.has_value());
    // No ladder yet: a known effort word is taken on trust, as ResolveCached
    // takes it -- not unknown until the catalog's download lands -- and is
    // neither cached nor listed.
    const auto trusted = config.Resolve(ModelRef{"p", "m@high"});
    REQUIRE(trusted != nullptr);
    CHECK(trusted->provisional);
    CHECK(trusted->parameters.at("reasoning_effort") == "high");
    CHECK(config.Resolve(ModelRef{"p", "m@sideways"}) == nullptr);
    CHECK(config.VariantsOf(ModelRef{"p", "m"}).empty());

    hook.unavailable = false;  // the data arrived
    const auto& after = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(after != nullptr);
    CHECK(*after->context_window_tokens == 200000);
    CHECK(config.VariantsOf(ModelRef{"p", "m"}) == std::vector<std::string>{"low", "high"});
    const auto recorded = config.Resolve(ModelRef{"p", "m@high"});
    REQUIRE(recorded != nullptr);
    CHECK_FALSE(recorded->provisional);

    // With no catalog to ask, nothing ever records a ladder: a full resolve
    // takes no word on trust.
    CHECK(StaticConfig().Resolve(ModelRef{"p", "m@high"}) == nullptr);

    // A final miss, by contrast, is asked once.
    const int calls = hook.calls;
    auto other = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "models": {"x": {}}}}
    })"));
    other.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });
    REQUIRE(other.Resolve(ModelRef{"p", "x"}) != nullptr);
    REQUIRE(other.Resolve(ModelRef{"p", "x"}) != nullptr);
    CHECK(hook.calls == calls + 1);
}

TEST_CASE("a listing published while the catalog had no data is fetched again once it has",
          "[providers][metadata][discover][regression]") {
    // The listed models are materialized at publish: without a refetch they
    // would keep the gaps the catalog would have filled until a refresh.
    auto config = DiscoverConfig();
    config.SetDiscoveryRetryBackoff(std::chrono::milliseconds(0));
    CountingHook listing;
    listing.models = {{"served", std::nullopt, nlohmann::json::object(), std::nullopt}};
    CountingMetadataHook metadata;
    metadata.answers["served"] = llm::MetadataAnswer{262144, std::nullopt, {"low", "high"}};
    metadata.unavailable = true;
    config.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
        return listing.AsHook(kind, c);
    });
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });

    const auto& before = config.Resolve(ModelRef{"local", "served"});
    REQUIRE(before != nullptr);
    CHECK_FALSE(before->context_window_tokens.has_value());
    CHECK(listing.calls == 1);

    // Still no data: each due resolve tries again, and the model keeps
    // resolving meanwhile.
    REQUIRE(config.Resolve(ModelRef{"local", "served"}) != nullptr);
    CHECK(listing.calls == 2);

    metadata.unavailable = false;
    const auto& after = config.Resolve(ModelRef{"local", "served"});
    REQUIRE(after != nullptr);
    REQUIRE(after->context_window_tokens.has_value());
    CHECK(*after->context_window_tokens == 262144);
    CHECK(config.VariantsOf(ModelRef{"local", "served"}) == std::vector<std::string>{"low", "high"});
    // Settled: no more refetches.
    const int calls = listing.calls;
    REQUIRE(config.Resolve(ModelRef{"local", "served"}) != nullptr);
    CHECK(listing.calls == calls);
}

TEST_CASE("a discover entry's static model its listing does not name is asked about",
          "[providers][metadata][discover]") {
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"d": {"backend": "openai", "url": "http://d:8000/v1", "discover": true,
                          "models": {"hand-written": {}}}}
    })"));
    CountingHook listing;
    listing.models = {{"other", 8192, nlohmann::json::object(), 1024}};
    CountingMetadataHook metadata;
    metadata.answers["hand-written"] = llm::MetadataAnswer{32768, 4096, {}};
    config.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
        return listing.AsHook(kind, c);
    });
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });
    const auto& model = config.Resolve(ModelRef{"d", "hand-written"});
    REQUIRE(model != nullptr);
    REQUIRE(model->context_window_tokens.has_value());
    CHECK(*model->context_window_tokens == 32768);
}

TEST_CASE("a discover entry's static variant its listing does not name gets the base's "
          "metadata, cold",
          "[providers][metadata][discover][variants][regression]") {
    // A declared sibling (`m@high`) came back raw -- no window, no cap --
    // where Resolve(m) got the metadata catalog's; and an autodetected
    // `@effort` on a cold catalog found no ladder until the base resolved.
    const char* providers = R"({
      "providers": {"d": {"backend": "openai", "url": "http://d:8000/v1", "discover": true,
                          "models": {"declared": {"variants": {"high": {"parameters": {"x": 1}}}},
                                     "bare": {}}}}
    })";
    const auto make = [&](CountingHook& listing, CountingMetadataHook& metadata) {
        auto config = ParseProvidersConfig(nlohmann::json::parse(providers));
        config.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
            return listing.AsHook(kind, c);
        });
        config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
            return metadata.AsHook(q, m);
        });
        return config;
    };
    CountingHook listing;
    listing.models = {{"other", 8192, nlohmann::json::object(), 1024}};
    CountingMetadataHook metadata;
    metadata.answers["declared"] = llm::MetadataAnswer{32768, 4096, {}};
    metadata.answers["bare"] = llm::MetadataAnswer{65536, 2048, {"low", "high"}};

    auto config = make(listing, metadata);
    const auto high = config.Resolve(ModelRef{"d", "declared@high"});
    REQUIRE(high != nullptr);
    CHECK(high->parameters.at("x") == 1);
    CHECK(high->context_window_tokens == std::optional<std::int64_t>(32768));
    REQUIRE(high->max_tokens.has_value());
    CHECK(*high->max_tokens == 4096);

    auto cold = make(listing, metadata);
    const auto effort = cold.Resolve(ModelRef{"d", "bare@high"});
    REQUIRE(effort != nullptr);
    CHECK(effort->context_window_tokens == std::optional<std::int64_t>(65536));
}

TEST_CASE("a static model's declared backend ladder outranks the catalog's",
          "[providers][metadata][variants]") {
    // declared_metadata is config: the model's own report, in its backend's
    // shape. The backend's reading of it wins over the catalog's ladder.
    auto config = StaticConfig();
    nlohmann::json declared = {{"ladder", {"medium"}}};
    {
        // Rebuild the one static model with a declared report.
        auto parsed = ParseProvidersConfig(nlohmann::json::parse(R"({
          "providers": {"p": {"backend": "openai", "url": "http://x/v1", "models": {"m": {}}}}
        })"));
        auto model = *parsed.Resolve(ModelRef{"p", "m"});
        model.declared_metadata = declared;
        config.Add(ModelRef{"p", "m"}, model);
    }
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {"low", "high"}};
    config.SetEffortsHook(LadderHook());
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    CHECK(config.VariantsOf(ModelRef{"p", "m"}) == std::vector<std::string>{"medium"});
    CHECK(*config.Resolve(ModelRef{"p", "m"})->context_window_tokens == 200000);  // still filled
}

TEST_CASE("a pending listing waits out the retry backoff between refetches",
          "[providers][metadata][discover]") {
    auto config = DiscoverConfig();
    config.SetDiscoveryRetryBackoff(std::chrono::hours(1));
    CountingHook listing;
    listing.models = {{"served", std::nullopt, nlohmann::json::object(), std::nullopt}};
    CountingMetadataHook metadata;
    metadata.unavailable = true;
    config.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
        return listing.AsHook(kind, c);
    });
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });
    for (int i = 0; i < 3; ++i) REQUIRE(config.Resolve(ModelRef{"local", "served"}) != nullptr);
    CHECK(listing.calls == 1);
}

TEST_CASE("malformed metadata knobs are named parse errors", "[providers][metadata]") {
    for (const char* body : {
             R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
                                     "metadata": "yes", "models": {"m": {}}}}})",
             R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
                                     "metadata_match": "fuzzy", "models": {"m": {}}}}})",
             R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
                                     "metadata_provider": "", "models": {"m": {}}}}})",
         }) {
        CHECK_THROWS_AS(ParseProvidersConfig(nlohmann::json::parse(body)), std::runtime_error);
    }
}

TEST_CASE("unknown fields are named parse errors at every level", "[providers]") {
    using Catch::Matchers::ContainsSubstring;
    const auto parse = [](const char* body) {
        return ParseProvidersConfig(nlohmann::json::parse(body));
    };
    CHECK_THROWS_WITH(parse(R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
                                    "credentials": "secret:p", "models": {"m": {}}}}})"),
                      ContainsSubstring("providers.p.credentials: unknown field"));
    CHECK_THROWS_WITH(parse(R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
                                    "apikey": "k", "models": {"m": {}}}}})"),
                      ContainsSubstring("providers.p.apikey: unknown field"));
    CHECK_THROWS_WITH(parse(R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
                                    "models": {"m": {"max_token": 5}}}}})"),
                      ContainsSubstring("providers.p.models.m.max_token: unknown field"));
    CHECK_THROWS_WITH(parse(R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
                                    "timeouts": {"connect": 5}, "models": {"m": {}}}}})"),
                      ContainsSubstring("providers.p.timeouts.connect: unknown field"));
    CHECK_THROWS_WITH(parse(R"({"providers": {}, "provider": {}})"),
                      ContainsSubstring("providers.json: provider: unknown field"));
}

TEST_CASE("a malformed header never echoes its value", "[providers][regression]") {
    // The error dumped the value: a mistyped Authorization header wrote the
    // credential into the startup error and the log.
    for (const char* headers :
         {R"({"Authorization": {"token": "s3cret"}})", R"([["Authorization", "s3cret", 1]])",
          R"("Bearer s3cret")"}) {
        CAPTURE(headers);
        const std::string doc = std::string(R"({"providers": {"p": {"backend": "openai",
            "url": "http://x/v1", "models": {"m": {}}, "headers": )") + headers + "}}}";
        try {
            (void)ParseProvidersConfig(nlohmann::json::parse(doc));
            FAIL("parsed");
        } catch (const std::exception& error) {
            const std::string what = error.what();
            CHECK(what.find("headers") != std::string::npos);
            CHECK(what.find("s3cret") == std::string::npos);
        }
    }
}

TEST_CASE("DescribeModels names the entries left out for an unloaded backend",
          "[providers]") {
    // Review: with every entry's backend plugin disabled the file read as
    // "empty", pointing the operator at a file that is not.
    const auto doc = nlohmann::json::parse(R"({
      "providers": {"claude": {"backend": "anthropic", "url": "https://api.anthropic.com",
                               "models": {"m": {}}}}
    })");
    ProviderConfigExtensions extensions;
    extensions.SetLoadedBackends({"openai"});
    const auto config = ParseProvidersConfig(doc, {}, &extensions);
    REQUIRE(config.provider_entries().empty());
    const std::string described = DescribeModels(config);
    CHECK(described.find("is empty") == std::string::npos);
    CHECK(described.find("'claude' (backend 'anthropic')") != std::string::npos);
}

TEST_CASE("a name with whitespace at either end is refused, not left unaddressable",
          "[providers]") {
    // A model ref is trimmed before lookup, so " local " or "qwen4 " parsed
    // into entries every input then missed as "unknown model".
    for (const char* doc : {
             R"({"providers": {" local ": {"backend": "openai", "url": "http://x/v1",
                                           "models": {"m": {}}}}})",
             R"({"providers": {"local": {"backend": "openai", "url": "http://x/v1",
                                         "models": {"qwen4 ": {}}}}})",
             R"({"providers": {"local": {"backend": "openai", "url": "http://x/v1",
                                         "models": {"m": {"variants": {"hi ": {}}}}}}})"}) {
        CAPTURE(doc);
        CHECK_THROWS_WITH(ParseProvidersConfig(nlohmann::json::parse(doc)),
                          Catch::Matchers::ContainsSubstring("whitespace at either end"));
    }
    // Inside a name it is the backend's business.
    CHECK_NOTHROW(ParseProvidersConfig(nlohmann::json::parse(
        R"({"providers": {"local": {"backend": "openai", "url": "http://x/v1",
                                    "models": {"my model": {}}}}})")));
}

TEST_CASE("a header name or effort word with control bytes is escaped in its error",
          "[providers]") {
    // A name from the file is quoted as the other config values are: a newline
    // or an ESC split or restyled the startup error.
    for (const char* bad : {R"("headers": {"X-A\nB": "1"})", R"("headers": {"X-A\u001b": {}})",
                            R"("variants": ["hi\u001b[31m"])"}) {
        CAPTURE(bad);
        std::string doc = R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
            "models": {"m": {}}, )";
        doc += bad;
        doc += "}}}";
        try {
            (void)ParseProvidersConfig(nlohmann::json::parse(doc));
            FAIL("parsed");
        } catch (const std::exception& error) {
            const std::string what = error.what();
            CHECK(what.find('\n') == std::string::npos);
            CHECK(what.find('\x1b') == std::string::npos);
        }
    }
}

TEST_CASE("comment keys are allowed wherever fields are", "[providers]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
        "//": "top",
        "providers": {"//": "a comment among providers",
                      "p": {"//": "entry", "backend": "openai", "url": "http://x/v1",
                            "headers": {"//": "header", "X-A": "1"},
                            "models": {"//note": "a comment among models",
                                       "m": {"//": "model",
                                             "variants": {"//": "variant", "hi": {}}}}}}})"));
    const auto model = config.Resolve(ModelRef{"p", "m"});
    REQUIRE(model != nullptr);
    REQUIRE(model->provider.headers.size() == 1);
    CHECK(model->provider.headers[0].first == "X-A");
    CHECK(config.Resolve(ModelRef{"p", "//note"}) == nullptr);
}

// --- runtime concurrency characterization (extraction safety net) ------------------
//
// The runtime half of ProvidersConfig is called from RPC threads (ListModels),
// session workers, the command pool and the discovery warm-up thread at once.
// These pin the externally visible behaviour under that load BEFORE the runtime
// state is restructured: timing-independent assertions only, no sleeps for
// correctness. Hooks here are thread-safe (the older CountingHook relies on the
// per-provider gate to serialize its own bookkeeping).

namespace {

struct ThreadSafeDiscoveryHook {
    std::atomic<int> calls{0};
    std::mutex mutex;
    std::vector<llm::DiscoveredModel> models;
    bool ok = true;
    std::string error = "boom";
    std::chrono::milliseconds delay{0};

    DiscoveryOutcome AsHook(const std::string&, const llm::ProviderConfig&) {
        ++calls;
        if (delay.count() > 0) std::this_thread::sleep_for(delay);
        DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        std::lock_guard<std::mutex> lock(mutex);
        outcome.ok = ok;
        outcome.error = ok ? "" : error;
        outcome.models = models;
        return outcome;
    }
};

struct ThreadSafeMetadataHook {
    std::atomic<int> calls{0};
    std::map<std::string, llm::MetadataAnswer> answers;
    std::chrono::milliseconds delay{0};

    llm::MetadataResult AsHook(const llm::MetadataQuery& query, llm::MetadataMatch) {
        ++calls;
        if (delay.count() > 0) std::this_thread::sleep_for(delay);
        const auto it = answers.find(query.model_id);
        if (it == answers.end()) return {};
        return {it->second, false};
    }
};

}  // namespace

TEST_CASE("RefreshDiscovery racing Resolve: every resolve succeeds, the end state is fresh",
          "[providers][discover][concurrency]") {
    ThreadSafeDiscoveryHook hook;
    hook.models = {{"big", 131072, nlohmann::json::object(), std::nullopt}};
    hook.delay = std::chrono::milliseconds(2);  // widen the race window
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& k, const llm::ProviderConfig& c) {
        return hook.AsHook(k, c);
    });

    std::atomic<int> null_resolves{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            for (int n = 0; n < 20; ++n) {
                if (config.Resolve(ModelRef{"local", "big"}) == nullptr) ++null_resolves;
            }
        });
    }
    threads.emplace_back([&] {
        for (int n = 0; n < 5; ++n) (void)config.RefreshDiscovery();
    });
    for (auto& t : threads) t.join();

    CHECK(null_resolves.load() == 0);
    CHECK(hook.calls.load() >= 1);
    CHECK(config.discovery_status("local").ok);
    const auto refs = config.ModelRefs();
    CHECK(std::count(refs.begin(), refs.end(), "local/big") == 1);
}

TEST_CASE("a resolve the overlay already answers does not wait on a fetch in flight",
          "[providers][discover][concurrency][regression]") {
    // ResolveDiscovered took the provider's fetch gate before looking in the
    // overlay, so a session starting on a model already listed waited out
    // another caller's whole catalog fetch.
    std::mutex mu;
    std::condition_variable cv;
    bool blocking = false, fetching = false, release = false;
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&](const std::string&, const llm::ProviderConfig& c) {
        if (c.base_url == "http://localhost:8000/v1") {
            std::unique_lock<std::mutex> lock(mu);
            if (blocking) {
                fetching = true;
                cv.notify_all();
                cv.wait(lock, [&] { return release; });
            }
        }
        DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        outcome.ok = true;
        outcome.models = {{"big", 131072, nlohmann::json::object(), std::nullopt}};
        return outcome;
    });
    REQUIRE(config.Resolve(ModelRef{"local", "big"}) != nullptr);   // listed and built

    {
        std::lock_guard<std::mutex> lock(mu);
        blocking = true;
    }
    std::thread refresh([&] { (void)config.RefreshDiscovery(); });
    {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return fetching; });
    }
    std::atomic<bool> resolved{false};
    std::thread resolver([&] {
        if (config.Resolve(ModelRef{"local", "big"}) != nullptr) resolved = true;
    });
    const bool answered = testing::WaitForDeadline(std::chrono::seconds(30),
                                                   [&] { return resolved.load(); });
    {
        std::lock_guard<std::mutex> lock(mu);
        release = true;
    }
    cv.notify_all();
    resolver.join();
    refresh.join();
    CHECK(answered);
}

TEST_CASE("RefreshDiscovery racing first-use gates of other providers",
          "[providers][discover][metadata][concurrency]") {
    // Metadata enrichment creates a provider's fetch gate on first use while a
    // refresh walks the discover entries' gates. The refresh used to look its
    // gates up in the shared map without the lock; this exercises the overlap
    // for TSan builds, though the window is too narrow to fail reliably.
    constexpr int kProviders = 512;
    nlohmann::json doc = nlohmann::json::parse(R"({"providers": {
        "local": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true,
                  "max_tokens": 4096}}})");
    for (int i = 0; i < kProviders; ++i) {
        doc["providers"]["s" + std::to_string(i)] =
            nlohmann::json{{"backend", "openai"}, {"url", "http://x/v1"},
                           {"models", {{"m", nlohmann::json::object()}}}};
    }
    auto config = ParseProvidersConfig(doc);
    ThreadSafeDiscoveryHook discovery;
    discovery.models = {{"big", 131072, nlohmann::json::object(), std::nullopt}};
    config.SetDiscoveryHook([&discovery](const std::string& k, const llm::ProviderConfig& c) {
        return discovery.AsHook(k, c);
    });
    ThreadSafeMetadataHook metadata;
    metadata.answers["m"] = llm::MetadataAnswer{8192, 1024, {}};
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });

    std::atomic<bool> done{false};
    std::thread refresher([&] {
        while (!done.load()) (void)config.RefreshDiscovery();
    });
    // Counted on the worker, checked here: Catch2's assertions are not
    // thread-safe.
    std::atomic<int> unresolved{0};
    std::thread resolver([&] {
        for (int i = 0; i < kProviders; ++i) {
            if (config.Resolve(ModelRef{"s" + std::to_string(i), "m"}) == nullptr) ++unresolved;
        }
    });
    resolver.join();
    done.store(true);
    refresher.join();
    CHECK(unresolved.load() == 0);
    CHECK(config.Resolve(ModelRef{"local", "big"}) != nullptr);
}

TEST_CASE("listings stay sorted and unique while discovery refreshes underneath",
          "[providers][discover][concurrency]") {
    ThreadSafeDiscoveryHook hook;
    hook.models = {{"a", 4096, nlohmann::json::object(), std::nullopt},
                   {"b", 4096, nlohmann::json::object(), std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& k, const llm::ProviderConfig& c) {
        return hook.AsHook(k, c);
    });
    REQUIRE(config.Resolve(ModelRef{"local", "a"}) != nullptr);  // warm

    std::atomic<bool> stop{false};
    std::atomic<int> violations{0};
    std::thread lister([&] {
        while (!stop.load()) {
            const auto refs = config.ModelRefs();
            if (!std::is_sorted(refs.begin(), refs.end())) ++violations;
            if (std::adjacent_find(refs.begin(), refs.end()) != refs.end()) ++violations;
            (void)config.discovery_status("local");
            (void)config.VariantsOf(ModelRef{"local", "a"});
        }
    });
    std::thread resolver([&] {
        for (int n = 0; n < 200; ++n) {
            (void)config.Resolve(ModelRef{"local", n % 2 ? "a" : "b"});
        }
    });
    for (int n = 0; n < 10; ++n) (void)config.RefreshDiscovery();
    resolver.join();
    stop = true;
    lister.join();

    CHECK(violations.load() == 0);
}

TEST_CASE("warm-up refresh and a first resolve of an unseen model both get an answer",
          "[providers][discover][concurrency]") {
    // The shape of main.cpp's discovery warm-up (RefreshDiscovery on its own
    // thread) racing the first /model switch to a not-yet-listed model.
    for (int round = 0; round < 10; ++round) {
        ThreadSafeDiscoveryHook hook;
        hook.models = {{"newmodel", 8192, nlohmann::json::object(), std::nullopt}};
        hook.delay = std::chrono::milliseconds(1);
        auto config = DiscoverConfig();
        config.SetDiscoveryHook([&hook](const std::string& k, const llm::ProviderConfig& c) {
            return hook.AsHook(k, c);
        });

        std::shared_ptr<const ResolvedModel> resolved;
        std::thread warmup([&] { (void)config.RefreshDiscovery(); });
        std::thread switcher([&] { resolved = config.Resolve(ModelRef{"local", "newmodel"}); });
        warmup.join();
        switcher.join();

        REQUIRE(resolved != nullptr);
        CHECK(*resolved->context_window_tokens == 8192);
        CHECK(config.discovery_status("local").ok);
    }
}

TEST_CASE("concurrent resolves of one static model consult metadata once",
          "[providers][metadata][concurrency]") {
    auto config = StaticConfig();
    ThreadSafeMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{32768, 4096, {}};
    hook.delay = std::chrono::milliseconds(5);  // keep the first consult in flight
    config.SetMetadataHook([&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return hook.AsHook(q, m);
    });

    std::atomic<int> enriched{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            const auto resolved = config.Resolve(ModelRef{"p", "m"});
            if (resolved && resolved->context_window_tokens == 32768) ++enriched;
        });
    }
    for (auto& t : threads) t.join();

    // Every resolver sees the enriched model, and the catalog is asked once:
    // the others find the answer (or the tombstone) after waiting on the gate.
    CHECK(enriched.load() == 8);
    CHECK(hook.calls.load() == 1);
}

TEST_CASE("move-assign carries the runtime state: hooks, backoff, tombstones, ladders",
          "[providers][discover][move]") {
    ThreadSafeDiscoveryHook discovery;
    discovery.models = {{"big", 131072, nlohmann::json::object(), std::nullopt}};
    discovery.ok = false;  // the first fetch fails: negative-cached
    ThreadSafeMetadataHook metadata;  // no answer for "m": it gets tombstoned
    metadata.answers["m2"] = llm::MetadataAnswer{8192, 1024, {"low", "high"}};

    ProvidersConfig source = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "local": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true,
                  "max_tokens": 4096},
        "p": {"backend": "openai", "url": "http://x/v1", "models": {"m": {}, "m2": {}}}
      }
    })"));
    source.SetDiscoveryHook([&](const std::string& k, const llm::ProviderConfig& c) {
        return discovery.AsHook(k, c);
    });
    source.SetMetadataHook([&](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });
    // No backoff: a failure is retried at the next resolve. The default
    // (30 s) would hold it, so the retry below shows the setting moved.
    source.SetDiscoveryRetryBackoff(std::chrono::milliseconds(0));
    REQUIRE(source.Resolve(ModelRef{"p", "m"}) != nullptr);    // tombstones "p/m"
    REQUIRE(source.Resolve(ModelRef{"p", "m2"}) != nullptr);   // records m2's ladder
    REQUIRE(metadata.calls.load() == 2);
    REQUIRE(source.Resolve(ModelRef{"local", "big"}) == nullptr);  // failed fetch
    REQUIRE(discovery.calls.load() == 1);

    ProvidersConfig moved;
    moved = std::move(source);

    // The tombstone and the recorded ladder survived: no further consult.
    REQUIRE(moved.Resolve(ModelRef{"p", "m"}) != nullptr);
    CHECK(moved.VariantsOf(ModelRef{"p", "m2"}) == std::vector<std::string>{"low", "high"});
    CHECK(moved.Resolve(ModelRef{"p", "m2@high"}) != nullptr);
    CHECK(metadata.calls.load() == 2);
    // The discovery hook and the zero backoff survived: the failed listing is
    // retried at once on the moved-to object.
    {
        std::lock_guard<std::mutex> lock(discovery.mutex);
        discovery.ok = true;
    }
    const auto big = moved.Resolve(ModelRef{"local", "big"});
    REQUIRE(big != nullptr);
    CHECK(discovery.calls.load() == 2);
}

TEST_CASE("a discovered variant is derived through the injected variant-params hook",
          "[providers][variants][discover]") {
    ThreadSafeDiscoveryHook hook;
    hook.models = {{"thinker", 65536,
                    nlohmann::json::parse(R"({"ladder": ["high"]})"),
                    std::nullopt}};
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([&hook](const std::string& k, const llm::ProviderConfig& c) {
        return hook.AsHook(k, c);
    });

    config.SetEffortsHook(LadderHook());
    std::atomic<int> hook_calls{0};
    config.SetVariantParamsHook([&hook_calls](const std::string& backend,
                                              const std::string& effort,
                                              std::optional<int>, const nlohmann::json&,
                                              const llm::ProviderConfig&)
                                    -> std::optional<std::pair<nlohmann::json, bool>> {
        ++hook_calls;
        return std::make_pair(nlohmann::json{{"custom_effort", backend + ":" + effort}}, false);
    });

    const auto high = config.Resolve(ModelRef{"local", "thinker@high"});
    REQUIRE(high != nullptr);
    CHECK(hook_calls.load() >= 1);
    CHECK(high->parameters.at("custom_effort") == "openai:high");
}

TEST_CASE("a throwing discovery hook leaves the catalog usable", "[providers][discover]") {
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([](const std::string&, const llm::ProviderConfig&) -> DiscoveryOutcome {
        throw std::runtime_error("hook exploded");
    });
    // It degrades as a failed listing would -- a refresh runs fetches on
    // worker threads, where an escaping exception would end the process...
    CHECK(config.Resolve(ModelRef{"local", "anything"}) == nullptr);
    const auto status = config.discovery_status("local");
    CHECK(status.attempted);
    CHECK_FALSE(status.ok);
    CHECK(status.error == "hook exploded");
    // ...and neither the config lock nor the provider's gate stays held: every
    // other read still answers instead of deadlocking.
    CHECK_NOTHROW(config.ModelRefs());
    const auto refreshed = config.RefreshDiscovery();
    REQUIRE_FALSE(refreshed.empty());
    CHECK_FALSE(refreshed.front().ok);
    CHECK(config.Resolve(ModelRef{"local", "anything"}) == nullptr);
}

TEST_CASE("a map-form body named after an effort is a full body: nothing is derived into it",
          "[providers][variants]") {
    // Regression: an empty `parameters` plus a known effort name read as the
    // list form, so "high": {"max_tokens": ...} got a thinking map injected.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "anthropic", "url": "https://api.anthropic.com",
                          "max_tokens": 32000,
                          "models": {"m": {"variants": {"high": {"max_tokens": 16384},
                                                        "low": {}}}}}}
    })"), AnthropicVariantParamsHookFixture());
    const auto& high = Require(config, "p/m@high");
    CHECK_FALSE(high.parameters.contains("thinking"));
    REQUIRE(high.max_tokens.has_value());
    CHECK(*high.max_tokens == 16384);
    CHECK_FALSE(Require(config, "p/m@low").parameters.contains("thinking"));
}

TEST_CASE("a derived budget is clamped against the variant's own cap, the one it is sent with",
          "[providers][variants][invariant]") {
    ResolvedModel base;
    base.ref = ModelRef{"p", "m"};
    base.backend = "anthropic";
    base.max_tokens = 32000;
    const ModelVariant variant{"xhigh", nlohmann::json::object(), 4096, std::nullopt,
                               /*derive_from_effort=*/true};
    const auto sibling = MakeVariantResolved(base, variant, AnthropicVariantParamsHookFixture());
    REQUIRE(sibling.max_tokens.has_value());
    CHECK(*sibling.max_tokens == 4096);
    // 32768 wanted; 4096 - 1024 fits the request, 32000 - 1024 would 400.
    CHECK(sibling.parameters.at("thinking").at("budget_tokens") == 3072);
}

TEST_CASE("a literal model key colliding with a variant sibling is refused, naming both",
          "[providers][variants]") {
    try {
        (void)ParseProvidersConfig(nlohmann::json::parse(R"({
          "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                              "models": {"m": {"variants": ["high"]}, "m@high": {}}}}
        })"));
        FAIL("expected the collision to be refused");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("'m@high'") != std::string::npos);
        CHECK(message.find("a model key") != std::string::npos);
        CHECK(message.find("'@high' variant of model 'm'") != std::string::npos);
    }
}

TEST_CASE("an effort a backend refuses names the model and variant, labeled once",
          "[providers][variants]") {
    testing::TempDir temp;
    std::ofstream(temp.path() / "providers.json") << R"({
      "providers": {"p": {"backend": "anthropic", "url": "https://api.anthropic.com",
                          "models": {"m": {"variants": ["minimal"]}}}}
    })";
    try {
        (void)LoadProvidersConfig(temp.path() / "providers.json",
                                  AnthropicVariantParamsHookFixture());
        FAIL("expected the refused effort to fail the load");
    } catch (const ConfigError& error) {
        const std::string message = error.what();
        CHECK(message.find("models.m") != std::string::npos);
        CHECK(message.find("'@minimal'") != std::string::npos);
        CHECK(message.find("no anthropic mapping") != std::string::npos);
        // One file label, not "providers.json: providers.json: ...".
        REQUIRE(message.find("providers.json") != std::string::npos);
        CHECK(message.find("providers.json") == message.rfind("providers.json"));
    }
}

TEST_CASE("DescribeModels does not call a discover-only providers.json empty",
          "[providers][discover]") {
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"d": {"backend": "openai", "url": "http://x/v1", "discover": true}}
    })"));
    const auto described = DescribeModels(config);
    CHECK(described.find("is empty") == std::string::npos);
    CHECK(described.find("discover") != std::string::npos);
    CHECK(DescribeModels(ParseProvidersConfig(nlohmann::json::parse("{}"))).find("is empty") !=
          std::string::npos);
}

TEST_CASE("DescribeModels points at the filter when every static model is filtered out",
          "[providers][compat]") {
    // Not "discover" -- nothing here discovers.
    const auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "blacklist": ["m"],
                          "models": {"m": {}}}}
    })"));
    const auto described = DescribeModels(config);
    CHECK(described.find("filtered out") != std::string::npos);
    CHECK(described.find("discover") == std::string::npos);
}

TEST_CASE("an effort listed twice in variants is named as a duplicate", "[providers][variants]") {
    try {
        (void)ParseProvidersConfig(nlohmann::json::parse(R"({
          "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                              "models": {"m": {"variants": ["high", "high"]}}}}
        })"));
        FAIL("expected the duplicate to be refused");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("declared twice") != std::string::npos);
        CHECK(message.find("rename one of them") == std::string::npos);
    }
}

TEST_CASE("a config with no secret: reference parses without a data directory",
          "[providers][secrets]") {
    // The secret store's path is the data dir's; only a secret: key needs it.
    ScopedEnv no_home("HOME", nullptr);
    ScopedEnv no_data("MINIMAL_DATA_DIR", nullptr);
    ScopedEnv no_xdg("XDG_DATA_HOME", nullptr);
    CHECK_NOTHROW(ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "api_key": "env:NOPE_UNSET",
                          "models": {"m": {}}},
                    "q": {"backend": "openai", "url": "http://y/v1", "models": {"n": {}}}}
    })")));
    // A secret: reference still needs one, and says so where the key is.
    CHECK_THROWS_WITH(ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1", "api_key": "secret:k",
                          "models": {"m": {}}}}
    })")), Catch::Matchers::ContainsSubstring("api_key"));
}

// --- the persisted discovery cache, refreshes, and ResolveCached --------------------

namespace {

// A thread-safe discovery hook: counts calls per url, optionally sleeps or
// fails, and answers with `window` for every model it lists.
struct EndpointHook {
    std::mutex mtx;
    std::condition_variable cv;
    std::map<std::string, int> calls;  // by base url
    std::vector<std::string> ids = {"served", "static1"};
    std::int64_t window = 65536;
    bool ok = true;
    // A call answers only once `rendezvous` calls have arrived, and -- with
    // `hold` -- once Release() was called; each wait bounded by kHoldBound,
    // so a regression fails the test instead of hanging it.
    int rendezvous = 0;
    bool hold = false;
    bool released = false;
    int arrived = 0;
    int in_flight = 0;
    int peak = 0;  // the most calls in flight at once
    static constexpr auto kHoldBound = std::chrono::seconds(30);

    DiscoveryHook Hook() {
        return [this](const std::string&, const llm::ProviderConfig& connection) {
            std::int64_t answer_window = 0;
            bool answer_ok = true;
            {
                std::unique_lock<std::mutex> lock(mtx);
                ++calls[connection.base_url];
                answer_window = window;
                answer_ok = ok;
                ++arrived;
                peak = std::max(peak, ++in_flight);
                cv.notify_all();
                cv.wait_for(lock, kHoldBound,
                            [&] { return arrived >= rendezvous && (!hold || released); });
                --in_flight;
            }
            DiscoveryOutcome outcome;
            outcome.catalog_present = true;
            outcome.ok = answer_ok;
            if (!answer_ok) {
                outcome.error = "connection refused";
                return outcome;
            }
            for (const auto& id : ids) {
                outcome.models.push_back(llm::DiscoveredModel{
                    id, answer_window, nlohmann::json::parse(R"({"ladder": ["high", "low"]})"),
                    std::nullopt});
            }
            return outcome;
        };
    }
    int Total() {
        std::lock_guard<std::mutex> lock(mtx);
        int total = 0;
        for (const auto& [url, count] : calls) total += count;
        return total;
    }
    int Peak() {
        std::lock_guard<std::mutex> lock(mtx);
        return peak;
    }
    void Release() {
        std::lock_guard<std::mutex> lock(mtx);
        released = true;
        cv.notify_all();
    }
};

ProvidersConfig CachedConfig(EndpointHook& hook, const std::filesystem::path& cache,
                             const char* providers = nullptr) {
    auto config = providers ? ParseProvidersConfig(nlohmann::json::parse(providers))
                            : DiscoverConfig();
    config.SetDiscoveryHook(hook.Hook());
    config.SetEffortsHook(LadderHook());
    config.UseDiscoveryCache(cache);
    return config;
}

std::optional<std::int64_t> WindowOf(const std::shared_ptr<const ResolvedModel>& model) {
    return model ? model->context_window_tokens : std::nullopt;
}

}  // namespace

TEST_CASE("a persisted listing whose backend no catalog serves is not loaded",
          "[providers][discover][discovery_cache][regression]") {
    // Loaded fresh, it was served as live until its age ran out, though no
    // loaded plugin lists that backend any more.
    testing::TempDir dir;
    const auto cache = dir.path() / "data" / "model-discovery.json";
    EndpointHook earlier;
    {
        auto first = CachedConfig(earlier, cache);
        for (const auto& outcome : first.RefreshDiscovery()) CHECK(outcome.ok);
    }
    EndpointHook hook;
    auto config = DiscoverConfig();
    config.SetDiscoveryHook(hook.Hook());
    config.SetEffortsHook(LadderHook());
    config.UseDiscoveryCache(cache, [](const std::string&) { return false; });
    const auto refs = config.ModelRefs();
    CHECK(std::find(refs.begin(), refs.end(), "local/served") == refs.end());
}

TEST_CASE("a fresh catalog serves the persisted listing without a fetch",
          "[providers][discover][discovery_cache]") {
    testing::TempDir dir;
    const auto cache = dir.path() / "data" / "model-discovery.json";
    EndpointHook earlier;
    {
        auto first = CachedConfig(earlier, cache);
        for (const auto& outcome : first.RefreshDiscovery()) CHECK(outcome.ok);
    }
    REQUIRE(std::filesystem::exists(cache));
    // Owner-only: the file is ours, whatever the umask.
    const auto perms = std::filesystem::status(cache).permissions();
    CHECK((perms & std::filesystem::perms::all) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
    // No connection detail is kept: neither the url nor anything secret-shaped.
    {
        std::ifstream in(cache);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        CHECK(text.find("localhost:8000") == std::string::npos);
        CHECK(text.find("served") != std::string::npos);
    }

    EndpointHook hook;
    auto config = CachedConfig(hook, cache);
    // The next server: the cached listing answers, through either resolve.
    CHECK(WindowOf(config.ResolveCached(ModelRef{"local", "served"})) == 65536);
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 65536);
    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1@high"})) == 65536);
    const auto refs = config.ModelRefs();
    CHECK(std::find(refs.begin(), refs.end(), "local/served@low") != refs.end());
    CHECK(hook.Total() == 0);

    // An interactive start's refresh skips a listing this young...
    (void)config.RefreshStaleDiscovery();
    CHECK(hook.Total() == 0);
    // ...ctrl+r refreshes regardless, and the fresh listing replaces it --
    // overlays built from the old one included -- in memory and on disk.
    hook.window = 200000;
    for (const auto& outcome : config.RefreshDiscovery()) CHECK(outcome.ok);
    CHECK(hook.Total() == 2);
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 200000);
    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1@high"})) == 200000);
    EndpointHook later;
    auto next = CachedConfig(later, cache);
    CHECK(WindowOf(next.ResolveCached(ModelRef{"local", "served"})) == 200000);
    CHECK(later.Total() == 0);
}

TEST_CASE("a stale persisted listing is refreshed by an interactive start",
          "[providers][discover][discovery_cache]") {
    testing::TempDir dir;
    const auto cache = dir.path() / "model-discovery.json";
    EndpointHook earlier;
    { (void)CachedConfig(earlier, cache).RefreshDiscovery(); }
    // Age the records past kDiscoveryRefreshMinAge, as a day-old file would be.
    nlohmann::json doc;
    {
        std::ifstream in(cache);
        in >> doc;
    }
    const auto old = std::chrono::duration_cast<std::chrono::seconds>(
                         (std::chrono::system_clock::now() - kDiscoveryRefreshMinAge -
                          std::chrono::seconds(1))
                             .time_since_epoch())
                         .count();
    for (auto& [name, record] : doc["providers"].items()) record["fetched_at"] = old;
    {
        std::ofstream out(cache);
        out << doc.dump();
    }

    EndpointHook hook;
    auto config = CachedConfig(hook, cache);
    CHECK(WindowOf(config.ResolveCached(ModelRef{"local", "served"})) == 65536);
    CHECK(hook.Total() == 0);
    const auto stale = config.RefreshStaleDiscovery();
    CHECK(hook.Total() == 2);
    REQUIRE_FALSE(stale.empty());
    for (const auto& outcome : stale) CHECK(outcome.fetched);
    // The refresh restarted the persisted age: a restart (a later TUI's
    // server) reads it young and asks nothing.
    {
        std::ifstream in(cache);
        in >> doc;
    }
    for (auto& [name, record] : doc["providers"].items()) CHECK(record["fetched_at"] > old);
    const auto young = config.RefreshStaleDiscovery();  // young now
    CHECK(hook.Total() == 2);
    // Kept, and said so: the start's log reported every kept listing as
    // "-> N model(s)", which read as a fetch at every TUI start.
    REQUIRE(young.size() == stale.size());
    for (const auto& outcome : young) {
        CHECK(outcome.ok);
        CHECK_FALSE(outcome.fetched);
    }
    EndpointHook restarted;
    auto again = CachedConfig(restarted, cache);
    for (const auto& outcome : again.RefreshStaleDiscovery()) CHECK_FALSE(outcome.fetched);
    CHECK(restarted.Total() == 0);
    // ctrl+r asks whatever the age.
    for (const auto& outcome : again.RefreshDiscovery()) CHECK(outcome.fetched);
    CHECK(restarted.Total() == 2);
}

TEST_CASE("an edited endpoint does not serve the old endpoint's listing",
          "[providers][discover][discovery_cache]") {
    testing::TempDir dir;
    const auto cache = dir.path() / "model-discovery.json";
    EndpointHook earlier;
    { (void)CachedConfig(earlier, cache).RefreshDiscovery(); }

    EndpointHook hook;
    auto moved = CachedConfig(hook, cache, R"({"providers": {
        "local": {"backend": "openai", "url": "http://elsewhere:8000/v1", "discover": true}}})");
    const auto served = moved.ResolveCached(ModelRef{"local", "served"});
    REQUIRE(served != nullptr);
    CHECK(served->provisional);  // on trust: nothing cached for this endpoint
    CHECK_FALSE(served->context_window_tokens.has_value());
    CHECK(hook.Total() == 0);
}

TEST_CASE("a corrupt discovery cache is ignored and rewritten",
          "[providers][discover][discovery_cache]") {
    testing::TempDir dir;
    const auto cache = dir.path() / "model-discovery.json";
    for (const char* garbage : {"{not json", R"({"version": 99, "providers": {}})",
                                R"({"version": 1, "providers": {"local": {"models": 3}}})"}) {
        INFO(garbage);
        {
            std::ofstream out(cache);
            out << garbage;
        }
        EndpointHook hook;
        auto config = CachedConfig(hook, cache);  // a warning, never a throw
        const auto served = config.ResolveCached(ModelRef{"local", "served"});
        REQUIRE(served != nullptr);
        CHECK(served->provisional);
        (void)config.RefreshDiscovery();
        EndpointHook later;
        auto next = CachedConfig(later, cache);
        CHECK(WindowOf(next.ResolveCached(ModelRef{"local", "served"})) == 65536);
    }
}

TEST_CASE("a failed refresh keeps the good listing, in memory and on disk",
          "[providers][discover][discovery_cache]") {
    testing::TempDir dir;
    const auto cache = dir.path() / "model-discovery.json";
    EndpointHook earlier;
    { (void)CachedConfig(earlier, cache).RefreshDiscovery(); }

    EndpointHook hook;
    hook.ok = false;
    auto config = CachedConfig(hook, cache);
    for (const auto& outcome : config.RefreshDiscovery()) {
        CHECK_FALSE(outcome.ok);
        CHECK(outcome.error == "connection refused");
    }
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 65536);
    EndpointHook later;
    auto next = CachedConfig(later, cache);
    CHECK(WindowOf(next.ResolveCached(ModelRef{"local", "served"})) == 65536);
}

TEST_CASE("a refresh fetches endpoints in parallel and a shared endpoint once",
          "[providers][discover]") {
    EndpointHook hook;
    // Each fetch answers only once the other has arrived: fetched one after
    // the other, the first would wait out kHoldBound alone.
    hook.rendezvous = 2;
    // Three entries, two endpoints: "capped" is "local" again with a cap.
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({"providers": {
        "local": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true},
        "capped": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true,
                   "max_tokens": 1024},
        "remote": {"backend": "openai", "url": "http://remote:8000/v1", "discover": true}}})"));
    config.SetDiscoveryHook(hook.Hook());

    const auto outcomes = config.RefreshDiscovery();

    REQUIRE(outcomes.size() == 3);
    for (const auto& outcome : outcomes) CHECK(outcome.ok);
    CHECK(hook.Peak() == 2);  // both endpoints in flight at once
    CHECK(hook.calls["http://localhost:8000/v1"] == 1);
    CHECK(hook.calls["http://remote:8000/v1"] == 1);
    // Each entry published its own view of the shared listing.
    const auto capped = config.Resolve(ModelRef{"capped", "served"});
    REQUIRE(capped != nullptr);
    CHECK(capped->max_tokens == 1024);
    const auto local = config.Resolve(ModelRef{"local", "served"});
    REQUIRE(local != nullptr);
    CHECK(local->max_tokens == std::nullopt);
}

TEST_CASE("entries over one endpoint with different timeouts are fetched each under its own",
          "[providers][discover]") {
    // Review: grouping ignored the timeouts, so the second entry's listing
    // ran under the first one's -- a long connect_ms for a slow link cut
    // short by a sibling's default (the bundled catalogs take it).
    EndpointHook hook;
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({"providers": {
        "local": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true},
        "patient": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true,
                    "timeouts": {"connect_ms": 60000}}}})"));
    config.SetDiscoveryHook(hook.Hook());

    for (const auto& outcome : config.RefreshDiscovery()) CHECK(outcome.ok);
    CHECK(hook.calls["http://localhost:8000/v1"] == 2);
}

TEST_CASE("a ctrl+r during a background refresh joins it instead of fetching again",
          "[providers][discover]") {
    EndpointHook hook;
    hook.hold = true;  // the background fetch answers only when released
    auto config = DiscoverConfig();
    config.SetDiscoveryHook(hook.Hook());
    testing::LogCapture log;

    std::thread background([&config] { (void)config.RefreshStaleDiscovery(); });
    // Until the background refresh is fetching (its flight is up by then).
    const bool fetching = testing::WaitForDeadline(std::chrono::seconds(30),
                                                   [&] { return hook.Total() > 0; });
    // Counted on the workers, checked here: Catch2's assertions are not
    // thread-safe.
    std::atomic<int> failed{0};
    std::vector<std::thread> ctrl_r;
    for (int i = 0; i < 3; ++i) {
        ctrl_r.emplace_back([&config, &failed] {
            for (const auto& outcome : config.RefreshDiscovery()) {
                if (!outcome.ok) ++failed;
            }
        });
    }
    // Every ctrl+r is waiting on the flight before the fetch is let go: none
    // can find it landed and fetch on its own.
    const bool joined = testing::WaitForDeadline(std::chrono::seconds(30), [&] {
        return log.Count("joining the refresh in flight") == 3;
    });
    hook.Release();
    background.join();
    for (auto& thread : ctrl_r) thread.join();
    REQUIRE(fetching);
    REQUIRE(joined);
    CHECK(failed.load() == 0);
    CHECK(hook.calls["http://localhost:8000/v1"] == 1);
    CHECK(hook.calls["http://mixed:8000/v1"] == 1);
}

TEST_CASE("ResolveCached never fetches: unknown ids and known effort words on trust",
          "[providers][discover][variants]") {
    EndpointHook hook;
    auto config = DiscoverConfig();
    config.SetDiscoveryHook(hook.Hook());
    config.SetEffortsHook(LadderHook());

    const auto plain = config.ResolveCached(ModelRef{"local", "anything"});
    REQUIRE(plain != nullptr);
    CHECK(plain->provisional);
    CHECK(plain->provider.model_name == "anything");
    CHECK(plain->max_tokens == 4096);  // the entry's own cap
    const auto high = config.ResolveCached(ModelRef{"local", "anything@high"});
    REQUIRE(high != nullptr);
    CHECK(high->provider.model_name == "anything");
    CHECK(high->parameters.at("reasoning_effort") == "high");
    const auto twin = config.ResolveCached(ModelRef{"mixed", "static1@low"});
    REQUIRE(twin != nullptr);
    CHECK(twin->parameters.at("reasoning_effort") == "low");
    CHECK(config.ResolveCached(ModelRef{"local", "anything@sideways"}) == nullptr);
    CHECK(hook.Total() == 0);
    // Nothing taken on trust is listed or kept.
    const auto refs = config.ModelRefs();
    CHECK(std::find(refs.begin(), refs.end(), "local/anything") == refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "local/anything@high") == refs.end());

    // With a listing, its ladder validates: "max" is a known word but not one
    // this model advertises.
    (void)config.RefreshDiscovery();
    CHECK(config.ResolveCached(ModelRef{"local", "served@high"}) != nullptr);
    CHECK(config.ResolveCached(ModelRef{"local", "served@max"}) == nullptr);
    const auto listed = config.ResolveCached(ModelRef{"local", "served"});
    REQUIRE(listed != nullptr);
    CHECK_FALSE(listed->provisional);

    // A non-discover entry has nothing to take on trust: an id it does not
    // declare, or a provider nobody declares, is a miss.
    const auto fixed = StaticConfig();
    CHECK(fixed.ResolveCached(ModelRef{"p", "undeclared"}) == nullptr);
    CHECK(fixed.ResolveCached(ModelRef{"nobody", "m"}) == nullptr);
}

TEST_CASE("a refetch under a new hook replaces what the old record built",
          "[providers][discover]") {
    // Review of #85: a resolve-triggered refetch published without evicting,
    // so the base kept the old record's window while its @effort sibling was
    // built from the new one.
    EndpointHook first;
    first.window = 1000;
    auto config = DiscoverConfig();
    config.SetEffortsHook(LadderHook());
    config.SetDiscoveryHook(first.Hook());
    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1"})) == 1000);
    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1@high"})) == 1000);

    EndpointHook second;
    second.window = 2000;
    config.SetDiscoveryHook(second.Hook());  // every record is stale now
    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1@low"})) == 2000);  // the refetch
    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1"})) == 2000);
    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1@high"})) == 2000);
    CHECK(second.calls["http://mixed:8000/v1"] == 1);
}

TEST_CASE("a record fetched under a replaced hook is refetched",
          "[providers][discover]") {
    // Review of #85: a record was stamped with the generation current at
    // publish, so a hook swapped in during the fetch made the old hook's
    // answer look current for good.
    EndpointHook replacement;
    replacement.window = 2000;
    auto config = DiscoverConfig();
    std::atomic<bool> swapped{false};
    config.SetDiscoveryHook([&](const std::string&, const llm::ProviderConfig&) {
        if (!swapped.exchange(true)) config.SetDiscoveryHook(replacement.Hook());
        DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        outcome.ok = true;
        outcome.models = {llm::DiscoveredModel{"served", 1000, nlohmann::json::object(),
                                               std::nullopt}};
        return outcome;
    });
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served@x"})) == std::nullopt);  // the swap
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 1000);  // as fetched
    // Its record predates the hook now in place: the next resolve that
    // consults discovery refetches.
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "other@high"})) == std::nullopt);
    CHECK(replacement.calls["http://localhost:8000/v1"] == 1);
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 2000);
}

TEST_CASE("a failed discovery of a static twin's @effort is retried after its backoff",
          "[providers][discover][variants]") {
    EndpointHook hook;
    hook.ok = false;
    auto config = DiscoverConfig();
    config.SetEffortsHook(LadderHook());
    config.SetDiscoveryRetryBackoff(std::chrono::milliseconds(0));
    config.SetDiscoveryHook(hook.Hook());
    CHECK(config.Resolve(ModelRef{"mixed", "static1@high"}) == nullptr);  // dead catalog
    CHECK(config.discovery_status("mixed").error == "connection refused");
    {
        std::lock_guard<std::mutex> lock(hook.mtx);
        hook.ok = true;  // the backend came up
    }
    const auto high = config.Resolve(ModelRef{"mixed", "static1@high"});
    REQUIRE(high != nullptr);
    CHECK(WindowOf(high) == 65536);
    CHECK(hook.calls["http://mixed:8000/v1"] == 2);
}

TEST_CASE("a static @variant under a discover entry gets its base's listed window",
          "[providers][discover][variants]") {
    // Review of #85: the parse-time sibling copied a window-less base, and
    // nothing filled it in, so a session on `m@high` ran without compaction.
    EndpointHook hook;
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({"providers": {
        "local": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true,
                  "models": {"served": {"variants": {"high": {"parameters": {"x": 1}}}}}}}})"));
    config.SetDiscoveryHook(hook.Hook());
    const auto high = config.Resolve(ModelRef{"local", "served@high"});
    REQUIRE(high != nullptr);
    CHECK(high->parameters.at("x") == 1);
    CHECK(WindowOf(high) == 65536);
}

TEST_CASE("a refresh revalidates a stored listing: unchanged keeps it, unparsed, and restarts its age",
          "[providers][discover][discovery_cache][conditional]") {
    testing::TempDir dir;
    const auto cache = dir.path() / "model-discovery.json";
    struct Seen {
        std::mutex mtx;
        std::vector<llm::CatalogValidators> stored;
        int metadata_calls = 0;
    } seen;
    const auto configure = [&](ProvidersConfig& config) {
        config.SetDiscoveryHook(RevalidatingDiscoveryHook(
            [&seen](const std::string&, const llm::ProviderConfig&,
                    const llm::CatalogValidators& stored) {
                {
                    std::lock_guard<std::mutex> lock(seen.mtx);
                    seen.stored.push_back(stored);
                }
                DiscoveryOutcome outcome;
                outcome.catalog_present = true;
                outcome.ok = true;
                outcome.validators.etag = "\"v1\"";
                if (stored.etag == "\"v1\"") {
                    outcome.not_modified = true;  // and no rows: nothing to parse
                    return outcome;
                }
                outcome.models = {llm::DiscoveredModel{"served", std::nullopt,
                                                       nlohmann::json::object(), std::nullopt}};
                return outcome;
            }));
        config.SetMetadataHook([&seen](const llm::MetadataQuery&, llm::MetadataMatch) {
            std::lock_guard<std::mutex> lock(seen.mtx);
            ++seen.metadata_calls;
            llm::MetadataResult result;
            result.answer = llm::MetadataAnswer{};
            result.answer->context_window_tokens = 77777;
            return result;
        });
        config.UseDiscoveryCache(cache);
    };
    {
        auto first = DiscoverConfig();
        configure(first);
        (void)first.RefreshDiscovery();
        CHECK(WindowOf(first.Resolve(ModelRef{"local", "served"})) == 77777);
    }
    REQUIRE(seen.stored.size() == 2);  // local and mixed, each unconditional
    CHECK(seen.stored[0].empty());
    const int filled = seen.metadata_calls;
    CHECK(filled >= 1);

    // A day later: the stored records are stale for an interactive start.
    nlohmann::json doc;
    {
        std::ifstream in(cache);
        in >> doc;
    }
    CHECK(doc["providers"]["local"]["etag"] == "\"v1\"");
    const auto day_old = std::chrono::duration_cast<std::chrono::seconds>(
                             (std::chrono::system_clock::now() - std::chrono::hours(24))
                                 .time_since_epoch())
                             .count();
    for (auto& [name, record] : doc["providers"].items()) record["fetched_at"] = day_old;
    {
        std::ofstream out(cache);
        out << doc.dump();
    }

    auto config = DiscoverConfig();
    configure(config);
    for (const auto& outcome : config.RefreshStaleDiscovery()) CHECK(outcome.ok);
    REQUIRE(seen.stored.size() == 4);
    CHECK(seen.stored[2].etag == "\"v1\"");  // the persisted validators went back
    CHECK(seen.metadata_calls == filled);    // nothing re-filled: nothing was parsed
    CHECK(WindowOf(config.ResolveCached(ModelRef{"local", "served"})) == 77777);
    // The revalidation restarted the age: a second start fetches nothing.
    (void)config.RefreshStaleDiscovery();
    CHECK(seen.stored.size() == 4);
    {
        std::ifstream in(cache);
        in >> doc;
    }
    CHECK(doc["providers"]["local"]["fetched_at"].get<std::int64_t>() > day_old);
    CHECK(doc["providers"]["local"]["models"].size() == 1);
}

TEST_CASE("ResolveCached never consults the metadata catalog",
          "[providers][metadata][regression]") {
    // Review: the cached path skipped discovery but still ran metadata
    // enrichment -- a first session start on a static model could wait on a
    // whole metadata catalog download, behind a listing fetch's gate.
    auto config = StaticConfig();
    CountingMetadataHook metadata;
    metadata.answers["m"] = llm::MetadataAnswer{32768, 4096, {"low", "high"}};
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });

    const auto parsed = config.ResolveCached(ModelRef{"p", "m"});
    REQUIRE(parsed != nullptr);
    CHECK_FALSE(parsed->context_window_tokens.has_value());  // its parsed self
    // A known effort word with no recorded ladder is taken on trust, not
    // kept; an unknown one is still refused.
    const auto high = config.ResolveCached(ModelRef{"p", "m@high"});
    REQUIRE(high != nullptr);
    CHECK(high->provisional);
    CHECK(config.ResolveCached(ModelRef{"p", "m@sideways"}) == nullptr);
    CHECK(metadata.calls == 0);

    // What a fetching resolve enriched is what the cached one reads.
    REQUIRE(WindowOf(config.Resolve(ModelRef{"p", "m"})) == 32768);
    CHECK(metadata.calls == 1);
    CHECK(WindowOf(config.ResolveCached(ModelRef{"p", "m"})) == 32768);
    CHECK(config.ResolveCached(ModelRef{"p", "m@max"}) == nullptr);  // the ladder validates
    const auto low = config.ResolveCached(ModelRef{"p", "m@low"});
    REQUIRE(low != nullptr);
    CHECK_FALSE(low->provisional);
    CHECK(metadata.calls == 1);
}

TEST_CASE("a failed refetch under a new hook keeps the good listing and retries after the backoff",
          "[providers][discover][regression]") {
    // Review: the resolve path published a failed refetch over a good
    // listing, evicting every model it had built.
    EndpointHook first;
    auto config = DiscoverConfig();
    config.SetDiscoveryHook(first.Hook());
    REQUIRE(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 65536);

    EndpointHook second;
    second.ok = false;
    config.SetDiscoveryHook(second.Hook());  // the listing is stale now
    config.SetDiscoveryRetryBackoff(std::chrono::hours(1));
    CHECK(config.Resolve(ModelRef{"local", "unlisted"}) == nullptr);  // the refetch, failed
    CHECK(second.Total() == 1);
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 65536);
    const auto refs = config.ModelRefs();
    CHECK(std::find(refs.begin(), refs.end(), "local/served") != refs.end());
    CHECK(config.discovery_status("local").ok);
    // Within the backoff, no fetch per resolve.
    CHECK(config.Resolve(ModelRef{"local", "unlisted"}) == nullptr);
    CHECK(second.Total() == 1);

    config.SetDiscoveryRetryBackoff(std::chrono::milliseconds(0));
    {
        std::lock_guard<std::mutex> lock(second.mtx);
        second.ok = true;
        second.window = 2000;
    }
    CHECK(config.Resolve(ModelRef{"local", "unlisted"}) == nullptr);  // the retry, good
    CHECK(second.Total() == 2);
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 2000);
}

TEST_CASE("a throwing efforts hook costs a listing its ladders, never the listing",
          "[providers][discover][regression]") {
    // Review: publishing called the efforts hook unguarded, so a throw
    // escaped Resolve (and failed an otherwise good refresh).
    EndpointHook hook;
    auto config = DiscoverConfig();
    config.SetDiscoveryHook(hook.Hook());
    config.SetEffortsHook([](const std::string&, const nlohmann::json&)
                              -> std::optional<std::vector<std::string>> {
        throw std::runtime_error("a malformed ladder");
    });
    const auto served = config.Resolve(ModelRef{"local", "served"});
    REQUIRE(served != nullptr);
    CHECK(config.VariantsOf(ModelRef{"local", "served"}).empty());
    for (const auto& outcome : config.RefreshDiscovery()) CHECK(outcome.ok);
    CHECK(config.Resolve(ModelRef{"local", "served"}) != nullptr);
}

TEST_CASE("a listing waiting on the metadata catalog is listed afresh, never revalidated",
          "[providers][discover][metadata][conditional][regression]") {
    // Review: its validators went back, a 304 kept it as it was -- unfilled
    // -- and it was refetched on every backoff forever.
    auto config = DiscoverConfig();
    config.SetDiscoveryRetryBackoff(std::chrono::milliseconds(0));
    std::mutex mtx;
    std::vector<llm::CatalogValidators> sent;  // local's requests
    std::atomic<bool> unavailable{true};
    config.SetDiscoveryHook(RevalidatingDiscoveryHook(
        [&](const std::string&, const llm::ProviderConfig& connection,
            const llm::CatalogValidators& stored) {
            DiscoveryOutcome outcome;
            outcome.catalog_present = true;
            outcome.ok = true;
            outcome.validators.etag = "\"v1\"";
            if (connection.base_url == "http://localhost:8000/v1") {
                std::lock_guard<std::mutex> lock(mtx);
                sent.push_back(stored);
            }
            if (stored.etag == "\"v1\"") {
                outcome.not_modified = true;
                return outcome;
            }
            outcome.models = {llm::DiscoveredModel{"served", std::nullopt,
                                                   nlohmann::json::object(), std::nullopt}};
            return outcome;
        }));
    config.SetMetadataHook([&unavailable](const llm::MetadataQuery&, llm::MetadataMatch) {
        if (unavailable.load()) return llm::MetadataResult{std::nullopt, true};
        return llm::MetadataResult{llm::MetadataAnswer{262144, std::nullopt, {}}, false};
    });

    (void)config.RefreshDiscovery();  // published unfilled: the catalog had no data
    CHECK_FALSE(WindowOf(config.Resolve(ModelRef{"local", "served"})).has_value());
    unavailable = false;
    (void)config.RefreshDiscovery();  // listed afresh, and filled
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 262144);
    (void)config.RefreshDiscovery();  // settled: revalidated now
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 262144);

    std::lock_guard<std::mutex> lock(mtx);
    REQUIRE(sent.size() >= 3);
    // Every request while the listing waited on the catalog was unconditional;
    // the last, for a filled listing, sent its validators.
    for (std::size_t i = 0; i + 1 < sent.size(); ++i) CHECK(sent[i].empty());
    CHECK(sent.back().etag == "\"v1\"");
}

TEST_CASE("a listing a catalog without data left a gap in is listed afresh, though partly filled",
          "[providers][discover][metadata][conditional]") {
    // One catalog answered the window, another had no data for the ladder:
    // the listing is published with the window, and fetched afresh later.
    auto config = DiscoverConfig();
    config.SetDiscoveryRetryBackoff(std::chrono::milliseconds(0));
    std::mutex mtx;
    std::vector<llm::CatalogValidators> sent;
    std::atomic<bool> unavailable{true};
    config.SetDiscoveryHook(RevalidatingDiscoveryHook(
        [&](const std::string&, const llm::ProviderConfig& connection,
            const llm::CatalogValidators& stored) {
            DiscoveryOutcome outcome;
            outcome.catalog_present = true;
            outcome.ok = true;
            outcome.validators.etag = "\"v1\"";
            if (connection.base_url == "http://localhost:8000/v1") {
                std::lock_guard<std::mutex> lock(mtx);
                sent.push_back(stored);
            }
            if (stored.etag == "\"v1\"") {
                outcome.not_modified = true;
                return outcome;
            }
            outcome.models = {llm::DiscoveredModel{"served", std::nullopt,
                                                   nlohmann::json::object(), std::nullopt}};
            return outcome;
        }));
    config.SetMetadataHook([&unavailable](const llm::MetadataQuery&, llm::MetadataMatch) {
        llm::MetadataAnswer answer;
        answer.context_window_tokens = 262144;
        if (!unavailable.load()) answer.thinking_toggle = true;
        return llm::MetadataResult{answer, unavailable.load()};
    });

    (void)config.RefreshDiscovery();
    CHECK(WindowOf(config.Resolve(ModelRef{"local", "served"})) == 262144);
    CHECK(config.VariantsOf(ModelRef{"local", "served"}).empty());
    unavailable = false;
    (void)config.RefreshDiscovery();  // listed afresh: the ladder arrives
    CHECK(config.VariantsOf(ModelRef{"local", "served"}) == std::vector<std::string>{"none"});
    (void)config.RefreshDiscovery();  // settled: revalidated now

    std::lock_guard<std::mutex> lock(mtx);
    REQUIRE(sent.size() >= 3);
    for (std::size_t i = 0; i + 1 < sent.size(); ++i) CHECK(sent[i].empty());
    CHECK(sent.back().etag == "\"v1\"");
}

TEST_CASE("the discovery cache stays owner-only over a file found wider",
          "[providers][discover][discovery_cache]") {
    testing::TempDir dir;
    const auto cache = dir.path() / "model-discovery.json";
    std::ofstream(cache) << "{}";
    std::filesystem::permissions(cache,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write |
                                     std::filesystem::perms::group_read |
                                     std::filesystem::perms::others_read,
                                 std::filesystem::perm_options::replace);
    EndpointHook hook;
    auto config = CachedConfig(hook, cache);
    for (const auto& outcome : config.RefreshDiscovery()) CHECK(outcome.ok);
    const auto perms = std::filesystem::status(cache).permissions();
    CHECK((perms & std::filesystem::perms::all) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
}

TEST_CASE("a stored fetch time past the clock's range or in the future reads as stale",
          "[providers][discover][discovery_cache]") {
    testing::TempDir dir;
    const auto cache = dir.path() / "model-discovery.json";
    EndpointHook earlier;
    { (void)CachedConfig(earlier, cache).RefreshDiscovery(); }
    const auto future = std::chrono::duration_cast<std::chrono::seconds>(
                            (std::chrono::system_clock::now() + std::chrono::hours(24 * 365))
                                .time_since_epoch())
                            .count();
    for (const std::int64_t fetched_at : {std::numeric_limits<std::int64_t>::max(), future}) {
        INFO(fetched_at);
        nlohmann::json doc;
        {
            std::ifstream in(cache);
            in >> doc;
        }
        for (auto& [name, record] : doc["providers"].items()) record["fetched_at"] = fetched_at;
        std::ofstream(cache) << doc.dump();

        EndpointHook hook;
        auto config = CachedConfig(hook, cache);
        // The listing serves, and an interactive start refreshes it.
        CHECK(WindowOf(config.ResolveCached(ModelRef{"local", "served"})) == 65536);
        (void)config.RefreshStaleDiscovery();
        CHECK(hook.Total() == 2);
    }
}

TEST_CASE("ResolveCached's trusted @effort is a miss when the backend refuses the word",
          "[providers][discover][variants][regression]") {
    // Review: the trust branches passed a known effort word straight to the
    // variant hook, whose refusal (anthropic has no 'minimal') threw out of
    // a lookup that promises a model or null.
    const auto refusing = [](const std::string&, const std::string& effort, std::optional<int>,
                             const nlohmann::json&, const llm::ProviderConfig&)
        -> std::optional<std::pair<nlohmann::json, bool>> {
        if (effort == "minimal") throw std::runtime_error("this backend has no 'minimal'");
        return std::make_pair(nlohmann::json{{"effort", effort}}, false);
    };
    EndpointHook hook;
    auto discovered = DiscoverConfig();
    discovered.SetDiscoveryHook(hook.Hook());
    discovered.SetVariantParamsHook(refusing);
    CHECK(discovered.ResolveCached(ModelRef{"local", "anything@minimal"}) == nullptr);
    const auto high = discovered.ResolveCached(ModelRef{"local", "anything@high"});
    REQUIRE(high != nullptr);
    CHECK(high->provisional);

    auto fixed = StaticConfig();  // a static model, no ladder recorded yet
    fixed.SetVariantParamsHook(refusing);
    CHECK(fixed.ResolveCached(ModelRef{"p", "m@minimal"}) == nullptr);
    CHECK(fixed.ResolveCached(ModelRef{"p", "m@high"}) != nullptr);
    CHECK(hook.Total() == 0);
}

TEST_CASE("ResolveCached's recorded ladder is a miss when the backend refuses its word",
          "[providers][metadata][variants][regression]") {
    // Review: only the trusted paths were guarded; a word a RECORDED ladder
    // holds went to the variant hook unguarded, and its refusal threw out of
    // ResolveCached. Resolve still reports it.
    auto config = StaticConfig();
    config.SetVariantParamsHook([](const std::string&, const std::string& effort,
                                   std::optional<int>, const nlohmann::json&,
                                   const llm::ProviderConfig&)
                                    -> std::optional<std::pair<nlohmann::json, bool>> {
        if (effort == "minimal") throw std::runtime_error("this backend has no 'minimal'");
        return std::make_pair(nlohmann::json{{"effort", effort}}, false);
    });
    CountingMetadataHook metadata;
    metadata.answers["m"] = llm::MetadataAnswer{32768, 4096, {"minimal", "high"}};
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);  // records the ladder
    CHECK(config.ResolveCached(ModelRef{"p", "m@minimal"}) == nullptr);
    const auto high = config.ResolveCached(ModelRef{"p", "m@high"});
    REQUIRE(high != nullptr);
    CHECK_FALSE(high->provisional);
    CHECK_THROWS(config.Resolve(ModelRef{"p", "m@minimal"}));
}

TEST_CASE("ResolveCached trusts no effort word of a discover entry's static model with no ladder "
          "source left",
          "[providers][discover][metadata][variants][regression]") {
    // Review: the no-trusted-ladder rule (metadata off, or the catalog's
    // remembered "unknown") applied only under plain entries. Under a
    // discover entry it applies once the cached listing has answered without
    // the model; before that, the listing may still give the ladder.
    EndpointHook hook;  // lists "served" and "static1"
    SECTION("metadata off") {
        auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
          "providers": {"mixed": {"backend": "openai", "url": "http://mixed:8000/v1",
                                  "discover": true, "metadata": false,
                                  "models": {"static1": {}, "other": {}}}}
        })"));
        config.SetDiscoveryHook(hook.Hook());
        config.SetEffortsHook(LadderHook());
        CHECK(config.ResolveCached(ModelRef{"mixed", "other@high"}) != nullptr);  // no listing yet
        (void)config.RefreshDiscovery();
        CHECK(config.ResolveCached(ModelRef{"mixed", "other@high"}) == nullptr);
    }
    SECTION("the catalog said it does not know the model") {
        auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
          "providers": {"mixed": {"backend": "openai", "url": "http://mixed:8000/v1",
                                  "discover": true, "models": {"static1": {}, "other": {}}}}
        })"));
        CountingMetadataHook metadata;  // knows nothing
        config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
            return metadata.AsHook(q, m);
        });
        config.SetDiscoveryHook(hook.Hook());
        config.SetEffortsHook(LadderHook());
        CHECK(config.ResolveCached(ModelRef{"mixed", "other@high"}) != nullptr);  // not asked yet
        REQUIRE(config.Resolve(ModelRef{"mixed", "other"}) != nullptr);  // lists, then asks
        CHECK(config.ResolveCached(ModelRef{"mixed", "other@high"}) == nullptr);
    }
}

TEST_CASE("Peek shows what is built and DeclaredModelRefs what the file declares, unfiltered",
          "[providers][discover]") {
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "p": {"backend": "openai", "url": "http://x/v1", "blacklist": ["hidden"],
              "models": {"shown": {"context_window_tokens": 1000,
                                   "variants": ["high"]},
                         "hidden": {"context_window_tokens": 2000}}},
        "d": {"backend": "openai", "url": "http://d/v1", "discover": true}
      }
    })"));
    // The picker's filter applies to a listing, never to what the file
    // declares: the startup check judges usability from this.
    CHECK(config.DeclaredModelRefs() ==
          std::vector<std::string>{"p/hidden", "p/shown", "p/shown@high"});
    const auto listed = config.ModelRefs();
    CHECK(std::find(listed.begin(), listed.end(), "p/hidden") == listed.end());

    // Peek: the built model, a variant's base before it is built, and
    // nothing for what no listing has built yet -- never a fetch.
    EndpointHook hook;
    config.SetDiscoveryHook(hook.Hook());
    CHECK(WindowOf(config.Peek(ModelRef{"p", "shown"})) == 1000);
    CHECK(WindowOf(config.Peek(ModelRef{"p", "hidden"})) == 2000);
    CHECK(config.Peek(ModelRef{"p", "shown@high"}) != nullptr);
    CHECK(config.Peek(ModelRef{"d", "served"}) == nullptr);
    CHECK(config.Peek(ModelRef{"d", "served@high"}) == nullptr);
    CHECK(hook.Total() == 0);
    (void)config.RefreshDiscovery();
    CHECK(WindowOf(config.Peek(ModelRef{"d", "served"})) == 65536);
    CHECK(WindowOf(config.Peek(ModelRef{"d", "served@high"})) == 65536);  // its base
}

TEST_CASE("a refresh asks the metadata catalog again for its provider's static models",
          "[providers][discover][metadata]") {
    // The recorded answer -- and a remembered miss -- go with the refresh,
    // so the catalog's current answer is what the next resolve records.
    EndpointHook hook;
    hook.ids = {"served"};  // neither static model is listed
    auto config = DiscoverConfig();
    config.SetDiscoveryHook(hook.Hook());
    config.SetEffortsHook(LadderHook());
    CountingMetadataHook metadata;
    metadata.answers["static1"] = llm::MetadataAnswer{1000, 100, {"low"}};
    config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return metadata.AsHook(q, m);
    });

    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1"})) == 1000);
    const auto windowed = config.Resolve(ModelRef{"mixed", "windowed"});  // a final miss
    REQUIRE(windowed != nullptr);
    CHECK_FALSE(windowed->max_tokens.has_value());
    const int asked = metadata.calls;
    (void)config.Resolve(ModelRef{"mixed", "static1"});
    (void)config.Resolve(ModelRef{"mixed", "windowed"});
    CHECK(metadata.calls == asked);  // both remembered

    metadata.answers["static1"] = llm::MetadataAnswer{2000, 200, {"high"}};
    metadata.answers["windowed"] = llm::MetadataAnswer{std::nullopt, 300, {}};
    for (const auto& outcome : config.RefreshDiscovery()) CHECK(outcome.ok);
    CHECK(WindowOf(config.Resolve(ModelRef{"mixed", "static1"})) == 2000);
    CHECK(config.Resolve(ModelRef{"mixed", "static1@high"}) != nullptr);
    CHECK(config.Resolve(ModelRef{"mixed", "static1@low"}) == nullptr);
    const auto capped = config.Resolve(ModelRef{"mixed", "windowed"});
    REQUIRE(capped != nullptr);
    CHECK(capped->max_tokens == 300);
}

TEST_CASE("the discovery cache file: bounded, validated, and what it keeps",
          "[providers][discover][discovery_cache]") {
    testing::TempDir dir;
    const auto path = dir.path() / "model-discovery.json";
    const auto read_text = [&path] {
        std::ifstream in(path);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    const auto record_of = [](std::vector<llm::DiscoveredModel> models) {
        DiscoveryCacheFile::Record record;
        record.fingerprint = "fp";
        record.fetched_at = std::chrono::system_clock::now();
        record.outcome.ok = true;
        record.outcome.catalog_present = true;
        record.outcome.models = std::move(models);
        return record;
    };

    SECTION("a write past the reader's bound is skipped; the file on disk stands") {
        {
            DiscoveryCacheFile cache(path);
            cache.Store("p", record_of({llm::DiscoveredModel{"small", 1000, {}, std::nullopt}}));
        }
        const std::string before = read_text();
        REQUIRE(before.find("small") != std::string::npos);
        llm::DiscoveredModel huge{"huge", 1000,
                                  nlohmann::json{{"blob", std::string(kMaxDiscoveryCacheBytes, 'x')}},
                                  std::nullopt};
        {
            minimal::testing::LogCapture capture;
            DiscoveryCacheFile cache(path);
            cache.Store("q", record_of({std::move(huge)}));
            CHECK(capture.Count("past the") == 1);
            CHECK_FALSE(cache.Find("q", "fp").has_value());
            // Review: the oversized record stayed in memory, so every later
            // write -- any provider's -- was past the bound as well.
            cache.Store("r", record_of({llm::DiscoveredModel{"later", 1000, {}, std::nullopt}}));
            CHECK(capture.Count("past the") == 1);
        }
        CHECK(read_text().find("later") != std::string::npos);
        DiscoveryCacheFile reread(path);
        CHECK(reread.Find("p", "fp").has_value());
        CHECK(reread.Find("r", "fp").has_value());
    }

    SECTION("a revalidation the file cannot take keeps the record as the file holds it") {
        // Review: the age and validators moved in memory while the write was
        // refused, so memory ran ahead of the file it stands for.
        const auto blob_of = [](std::size_t size) {
            return llm::DiscoveredModel{"m", 1000, nlohmann::json{{"blob", std::string(size, 'x')}},
                                        std::nullopt};
        };
        // Grown to a few bytes under the bound: a longer ETag tips it over.
        const auto stored_at = std::chrono::system_clock::now() - std::chrono::hours(1);
        const auto sized = [&](std::size_t blob) {
            auto record = record_of({blob_of(blob)});
            record.fetched_at = stored_at;
            record.outcome.validators.etag = "\"v1\"";
            return record;
        };
        const std::size_t probe = kMaxDiscoveryCacheBytes - 4096;
        DiscoveryCacheFile cache(path);
        cache.Store("p", sized(probe));
        const std::size_t slack = kMaxDiscoveryCacheBytes - read_text().size();
        cache.Store("p", sized(probe + slack - 8));
        REQUIRE(read_text().size() == kMaxDiscoveryCacheBytes - 8);

        minimal::testing::LogCapture capture;
        // Not concatenated: GCC 13 at -O2 reads a concatenated temporary's
        // buffer copy as out of bounds (-Warray-bounds).
        std::string longer_etag(66, 'e');
        longer_etag.front() = '"';
        longer_etag.back() = '"';
        cache.Revalidated("p", "fp", std::chrono::system_clock::now(),
                          llm::CatalogValidators{longer_etag, ""});
        CHECK(capture.Count("past the") == 1);
        const auto kept = cache.Find("p", "fp");
        REQUIRE(kept.has_value());
        CHECK(kept->outcome.validators.etag == "\"v1\"");
        CHECK(kept->fetched_at == stored_at);
    }

    SECTION("a stored window or cap no listing could report reads as absent") {
        std::ofstream(path) << R"({"version": 1, "providers": {"p": {
            "fingerprint": "fp", "fetched_at": 0,
            "models": [{"id": "zero", "context_window_tokens": 0, "max_tokens": -5},
                       {"id": "big", "context_window_tokens": 4096,
                        "max_tokens": 99999999999},
                       {"id": "ok", "context_window_tokens": 8192, "max_tokens": 512}]}}})";
        DiscoveryCacheFile cache(path);
        const auto record = cache.Find("p", "fp");
        REQUIRE(record.has_value());
        REQUIRE(record->outcome.models.size() == 3);
        CHECK_FALSE(record->outcome.models[0].context_window_tokens.has_value());
        CHECK_FALSE(record->outcome.models[0].max_tokens.has_value());
        CHECK(record->outcome.models[1].context_window_tokens == 4096);
        CHECK_FALSE(record->outcome.models[1].max_tokens.has_value());
        CHECK(record->outcome.models[2].context_window_tokens == 8192);
        CHECK(record->outcome.models[2].max_tokens == 512);
    }

    SECTION("a validator with a control character is dropped; a remote's bad UTF-8 is replaced") {
        std::ofstream(path) << "{\"version\": 1, \"providers\": {\"p\": {\"fingerprint\": \"fp\","
                               " \"fetched_at\": 0, \"models\": [], \"etag\": \"\\\"v1\\u0001\\\"\","
                               " \"last_modified\": \"Sun, 27 Dec 2026 10:00:00 GMT\"}}}";
        {
            DiscoveryCacheFile cache(path);
            const auto record = cache.Find("p", "fp");
            REQUIRE(record.has_value());
            CHECK(record->outcome.validators.etag.empty());
            CHECK(record->outcome.validators.last_modified == "Sun, 27 Dec 2026 10:00:00 GMT");
            // A listing whose id is not UTF-8 is still written, readable.
            cache.Store("p", record_of({llm::DiscoveredModel{"bad\xff" "id", 1000, {},
                                                             std::nullopt}}));
        }
        DiscoveryCacheFile reread(path);
        const auto record = reread.Find("p", "fp");
        REQUIRE(record.has_value());
        REQUIRE(record->outcome.models.size() == 1);
        CHECK(record->outcome.models[0].id == "bad\xEF\xBF\xBDid");  // U+FFFD
    }

    SECTION("a record of an edited endpoint, or a removed provider, is dropped at the next write") {
        {
            DiscoveryCacheFile cache(path);
            cache.Store("p", record_of({llm::DiscoveredModel{"m", 1000, {}, std::nullopt}}));
            cache.Store("gone", record_of({llm::DiscoveredModel{"m", 1000, {}, std::nullopt}}));
        }
        DiscoveryCacheFile cache(path);
        cache.Retain({{"p", "edited"}, {"other", "fp"}});
        CHECK_FALSE(cache.Find("p", "fp").has_value());
        auto other = record_of({llm::DiscoveredModel{"n", 1000, {}, std::nullopt}});
        cache.Store("other", other);
        const std::string text = read_text();
        CHECK(text.find("\"gone\"") == std::string::npos);
        CHECK(text.find("\"p\"") == std::string::npos);
        CHECK(text.find("\"other\"") != std::string::npos);
    }
}

// --- Fluid model metadata: the changed hook, the static warm-up, re-asking ---

TEST_CASE("the changed hook fires for a published listing, never for a revalidation or a cached "
          "resolve",
          "[providers][discover][fluid_metadata]") {
    int changed = 0;
    std::atomic<int> revalidated{0};  // two endpoints, fetched in parallel
    std::string etag;
    auto config = DiscoverConfig();
    config.SetDiscoveryHook(RevalidatingDiscoveryHook(
        [&etag, &revalidated](const std::string&, const llm::ProviderConfig&,
                              const llm::CatalogValidators& stored) {
            DiscoveryOutcome outcome;
            outcome.catalog_present = true;
            outcome.ok = true;
            outcome.validators.etag = etag;
            if (!etag.empty() && stored.etag == etag) {
                ++revalidated;
                outcome.not_modified = true;
                return outcome;
            }
            outcome.models = {llm::DiscoveredModel{"served", 8192, nlohmann::json::object(),
                                                   std::nullopt}};
            return outcome;
        }));
    // Called with no config lock held: the hook may read the config (a
    // lock held here would deadlock the test).
    config.SetChangedHook([&changed, &config] {
        (void)config.Peek(ModelRef{"local", "served"});
        (void)config.ModelRefs();
        ++changed;
    });

    // A cached resolve of a model nothing cached speaks for builds nothing
    // it keeps: no signal.
    (void)config.ResolveCached(ModelRef{"local", "served"});
    CHECK(changed == 0);

    etag = "\"v1\"";
    (void)config.RefreshDiscovery();
    // Once per call, however many entries it published: both did.
    REQUIRE(config.Peek(ModelRef{"local", "served"}) != nullptr);
    REQUIRE(config.Peek(ModelRef{"mixed", "served"}) != nullptr);
    CHECK(changed == 1);

    // Every listing answered "not modified": nothing changed, nothing said.
    (void)config.RefreshDiscovery();
    CHECK(revalidated == 2);
    CHECK(changed == 1);

    // A lazy fetch inside a resolve says so too.
    auto fresh = DiscoverConfig();
    int fresh_changed = 0;
    fresh.SetDiscoveryHook([](const std::string&, const llm::ProviderConfig&) {
        DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        outcome.ok = true;
        outcome.models = {llm::DiscoveredModel{"served", 8192, nlohmann::json::object(),
                                               std::nullopt}};
        return outcome;
    });
    fresh.SetChangedHook([&fresh_changed] { ++fresh_changed; });
    // The resolve's lazy fetch is a listing refresh inside it: one signal
    // for the whole call, not one for each.
    REQUIRE(fresh.Resolve(ModelRef{"local", "served"}) != nullptr);
    CHECK(fresh_changed == 1);
    REQUIRE(fresh.Resolve(ModelRef{"local", "served"}) != nullptr);  // cached now
    CHECK(fresh_changed == 1);
}

TEST_CASE("a cached resolve that keeps what it built says the catalog changed",
          "[providers][discover][fluid_metadata]") {
    // A static model under a discover entry is enriched from the stored
    // listing the first time something resolves it, and the copy is kept:
    // the listing's row for it now carries the window.
    auto config = DiscoverConfig();
    config.SetDiscoveryHook([](const std::string&, const llm::ProviderConfig&) {
        DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        outcome.ok = true;
        outcome.models = {llm::DiscoveredModel{"static1", 8192, nlohmann::json::object(),
                                               std::nullopt}};
        return outcome;
    });
    (void)config.RefreshDiscovery();
    int changed = 0;
    config.SetChangedHook([&changed] { ++changed; });
    const auto twin = config.ResolveCached(ModelRef{"mixed", "static1"});
    REQUIRE(twin != nullptr);
    CHECK(twin->context_window_tokens == 8192);
    CHECK(changed == 1);
    REQUIRE(config.ResolveCached(ModelRef{"mixed", "static1"}) != nullptr);  // kept: a lookup
    CHECK(changed == 1);
}

TEST_CASE("EnrichStaticModels fills a static model's window for ResolveCached and the listing",
          "[providers][metadata][fluid_metadata]") {
    auto config = StaticConfig();
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });
    int changed = 0;
    config.SetChangedHook([&changed] { ++changed; });

    // A session's start never asks the catalog.
    CHECK_FALSE(config.ResolveCached(ModelRef{"p", "m"})->context_window_tokens.has_value());
    CHECK(hook.calls == 0);

    config.EnrichStaticModels();
    CHECK(hook.calls == 1);
    CHECK(changed == 1);
    CHECK(config.ResolveCached(ModelRef{"p", "m"})->context_window_tokens == 200000);
    CHECK(config.ResolveCached(ModelRef{"p", "m"})->max_tokens == 65536);
    CHECK(config.Peek(ModelRef{"p", "m"})->context_window_tokens == 200000);

    // Answered: not asked again, and nothing changed.
    config.EnrichStaticModels();
    CHECK(hook.calls == 1);
    CHECK(changed == 1);
}

TEST_CASE("EnrichStaticModels answers every static model, and says so once",
          "[providers][metadata][fluid_metadata]") {
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {"p": {"backend": "openai", "url": "http://x/v1",
                          "models": {"a": {}, "b": {}, "c": {}}}}
    })"));
    CountingMetadataHook hook;
    hook.answers["a"] = llm::MetadataAnswer{1000, std::nullopt, {}};
    hook.answers["b"] = llm::MetadataAnswer{2000, std::nullopt, {}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });
    int changed = 0;
    config.SetChangedHook([&changed] { ++changed; });
    config.EnrichStaticModels();
    CHECK(hook.calls == 3);  // c is asked too: its miss is an answer
    CHECK(changed == 1);
    CHECK(config.Peek(ModelRef{"p", "a"})->context_window_tokens == 1000);
    CHECK(config.Peek(ModelRef{"p", "b"})->context_window_tokens == 2000);
}

TEST_CASE("EnrichStaticModels leaves discover entries and declined entries alone",
          "[providers][metadata][fluid_metadata]") {
    auto config = ParseProvidersConfig(nlohmann::json::parse(R"({
      "providers": {
        "off": {"backend": "openai", "url": "http://x/v1", "metadata": false,
                "models": {"m": {}}},
        "listed": {"backend": "openai", "url": "http://y/v1", "discover": true,
                   "models": {"twin": {}}}
      }
    })"));
    CountingMetadataHook hook;
    int listings = 0;
    config.SetDiscoveryHook([&listings](const std::string&, const llm::ProviderConfig&) {
        ++listings;
        return DiscoveryOutcome{};
    });
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });
    config.EnrichStaticModels();
    CHECK(hook.calls == 0);
    CHECK(listings == 0);  // never a listing fetch either
}

TEST_CASE("ReconsultMetadata takes a changed answer and evicts the siblings built from the old",
          "[providers][metadata][fluid_metadata]") {
    auto config = StaticConfig();
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {"low", "high"}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });
    int changed = 0;
    config.SetChangedHook([&changed] { ++changed; });
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    const auto high = config.Resolve(ModelRef{"p", "m@high"});
    REQUIRE(high != nullptr);
    CHECK(high->context_window_tokens == 200000);
    // The base enriched, the sibling built and kept: each a listing change.
    CHECK(changed == 2);

    // The same answer: nothing is replaced, nothing said, the sibling kept.
    config.ReconsultMetadata();
    CHECK(hook.calls == 2);
    CHECK(changed == 2);
    CHECK(config.ResolveCached(ModelRef{"p", "m@high"}) == high);

    // The catalog's data was replaced (a refresh landed): a larger window.
    hook.answers["m"] = llm::MetadataAnswer{400000, 65536, {"low", "high"}};
    config.ReconsultMetadata();
    CHECK(changed == 3);  // once for the call
    CHECK(config.ResolveCached(ModelRef{"p", "m"})->context_window_tokens == 400000);
    // The sibling is rebuilt from the new base, not served from the old.
    const auto rebuilt = config.ResolveCached(ModelRef{"p", "m@high"});
    REQUIRE(rebuilt != nullptr);
    CHECK(rebuilt->context_window_tokens == 400000);

    // Only the output cap changes: that is a new answer too.
    hook.answers["m"] = llm::MetadataAnswer{400000, 8192, {"low", "high"}};
    int before = changed;
    config.ReconsultMetadata();
    CHECK(changed == before + 1);
    CHECK(config.ResolveCached(ModelRef{"p", "m"})->max_tokens == 8192);
    CHECK(config.ResolveCached(ModelRef{"p", "m@high"})->max_tokens == 8192);

    // Only the ladder changes: the old rung is gone, the new one served.
    hook.answers["m"] = llm::MetadataAnswer{400000, 8192, {"low", "max"}};
    before = changed;
    config.ReconsultMetadata();
    CHECK(changed == before + 1);
    CHECK(config.ResolveCached(ModelRef{"p", "m@max"}) != nullptr);
    const auto variants = config.VariantsOf(ModelRef{"p", "m"});
    CHECK(std::find(variants.begin(), variants.end(), "high") == variants.end());
    CHECK(std::find(variants.begin(), variants.end(), "max") != variants.end());
}

TEST_CASE("ReconsultMetadata keeps answers through an outage and withdraws a model gone",
          "[providers][metadata][fluid_metadata]") {
    auto config = StaticConfig();
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });
    REQUIRE(config.Resolve(ModelRef{"p", "m"})->context_window_tokens == 200000);
    int changed = 0;
    config.SetChangedHook([&changed] { ++changed; });

    // No data (a failed download): asked, and what stands, stands.
    hook.unavailable = true;
    const int before_outage = hook.calls;
    config.ReconsultMetadata();
    CHECK(hook.calls == before_outage + 1);
    CHECK(config.ResolveCached(ModelRef{"p", "m"})->context_window_tokens == 200000);
    CHECK(changed == 0);

    // The catalog no longer knows the model: what it filled goes, and the
    // miss is remembered (no re-ask on the next resolve).
    hook.unavailable = false;
    hook.answers.clear();
    config.ReconsultMetadata();
    CHECK(changed == 1);
    CHECK_FALSE(config.ResolveCached(ModelRef{"p", "m"})->context_window_tokens.has_value());
    const int asked = hook.calls;
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    CHECK(hook.calls == asked);

    // A model the catalog never answered is not asked: that could download.
    auto cold = StaticConfig();
    CountingMetadataHook cold_hook;
    cold.SetMetadataHook([&cold_hook](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return cold_hook.AsHook(q, m);
    });
    cold.ReconsultMetadata();
    CHECK(cold_hook.calls == 0);
}

TEST_CASE("ReconsultMetadata fills a listing the catalog had no data for without listing it again",
          "[providers][metadata][fluid_metadata][discover][discovery_cache]") {
    // A discover entry's fill used to wait for its listing's next refresh,
    // though the catalog watch runs this pass once a catalog's download
    // lands. The listing's gaps are filled from the catalog now, and
    // persisted.
    testing::TempDir dir;
    const auto cache = dir.path() / "model-discovery.json";
    const auto use = [](ProvidersConfig& config, CountingMetadataHook& metadata) {
        config.SetMetadataHook([&metadata](const llm::MetadataQuery& q, llm::MetadataMatch m) {
            return metadata.AsHook(q, m);
        });
    };
    const auto cap_of = [](const std::shared_ptr<const ResolvedModel>& model) {
        return model ? model->max_tokens : std::nullopt;
    };
    // "mixed" lists its models with a window and no cap: the cap is the
    // catalog's to fill.
    EndpointHook hook;
    CountingMetadataHook metadata;
    metadata.answers["served"] = llm::MetadataAnswer{std::nullopt, 2048, {}};
    metadata.unavailable = true;
    auto config = CachedConfig(hook, cache);
    use(config, metadata);
    for (const auto& outcome : config.RefreshDiscovery()) CHECK(outcome.ok);
    REQUIRE(hook.Total() == 2);
    CHECK_FALSE(cap_of(config.ResolveCached(ModelRef{"mixed", "served"})).has_value());
    int changed = 0;
    config.SetChangedHook([&changed] { ++changed; });

    // Still no data: asked, and nothing is published.
    const int unanswered = metadata.calls;
    config.ReconsultMetadata();
    CHECK(metadata.calls > unanswered);
    CHECK(changed == 0);

    // A process that read the waiting listing from the cache asks nothing
    // for it -- a headless run's pass must not start a download; its own
    // fetch fills it.
    {
        EndpointHook reader_hook;
        CountingMetadataHook reader_metadata;
        auto reader = CachedConfig(reader_hook, cache);
        use(reader, reader_metadata);
        reader.ReconsultMetadata();
        CHECK(reader_metadata.calls == 0);
        CHECK(reader_hook.Total() == 0);
    }

    // The data landed: filled from the catalog, the listing not fetched.
    metadata.unavailable = false;
    config.ReconsultMetadata();
    CHECK(changed == 1);
    CHECK(cap_of(config.ResolveCached(ModelRef{"mixed", "served"})) == 2048);
    CHECK(hook.Total() == 2);

    // Settled: the next pass asks nothing for it.
    const int settled = metadata.calls;
    config.ReconsultMetadata();
    CHECK(metadata.calls == settled);
    CHECK(changed == 1);

    // Persisted: the next process serves the fill as read.
    EndpointHook later_hook;
    CountingMetadataHook later_metadata;
    auto later = CachedConfig(later_hook, cache);
    use(later, later_metadata);
    CHECK(cap_of(later.ResolveCached(ModelRef{"mixed", "served"})) == 2048);
    CHECK(later_hook.Total() == 0);
    CHECK(later_metadata.calls == 0);
}

TEST_CASE("a refill keeps the ladder of a model the catalog cannot answer this time",
          "[providers][metadata][fluid_metadata][discover]") {
    // Review: the refill republished from the listing's models alone, so a
    // model whose ladder the catalog had filled lost it when another
    // model's fill republished the listing while the catalog could not
    // answer for it.
    auto config = DiscoverConfig();
    CountingHook listing;
    listing.models = {{"a", 8192, nlohmann::json::object(), std::nullopt},
                      {"b", std::nullopt, nlohmann::json::object(), std::nullopt}};
    config.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
        return listing.AsHook(kind, c);
    });
    std::map<std::string, llm::MetadataAnswer> answers = {
        {"a", llm::MetadataAnswer{std::nullopt, std::nullopt, {"low", "high"}}}};
    std::set<std::string> unavailable = {"b"};
    config.SetMetadataHook([&](const llm::MetadataQuery& query, llm::MetadataMatch) {
        if (unavailable.count(query.model_id) != 0) return llm::MetadataResult{std::nullopt, true};
        const auto it = answers.find(query.model_id);
        if (it == answers.end()) return llm::MetadataResult{};
        return llm::MetadataResult{it->second, false};
    });
    (void)config.RefreshDiscovery();
    REQUIRE(config.VariantsOf(ModelRef{"local", "a"}) == std::vector<std::string>{"low", "high"});
    CHECK_FALSE(WindowOf(config.ResolveCached(ModelRef{"local", "b"})).has_value());

    // Now "b" is answered and "a" is not: b is filled, a keeps its rungs.
    answers["b"] = llm::MetadataAnswer{32768, std::nullopt, {}};
    unavailable = {"a"};
    const int listed = listing.calls;
    config.ReconsultMetadata();
    CHECK(WindowOf(config.ResolveCached(ModelRef{"local", "b"})) == 32768);
    CHECK(config.VariantsOf(ModelRef{"local", "a"}) == std::vector<std::string>{"low", "high"});
    CHECK(listing.calls == listed);
}

TEST_CASE("ModelRefs lists the ladder the metadata catalog answered for a static model",
          "[providers][metadata][variants]") {
    // Review: the variant union listed only what a discovery listing names,
    // so a plain entry's metadata ladder resolved but never reached the picker.
    auto config = StaticConfig();
    CountingMetadataHook hook;
    hook.answers["m"] = llm::MetadataAnswer{200000, 65536, {"low", "high"}};
    config.SetMetadataHook(
        [&hook](const llm::MetadataQuery& q, llm::MetadataMatch m) { return hook.AsHook(q, m); });
    REQUIRE(config.Resolve(ModelRef{"p", "m"}) != nullptr);
    REQUIRE(config.VariantsOf(ModelRef{"p", "m"}) == std::vector<std::string>{"low", "high"});

    const auto refs = config.ModelRefs();
    CHECK(std::count(refs.begin(), refs.end(), "p/m") == 1);
    CHECK(std::count(refs.begin(), refs.end(), "p/m@low") == 1);
    CHECK(std::count(refs.begin(), refs.end(), "p/m@high") == 1);
}

TEST_CASE("a refill publishes a changed ladder while another model still waits",
          "[providers][metadata][fluid_metadata][discover]") {
    // Review: a model that already had a ladder was never "filled anew", so
    // with another model still unanswered the refill kept serving the old one.
    auto config = DiscoverConfig();
    CountingHook listing;
    listing.models = {{"a", 8192, nlohmann::json::object(), std::nullopt},
                      {"b", std::nullopt, nlohmann::json::object(), std::nullopt}};
    config.SetDiscoveryHook([&listing](const std::string& kind, const llm::ProviderConfig& c) {
        return listing.AsHook(kind, c);
    });
    std::map<std::string, llm::MetadataAnswer> answers = {
        {"a", llm::MetadataAnswer{std::nullopt, std::nullopt, {"low", "high"}}}};
    config.SetMetadataHook([&](const llm::MetadataQuery& query, llm::MetadataMatch) {
        if (query.model_id == "b") return llm::MetadataResult{std::nullopt, true};
        const auto it = answers.find(query.model_id);
        if (it == answers.end()) return llm::MetadataResult{};
        return llm::MetadataResult{it->second, false};
    });
    (void)config.RefreshDiscovery();
    REQUIRE(config.VariantsOf(ModelRef{"local", "a"}) == std::vector<std::string>{"low", "high"});

    // The same ladder again: nothing to publish.
    int changed = 0;
    config.SetChangedHook([&changed] { ++changed; });
    config.ReconsultMetadata();
    CHECK(changed == 0);

    answers["a"] = llm::MetadataAnswer{std::nullopt, std::nullopt, {"low", "max"}};
    const int listed = listing.calls;
    config.ReconsultMetadata();
    CHECK(config.VariantsOf(ModelRef{"local", "a"}) == std::vector<std::string>{"low", "max"});
    CHECK(changed == 1);
    CHECK(listing.calls == listed);
}

TEST_CASE("a change made inside another catalog's call is reported by its own catalog",
          "[providers][metadata][fluid_metadata]") {
    // Two catalogs live in one process at startup: a call on one nested in
    // a call on the other is still outermost for its own.
    auto outer = StaticConfig();
    auto inner = StaticConfig();
    CountingMetadataHook outer_answers, inner_answers;
    outer_answers.answers["m"] = llm::MetadataAnswer{1000, std::nullopt, {}};
    inner_answers.answers["m"] = llm::MetadataAnswer{2000, std::nullopt, {}};
    outer.SetMetadataHook([&](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        // A lookup that resolves through the other catalog.
        (void)inner.Resolve(ModelRef{"p", "m"});
        return outer_answers.AsHook(q, m);
    });
    inner.SetMetadataHook([&](const llm::MetadataQuery& q, llm::MetadataMatch m) {
        return inner_answers.AsHook(q, m);
    });
    int outer_changed = 0, inner_changed = 0;
    outer.SetChangedHook([&] { ++outer_changed; });
    inner.SetChangedHook([&] { ++inner_changed; });
    REQUIRE(outer.Resolve(ModelRef{"p", "m"})->context_window_tokens == 1000);
    CHECK(inner.Peek(ModelRef{"p", "m"})->context_window_tokens == 2000);
    CHECK(outer_changed == 1);
    CHECK(inner_changed == 1);
}

TEST_CASE("a catalog runtime moved into itself keeps its state", "[providers_config]") {
    // Both locks would land on one non-recursive mutex; only ProvidersConfig's
    // move-assign guarded it, not the runtime's own MoveFrom.
    CatalogRuntime runtime;
    runtime.generation_ = 7;
    runtime.MoveFrom(std::move(runtime));  // NOLINT(bugprone-use-after-move)
    CHECK(runtime.generation_ == 7);
}
