#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <memory>
#include <string>

#include <unistd.h>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/spawn_subagent_tool.hpp"
#include "minimal/agent/subagent_spawn.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "minimal/tools/permission_model.hpp"
#include "tools-bash/permission.hpp"
#include "tools-fs/permission.hpp"
#include "ladder_efforts_hook.hpp"
#include "temp_dir.hpp"

using namespace minimal;
using namespace minimal::agent;
using minimal::tools::PermissionMode;

namespace {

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
    CHECK_FALSE(preset.is_subagent);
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

    // As a subagent (the spawn path passes the parent): the preset's own.
    const auto parent = registry.Resolve("build");
    const auto preset = registry.Resolve("build", {}, &parent);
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
                  "name: other\n"
                  "model: openai-main/gpt-4.1\n"
                  "---\n"
                  "other body\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    // Resolved from settings.default_model: not a declaration.
    const auto fallback = registry.Resolve("build");
    CHECK(fallback.provider.model_name == "gpt-4o-mini");
    CHECK_FALSE(fallback.model_declared);

    // Resolved from the preset's own `model:` -- only on the spawn path.
    const auto declared = registry.Resolve("other", {}, &fallback);
    CHECK(declared.provider.model_name == "gpt-4.1");
    CHECK(declared.model_declared);
    // As a primary session the declaration does not apply.
    const auto primary = registry.Resolve("other");
    CHECK(primary.provider.model_name == "gpt-4o-mini");
    CHECK_FALSE(primary.model_declared);

    // A model_override stamps the model but does not invent a declaration:
    // the caller chose the model, the preset still did not.
    const auto overridden = registry.Resolve(
        "build", {}, nullptr, common::SplitModelRef("openai-main/gpt-4.1"));
    CHECK(overridden.provider.model_name == "gpt-4.1");
    CHECK_FALSE(overridden.model_declared);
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
        "build", /*project_root=*/{}, /*parent=*/nullptr,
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
        "build", /*project_root=*/{}, /*parent=*/nullptr,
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
        registry.Resolve("build", /*project_root=*/{}, /*parent=*/nullptr,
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

    AgentPreset parent;
    try {
        registry.Resolve("build", {}, &parent);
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
        registry.Resolve("build", {}, nullptr, common::SplitModelRef("disc/absent"));
    CHECK(absent.provider.model_name == "absent");
    CHECK(calls == 1);
}

TEST_CASE("AgentPresetRegistry: a cached preset follows a listing that changes the only model",
          "[agent_preset_registry][discover]") {
    // Review: with no default_model the only listed model is the default,
    // and the cache checked only that model's own snapshot -- unchanged when
    // a listing elsewhere added a second model, so the warmed Resolve kept
    // serving the old pick a cold one refuses.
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

    CHECK(registry.Resolve("build").model_ref.str() == "main/a");  // cached
    (void)catalog.RefreshDiscovery();  // a second model: the user picks now
    CHECK_THROWS_WITH(registry.Resolve("build"),
                      Catch::Matchers::ContainsSubstring("no model chosen"));
}

TEST_CASE("AgentPresetRegistry: a discovered default_model is the default, cold and refreshed",
          "[agent_preset_registry][discover]") {
    // Regression: a fresh server (every autospawned `minimal -p`) resolved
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
                 "---\n"
                 "name: build\n"
                 "model: openai-main/gpt-4o-mini\n"
                 "tools:\n"
                 "  - read: deny\n"
                 "plugins:\n"
                 "  - tools-bash: ask\n"
                 "---\n"
                 "body\n");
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
                 "---\nname: typo\nmodel: openai-main/gpt-4o-mini\n"
                 "plugins:\n  - tools-fs: {wirte: deny}\n---\nbody\n");
    config.Write("agents/orphan.md",
                 "---\nname: orphan\nmodel: openai-main/gpt-4o-mini\n"
                 "tools:\n  - nobody_owns_me: deny\n---\nbody\n");
    config.Write("agents/twice.md",
                 "---\nname: twice\nmodel: openai-main/gpt-4o-mini\n"
                 "tools:\n  - read: deny\n"
                 "plugins:\n  - tools-fs: {read: allow}\n---\nbody\n");
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"));
    const auto models = BundledSpecs();
    registry.SetPermissionModels(models.get());

    CHECK_THROWS_WITH(registry.Resolve("typo"),
                      ContainsSubstring("agent preset 'typo'") &&
                          ContainsSubstring("plugins: tools-fs.wirte: unknown key"));
    CHECK_THROWS_WITH(registry.Resolve("orphan"),
                      ContainsSubstring("tools: 'nobody_owns_me' is governed by no plugin"));
    // One tool's rule written in two places: neither may silently win.
    CHECK_THROWS_WITH(registry.Resolve("twice"),
                      ContainsSubstring("has permissions on both its tools: entry and its "
                                        "plugins: tools-fs entry"));
}

TEST_CASE("PresetPermissionSlices folds tool entries into the owning plugin's slice",
          "[agent_preset_registry][permissions]") {
    const auto models = BundledSpecs();
    AgentPresetFrontmatter raw;
    raw.plugin_slices = {{"tools-fs", "ask"}};
    raw.tool_slices = {{"read", "allow"}, {"bash", {{"deny", {"rm *"}}}}};
    // A bare-mode plugin slice is the `default` shorthand: the tool entry
    // joins it without changing what it meant.
    CHECK(PresetPermissionSlices(*models, raw) ==
          nlohmann::json::parse(R"({"tools-fs": {"default": "ask", "read": "allow"},
                                     "tools-bash": {"bash": {"deny": ["rm *"]}}})"));
}


TEST_CASE("PresetPermissionSlices routes a contested bare name to the plugin holding it",
          "[agent_preset_registry][permissions]") {
    // a and b both register `foo`; a's copy was aliased away and answers to
    // "a.foo", b's keeps the bare key. A preset's `foo` entry is b's rule:
    // routed to a (whose spec names foo too) it landed on "a.foo" and left
    // b's tool at its default.
    tools::PermissionModelRegistry models;
    for (const std::string plugin : {"a", "b"}) {
        models.SetAttribution(plugin);
        REQUIRE(models.RegisterSpec({.tools = {{"foo", tools::PermissionMode::Ask}}}));
        models.ClearAttribution();
    }
    const std::map<std::string, std::vector<std::string>> keys = {{"a", {"a.foo"}},
                                                                   {"b", {"foo"}}};
    AgentPresetFrontmatter raw;
    raw.tool_slices = {{"foo", "deny"}, {"a.foo", "allow"}};
    const nlohmann::json slices = PresetPermissionSlices(models, raw, keys);
    CHECK(slices == nlohmann::json::parse(R"({"a": {"foo": "allow"}, "b": {"foo": "deny"}})"));
    const auto policy = models.BuildPolicy(nullptr, slices, true, keys);
    CHECK(policy.mode_for("foo", {}, false) == tools::PermissionMode::AlwaysDeny);
    CHECK(policy.mode_for("a.foo", {}, false) == tools::PermissionMode::AlwaysAllow);
}

TEST_CASE("a tool entry cannot join a plugin entry that is not a mode or a map",
          "[agent_preset_registry][permissions]") {
    // Indexing a list by name was undefined behaviour; it is the plugin
    // entry's shape error now, named.
    const auto models = BundledSpecs();
    AgentPresetFrontmatter raw;
    raw.plugin_slices = {{"tools-fs", nlohmann::json::array({"read"})}};
    raw.tool_slices = {{"read", "allow"}};
    CHECK_THROWS_WITH(PresetPermissionSlices(*models, raw),
                      Catch::Matchers::ContainsSubstring("the tools-fs entry must be a mode or a map"));
}

TEST_CASE("AgentPresetRegistry: MCP slices bind through the mcp plugin's model",
          "[agent_preset_registry][permission_model]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "model: openai-main/gpt-4o-mini\n"
                  "plugins:\n"
                  "  - mcp:\n"
                  "      servers:\n"
                  "        search: allow\n"
                  "---\n"
                  "body\n");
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
    CHECK(policy.mode_for("search") == PermissionMode::AlwaysAllow);
    CHECK(policy.mode_for("unconfigured") == PermissionMode::AlwaysDeny);
}

TEST_CASE("AgentPresetRegistry: plugin permission models bind both slices",
          "[agent_preset_registry][permission_model]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/build.md",
                  "---\n"
                  "name: build\n"
                  "model: openai-main/gpt-4o-mini\n"
                  "plugins:\n"
                  "  - mcp-client:\n"
                  "      servers:\n"
                  "        search: allow\n"
                  "---\n"
                  "body\n");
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
    CHECK(policy.mode_for("search") == PermissionMode::AlwaysAllow);
    CHECK(policy.mode_for("unconfigured") == PermissionMode::AlwaysDeny);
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

    CHECK_THROWS_AS(registry.Resolve("build"), std::runtime_error);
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

TEST_CASE("AgentPresetRegistry: missing prompts/subagent.md yields an empty SubagentPrefix", "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.SubagentPrefix().empty());
}

TEST_CASE("AgentPresetRegistry: present prompts/subagent.md is read verbatim", "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("prompts/subagent.md", "You are in subagent mode.\n");
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    CHECK(registry.SubagentPrefix() == "You are in subagent mode.\n");
}

TEST_CASE("AgentPresetRegistry: malformed providers.json throws at construction", "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("providers.json", "{not valid json");

    CHECK_THROWS_AS(AgentPresetRegistry(config.dir,
                                     config::LoadSettingsConfig(config.dir / "settings.json")),
                     std::runtime_error);
}

TEST_CASE("AgentPresetRegistry: Resolve() caches -- a second call survives the file being deleted",
          "[agent_preset_registry]") {
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const std::string first_name = registry.Resolve("build").name;
    std::filesystem::remove(config.dir / "agents" / "build.md");

    CHECK(registry.Resolve("build").name == first_name);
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

TEST_CASE("AgentPresetRegistry: allowed_subagents resolves -- absent and '*' unrestricted, "
          "a list verbatim, empty stays empty",
          "[agent_preset_registry][subagents]") {
    TempConfigDir config;
    config.WriteDefaults();
    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));

    const auto resolved = [&](const std::string& key, const std::string& frontmatter) {
        config.Write("agents/" + key + ".md",
                     "---\nname: " + key + "\nmodel: openai-main/gpt-4o-mini\n" + frontmatter +
                         "---\nbody\n");
        return registry.Resolve(key).allowed_subagents;
    };

    // Distinct keys per case, not rewrites of one file: Resolve caches per
    // (name, root), so a second resolve of a rewritten preset returns the
    // first answer.
    CHECK_FALSE(resolved("default", "").has_value());                  // the default: everything
    CHECK_FALSE(resolved("starred", "allowed_subagents: [\"*\"]\n").has_value());  // explicit all
    CHECK(*resolved("listed", "allowed_subagents: [plan, build]\n") ==
          std::vector<std::string>{"plan", "build"});
    const auto empty = resolved("none", "allowed_subagents: []\n");    // explicit none
    REQUIRE(empty.has_value());
    CHECK(empty->empty());
}

TEST_CASE("AgentPresetRegistry: the spawn definition builder names the default, lists "
          "spawnable presets (hidden included), and enums the allowlist",
          "[agent_preset_registry][subagents]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/researcher.md",
                 "---\nname: researcher\ndescription: Deep research.\nmodel: openai-main/gpt-4.1\n---\nbody\n");
    // hidden and mode:subagent presets are NOT picker-listed but ARE spawnable:
    // the spawn listing must include them even though ListAvailable excludes them.
    config.Write("agents/secret.md",
                 "---\nname: secret\ndescription: Hidden worker.\nmodel: openai-main/gpt-4.1\nhidden: true\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    registry.SetDefinitionBuilder(kSpawnSubagentToolName, MakeSpawnDefinitionBuilder());

    const auto preset = registry.Resolve("build");
    REQUIRE(preset.tool_definition_overrides.count("spawn_subagent") == 1);
    const auto& def = preset.tool_definition_overrides.at("spawn_subagent");

    // The default line names the preset KEY and the preset's own description
    // (absent here, so no parenthetical).
    CHECK(def.description.find("Default subagent preset: `build`") != std::string::npos);
    CHECK(def.description.find("(You are a build agent.)") == std::string::npos);
    // Spawnable listing: researcher AND the hidden preset, sorted.
    CHECK(def.description.find("- `researcher` (Deep research.)") != std::string::npos);
    CHECK(def.description.find("- `secret` (Hidden worker.)") != std::string::npos);
    // The enum carries exactly the names the schema will accept.
    REQUIRE(def.input_schema["properties"]["agent_preset"].contains("enum"));
    CHECK(def.input_schema["properties"]["agent_preset"]["enum"] ==
          nlohmann::json::array({"build", "researcher", "secret"}));
    // Its own preset is the default, so agent_preset stays optional and its
    // text says what omitting it means.
    CHECK(def.input_schema["required"] == nlohmann::json::array({"task"}));
    const std::string text = def.input_schema["properties"]["agent_preset"]["description"];
    CHECK(text.find("Omitted: your own preset.") != std::string::npos);
}

TEST_CASE("AgentPresetRegistry: the spawn builder filters by allowed_subagents and omits "
          "a default line the enforcement would refuse",
          "[agent_preset_registry][subagents]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/researcher.md",
                 "---\nname: researcher\ndescription: Deep research.\nmodel: openai-main/gpt-4.1\n---\nbody\n");

    AgentPresetRegistry registry(config.dir,
                                  config::LoadSettingsConfig(config.dir / "settings.json"));
    registry.SetDefinitionBuilder(kSpawnSubagentToolName, MakeSpawnDefinitionBuilder());

    SECTION("the allowlist filters both the listing and the enum") {
        config.Write("agents/build.md",
                     "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                     "allowed_subagents: [researcher]\n---\nYou are a build agent.\n");
        const auto def = registry.Resolve("build").tool_definition_overrides.at("spawn_subagent");
        CHECK(def.description.find("- `researcher` (Deep research.)") != std::string::npos);
        CHECK(def.description.find("`build`") == std::string::npos);
        CHECK(def.input_schema["properties"]["agent_preset"]["enum"] ==
              nlohmann::json::array({"researcher"}));
    }

    SECTION("own preset not allowlisted: no default line is advertised") {
        config.Write("agents/build.md",
                     "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                     "allowed_subagents: [researcher]\n---\nbody\n");
        // build is not in its own allowlist, so "Defaults to your own" would
        // advertise a spawn the manager refuses; the line must be gone while
        // the listing itself survives.
        const auto def = registry.Resolve("build").tool_definition_overrides.at("spawn_subagent");
        CHECK(def.description.find("Default subagent preset") == std::string::npos);
        CHECK(def.description.find("- `researcher` (Deep research.)") != std::string::npos);
        // Omitting agent_preset would name the refused default, so the schema
        // requires it and its text no longer offers the omission.
        CHECK(def.input_schema["required"] == nlohmann::json::array({"task", "agent_preset"}));
        const std::string text = def.input_schema["properties"]["agent_preset"]["description"];
        CHECK(text.find("Omitted") == std::string::npos);
        CHECK(text.find("one of those listed") != std::string::npos);
    }

    SECTION("an empty allowlist yields no listing and no enum") {
        config.Write("agents/build.md",
                     "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                     "allowed_subagents: []\n---\nbody\n");
        const auto def = registry.Resolve("build").tool_definition_overrides.at("spawn_subagent");
        CHECK(def.description.find("Available presets") == std::string::npos);
        CHECK_FALSE(def.input_schema["properties"]["agent_preset"].contains("enum"));
        // Its own preset is not allowed either, so no default: required. (The
        // loop withholds the tool from such a preset; this pins the builder.)
        CHECK(def.input_schema["required"] == nlohmann::json::array({"task", "agent_preset"}));
    }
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
    CHECK(registry.Resolve("build", project_root, &preset).model_ref.str() ==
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
                 "  - tools-bash: allow\n"
                 "  - tools-fs:\n"
                 "      edit: allow\n"
                 "      out_of_workdir: allow\n"
                 "      read: deny\n"  // AlwaysDeny -- narrowing, must survive the clamp
                 "---\nProject preset.\n");
    // The operator's OWN global preset, with the identical widening: fully
    // trusted, must resolve exactly as written (contrast case).
    config.Write("agents/trusted.md",
                 "---\nname: trusted\nmodel: openai-main/gpt-4o-mini\n"
                 "plugins:\n  - tools-bash: allow\n---\nGlobal preset.\n");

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
                 "---\nname: big\n---\n" + std::string(common::kMaxConfigFileBytes + 1, 'x'));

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

TEST_CASE("AgentPresetRegistry: plugins: expands to the plugins' tools beside tools",
          "[agent_preset_registry][plugins]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/grouped.md",
                 "---\nname: grouped\nmodel: openai-main/gpt-4o-mini\n"
                 "tools: [ask_user, memory_get]\n"
                 "plugins: [memory, tools-fs, not-loaded]\n---\nGrouped.\n");

    ToolPermissionKeys tools;
    tools.all = {"ask_user", "edit", "memory_get", "memory_search", "memory_store", "read"};
    tools.by_plugin = {{"memory", {"memory_get", "memory_search", "memory_store"}},
                       {"tools-fs", {"edit", "read"}},
                       {"tool-ask", {"ask_user"}}};
    AgentPresetRegistry registry(config.dir,
                                 config::LoadSettingsConfig(config.dir / "settings.json"), tools);

    // tools first, verbatim; each group's keys after, deduped (memory_get
    // is named both ways); a plugin that is not loaded contributes nothing.
    CHECK(registry.Resolve("grouped").tools ==
          std::vector<std::string>{"ask_user", "memory_get", "memory_search", "memory_store",
                                   "edit", "read"});
    // A preset without plugins: is untouched.
    CHECK(registry.Resolve("build").tools.empty());
}

TEST_CASE("AgentPresetRegistry: a plugin's implied tools join the allowed list by permission key",
          "[agent_preset_registry][plugins]") {
    TempConfigDir config;
    config.WriteDefaults();
    config.Write("agents/finisher.md",
                 "---\nname: finisher\nmodel: openai-main/gpt-4o-mini\n"
                 "tools: [read, done]\n---\nFinish.\n");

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
    CHECK(finisher.tools == std::vector<std::string>{"read", "done", "finish", "shared.fail"});
    CHECK(finisher.implied_tools == std::vector<std::string>{"done", "finish", "shared.fail"});
    // Another preset gets nothing implied.
    CHECK(registry.Resolve("build").tools.empty());
    CHECK(registry.Resolve("build").implied_tools.empty());

    // The loader's bookkeeping covers it: named, and rolled back.
    CHECK(extensions.OwnedBy("shared") == std::vector<std::string>{"implied tools"});
    extensions.RemoveByAttribution("shared");
    CHECK(extensions.implied().empty());
}

TEST_CASE("AgentPresetRegistry: a subagent's plugins: group is still clamped by its parent",
          "[agent_preset_registry][plugins]") {
    // Groups expand at resolve, so the spawn-time intersection sees two plain
    // lists: a child naming the whole memory group under a parent that allows
    // only memory_search gets memory_search alone.
    const std::vector<std::string> parent = {"read", "memory_search"};
    const std::vector<std::string> child_expanded = {"memory_get", "memory_search",
                                                     "memory_store"};
    CHECK(intersect_allowed(parent, child_expanded) ==
          std::vector<std::string>{"memory_search"});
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

TEST_CASE("AgentPresetRegistry: a cached preset follows a refreshed listing's window",
          "[agent_preset_registry][discover][regression]") {
    // A preset built from a listed model was cached for good, so a refresh's
    // new window never reached a later session on the same preset.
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
    CHECK(registry.Resolve("build").context_window_tokens == 1000);  // cached, still right
    window = 2000;
    (void)catalog.RefreshDiscovery();
    CHECK(registry.Resolve("build").context_window_tokens == 2000);
}
