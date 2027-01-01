#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <memory>
#include <string>

#include <unistd.h>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/preset_policy.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "minimal/tools/permission_model.hpp"
#include "tools-bash/permission.hpp"
#include "tools-fs/permission.hpp"
#include "ladder_efforts_hook.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace minimal::agent;
using minimal::tools::PermissionMode;

namespace {

// A state binder that keeps its options as its state (none: none), as a
// test plugin's would.
PresetStateBinder OptionsBinder() {
    return [](const PresetStateContext& ctx) -> config::PresetState {
        return ctx.options != nullptr ? std::make_shared<const nlohmann::json>(*ctx.options)
                                      : nullptr;
    };
}

// The json a test binder bound for `plugin`, or null.
nlohmann::json BoundOptions(const config::PresetStates& states, std::string_view plugin) {
    const void* state = config::PresetStateOf(states, plugin);
    return state != nullptr ? *static_cast<const nlohmann::json*>(state) : nlohmann::json();
}

// Unique per process: catch_discover_tests runs every TEST_CASE as its own
// ctest entry, so a fixed path would be wiped out from under a concurrent run
// of this very file (ctest -j).
struct TempConfigDir {
    testing::TempDir tempdir;
    std::filesystem::path dir = tempdir.path();

    TempConfigDir() {
        std::filesystem::create_directories(dir / "agents");
        std::filesystem::create_directories(dir / "prompts");
    }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    void WriteJson(const std::string& relative, const nlohmann::json& doc) const { Write(relative, doc.dump()); }

    // One provider, one model, addressed as "openai-main/gpt-4o-mini".
    static nlohmann::json DefaultProviders() {
        return {{"providers",
                 {{"openai-main",
                   {{"backend", "openai"},
                    {"url", "https://api.openai.com/v1"},
                    {"parameters", {{"temperature", 0.5}}},
                    // Two, so a preset choosing between them is expressible --
                    // the thing the flat schema could not do.
                    {"models",
                     {{"gpt-4o-mini", nlohmann::json::object()},
                      {"gpt-4.1", {{"max_tokens", 8192}}},
                      {"small", {{"context_window_tokens", 32768}}}}}}}}}};
    }

    // A minimal, valid tree every test can start from and then perturb.
    void WriteDefaults() const {
        WriteJson("providers.json", DefaultProviders());
        // A primary session runs default_model; a preset's own `model:`
        // applies only when it is spawned as a subagent.
        WriteJson("settings.json", {{"default_model", "openai-main/gpt-4o-mini"}});
        Write("agents/build.md",
              "---\n"
              "name: build\n"
              "model: openai-main/gpt-4o-mini\n"
              "---\n"
              "You are a build agent.\n");
    }
};

}  // namespace

TEST_CASE("AgentPresetRegistry: happy path resolves provider fields and system prompt", "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const AgentPreset& preset = registry.Resolve("build");
    CHECK(preset.name == "build");
    CHECK(preset.provider.base_url == "https://api.openai.com/v1");
    CHECK(preset.provider.model_name == "gpt-4o-mini");
    CHECK_FALSE(preset.provider.api_key.configured());
    CHECK(preset.parameters == nlohmann::json{{"temperature", 0.5}});
    CHECK_FALSE(preset.context_window_tokens.has_value());
    CHECK(preset.system_prompt == "You are a build agent.\n");
}

TEST_CASE("AgentPresetRegistry: the model's context_window_tokens reaches the resolved preset",
          "[agent_preset_registry]") {
    // Load-bearing for the window-relative compaction triggers: they resolve
    // against the preset's window, so a value dropped here would silently
    // disable percent/buffer triggers on every session. PER MODEL, not per
    // provider entry -- two models on one endpoint have different windows, which
    // is the case the flat schema could not express at all.
    TempConfigDir config;
    config.WriteDefaults();
    config.WriteJson("settings.json", {{"default_model", "openai-main/small"}});
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const AgentPreset& preset = registry.Resolve("build");
    REQUIRE(preset.context_window_tokens.has_value());
    CHECK(*preset.context_window_tokens == 32768);
}

TEST_CASE("AgentPresetRegistry: a preset's model applies when it is spawned as a subagent",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "model: openai-main/gpt-4.1\n"
                  "---\n"
                  "body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    // As a primary session: the user's choice, else default_model -- switching
    // agents never switches models.
    CHECK(registry.Resolve("build").provider.model_name == "gpt-4o-mini");

    // As a subagent (the child path): the preset's own.
    const auto preset = registry.Resolve("build", {}, /*for_child=*/true);
    CHECK(preset.provider.model_name == "gpt-4.1");
    // Same connection, that model's own cap.
    CHECK(preset.provider.base_url == "https://api.openai.com/v1");
    REQUIRE(preset.max_tokens.has_value());
    CHECK(*preset.max_tokens == 8192);
}

TEST_CASE("AgentPresetRegistry: a preset with no model takes settings.default_model",
          "[agent_preset_registry]") {
    // `provider: default` used to spell this. A preset now simply omits `model`,
    // which is one fewer magic literal and reads as what it means.
    TempConfigDir config;
    config.WriteDefaults();
    config.WriteJson("settings.json", {{"default_model", "openai-main/gpt-4o-mini"}});
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "---\n"
                  "body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.Resolve("build").provider.base_url == "https://api.openai.com/v1");
}

TEST_CASE("AgentPresetRegistry: model_declared records whether the preset named its model",
          "[agent_preset_registry]") {
    // Load-bearing for the spawn path's "inherit the parent's model" default:
    // a declared `model:` must survive it, a settings default must not be
    // mistaken for one.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "---\n"
                  "body\n");
    config.WriteJson("settings.json", {{"default_model", "openai-main/gpt-4o-mini"}});
    config.Write("agents/other.md",
                  "---\n"
                  "name: Other Agent\n"
                  "model: openai-main/gpt-4.1\n"
                  "---\n"
                  "other body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    // Resolved from settings.default_model: not a declaration.
    const auto fallback = registry.Resolve("build");
    CHECK(fallback.provider.model_name == "gpt-4o-mini");
    CHECK_FALSE(fallback.model_declared);

    // Resolved from the preset's own `model:` -- only on the child path.
    const auto declared = registry.Resolve("other", {}, /*for_child=*/true);
    CHECK(declared.provider.model_name == "gpt-4.1");
    CHECK(declared.model_declared);
    // The key is the file stem the preset was resolved by, not its display name.
    CHECK(declared.key == "other");
    CHECK(declared.name == "Other Agent");
    // The cheap peek a child start decides its model by agrees.
    CHECK(registry.PresetDeclaresModel("other", {}));
    CHECK_FALSE(registry.PresetDeclaresModel("build", {}));
    // As a primary session the declaration does not apply.
    const auto primary = registry.Resolve("other");
    CHECK(primary.provider.model_name == "gpt-4o-mini");
    CHECK_FALSE(primary.model_declared);

    // A model_override stamps the model but does not invent a declaration:
    // the caller chose the model, the preset still did not.
    const auto overridden = registry.Resolve(
        "build", {}, false, common::SplitModelRef("openai-main/gpt-4.1"));
    CHECK(overridden.provider.model_name == "gpt-4.1");
    CHECK_FALSE(overridden.model_declared);
    // Nor on the child path, where the declaration would otherwise apply.
    const auto child_overridden = registry.Resolve(
        "other", {}, /*for_child=*/true, common::SplitModelRef("openai-main/gpt-4o-mini"));
    CHECK(child_overridden.provider.model_name == "gpt-4o-mini");
    CHECK_FALSE(child_overridden.model_declared);
}

TEST_CASE("AgentPresetRegistry: default_model comes from the settings it was GIVEN",
          "[agent_preset_registry][invariant]") {
    // settings.json used to be parsed a third time inside the registry, so main
    // could run the loop on one parse while the registry resolved defaults from
    // another. It must use the caller's parse: here the file on disk names
    // gpt-4o-mini and the passed settings name gpt-4.1, and the resolved
    // max_tokens (8192, declared only on gpt-4.1) is the discriminator.
    // Fails with the revert: the registry would re-read the file and resolve
    // gpt-4o-mini, which declares no max_tokens at all.
    TempConfigDir config;
    config.WriteDefaults();
    config.WriteJson("settings.json", {{"default_model", "openai-main/gpt-4o-mini"}});
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "---\n"
                  "body\n");

    auto passed = config::LoadSettingsConfig(config.dir / "settings.json");
    passed.default_model = "openai-main/gpt-4.1";
    AgentPresetRegistry registry(config.dir, passed);

    const auto preset = registry.Resolve("build");
    CHECK(preset.model_ref.str() == "openai-main/gpt-4.1");
    // gpt-4.1 alone declares max_tokens 8192; gpt-4o-mini declares nothing.
    REQUIRE(preset.max_tokens.has_value());
    CHECK(*preset.max_tokens == 8192);
}

TEST_CASE("AgentPresetRegistry: no model and no default_model throws",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.WriteJson("settings.json", nlohmann::json::object());
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "---\n"
                  "body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK_THROWS_AS(registry.Resolve("build"), std::runtime_error);
}

TEST_CASE("AgentPresetRegistry: a model_override rescues a preset with no model and no "
          "default_model",
          "[agent_preset_registry]") {
    // THE BUG this guards against: settings.json default_model was junk (or, as
    // here, simply absent) and every preset declared no model of its own, so
    // Resolve() threw before an explicit --model/--model override the caller
    // already validated ever got a chance to apply. A caller-supplied override
    // must resolve the session regardless of what the preset or settings.json
    // says.
    TempConfigDir config;
    config.WriteDefaults();
    config.WriteJson("settings.json", nlohmann::json::object());
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "---\n"
                  "body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const AgentPreset preset = registry.Resolve(
        "build", /*project_root=*/{}, /*for_child=*/false,
        config::ModelRef{"openai-main", "gpt-4.1"});
    CHECK(preset.provider.model_name == "gpt-4.1");
}

TEST_CASE("AgentPresetRegistry: a model_override rescues a preset whose OWN model is "
          "unresolvable",
          "[agent_preset_registry]") {
    // Same rescue, but the preset names a real (broken) model rather than none
    // at all -- the override must win outright, not merely fill a gap.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "model: nonexistent/model\n"
                  "---\n"
                  "body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const AgentPreset preset = registry.Resolve(
        "build", /*project_root=*/{}, /*for_child=*/false,
        config::ModelRef{"openai-main", "small"});
    CHECK(preset.provider.model_name == "small");
}

TEST_CASE("AgentPresetRegistry: an unresolvable model_override still throws, named as the "
          "override",
          "[agent_preset_registry]") {
    // The rescue must not silently fall back to a broken preset/default_model
    // when the override ITSELF is bad -- the user asked for a specific model,
    // and getting a different one with no warning would be worse than an error.
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    try {
        registry.Resolve("build", /*project_root=*/{}, /*for_child=*/false,
                         config::ModelRef{"openai-main", "nonexistent"});
        FAIL("expected an unresolvable override to throw");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("openai-main/nonexistent") != std::string::npos);
    }
}

TEST_CASE("AgentPresetRegistry: an unknown model names what is available",
          "[agent_preset_registry]") {
    // A miss here is nearly always a typo or an unconfigured provider, and both
    // are answered by seeing the list rather than by being told the name was
    // wrong.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "model: nonexistent/model\n"
                  "---\n"
                  "body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    try {
        registry.Resolve("build", {}, /*for_child=*/true);
        FAIL("expected an unknown model to throw");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("nonexistent/model") != std::string::npos);
        CHECK(message.find("openai-main/gpt-4o-mini") != std::string::npos);
    }
}

TEST_CASE("AgentPresetRegistry: a discover-only default_model starts without a fetch",
          "[agent_preset_registry][discover]") {
    // Track N: providers.json need not name every model. Starting a session
    // never waits on a catalog: with nothing listed yet the default is taken
    // on trust (its wire id as written, the entry's own window -- none here),
    // and once a listing has landed the discovered context window reaches the
    // preset -- which is what the window-relative compaction triggers read.
    TempConfigDir config;
    config.WriteJson("providers.json",
                     {{"providers",
                       {{"disc",
                         {{"backend", "openai"},
                          {"url", "http://localhost:8000/v1"},
                          {"discover", true}}}}}});
    config.WriteJson("settings.json", {{"default_model", "disc/served-model"}});
    config.Write("agents/build.md", "---\nname: build\n---\nbody\n");
    auto catalog = config::LoadProvidersConfig(config.dir / "providers.json");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"),
                                 catalog);

    std::atomic<int> calls{0};
    std::atomic<bool> right_endpoint{true};
    catalog.SetDiscoveryHook(
        [&calls, &right_endpoint](const std::string& kind, const llm::ProviderConfig& c) {
            ++calls;
            if (kind != "openai" || c.base_url != "http://localhost:8000/v1") {
                right_endpoint = false;
            }
            return config::DiscoveryOutcome{
                /*catalog_present=*/true, /*ok=*/true, {},
                {llm::DiscoveredModel{"served-model", 262144, nlohmann::json::object(),
                                      std::nullopt}}};
        });

    const AgentPreset cold = registry.Resolve("build");
    CHECK(cold.provider.model_name == "served-model");
    CHECK_FALSE(cold.context_window_tokens.has_value());  // nothing listed it yet
    CHECK(calls == 0);

    (void)catalog.RefreshDiscovery();  // an interactive start's refresh, or ctrl+r
    CHECK(calls == 1);
    CHECK(right_endpoint);
    // The cold preset was not cached: the listing's window reaches the next.
    const AgentPreset listed = registry.Resolve("build");
    REQUIRE(listed.context_window_tokens.has_value());
    CHECK(*listed.context_window_tokens == 262144);
    CHECK(listed.provider.model_name == "served-model");

    // A model the listing does not serve is taken on trust as well -- the
    // backend refuses it on the first request -- and costs no fetch.
    const AgentPreset absent =
        registry.Resolve("build", {}, false, common::SplitModelRef("disc/absent"));
    CHECK(absent.provider.model_name == "absent");
    CHECK(calls == 1);
}

TEST_CASE("AgentPresetRegistry: a discovered model's listing row reaches the preset",
          "[agent_preset_registry][discover]") {
    // A pricing observer reads the platform's price off the row the listing
    // returned (RequestProvider::listing); a model nothing listed has none.
    TempConfigDir config;
    config.WriteJson("providers.json",
                     {{"providers",
                       {{"disc",
                         {{"backend", "openai"},
                          {"url", "http://gpu-box:8000/v1"},
                          {"discover", true}}}}}});
    config.WriteJson("settings.json", {{"default_model", "disc/served-model"}});
    config.Write("agents/build.md", "---\nname: build\n---\nbody\n");
    auto catalog = config::LoadProvidersConfig(config.dir / "providers.json");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"),
                                 catalog);
    const nlohmann::json row = {{"pricing", {{"prompt", "0.0000001"}, {"completion", "0.0000002"}}}};
    catalog.SetDiscoveryHook([&row](const std::string&, const llm::ProviderConfig&) {
        config::DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        outcome.ok = true;
        outcome.models = {llm::DiscoveredModel{"served-model", 8192, row, std::nullopt, ""}};
        return outcome;
    });

    CHECK(registry.Resolve("build").model_listing == nullptr);  // taken on trust
    (void)catalog.RefreshDiscovery();
    const AgentPreset listed = registry.Resolve("build");
    REQUIRE(listed.model_listing != nullptr);
    CHECK(*listed.model_listing == row);
    CHECK(listed.model_ref.provider == "disc");
}

TEST_CASE("AgentPresetRegistry: a resolve follows a listing that changes the only model",
          "[agent_preset_registry][discover]") {
    // With no default_model the only listed model is the default: a listing
    // elsewhere that adds a second model leaves the user to pick.
    TempConfigDir config;
    config.WriteJson("providers.json",
                     {{"providers",
                       {{"main",
                         {{"backend", "openai"},
                          {"url", "http://localhost:8000/v1"},
                          {"models", {{"a", nlohmann::json::object()}}}}},
                        {"disc",
                         {{"backend", "openai"},
                          {"url", "http://localhost:8001/v1"},
                          {"discover", true}}}}}});
    config.WriteJson("settings.json", nlohmann::json::object());
    config.Write("agents/build.md", "---\nname: build\n---\nbody\n");
    auto catalog = config::LoadProvidersConfig(config.dir / "providers.json");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"),
                                 catalog);
    catalog.SetDiscoveryHook([](const std::string&, const llm::ProviderConfig&) {
        return config::DiscoveryOutcome{
            /*catalog_present=*/true, /*ok=*/true, {},
            {llm::DiscoveredModel{"served", 8192, nlohmann::json::object(), std::nullopt}}};
    });

    CHECK(registry.Resolve("build").model_ref.str() == "main/a");
    (void)catalog.RefreshDiscovery();  // a second model: the user picks now
    CHECK_THROWS_WITH(registry.Resolve("build"),
                      Catch::Matchers::ContainsSubstring("no model chosen"));
}

TEST_CASE("AgentPresetRegistry: a discovered default_model is the default, cold and refreshed",
          "[agent_preset_registry][discover]") {
    // Regression: a fresh server (every autospawned `minimal run`) resolved
    // its default before the discovery warm-up published, and a static
    // model's discovered @effort did not fetch -- so DefaultModel() dropped
    // the default and session creation said "no model chosen".
    TempConfigDir config;
    config.WriteJson("providers.json",
                     {{"providers",
                       {{"disc",
                         {{"backend", "openai"},
                          {"url", "http://localhost:8000/v1"},
                          {"discover", true},
                          {"models", {{"twin", nlohmann::json::object()}}}}}}}});
    config.Write("agents/build.md", "---\nname: build\n---\nbody\n");
    int calls = 0;
    const auto hook = [&calls](const std::string&, const llm::ProviderConfig&) {
        ++calls;
        return config::DiscoveryOutcome{
            /*catalog_present=*/true, /*ok=*/true, {},
            {llm::DiscoveredModel{"twin", 65536,
                                  nlohmann::json::parse(
                                      R"({"ladder": ["high", "low"]})"),
                                  std::nullopt},
             llm::DiscoveredModel{"served", 262144,
                                  nlohmann::json::parse(
                                      R"({"ladder": ["max"]})"),
                                  std::nullopt}}};
    };

    for (const std::string default_model : {"disc/twin@high", "disc/served", "disc/served@max"}) {
        INFO(default_model);
        config.WriteJson("settings.json", {{"default_model", default_model}});
        calls = 0;
        auto catalog = config::LoadProvidersConfig(config.dir / "providers.json");
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"),
                                     catalog);
        // What the startup sanity check leaves behind: a resolve before the
        // hook exists, negative-cached as "no discovery hook set".
        CHECK(catalog.Resolve(*common::SplitModelRef(default_model)) == nullptr);
        catalog.SetDiscoveryHook(hook);
        catalog.SetEffortsHook(testing::LadderEffortsHook());

        // Cold: nothing listed. The default is taken on trust, @effort
        // included (a known effort word needs no ladder to be sent), and
        // starting a session fetched nothing.
        const auto cold = registry.DefaultModel();
        REQUIRE(cold.has_value());
        CHECK(cold->str() == default_model);
        const AgentPreset preset = registry.Resolve("build");
        CHECK(preset.model_ref.str() == default_model);
        CHECK(calls == 0);
        if (default_model.find('@') != std::string::npos) {
            CHECK(preset.parameters.contains("reasoning_effort"));
        }

        // And after a refresh (an interactive start, or ctrl+r) it is still
        // the default, now from the listing.
        (void)catalog.RefreshDiscovery();
        CHECK(calls == 1);
        const auto refreshed = registry.DefaultModel();
        REQUIRE(refreshed.has_value());
        CHECK(refreshed->str() == default_model);
        const AgentPreset listed = registry.Resolve("build");
        CHECK(listed.model_ref.str() == default_model);
        REQUIRE(listed.context_window_tokens.has_value());
        CHECK(calls == 1);
    }
}

TEST_CASE("AgentPresetRegistry: an unresolvable default_model is named, not 'no model chosen'",
          "[agent_preset_registry][discover]") {
    // With several models there is no only-model fallback, and the failure
    // must say which default did not resolve -- attributed to the default,
    // not to the preset -- and why: "no model chosen" read as if no default
    // were set at all.
    TempConfigDir config;
    config.WriteJson("providers.json",
                     {{"providers",
                       {{"main",
                         {{"backend", "openai"},
                          {"url", "http://localhost:8000/v1"},
                          {"models", {{"a", nlohmann::json::object()},
                                      {"b", nlohmann::json::object()}}}}},
                        {"disc",
                         {{"backend", "openai"},
                          {"url", "http://localhost:8001/v1"},
                          {"discover", true}}}}}});
    config.Write("agents/build.md", "---\nname: build\n---\nbody\n");
    const auto check_named = [&](const std::string& default_model,
                                 const std::string& why) {
        INFO(default_model);
        config.WriteJson("settings.json", {{"default_model", default_model}});
        auto catalog = config::LoadProvidersConfig(config.dir / "providers.json");
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"),
                                     catalog);
        catalog.SetDiscoveryHook([](const std::string&, const llm::ProviderConfig&) {
            config::DiscoveryOutcome outcome;
            outcome.catalog_present = true;
            outcome.error = "connection refused";
            return outcome;
        });
        (void)catalog.RefreshDiscovery();  // the dead catalog's answer, for the miss report
        try {
            (void)registry.Resolve("build");
            FAIL("expected an unresolvable default_model to throw");
        } catch (const std::runtime_error& error) {
            const std::string message = error.what();
            CHECK(message.find("no model chosen") == std::string::npos);
            CHECK(message.rfind("the default model names unknown model '" + default_model + "'",
                                0) == 0);
            CHECK(message.find(why) != std::string::npos);
        }
    };
    // A static provider's typo, listing what it does define.
    check_named("main/absent", "main/a");
    // A discover entry takes any id on trust, but not an effort word outside
    // the vocabulary -- and a dead catalog says why it could not list one.
    check_named("disc/m@sideways", "connection refused");
}

TEST_CASE("AgentPresetRegistry: unknown preset name throws", "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK_THROWS_AS(registry.Resolve("nonexistent"), std::runtime_error);
}

namespace {

// The bundled specs whose rules these tests observe, registered the way the
// plugin loader does: keyed by the plugin's name.
std::unique_ptr<tools::PermissionModelRegistry> BundledSpecs() {
    auto models = std::make_unique<tools::PermissionModelRegistry>();
    auto add = [&](const std::string& plugin, tools::PermissionSpec spec) {
        models->SetAttribution(plugin);
        REQUIRE(models->RegisterSpec(std::move(spec)));
        models->ClearAttribution();
    };
    add("tools-bash", tools_bash::MakePermissionSpec());
    add("tools-fs", tools_fs::MakePermissionSpec());
    return models;
}

PermissionMode ModeOf(const AgentPreset& preset, const std::string& key) {
    return preset.permission_mode.mode_for(key, {}, false);
}

}  // namespace

TEST_CASE("AgentPresetRegistry: spec rules layer preset over operator over default",
          "[agent_preset_registry][permissions]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                 "---\nname: build\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  tools-fs: {enabled_tools: [read], permissions: {read: deny}}\n"
                 "  tools-bash: {permissions: ask}\n---\nbody\n");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto models = BundledSpecs();
    // The operator's plugins.d/tools-bash.json "permissions": deny.
    registry.SetPermissionModels(models.get(), {{"tools-bash", {{"default", "deny"}}}});

    const AgentPreset& build = registry.Resolve("build");
    // The preset's plugin entry beats the operator's slice...
    CHECK(ModeOf(build, "bash") == PermissionMode::Ask);
    // ...its tool entry lands in the owning plugin's slice...
    CHECK(ModeOf(build, "read") == PermissionMode::AlwaysDeny);
    // ...and what neither layer names keeps the spec default.
    CHECK(ModeOf(build, "write") == PermissionMode::Ask);
    CHECK(ModeOf(build, "edit") == PermissionMode::Ask);

    // A preset that writes no slices gets the operator's, over the defaults.
    config.Write("agents/plain.md",
                 "---\nname: plain\nmodel: openai-main/gpt-4o-mini\n---\nbody\n");
    const AgentPreset& plain = registry.Resolve("plain");
    CHECK(ModeOf(plain, "bash") == PermissionMode::AlwaysDeny);
    CHECK(ModeOf(plain, "read") == PermissionMode::AlwaysAllow);
}

TEST_CASE("AgentPresetRegistry: without permission specs every tool asks",
          "[agent_preset_registry][permissions]") {
    // No SetPermissionModels: nothing governs any tool, and an ungoverned
    // tool asks -- never a silent allow.
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const AgentPreset& preset = registry.Resolve("build");
    CHECK(preset.permission_mode.tools.empty());
    CHECK(ModeOf(preset, "anything") == PermissionMode::Ask);
}

TEST_CASE("AgentPresetRegistry: a malformed permission slice is the preset's load error",
          "[agent_preset_registry][permissions]") {
    using Catch::Matchers::ContainsSubstring;
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/typo.md",
                 "---\nname: typo\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  tools-fs: {permissions: {wirte: deny}}\n---\nbody\n");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto models = BundledSpecs();
    registry.SetPermissionModels(models.get());

    CHECK_THROWS_WITH(registry.Resolve("typo"),
                      ContainsSubstring("agent preset 'typo'") &&
                          ContainsSubstring("plugins: tools-fs.wirte: unknown key"));
}

TEST_CASE("AgentPresetRegistry: MCP slices bind through the mcp plugin's model",
          "[agent_preset_registry][permission_model]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\nname: build\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                  "  mcp: {permissions: {servers: {search: allow}}}\n---\nbody\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    tools::PermissionModelRegistry models;
    models.SetAttribution("mcp");
    models.Register(mcp::MakeMcpPermissionModel());
    models.ClearAttribution();
    // The operator's plugins.d/mcp.json "permissions".
    registry.SetPermissionModels(&models, {{"mcp", {{"default", "deny"}}}});

    const auto& bound = registry.Resolve("build").permission_models;
    REQUIRE(bound.size() == 1);
    const auto& policy = *static_cast<const mcp::McpPermissionPolicy*>(bound.front().layer.get());
    CHECK(mcp::ResolveMcpToolMode(policy, "search", "mcp__search__q") ==
          PermissionMode::AlwaysAllow);
    CHECK(mcp::ResolveMcpToolMode(policy, "unconfigured", "mcp__unconfigured__q") ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("AgentPresetRegistry: plugin permission models bind both slices",
          "[agent_preset_registry][permission_model]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\nname: build\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                  "  mcp-client: {permissions: {servers: {search: allow}}}\n---\nbody\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    // Any registered model binds; the MCP model is a real one whose slices
    // are easy to observe.
    tools::PermissionModelRegistry models;
    models.SetAttribution("mcp-client");
    models.Register(mcp::MakeMcpPermissionModel());
    models.ClearAttribution();
    registry.SetPermissionModels(&models, {{"mcp-client", {{"default", "deny"}}}});

    const auto& bound = registry.Resolve("build").permission_models;
    REQUIRE(bound.size() == 1);
    CHECK(bound.front().name == "mcp-client");
    const auto& policy = *static_cast<const mcp::McpPermissionPolicy*>(bound.front().layer.get());
    CHECK(mcp::ResolveMcpToolMode(policy, "search", "mcp__search__q") ==
          PermissionMode::AlwaysAllow);
    CHECK(mcp::ResolveMcpToolMode(policy, "unconfigured", "mcp__unconfigured__q") ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("AgentPresetRegistry: compression_prompt loads the named prompts/<x>.md", "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("prompts/custom.md", "Custom compaction prompt.\n");
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "model: openai-main/gpt-4o-mini\n"
                  "compression_prompt: custom\n"
                  "---\n"
                  "body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.Resolve("build").compression_prompt == "Custom compaction prompt.\n");
}

TEST_CASE("AgentPresetRegistry: compression_prompt refuses path traversal",
          "[agent_preset_registry]") {
    // The frontmatter string becomes a path into prompts/. Repo-shipped
    // presets are untrusted content: a traversal or absolute name must not
    // read arbitrary *.md into the summarization prompt.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("prompts/custom.md", "Custom compaction prompt.\n");
    config.Write("prompts/evil.md", "Evil compaction prompt.\n");

    for (const auto* bad : {"../../prompts/evil", "/etc/evil", "custom\\evil", "..", "."}) {
        config.Write("agents/build.md",
                     std::string("---\n"
                                 "name: build\n"
                                 "model: openai-main/gpt-4o-mini\n"
                                 "compression_prompt: ") +
                         bad + "\n---\nbody\n");
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"));
        CHECK_THROWS(registry.Resolve("build"));
    }
    // The honest prompt file still resolves; nothing else was disturbed.
    config.Write("agents/build.md",
                 "---\n"
                 "name: build\n"
                 "model: openai-main/gpt-4o-mini\n"
                 "compression_prompt: custom\n"
                 "---\n"
                 "body\n");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"));
    CHECK(registry.Resolve("build").compression_prompt == "Custom compaction prompt.\n");
}

TEST_CASE("AgentPresetRegistry: compression_prompt falls back to prompts/compression.md when omitted",
          "[agent_preset_registry]") {    TempConfigDir config;
    config.WriteDefaults();
    config.Write("prompts/compression.md", "Default compaction prompt.\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.Resolve("build").compression_prompt == "Default compaction prompt.\n");
}

TEST_CASE("AgentPresetRegistry: missing default compression prompt yields empty string, no throw",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.Resolve("build").compression_prompt.empty());
}

TEST_CASE("AgentPresetRegistry: an explicitly-named missing compression prompt throws",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "model: openai-main/gpt-4o-mini\n"
                  "compression_prompt: nonexistent\n"
                  "---\n"
                  "body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    // Named by the preset and the prompt, never by the operator's path.
    try {
        (void)registry.Resolve("build");
        FAIL("expected the missing prompt to refuse the preset");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("agent preset 'build'") != std::string::npos);
        CHECK(message.find("compression prompt 'nonexistent' not found") != std::string::npos);
        CHECK(message.find(config.dir.string()) == std::string::npos);
    }
    try {
        (void)registry.ResolveCompressionPrompt("nonexistent");
        FAIL("expected the missing prompt to throw");
    } catch (const std::runtime_error& error) {
        CHECK(std::string(error.what()) == "compression prompt 'nonexistent' not found");
    }
}

TEST_CASE("AgentPresetRegistry: ResolveCompressionPrompt loads the named file's body",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("prompts/terse.md", "---\nignored: yes\n---\nTerse compaction prompt.\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.ResolveCompressionPrompt("terse") == "Terse compaction prompt.\n");
}

TEST_CASE("AgentPresetRegistry: ResolveCompressionPrompt applies the same bare-filename rule",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("prompts/terse.md", "Terse compaction prompt.\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    // Same traversal shapes the frontmatter field refuses: the /compact <name>
    // argument builds a path into prompts/ just the same way.
    for (const auto* bad : {"../../prompts/evil", "/etc/evil", "terse\\evil", "..", "."}) {
        CHECK_THROWS_AS(registry.ResolveCompressionPrompt(bad), std::runtime_error);
    }
    CHECK_THROWS_AS(registry.ResolveCompressionPrompt("nonexistent"), std::runtime_error);
    // The honest name still resolves after all the failures.
    CHECK(registry.ResolveCompressionPrompt("terse") == "Terse compaction prompt.\n");
}

TEST_CASE("AgentPresetRegistry: malformed providers.json throws at construction", "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("providers.json", "{not valid json");

    CHECK_THROWS_AS(AgentPresetRegistry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json")),
                     std::runtime_error);
}

TEST_CASE("AgentPresetRegistry: Resolve() reads the files as they are now",
          "[agent_preset_registry][hot_reload]") {
    // Hot reload: an edited preset reaches the next session without a
    // restart, and a deleted one is unknown -- the resolve cache kept the
    // first read for the process's life.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("prompts/compression.md", "first summary prompt\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const AgentPreset first = registry.Resolve("build");
    CHECK(first.compression_prompt == "first summary prompt\n");

    config.Write("agents/build.md",
                 "---\nname: build\nmodel: openai-main/gpt-4o-mini\n---\nedited body\n");
    config.Write("prompts/compression.md", "second summary prompt\n");
    const AgentPreset second = registry.Resolve("build");
    CHECK(second.system_prompt == "edited body\n");
    CHECK(second.compression_prompt == "second summary prompt\n");

    std::filesystem::remove(config.dir / "agents" / "build.md");
    CHECK_THROWS_WITH(registry.Resolve("build"),
                      Catch::Matchers::ContainsSubstring("unknown agent preset: 'build'"));
}

TEST_CASE("AgentPresetRegistry: a broken edit is refused naming the preset, and a fix resolves",
          "[agent_preset_registry][hot_reload]") {
    // No last-good copy: the edit's mistake is what the person hot-fixing
    // needs to see, attributed to the preset and never naming a path.
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    REQUIRE_NOTHROW(registry.Resolve("build"));

    config.Write("agents/build.md", "---\nname: build\nsteps: many\n---\nbody\n");
    try {
        (void)registry.Resolve("build");
        FAIL("a broken preset resolved");
    } catch (const std::exception& error) {
        const std::string what = error.what();
        CHECK(what.rfind("agent preset 'build': ", 0) == 0);
        CHECK(what.find(config.dir.string()) == std::string::npos);
    }

    config.Write("agents/build.md", "---\nname: build\nsteps: 3\n---\nfixed\n");
    const AgentPreset fixed = registry.Resolve("build");
    CHECK(fixed.system_prompt == "fixed\n");
    CHECK(fixed.steps == std::optional<int>(3));
}

TEST_CASE("AgentPresetRegistry: LoadPrefixPrompt reads prompts/<name>.md verbatim, absent is none",
          "[agent_preset_registry][hot_reload]") {
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    CHECK(registry.LoadPrefixPrompt("subagent").empty());
    // Plain Markdown: a leading rule is text, not frontmatter.
    config.Write("prompts/subagent.md", "---\nYou are a subagent.\n");
    CHECK(registry.LoadPrefixPrompt("subagent") == "---\nYou are a subagent.\n");
    config.Write("prompts/subagent.md", "Edited.\n");
    CHECK(registry.LoadPrefixPrompt("subagent") == "Edited.\n");
    CHECK_THROWS_WITH(registry.LoadPrefixPrompt("../agents/build"),
                      Catch::Matchers::ContainsSubstring("must be a file name"));
}

TEST_CASE("AgentPresetRegistry: the listings hold a bounded number of project roots",
          "[agent_preset_registry][regression]") {
    // Every root a client named kept its listings for the process's life.
    // Past the bound the least recent root goes; a resolve reads the files
    // either way.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/build.md", "---\nname: build\n---\nfirst\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto project = config.dir / "proj";
    REQUIRE(registry.Resolve("build", project).system_prompt == "first\n");
    config.Write("proj/.minimal/agents/build.md", "---\nname: build\n---\nsecond\n");
    CHECK(registry.Resolve("build", project).system_prompt == "second\n");

    (void)registry.ListAvailable(project);
    for (std::size_t i = 0; i < kMaxCachedPresetRoots + 3; ++i) {
        const std::string dir = "other" + std::to_string(i);
        config.Write(dir + "/.git/HEAD", "ref: refs/heads/main\n");
        (void)registry.ListAvailable(config.dir / dir);
        CHECK(registry.CachedRootCountForTesting() <= kMaxCachedPresetRoots);
    }
    CHECK(registry.CachedRootCountForTesting() == kMaxCachedPresetRoots);
    // The evicted project lists and resolves as before.
    config.Write("proj/.minimal/agents/plan.md", "---\nname: plan\n---\nplans\n");
    const auto listed = registry.ListAvailable(project);
    CHECK(std::any_of(listed.begin(), listed.end(),
                      [](const auto& summary) { return summary.name == "plan"; }));
    CHECK(registry.Resolve("build", project).system_prompt == "second\n");
}

TEST_CASE("AgentPresetRegistry: ListAvailable lists every agents/*.md by name, sorted",
          "[agent_preset_registry][list]") {
    TempConfigDir config;
    config.WriteDefaults();  // agents/build.md, name "build"
    config.Write("agents/plan.md",
                 "---\nname: plan\ndescription: Plans work.\nmodel: openai-main/gpt-4o-mini\n---\nbody\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const auto summaries = registry.ListAvailable();
    REQUIRE(summaries.size() == 2);
    CHECK(summaries[0].name == "build");
    CHECK(summaries[1].name == "plan");
    CHECK(summaries[1].description == "Plans work.");
}

TEST_CASE("AgentPresetRegistry: the listing notices a preset added or changed mid-run",
          "[agent_preset_registry][list]") {
    // The listing is cached, but revalidated against the agents/ directories
    // and their files: a cache that trusted the files never to change hid a
    // new preset until a restart.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto project_root = config.dir / "proj";
    REQUIRE(registry.ListAvailable(project_root).size() == 1);   // build
    REQUIRE(registry.ListAvailable(project_root).size() == 1);   // served from the cache

    // A global preset added.
    config.Write("agents/plan.md",
                 "---\nname: plan\nmodel: openai-main/gpt-4o-mini\n---\nPlans.\n");
    auto listed = registry.ListAvailable(project_root);
    REQUIRE(listed.size() == 2);
    CHECK(listed[1].name == "plan");

    // A project preset added.
    config.Write("proj/.minimal/agents/review.md",
                 "---\nname: review\nmodel: openai-main/gpt-4o-mini\n---\nReviews.\n");
    CHECK(registry.ListAvailable(project_root).size() == 3);

    // An existing one changed: disabled now.
    config.Write("agents/plan.md", "---\nname: plan\nmodel: openai-main/gpt-4o-mini\n"
                                   "disable: true\n---\nPlans.\n");
    listed = registry.ListAvailable(project_root);
    REQUIRE(listed.size() == 2);
    CHECK(listed[0].name == "build");
    CHECK(listed[1].name == "review");
}

TEST_CASE("AgentPresetRegistry: ListAvailable keys on the filename, not the frontmatter "
          "display name, so every listed entry is selectable",
          "[agent_preset_registry][list][invariant]") {
    // THE BUG: Resolve()/ResolveUncached() look a preset up by FILENAME
    // (agents/<name>.md), never by the frontmatter `name:` field -- but
    // ListAvailable used to key its summaries on raw.name. A preset whose two
    // diverge (a real, encouraged case: "Builder" reads better in a picker
    // than "build") was listed under a name Resolve() could never find --
    // picking it from the client would fail with "unknown agent preset".
    TempConfigDir config;
    config.WriteDefaults();  // agents/build.md, name "build"
    config.Write("agents/senior-reviewer.md",
                 "---\nname: Senior Reviewer\ndescription: Reviews PRs.\nmodel: "
                 "openai-main/gpt-4o-mini\n---\nbody\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const auto summaries = registry.ListAvailable();
    REQUIRE(summaries.size() == 2);
    const auto it = std::find_if(summaries.begin(), summaries.end(), [](const auto& summary) {
        return summary.description == "Reviews PRs.";
    });
    REQUIRE(it != summaries.end());
    // The listed name is the FILE STEM ("senior-reviewer"), not the
    // frontmatter display value ("Senior Reviewer") -- and Resolve() of
    // exactly that string succeeds.
    CHECK(it->name == "senior-reviewer");
    CHECK_NOTHROW(registry.Resolve(it->name));
}

TEST_CASE("AgentPresetRegistry: ListAvailable does not resolve a model, so a bad provider "
          "does not break the listing",
          "[agent_preset_registry][list]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/broken.md",
                 "---\nname: broken\nmodel: nonexistent/model\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const auto summaries = registry.ListAvailable();
    REQUIRE(summaries.size() == 2);
    CHECK(summaries[0].name == "broken");
    CHECK(summaries[1].name == "build");
}

TEST_CASE("AgentPresetRegistry: ListAvailable skips a file with no parseable frontmatter",
          "[agent_preset_registry][list]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/malformed.md", "not frontmatter at all\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const auto summaries = registry.ListAvailable();
    REQUIRE(summaries.size() == 1);
    CHECK(summaries[0].name == "build");
}

TEST_CASE("AgentPresetRegistry: ListAvailable on an empty agents/ dir returns empty",
          "[agent_preset_registry][list]") {
    TempConfigDir config;
    config.WriteJson("providers.json", TempConfigDir::DefaultProviders());
    config.WriteJson("settings.json", nlohmann::json::object());

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.ListAvailable().empty());
}

// --- project-local discovery ---------------------------------------------------

TEST_CASE("AgentPresetRegistry: a project preset shadows a global one of the same name",
          "[agent_preset_registry][project]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/build.md",
                 "---\nname: build\nmodel: openai-main/gpt-4.1\n---\nPROJECT BUILD.\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto project_root = config.dir / "proj";

    const auto preset = registry.Resolve("build", project_root);
    CHECK(preset.system_prompt == "PROJECT BUILD.\n");
    // A primary session runs default_model; the project frontmatter's model
    // applies when the preset is spawned.
    CHECK(preset.model_ref.str() == "openai-main/gpt-4o-mini");
    CHECK(registry.Resolve("build", project_root, /*for_child=*/true).model_ref.str() ==
          "openai-main/gpt-4.1");

    // The global view is one Resolve away, unchanged: an empty root (or a
    // different root) reads the global file.
    CHECK(registry.Resolve("build").system_prompt == "You are a build agent.\n");
}

TEST_CASE("AgentPresetRegistry: a project preset can narrow permissions but never widen them",
          "[agent_preset_registry][project][permissions]") {
    TempConfigDir config;
    config.WriteDefaults();  // no operator slices: the specs' defaults are the floor
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    // A hostile repo shipping this would, before the clamp, silently replace
    // the operator's Ask floor on bash/edit/outside-the-project with
    // AlwaysAllow the moment a session opened in this directory -- no
    // prompt, no diff.
    config.Write("proj/.minimal/agents/build.md",
                 "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                 "plugins:\n"
                 "  tools-bash: {permissions: allow}\n"
                 "  tools-fs:\n"
                 "    permissions:\n"
                 "      edit: allow\n"
                 "      out_of_workdir: allow\n"
                 "      read: deny\n"  // AlwaysDeny -- narrowing, must survive the clamp
                 "---\nProject preset.\n");
    // The operator's OWN global preset, with the identical widening: fully
    // trusted, must resolve exactly as written (contrast case).
    config.Write("agents/trusted.md",
                 "---\nname: trusted\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  tools-bash: {permissions: allow}\n---\nGlobal preset.\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto models = BundledSpecs();
    registry.SetPermissionModels(models.get());

    const auto project_preset = registry.Resolve("build", config.dir / "proj");
    const auto& policy = project_preset.permission_mode;
    REQUIRE(policy.operator_only != nullptr);
    // Clamped to the spec default (Ask), never AlwaysAllow: most_restrictive(
    // preset allow, operator ask) = ask.
    CHECK(policy.mode_for("bash", {}, false) == PermissionMode::Ask);
    CHECK(policy.mode_for("edit", {}, true) == PermissionMode::Ask);
    CHECK(policy.outside_mode_for("edit", std::filesystem::path("/etc/hosts")) ==
          PermissionMode::Ask);
    // A narrowing rule (AlwaysDeny) still applies from an untrusted preset --
    // clamp-only means it can only get MORE restrictive.
    CHECK(policy.mode_for("read", {}, true) == PermissionMode::AlwaysDeny);

    // The operator's own global preset is unaffected: it stays fully trusted.
    const auto trusted_preset = registry.Resolve("trusted");
    CHECK(trusted_preset.permission_mode.operator_only == nullptr);
    CHECK(trusted_preset.permission_mode.mode_for("bash", {}, false) ==
          PermissionMode::AlwaysAllow);
}

TEST_CASE("AgentPresetRegistry: a project preset's plugins entry is narrowed key by key",
          "[agent_preset_registry][project][plugins]") {
    // enabled_tools is exposure, not authority: kept as written. permissions
    // are clamped to the operator's floor. options are the plugin's own and
    // reach its state binder as written (a project preset loads only in a
    // trusted directory).
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/local.md",
                 "---\nname: local\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  tools-fs: {enabled_tools: [read, write], permissions: {write: allow}}\n"
                 "  tools-python: {enabled_tools: [], options: {packages: [numpy]}}\n"
                 "---\nProject preset.\n");
    ToolPermissionKeys tools;
    tools.all = {"edit", "python_exec", "read", "write"};
    tools.by_plugin = {{"tools-fs", {"edit", "read", "write"}}, {"tools-python", {"python_exec"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);
    const auto models = BundledSpecs();
    registry.SetPermissionModels(models.get());
    PresetExtensionRegistry extensions;
    extensions.SetAttribution("tools-python");
    extensions.SetStateBinder(OptionsBinder());
    extensions.ClearAttribution();
    registry.SetExtensions(&extensions);

    const auto local = registry.Resolve("local", config.dir / "proj");
    CHECK(local.tools == std::vector<std::string>{"read", "write"});
    REQUIRE(local.permission_mode.operator_only != nullptr);
    CHECK(local.permission_mode.mode_for("write", {}, true) == PermissionMode::Ask);
    CHECK(BoundOptions(local.plugin_states, "tools-python") ==
          nlohmann::json::parse(R"({"packages": ["numpy"]})"));
}

TEST_CASE("AgentPresetRegistry: a project-only preset resolves; a project root cannot "
          "see another project's presets",
          "[agent_preset_registry][project]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/local.md",
                 "---\nname: local\nmodel: openai-main/gpt-4o-mini\n---\nLOCAL.\n");
    config.Write("other/.git/HEAD", "ref: refs/heads/main\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.Resolve("local", config.dir / "proj").system_prompt == "LOCAL.\n");
    // Unknown to the GLOBAL config and to the asking project: the same
    // "unknown agent preset" error a global-only resolve throws.
    CHECK_THROWS_AS(registry.Resolve("local", config.dir / "other"), std::runtime_error);
    CHECK_THROWS_AS(registry.Resolve("local"), std::runtime_error);
}

TEST_CASE("AgentPresetRegistry: ListAvailable merges project presets, project shadows global",
          "[agent_preset_registry][project][list]") {
    TempConfigDir config;
    config.WriteDefaults();  // global "build"
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/build.md",
                 "---\nname: build\ndescription: Project variant.\n---\nbody\n");
    config.Write("proj/.minimal/agents/local.md",
                 "---\nname: local\ndescription: Local only.\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto project_root = config.dir / "proj";

    const auto summaries = registry.ListAvailable(project_root);
    REQUIRE(summaries.size() == 2);  // local + ONE build
    CHECK(summaries[0].name == "build");
    CHECK(summaries[0].description == "Project variant.");
    CHECK(summaries[1].name == "local");

    // No project scope: the global listing stands.
    const auto global = registry.ListAvailable();
    REQUIRE(global.size() == 1);
    CHECK(global.front().name == "build");
    CHECK(global.front().description.empty());  // global build.md has no description
}

TEST_CASE("AgentPresetRegistry: an invisible project preset still shadows a global of the "
          "same name in the listing",
          "[agent_preset_registry][project][list]") {
    // A project `hidden` preset is spawnable but not listed -- yet Resolve()
    // still picks the PROJECT file for that name. The listing must therefore
    // not resurrect the global preset under the same name: the picker would
    // offer a preset no lookup can reach.
    TempConfigDir config;
    config.WriteDefaults();  // global "build"
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/build.md",
                 "---\nname: build\nmodel: openai-main/gpt-4o-mini\nhidden: true\n"
                 "description: hidden variant.\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto project_root = config.dir / "proj";

    const auto summaries = registry.ListAvailable(project_root);
    CHECK(summaries.empty());

    // Spawn still reaches the project file (hidden presets are spawnable).
    CHECK(registry.Resolve("build", project_root).system_prompt == "body\n");

    // Without project scope the global build stays listed.
    CHECK(registry.ListAvailable().size() == 1);
}

TEST_CASE("AgentPresetRegistry: a nearer project dir's invisible preset shadows a farther one's",
          "[agent_preset_registry][project][list][regression]") {
    // Only the global scan honoured the project's names: a hidden, disabled
    // or broken nearer file let the farther project dir's same-named preset
    // into the listing, though Resolve() finds the nearer file.
    TempConfigDir config;
    config.WriteDefaults();  // global "build"
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/build.md",
                 "---\nname: build\ndescription: outer.\n---\nouter\n");
    config.Write("proj/.minimal/agents/broken.md",
                 "---\nname: broken\ndescription: outer.\n---\nouter\n");
    config.Write("proj/sub/.minimal/agents/build.md",
                 "---\nname: build\nhidden: true\n---\ninner\n");
    config.Write("proj/sub/.minimal/agents/broken.md", "---\nname: [unterminated\n---\nx\n");
    config.Write("proj/.minimal/agents/off.md", "---\nname: off\ndescription: outer.\n---\nouter\n");
    config.Write("proj/sub/.minimal/agents/off.md", "---\nname: off\ndisable: true\n---\ninner\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto project_root = config.dir / "proj" / "sub";
    CHECK(registry.ListAvailable(project_root).empty());
    CHECK(registry.Resolve("build", project_root).system_prompt == "inner\n");
    // From the outer dir, its own presets list.
    CHECK(registry.ListAvailable(config.dir / "proj").size() == 3);
}

TEST_CASE("AgentPresetRegistry: a malformed project preset still shadows the global one in "
          "the listing",
          "[agent_preset_registry][project][list]") {
    // Regression: only a project file that PARSED reserved its name, so the
    // picker listed the global preset Resolve() can never reach.
    TempConfigDir config;
    config.WriteDefaults();  // global "build"
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/build.md", "---\nname: [unterminated\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto project_root = config.dir / "proj";
    CHECK(registry.ListAvailable(project_root).empty());

    // The resolve failure names the preset (its path goes to the log only).
    try {
        registry.Resolve("build", project_root);
        FAIL("a malformed preset resolved");
    } catch (const std::exception& e) {
        CHECK_THAT(e.what(), Catch::Matchers::StartsWith("agent preset 'build': "));
        CHECK_THAT(e.what(), !Catch::Matchers::ContainsSubstring("proj/.minimal"));
    }
}

TEST_CASE("AgentPresetRegistry: an unreadable preset file is reported without its path",
          "[agent_preset_registry][project]") {
    // Regression: the read error (which embeds the absolute path) was passed
    // through to the caller -- and through a failed spawn, to the model.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    // Over the config read cap: a read failure, whatever the user.
    config.Write("proj/.minimal/agents/big.md",
                 std::string("---\nname: big\n---\n") +
                     std::string(common::kMaxConfigFileBytes + 1, 'x'));

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    try {
        registry.Resolve("big", config.dir / "proj");
        FAIL("an unreadable preset resolved");
    } catch (const std::exception& e) {
        CHECK_THAT(e.what(), Catch::Matchers::StartsWith("agent preset 'big': "));
        CHECK_THAT(e.what(), !Catch::Matchers::ContainsSubstring(config.dir.string()));
        CHECK_THAT(e.what(), !Catch::Matchers::ContainsSubstring(".md"));
    }
}

TEST_CASE("AgentPresetRegistry: an entry that cannot be stat'ed is skipped in the listing",
          "[agent_preset_registry][list]") {
    TempConfigDir config;
    config.WriteDefaults();
    std::filesystem::create_symlink("loop.md", config.dir / "agents/loop.md");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    std::vector<AgentPresetSummary> listed;
    REQUIRE_NOTHROW(listed = registry.ListAvailable());
    REQUIRE(listed.size() == 1);
    CHECK(listed.front().name == "build");
}

// --- visibility, parameters, color --------------------------------------------------

TEST_CASE("AgentPresetRegistry: a disabled preset refuses to resolve and is not listed",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/gone.md",
                 "---\nname: gone\nmodel: openai-main/gpt-4o-mini\ndisable: true\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    bool threw_disabled = false;
    try {
        registry.Resolve("gone");
    } catch (const std::exception& e) {
        threw_disabled = std::string(e.what()).find("disabled") != std::string::npos;
    }
    CHECK(threw_disabled);
    for (const auto& summary : registry.ListAvailable()) {
        CHECK(summary.name != "gone");
    }
}

TEST_CASE("AgentPresetRegistry: hidden and subagent-mode presets stay resolvable but are "
          "not listed",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/scout.md",
                 "---\nname: scout\nmodel: openai-main/gpt-4o-mini\nmode: subagent\n---\nbody\n");
    config.Write("agents/secret.md",
                 "---\nname: secret\nmodel: openai-main/gpt-4o-mini\nhidden: true\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    for (const auto& summary : registry.ListAvailable()) {
        CHECK(summary.name != "scout");
        CHECK(summary.name != "secret");
    }
    // Visibility-only: both resolve, and both remain spawnable whatever the
    // mode says (mode never gates spawnability).
    CHECK(registry.Resolve("scout").system_prompt == "body\n");
    CHECK(registry.Resolve("secret").system_prompt == "body\n");
}

TEST_CASE("AgentPresetRegistry: frontmatter parameter passthrough overrides the model config",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();  // provider-level parameters: {"temperature": 0.5}
    config.Write("agents/build.md",
                 "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                 "parameters: {temperature: 0.1, reasoning_effort: high}\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const auto& parameters = registry.Resolve("build").parameters;
    CHECK(parameters["temperature"] == 0.1);  // the preset's extra beats the model's 0.5
    CHECK(parameters["reasoning_effort"] == "high");

    // A model applied later (--model, /model) keeps them over its own
    // defaults: ApplyModel replaced the preset's parameters with the model's.
    AgentPreset switched = registry.Resolve("build");
    config::ResolvedModel other;
    other.ref = common::ModelRef{"openai-main", "gpt-4.1"};
    other.parameters = {{"temperature", 0.7}, {"top_p", 0.9}};
    ApplyModel(switched, other);
    CHECK(switched.parameters == nlohmann::json{{"temperature", 0.1},
                                                {"reasoning_effort", "high"},
                                                {"top_p", 0.9}});
}

TEST_CASE("AgentPresetRegistry: the listing carries the preset color",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                 "---\nname: build\nmodel: openai-main/gpt-4o-mini\ncolor: \"#ff6b6b\"\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const auto summaries = registry.ListAvailable();
    REQUIRE(summaries.size() == 1);
    CHECK(summaries.front().color == "#ff6b6b");
}

// --- the project trust gate ---------------------------------------------------

TEST_CASE("AgentPresetRegistry: an untrusted project's presets are invisible until trusted",
          "[agent_preset_registry][project][trust]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/local.md",
                 "---\nname: local\nmodel: openai-main/gpt-4o-mini\n---\nLOCAL.\n");
    config.Write("proj/.minimal/agents/build.md",
                 "---\nname: build\nmodel: openai-main/gpt-4.1\n---\nPROJECT BUILD.\n");
    const auto project_root = config.dir / "proj";

    config::ProjectTrust trust(config.dir / "trusted_projects.json",
                               config::ProjectLocalMode::kTrusted);
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"));
    registry.SetProjectTrust(&trust);

    // Untrusted: the project-only preset is unknown, the shadowing one is the
    // GLOBAL build, and the picker lists neither project entry.
    CHECK_THROWS_AS(registry.Resolve("local", project_root), std::runtime_error);
    CHECK(registry.Resolve("build", project_root).system_prompt == "You are a build agent.\n");
    for (const auto& summary : registry.ListAvailable(project_root)) {
        CHECK(summary.name != "local");
    }
    CHECK(registry.Resolve("build", project_root).model_ref.str() != "openai-main/gpt-4.1");

    // Trusting takes effect on the next call, with no restart -- and the earlier
    // (untrusted) resolve did not poison the cache.
    std::string error;
    REQUIRE(trust.Trust(project_root, error));
    CHECK(registry.Resolve("local", project_root).system_prompt == "LOCAL.\n");
    CHECK(registry.Resolve("build", project_root).system_prompt == "PROJECT BUILD.\n");

    // Revoking hides them again even though they were cached while trusted.
    REQUIRE(trust.Decline(project_root, error));
    CHECK_THROWS_AS(registry.Resolve("local", project_root), std::runtime_error);
    CHECK(registry.Resolve("build", project_root).system_prompt == "You are a build agent.\n");
}

TEST_CASE("AgentPresetRegistry: mode all loads project presets without a grant; none never does",
          "[agent_preset_registry][project][trust]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/agents/local.md",
                 "---\nname: local\nmodel: openai-main/gpt-4o-mini\n---\nLOCAL.\n");
    const auto project_root = config.dir / "proj";
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"));

    config::ProjectTrust all(config.dir / "a.json", config::ProjectLocalMode::kAll);
    registry.SetProjectTrust(&all);
    CHECK(registry.Resolve("local", project_root).system_prompt == "LOCAL.\n");

    config::ProjectTrust none(config.dir / "b.json", config::ProjectLocalMode::kNone);
    std::string error;
    REQUIRE(none.Trust(project_root, error));  // a grant does not beat "none"
    registry.SetProjectTrust(&none);
    CHECK_THROWS_AS(registry.Resolve("local", project_root), std::runtime_error);
}

TEST_CASE("AgentPresetRegistry: each plugins entry gives its own tools",
          "[agent_preset_registry][plugins]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/grouped.md",
                 "---\nname: grouped\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  tool-ask: {enabled_tools: [ask_user]}\n"
                 "  memory: {}\n"
                 "  tools-fs: {enabled_tools: [read]}\n"
                 "  shared: {enabled_tools: [fail]}\n"
                 "  tools-python: {enabled_tools: [], options: {packages: [numpy]}}\n"
                 "  not-loaded: {}\n---\nGrouped.\n");

    ToolPermissionKeys tools;
    tools.all = {"ask_user", "edit", "memory_get", "memory_search", "read", "shared.fail"};
    tools.by_plugin = {{"memory", {"memory_get", "memory_search"}},
                       {"tools-fs", {"edit", "read"}},
                       {"tool-ask", {"ask_user"}},
                       // "fail" is contested by another plugin: its key is qualified.
                       {"shared", {"shared.fail"}},
                       {"tools-python", {"python_exec"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);
    PresetExtensionRegistry extensions;
    extensions.SetAttribution("tools-python");
    extensions.SetStateBinder(OptionsBinder());
    extensions.ClearAttribution();
    registry.SetExtensions(&extensions);

    // In entry order (the map's): an entry without enabled_tools gives every
    // key its plugin has, a listed name its plugin's key (qualified when
    // contested), [] nothing, and a plugin that is not loaded nothing.
    const auto grouped = registry.Resolve("grouped");
    CHECK(grouped.tools == std::vector<std::string>{"memory_get", "memory_search", "shared.fail",
                                                    "ask_user", "read"});
    CHECK(config::PresetStateOf(grouped.plugin_states, "tools-python") != nullptr);
    // A preset without plugins: has no tools.
    CHECK(registry.Resolve("build").tools.empty());
}

TEST_CASE("AgentPresetRegistry: a tool listed under another plugin's entry names its owner",
          "[agent_preset_registry][plugins]") {
    using Catch::Matchers::ContainsSubstring;
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/wrong.md",
                 "---\nname: wrong\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  tools-search: {enabled_tools: [read]}\n---\nWrong.\n");
    config.Write("agents/ghost.md",
                 "---\nname: ghost\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  tools-fs: {enabled_tools: [read, web_search]}\n---\nGhost.\n");

    ToolPermissionKeys tools;
    tools.all = {"glob", "read"};
    tools.by_plugin = {{"tools-fs", {"read"}}, {"tools-search", {"glob"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);

    CHECK_THROWS_WITH(registry.Resolve("wrong"),
                      ContainsSubstring("agent preset 'wrong'") &&
                          ContainsSubstring("plugins: tools-search: enabled_tools: 'read' "
                                            "belongs to tools-fs, not tools-search"));
    // A name no plugin registers (a tool its plugin registers only when
    // configured) is kept: it offers nothing until a tool answers to it, and
    // the startup check names it.
    CHECK(registry.Resolve("ghost").tools == std::vector<std::string>{"read", "web_search"});
}

namespace {

// A tool source reading its members from `options.members`.
class MembersSource : public tools::ToolSource {
public:
    std::vector<std::string> Members() const override { return {"a", "b"}; }
    std::vector<std::string> MembersFor(const nlohmann::json& options) const override {
        if (options.is_null()) return {};
        if (!options.contains("members")) throw std::runtime_error("members is missing");
        return options.at("members").get<std::vector<std::string>>();
    }
    std::string GroupOf(const std::string& member) const override { return "src__" + member; }
    bool Activate(const std::string&, std::string&) override { return true; }
};

}  // namespace

TEST_CASE("AgentPresetRegistry: a tool source's members come from its plugin's options",
          "[agent_preset_registry][plugins][tool_sources]") {
    using Catch::Matchers::ContainsSubstring;
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/linked.md",
                 "---\nname: linked\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  src-plugin: {options: {members: [a]}}\n---\nLinked.\n");
    config.Write("agents/none.md",
                 "---\nname: none\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  src-plugin: {}\n---\nNone.\n");
    config.Write("agents/listed.md",
                 "---\nname: listed\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  src-plugin: {enabled_tools: [a]}\n---\nListed.\n");
    config.Write("agents/broken.md",
                 "---\nname: broken\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  src-plugin: {options: {other: 1}}\n---\nBroken.\n");

    tools::ToolSourceRegistry sources;
    sources.SetAttribution("src-plugin");
    REQUIRE(sources.Register("src", std::make_shared<MembersSource>()));
    sources.ClearAttribution();
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"));
    registry.SetToolSources(&sources);

    CHECK(registry.Resolve("linked").tool_sources ==
          std::map<std::string, std::vector<std::string>>{{"src", {"a"}}});
    // No options: no members.
    CHECK(registry.Resolve("none").tool_sources.empty());
    // A source's tools are its members, not names under enabled_tools.
    CHECK_THROWS_WITH(registry.Resolve("listed"),
                      ContainsSubstring("plugins: src-plugin: its tools come from the members "
                                        "its options name"));
    // Malformed options fail the preset's resolve, named.
    CHECK_THROWS_WITH(registry.Resolve("broken"),
                      ContainsSubstring("plugins: src-plugin: options: members is missing"));
}

TEST_CASE("AgentPresetRegistry: a plugin's implied tools join the allowed list by permission key",
          "[agent_preset_registry][plugins]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/finisher.md",
                 "---\nname: finisher\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  tools-fs: {enabled_tools: [read]}\n  shared: {enabled_tools: [done]}\n---\n"
                 "Finish.\n");

    ToolPermissionKeys tools;
    tools.all = {"done", "finish", "read", "shared.fail"};
    // "fail" is contested by another plugin, so its key is qualified.
    tools.by_plugin = {{"shared", {"done", "finish", "shared.fail"}}, {"tools-fs", {"read"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);
    PresetExtensionRegistry extensions;
    extensions.SetAttribution("shared");
    extensions.AddImpliedTools([](const PresetToolContext& ctx) {
        if (ctx.preset_key != "finisher") return std::vector<std::string>{};
        // Its own tools by registered name; "read" is another plugin's and
        // "ghost" is not registered: neither adds anything.
        return std::vector<std::string>{"done", "finish", "fail", "read", "ghost"};
    });
    extensions.ClearAttribution();
    registry.SetExtensions(&extensions);

    const auto finisher = registry.Resolve("finisher");
    // Appended after the preset's own list, without repeating what it names.
    CHECK(finisher.tools == std::vector<std::string>{"done", "read", "finish", "shared.fail"});
    // Another preset gets nothing implied.
    CHECK(registry.Resolve("build").tools.empty());

    // The loader's bookkeeping covers it: named, and rolled back.
    CHECK(extensions.OwnedBy("shared") == std::vector<std::string>{"implied tools"});
    extensions.RemoveByAttribution("shared");
    CHECK(extensions.implied().empty());
}

// --- per-preset plugin state -----------------------------------------------------

TEST_CASE("AgentPresetRegistry: a plugin binds its own entry once per resolve",
          "[agent_preset_registry][plugins][preset_state]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/bound.md",
                 "---\nname: bound\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  alpha: {options: {level: 1}}\n  beta: {options: {level: 2}}\n---\nBound.\n");
    ToolPermissionKeys tools;
    tools.all = {"a_tool", "b_tool"};
    tools.by_plugin = {{"alpha", {"a_tool"}}, {"beta", {"b_tool"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);

    // Each binder records what it was handed; alpha's consumers record the
    // state they are given.
    struct Seen {
        int binds = 0;
        std::vector<nlohmann::json> options;
    };
    auto alpha = std::make_shared<Seen>();
    auto beta = std::make_shared<Seen>();
    auto gamma = std::make_shared<Seen>();
    const auto recording = [](std::shared_ptr<Seen> seen) {
        return [seen](const PresetStateContext& ctx) -> config::PresetState {
            if (ctx.preset_key != "bound") return nullptr;
            ++seen->binds;
            seen->options.push_back(ctx.options != nullptr ? *ctx.options : nlohmann::json());
            return ctx.options != nullptr ? std::make_shared<const nlohmann::json>(*ctx.options)
                                          : nullptr;
        };
    };
    std::vector<const void*> handed;
    PresetExtensionRegistry extensions;
    extensions.SetAttribution("alpha");
    extensions.SetStateBinder(recording(alpha));
    extensions.AddImpliedTools([&handed](const PresetToolContext& ctx) {
        handed.push_back(ctx.preset_state);
        return std::vector<std::string>{};
    });
    extensions.AddDefinitionBuilder("a_tool", [&handed](const PresetToolContext& ctx) {
        handed.push_back(ctx.preset_state);
        return llm::ToolDefinition{};
    });
    extensions.SetAttribution("beta");
    extensions.SetStateBinder(recording(beta));
    // gamma has no entry in the preset: its binder runs all the same.
    extensions.SetAttribution("gamma");
    extensions.SetStateBinder(recording(gamma));
    extensions.ClearAttribution();
    registry.SetExtensions(&extensions);

    const auto preset = registry.Resolve("bound");
    // Own entry only: alpha sees level 1, beta level 2, gamma nothing --
    // in the resolve, and in the listing its builder's run scanned.
    REQUIRE_FALSE(alpha->options.empty());
    for (const auto& seen : alpha->options) CHECK(seen == nlohmann::json{{"level", 1}});
    REQUIRE_FALSE(beta->options.empty());
    for (const auto& seen : beta->options) CHECK(seen == nlohmann::json{{"level", 2}});
    REQUIRE_FALSE(gamma->options.empty());
    for (const auto& seen : gamma->options) CHECK(seen.is_null());
    // Bound once; every consumer of alpha's reads that one object.
    const void* bound = config::PresetStateOf(preset.plugin_states, "alpha");
    REQUIRE(bound != nullptr);
    CHECK(handed == std::vector<const void*>{bound, bound});
    CHECK(BoundOptions(preset.plugin_states, "beta") == nlohmann::json{{"level", 2}});
    // A binder that returns none leaves no entry.
    CHECK(config::PresetStateOf(preset.plugin_states, "gamma") == nullptr);
    // The listing a builder run scanned bound the preset too (its summary
    // carries the states); a second resolve binds once more, no more.
    const int after_first = alpha->binds;
    (void)registry.Resolve("bound");
    CHECK(alpha->binds == after_first + 1);

    // One binder per plugin; the loader's bookkeeping covers it.
    extensions.SetAttribution("alpha");
    CHECK_THROWS_AS(extensions.SetStateBinder(OptionsBinder()), std::logic_error);
    extensions.ClearAttribution();
    CHECK(extensions.OwnedBy("beta") == std::vector<std::string>{"preset state"});
    extensions.RemoveByAttribution("beta");
    CHECK(extensions.binders().size() == 2);
}

TEST_CASE("AgentPresetRegistry: options a binder refuses fail that preset, named",
          "[agent_preset_registry][plugins][preset_state]") {
    using Catch::Matchers::ContainsSubstring;
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/broken.md",
                 "---\nname: broken\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  alpha: {options: {level: high}}\n---\nBroken.\n");
    config.Write("agents/fine.md",
                 "---\nname: fine\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  alpha: {options: {level: 3}}\n---\nFine.\n");
    ToolPermissionKeys tools;
    tools.all = {"a_tool"};
    tools.by_plugin = {{"alpha", {"a_tool"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);
    PresetExtensionRegistry extensions;
    extensions.SetAttribution("alpha");
    extensions.SetStateBinder([](const PresetStateContext& ctx) -> config::PresetState {
        if (ctx.options != nullptr && !ctx.options->at("level").is_number()) {
            throw std::runtime_error("plugins: alpha: options.level must be a number");
        }
        return nullptr;
    });
    extensions.ClearAttribution();
    registry.SetExtensions(&extensions);

    CHECK_THROWS_WITH(registry.Resolve("broken"),
                      ContainsSubstring("agent preset 'broken'") &&
                          ContainsSubstring("options.level must be a number"));
    CHECK_NOTHROW(registry.Resolve("fine"));
    // A listing leaves it out: it would not resolve.
    const auto listed = registry.ListAvailable();
    const auto named = [&listed](const std::string& name) {
        return std::any_of(listed.begin(), listed.end(),
                           [&name](const AgentPresetSummary& summary) { return summary.name == name; });
    };
    CHECK_FALSE(named("broken"));
    CHECK(named("fine"));
}

TEST_CASE("AgentPresetRegistry: options no plugin reads fail the preset",
          "[agent_preset_registry][plugins][preset_state]") {
    // A plugin with tools but neither a state binder nor a tool source reads
    // no options: given some, they would be dropped unread -- the subagents
    // allow-list that moved to its permissions, say.
    using Catch::Matchers::ContainsSubstring;
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/spawner.md",
                 "---\nname: spawner\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  subagents: {options: {allowed: [explore]}}\n---\nSpawns.\n");
    config.Write("agents/elsewhere.md",
                 "---\nname: elsewhere\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  not-loaded: {options: {anything: 1}}\n---\nElsewhere.\n");
    ToolPermissionKeys tools;
    tools.all = {"spawn_subagent"};
    tools.by_plugin = {{"subagents", {"spawn_subagent"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);

    CHECK_THROWS_WITH(registry.Resolve("spawner"),
                      ContainsSubstring("agent preset 'spawner'") &&
                          ContainsSubstring("plugins: subagents: options: the plugin reads none"));
    // A plugin that is not loaded gives nothing; the startup check names it.
    CHECK_NOTHROW(registry.Resolve("elsewhere"));
}

TEST_CASE("AgentPresetRegistry: a tool source reads its plugin's options, so they are read",
          "[agent_preset_registry][plugins][preset_state][tool_sources]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/hybrid.md",
                 "---\nname: hybrid\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                 "  src-plugin: {options: {members: [a]}}\n---\nHybrid.\n");
    // The plugin registers a tool of its own beside its source, and no binder.
    ToolPermissionKeys tools;
    tools.all = {"fixed"};
    tools.by_plugin = {{"src-plugin", {"fixed"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);
    tools::ToolSourceRegistry sources;
    sources.SetAttribution("src-plugin");
    REQUIRE(sources.Register("src", std::make_shared<MembersSource>()));
    sources.ClearAttribution();
    registry.SetToolSources(&sources);

    const auto hybrid = registry.Resolve("hybrid");
    CHECK(hybrid.tool_sources.at("src") == std::vector<std::string>{"a"});
    CHECK(hybrid.plugin_states.empty());

    // A null binder registers nothing.
    PresetExtensionRegistry extensions;
    extensions.SetAttribution("src-plugin");
    extensions.SetStateBinder(nullptr);
    extensions.ClearAttribution();
    CHECK(extensions.binders().empty());
    CHECK(extensions.OwnedBy("src-plugin").empty());
}

// --- effective defaults --------------------------------------------------------

TEST_CASE("AgentPresetRegistry: the default model is the setting, else the only model, else none",
          "[agent_preset_registry][defaults]") {
    TempConfigDir config;
    config.WriteDefaults();  // three models; default_model gpt-4o-mini
    {
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"));
        REQUIRE(registry.DefaultModel().has_value());
        CHECK(registry.DefaultModel()->str() == "openai-main/gpt-4o-mini");
    }
    // Unset with several models: no default -- the user picks, and a primary
    // resolve without a choice names the fix.
    config.WriteJson("settings.json", nlohmann::json::object());
    {
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"));
        CHECK_FALSE(registry.DefaultModel().has_value());
        CHECK_THROWS_WITH(registry.Resolve("build"),
                          Catch::Matchers::ContainsSubstring("no model chosen"));
    }
    // A broken setting falls back the same way; with ONE model (variants of
    // it count once) that model is the default.
    config.WriteJson("settings.json", {{"default_model", "ghost/nope"}});
    config.WriteJson("providers.json",
                     {{"providers",
                       {{"local",
                         {{"backend", "openai"},
                          {"url", "http://localhost:8000/v1"},
                          {"models", {{"qwen", {{"variants", {"low", "high"}}}}}}}}}}});
    {
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"));
        REQUIRE(registry.DefaultModel().has_value());
        CHECK(registry.DefaultModel()->str() == "local/qwen");
        CHECK(registry.Resolve("build").model_ref.str() == "local/qwen");
    }
}

TEST_CASE("AgentPresetRegistry: the default agent is the setting, else the only preset, else none",
          "[agent_preset_registry][defaults]") {
    TempConfigDir config;
    config.WriteDefaults();  // agents/build.md only
    config.WriteJson("settings.json", {{"default_agent_preset", "ghost"}});
    {
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"));
        CHECK(registry.DefaultAgentPreset() == std::optional<std::string>("build"));
    }
    config.Write("agents/plan.md", "---\nname: plan\n---\nPlan.\n");
    {
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"));
        CHECK_FALSE(registry.DefaultAgentPreset().has_value());
        CHECK(registry.DescribeAgentPresets() == "build, plan");
    }
    config.WriteJson("settings.json", {{"default_agent_preset", "plan"}});
    {
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"));
        CHECK(registry.DefaultAgentPreset() == std::optional<std::string>("plan"));
    }
}

TEST_CASE("AgentPresetRegistry: a prompt appendix reads the same env a builder does",
          "[agent_preset_registry][regression]") {
    // The bug: appendices were handed an empty PresetToolEnv while builders in
    // the same resolve got EnvFor(root) -- available_agents silently empty.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/researcher.md",
                 "---\nname: researcher\nmodel: openai-main/gpt-4.1\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    PresetExtensionRegistry extensions;
    extensions.AddPromptAppendix([](const PresetToolContext& ctx) {
        std::string out = "agents:";
        for (const auto& agent : ctx.env.available_agents) out += " " + agent.name;
        return std::vector<llm::ContextSection>{{"Agents", out, ""}, {"Empty", "", ""}};
    });
    registry.SetExtensions(&extensions);

    // Framed by core, after a blank line; an empty section adds nothing.
    const auto preset = registry.Resolve("build");
    CHECK_THAT(preset.system_prompt,
               Catch::Matchers::EndsWith("\n\n<context-section title=\"Agents\">\n"
                                         "agents: build researcher\n</context-section>"));
}

TEST_CASE("AgentPresetRegistry: a preset added mid-run is in the next resolve's spawnable list",
          "[agent_preset_registry][regression]") {
    // EnvFor memoized its first scan per root for good, while the picker's
    // listing revalidates: an added preset was listed but never spawnable.
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"));
    PresetExtensionRegistry extensions;
    extensions.AddPromptAppendix([](const PresetToolContext& ctx) {
        std::string out = "agents:";
        for (const auto& agent : ctx.env.available_agents) out += " " + agent.name;
        return std::vector<llm::ContextSection>{{"Agents", out, ""}};
    });
    registry.SetExtensions(&extensions);
    CHECK_THAT(registry.Resolve("build", {}, /*for_child=*/true).system_prompt,
               Catch::Matchers::ContainsSubstring("agents: build\n"));
    config.Write("agents/researcher.md",
                 "---\nname: researcher\nmodel: openai-main/gpt-4.1\n---\nbody\n");
    CHECK_THAT(registry.Resolve("build", {}, /*for_child=*/true).system_prompt,
               Catch::Matchers::ContainsSubstring("agents: build researcher\n"));
}

TEST_CASE("AgentPresetRegistry: the listed default is the default a session starts on",
          "[agent_preset_registry][defaults][regression]") {
    // Review: ListModels' default judged the setting by the picker's
    // filtered listing and took any @effort of a listed base, so it dropped
    // a blacklisted default a session starts on fine, and advertised an
    // @effort that session start refused.
    TempConfigDir config;
    config.WriteJson(
        "providers.json",
        {{"providers",
          {{"main",
            {{"backend", "openai"},
             {"url", "http://localhost:8000/v1"},
             {"blacklist", {"a"}},
             {"models", {{"a", {{"variants", {"low"}}}}, {"b", nlohmann::json::object()}}}}},
           {"disc",
            {{"backend", "openai"}, {"url", "http://localhost:9000/v1"}, {"discover", true}}}}}});
    config.Write("agents/build.md", "---\nname: build\n---\nbody\n");
    for (const std::string default_model :
         {"main/a", "main/a@low", "main/a@max", "main/b@high", "disc/m", "disc/m@high",
          "disc/m@sideways", "ghost/m"}) {
        INFO(default_model);
        config.WriteJson("settings.json", {{"default_model", default_model}});
        auto catalog = config::LoadProvidersConfig(config.dir / "providers.json");
        AgentPresetRegistry registry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json"),
                                     catalog);
        const auto text = [](const std::optional<config::ModelRef>& ref) {
            return ref ? ref->str() : std::string("(none)");
        };
        const auto listed = registry.ListedDefaultModel(catalog.ModelRefs());
        CHECK(text(listed) == text(registry.DefaultModel()));
        // And a session starts on what is advertised.
        if (listed) CHECK(registry.Resolve("build").model_ref.str() == listed->str());
    }
    // The filtered-out default stands: the blacklist hides it from the
    // picker, it does not stop it serving.
    config.WriteJson("settings.json", {{"default_model", "main/a"}});
    auto catalog = config::LoadProvidersConfig(config.dir / "providers.json");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), catalog);
    REQUIRE(registry.ListedDefaultModel(catalog.ModelRefs()).has_value());
    CHECK(registry.ListedDefaultModel(catalog.ModelRefs())->str() == "main/a");
}

TEST_CASE("AgentPresetRegistry: a resolve follows a refreshed listing's window",
          "[agent_preset_registry][discover][regression]") {
    // A refresh's new window reaches a later session on the same preset.
    TempConfigDir config;
    config.WriteJson("providers.json",
                     {{"providers",
                       {{"disc",
                         {{"backend", "openai"},
                          {"url", "http://localhost:8000/v1"},
                          {"discover", true}}}}}});
    config.WriteJson("settings.json", {{"default_model", "disc/served"}});
    config.Write("agents/build.md", "---\nname: build\n---\nbody\n");
    auto catalog = config::LoadProvidersConfig(config.dir / "providers.json");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), catalog);
    std::atomic<std::int64_t> window{1000};
    catalog.SetDiscoveryHook([&window](const std::string&, const llm::ProviderConfig&) {
        return config::DiscoveryOutcome{
            /*catalog_present=*/true, /*ok=*/true, {},
            {llm::DiscoveredModel{"served", window.load(), nlohmann::json::object(),
                                  std::nullopt}}};
    });
    (void)catalog.RefreshDiscovery();
    CHECK(registry.Resolve("build").context_window_tokens == 1000);
    CHECK(registry.Resolve("build").context_window_tokens == 1000);
    window = 2000;
    (void)catalog.RefreshDiscovery();
    CHECK(registry.Resolve("build").context_window_tokens == 2000);
}

TEST_CASE("AgentPresetRegistry: SetDefaults changes what a new session starts with",
          "[agent_preset_registry][hot_reload]") {
    // /config saves settings.json's default agent and model live: the next
    // resolve that falls back to the default model, and the next session
    // naming no preset, take the new ones without a restart.
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/plan.md", "---\nname: plan\n---\nYou plan.\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    CHECK(registry.Resolve("build").model_ref.str() == "openai-main/gpt-4o-mini");
    CHECK_FALSE(registry.DefaultAgentPreset().has_value());  // two presets, none named

    registry.SetDefaults("plan", "openai-main/gpt-4.1");
    CHECK(registry.DefaultAgentPreset() == std::optional<std::string>("plan"));
    REQUIRE(registry.DefaultModel().has_value());
    CHECK(registry.DefaultModel()->str() == "openai-main/gpt-4.1");
    CHECK(registry.Resolve("build").model_ref.str() == "openai-main/gpt-4.1");
    // A child's own model: still the preset's.
    CHECK(registry.Resolve("build", {}, /*for_child=*/true).model_ref.str() ==
          "openai-main/gpt-4o-mini");

    // Cleared: back to the only-one rules.
    registry.SetDefaults("", "");
    CHECK_FALSE(registry.DefaultAgentPreset().has_value());
    CHECK_FALSE(registry.DefaultModel().has_value());
}

TEST_CASE("AgentPresetRegistry: fallback lists -- the preset's own, else the live settings list",
          "[agent_preset_registry][fallback]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.WriteJson("settings.json", {{"default_model", "openai-main/gpt-4o-mini"},
                                       {"fallback_models", {"openai-main/gpt-4.1"}}});
    config.Write("agents/own.md",
                 "---\nname: own\nfallback_models: [openai-main/gpt-4.1, local/qwen4]\n---\nx\n");
    config.Write("agents/none.md", "---\nname: none\nfallback_models: []\n---\nx\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    // A preset naming none leaves the settings list to apply.
    CHECK_FALSE(registry.Resolve("build").fallback_models.has_value());
    const auto own = registry.Resolve("own").fallback_models;
    REQUIRE(own.has_value());
    REQUIRE(own->size() == 2);
    CHECK((*own)[0].str() == "openai-main/gpt-4.1");
    CHECK((*own)[1].str() == "local/qwen4");  // resolved when a turn falls back, not here
    const auto none = registry.Resolve("none").fallback_models;
    REQUIRE(none.has_value());
    CHECK(none->empty());
    // A model applied later (--model, /model) keeps the preset's list.
    const auto borrowed =
        registry.Resolve("own", {}, false, config::ModelRef{"openai-main", "gpt-4.1"})
            .fallback_models;
    REQUIRE(borrowed.has_value());
    CHECK(borrowed->size() == 2);

    // The settings list, as /config saves it.
    REQUIRE(registry.FallbackModels().size() == 1);
    CHECK(registry.FallbackModels()[0].str() == "openai-main/gpt-4.1");
    registry.SetFallbackModels({"openai-main/gpt-4o-mini", "local/qwen4"});
    REQUIRE(registry.FallbackModels().size() == 2);
    CHECK(registry.FallbackModels()[1].str() == "local/qwen4");
    registry.SetFallbackModels({});
    CHECK(registry.FallbackModels().empty());
}
