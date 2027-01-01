#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "fakes.hpp"
#include "minimal/llm/token_counter.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/common/config_paths.hpp"
#include "commands_core_fixture.hpp"
#include "minimal/config/config_bundle.hpp"
#include "minimal/startup/sanity_check.hpp"
#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "sdk_tools.hpp"
#include "skill_registry.hpp"
#include "skills_model.hpp"
#include "minimal/plugins/name_resolution.hpp"
#include "minimal/tools/tool_source.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace minimal::testing;
using config::CheckResult;
using config::CheckSeverity;
using startup::StartupSanityCheck;

namespace {

// RAII env override (same convention as the other config tests): DataDir() is
// resolved when the check RUNS, so scoping it per test keeps every database the
// check opens inside the temp dir.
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

void WriteFile(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    out << content;
}

// A configuration that passes every check: the baseline each broken fixture is
// one mutation away from.
void WriteGoodConfig(const std::filesystem::path& dir) {
    WriteFile(dir / "settings.json",
              R"({"default_agent_preset":"build","default_model":"fixture-main/test-model"})");
    WriteFile(dir / "providers.json",
              R"({"providers":{"fixture-main":{"backend":"fixture",)"
              R"("url":"http://localhost:1/v1","models":{"test-model":{}}}}})");
    WriteFile(dir / "agents/build.md",
              "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
              "  tools-bash: {enabled_tools: [bash]}\n---\nYou are a test preset.\n");
    WriteFile(dir / "prompts/compression.md", "# compression\nSummarize the earlier messages.\n");
    WriteFile(dir / "prompts/compression-structured.md", "Call record_summary.\n");
}

struct Fixture {
    TempDir tmp;
    std::filesystem::path config_dir = tmp.path() / "config";
    // XDG_DATA_HOME itself, and what DataDir() resolves to beneath it -- the
    // check under test calls common::DataDir(), so the fixture must mirror its
    // resolution rather than pretend to be it.
    std::filesystem::path xdg_data = tmp.path() / "xdg";
    std::filesystem::path data_dir = xdg_data / "minimal";
    tools::ToolRegistry tool_registry;
    llm::ProviderFactoryRegistry provider_factories;
    llm::ModelCatalogRegistry model_catalogs;
    agent::CompactionStrategyRegistry compaction_strategies;
    // Wired only by the tests about token counters (null: not offered).
    llm::TokenCounterRegistry* token_counters = nullptr;
    plugins::ServiceRegistry service_registry;
    tools::ToolSourceRegistry tool_sources;
    tools::PermissionModelRegistry permission_models;
    agent::PresetExtensionRegistry preset_extensions;
    hooks::HookDispatcher hook_dispatcher{common::DefaultLogger()};
    // plugin name -> its plugins.d "permissions" slice, as PluginLoader lifts
    // them out (SanityCheckInputs::operator_permission_slices).
    nlohmann::json operator_slices = nlohmann::json::object();
    // plugin -> the spec its registered tools are governed by, registered
    // into permission_models when the inputs are built: one spec per plugin,
    // however many tools it registers.
    std::map<std::string, tools::PermissionSpec> specs;
    bool specs_registered = false;
    // The plugins the registrations above came from (Loaded).
    std::vector<plugins::PluginRecord> records;

    Fixture() {
        std::filesystem::create_directories(config_dir);
        std::filesystem::create_directories(data_dir);
        provider_factories.Register("fixture", [](const llm::ProviderConfig&) {
            return std::make_unique<FakeLlmProvider>();
        });
    }

    void Write(const std::string& rel, const std::string& content) { WriteFile(config_dir / rel, content); }

    // One tool registration under a plugin attribution -- the shape the loader
    // produces, which is what collision detection and permission keys feed on.
    // `governed`: the plugin also declares the tool in its permission spec,
    // as every bundled plugin does; an ungoverned tool draws the "every call
    // to it asks" warning.
    void RegisterTool(const std::string& plugin, const std::string& name, bool governed = true) {
        tool_registry.SetAttribution(plugin);
        tool_registry.Register(std::make_unique<FakeTool>(name));
        tool_registry.ClearAttribution();
        Loaded(plugin).registered["tool"].push_back(name);
        if (governed) Govern(plugin, name);
    }

    void Govern(const std::string& plugin, const std::string& name) {
        specs[plugin].tools.push_back({name, tools::PermissionMode::Ask});
    }

    // A loaded plugin's record, as the loader leaves it: RunChecks passes
    // these when a test gives no records of its own.
    plugins::PluginRecord& Loaded(const std::string& plugin) {
        for (auto& record : records) {
            if (record.name == plugin) return record;
        }
        plugins::PluginRecord record;
        record.file = plugin + ".so";
        record.name = plugin;
        record.status = plugins::LoadStatus::Loaded;
        records.push_back(std::move(record));
        return records.back();
    }

    // A per-preset state binder registered by `plugin`, as its preset
    // extensions window attributes it.
    void AddBinder(const std::string& plugin, agent::PresetStateBinder bind) {
        preset_extensions.SetAttribution(plugin);
        preset_extensions.SetStateBinder(std::move(bind));
        preset_extensions.ClearAttribution();
    }

    // A tool source registered by `plugin`, as its loader window attributes it.
    void AddSource(const std::string& plugin, const std::string& name,
                   std::shared_ptr<tools::ToolSource> source) {
        tool_sources.SetAttribution(plugin);
        tool_sources.Register(name, std::move(source));
        tool_sources.ClearAttribution();
        (void)Loaded(plugin);
    }

    // One service registration under a plugin attribution -- the shape the
    // loader produces for minimal_plugin_register_services.
    void ProvideService(const std::string& plugin, const std::string& name) {
        static int dummy;  // identity only; nothing calls through it here
        service_registry.SetAttribution(plugin);
        service_registry.Provide(name, &dummy);
        service_registry.ClearAttribution();
    }

    startup::SanityCheckInputs Inputs(const std::vector<plugins::PluginRecord>& records,
                                     const std::map<std::string, std::string>& aliases,
                                     commands::CommandRegistry* command_registry,
                                     tools::PermissionAdvisorRegistry* advisors = nullptr,
                                     plugins::ServiceRegistry* services = nullptr) {
        // ApplyAliases runs after ALL registration, as it does in main.
        tool_registry.ApplyAliases(aliases);
        if (!specs_registered) {
            specs_registered = true;
            for (const auto& [plugin, spec] : specs) {
                permission_models.SetAttribution(plugin);
                permission_models.RegisterSpec(spec);
                permission_models.ClearAttribution();
            }
        }
        auto resolution =
            plugins::ResolveRegistrationNames(tool_registry, aliases, command_registry, services);
        plugins::PluginConfig plugin_config;
        plugin_config.aliases = aliases;
        plugins::HostRegistries registries;
        registries.tools = &tool_registry;
        registries.providers = &provider_factories;
        registries.commands = command_registry;
        registries.permission_advisors = advisors;
        registries.services = services;
        registries.model_catalogs = &model_catalogs;
        registries.compaction_strategies = &compaction_strategies;
        registries.token_counters = token_counters;
        registries.hooks = &hook_dispatcher;
        registries.tool_sources = &tool_sources;
        registries.permission_models = &permission_models;
        registries.preset_extensions = &preset_extensions;
        return startup::SanityCheckInputs{config_dir, records, plugin_config, resolution,
                                          registries, operator_slices};
    }
};

std::vector<CheckResult> RunChecks(Fixture& f,
                                   const std::vector<plugins::PluginRecord>& records = {},
                                   const std::map<std::string, std::string>& aliases = {},
                                   commands::CommandRegistry* commands = nullptr,
                                   tools::PermissionAdvisorRegistry* advisors = nullptr,
                                   const config::ProviderConfigExtensions* extensions = nullptr) {
    // The fixture's service registry is passed always: it is empty unless a
    // test populates it, which is also the shape main() sees for every other
    // registry.
    // What main() does: load, validate, then open the database (main skips
    // that step after a Fatal; here it always runs, so its check is testable
    // beside the others) -- every problem in one list.
    const config::ConfigBundle bundle =
        config::LoadConfigBundle(f.config_dir, config::MakeVariantParamsHook(nullptr), extensions);
    std::vector<CheckResult> results = bundle.problems;
    auto validation = StartupSanityCheck(bundle, f.Inputs(records.empty() ? f.records : records,
                                                          aliases, commands, advisors,
                                                          &f.service_registry))
                          .RunAll();
    results.insert(results.end(), validation.begin(), validation.end());
    startup::OpenSessionDatabase(bundle, results);
    return results;
}

std::vector<const CheckResult*> ByCheck(const std::vector<CheckResult>& results, const std::string& name) {
    std::vector<const CheckResult*> out;
    for (const auto& result : results) {
        if (result.check_name == name) out.push_back(&result);
    }
    return out;
}

bool HasFatal(const std::vector<CheckResult>& results) {
    return std::any_of(results.begin(), results.end(),
                       [](const CheckResult& r) { return r.severity == CheckSeverity::Fatal; });
}

plugins::PluginRecord Record(std::filesystem::path file, std::string name, plugins::Provenance provenance,
                             plugins::LoadStatus status, std::string error = {}) {
    plugins::PluginRecord record;
    record.file = std::move(file);
    record.name = std::move(name);
    record.version = "1.0";
    record.abi_tag = "tag";
    record.provenance = provenance;
    record.status = status;
    record.error = std::move(error);
    return record;
}

}  // namespace

// --- Baseline -------------------------------------------------------------------

TEST_CASE("a good configuration passes every check", "[sanity_check]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");

    const auto results = RunChecks(f);

    for (const auto& result : results) {
        FAIL("unexpected check result: " << result.check_name << ": " << result.message);
    }
    CHECK(results.empty());
}

// --- config_parse ----------------------------------------------------------------

TEST_CASE("each core config file must parse, and a broken one is fatal", "[sanity_check][config_parse]") {
    for (const char* file : {"settings.json", "providers.json"}) {
        Fixture f;
        WriteGoodConfig(f.config_dir);
        ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
        f.Write(file, "{ not json");

        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "config_parse");
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]->severity == CheckSeverity::Fatal);
        CHECK(hits[0]->message.find(file) != std::string::npos);
    }
}

TEST_CASE("a re-completed bundle drops the first completion's problems, not the settings'",
          "[sanity_check][config_parse]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    f.Write("providers.json", "{ not json");
    config::ConfigBundle bundle = config::LoadSettingsBundle(f.config_dir);
    REQUIRE(bundle.problems.empty());
    config::LoadRestOfConfigBundle(bundle, f.config_dir, config::MakeVariantParamsHook(nullptr),
                                   nullptr);
    REQUIRE(bundle.problems.size() == 1);

    WriteGoodConfig(f.config_dir);
    config::LoadRestOfConfigBundle(bundle, f.config_dir, config::MakeVariantParamsHook(nullptr),
                                   nullptr);
    CHECK(bundle.providers_loaded);
    CHECK(bundle.problems.empty());

    // A settings failure is not the rest's to drop.
    f.Write("settings.json", "{ not json");
    config::ConfigBundle broken = config::LoadSettingsBundle(f.config_dir);
    REQUIRE(broken.problems.size() == 1);
    config::LoadRestOfConfigBundle(broken, f.config_dir, config::MakeVariantParamsHook(nullptr),
                                   nullptr);
    config::LoadRestOfConfigBundle(broken, f.config_dir, config::MakeVariantParamsHook(nullptr),
                                   nullptr);
    CHECK(broken.problems.size() == 1);
}

TEST_CASE("a loaded plugin's reported config warnings print under its name",
          "[sanity_check][plugin_warnings]") {
    // The mcp plugin validates its own mcps.json/channels.json and reports
    // problems through PluginRegistrationContext::report_warning; the check
    // prints them beside core's findings, never as fatal.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    auto record = Record("mcp.so", "mcp", plugins::Provenance::Bundled, plugins::LoadStatus::Loaded);
    record.warnings = {"mcps.json: not valid JSON; nothing from it is configured"};
    auto failed = Record("x.so", "x", plugins::Provenance::User, plugins::LoadStatus::OpenFailed,
                         "image not found");
    failed.warnings = {"never printed: the plugin did not load"};

    const auto results = RunChecks(f, {record, failed});
    const auto hits = ByCheck(results, "mcp");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("mcps.json") != std::string::npos);
    CHECK(ByCheck(results, "x").empty());
}

// --- usable_provider ---------------------------------------------------------------

TEST_CASE("no usable provider entry is fatal; a bad kind alone is a warning", "[sanity_check][usable_provider]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    // The only entry names a kind no loaded plugin registers.
    f.Write("providers.json",
            R"({"providers":{"ghost":{"backend":"anthropic",)"
            R"("url":"http://localhost:1/v1","models":{"m":{}}}}})");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "usable_provider");
    REQUIRE(hits.size() == 2);
    CHECK(hits[0]->severity == CheckSeverity::Warning);   // names the entry and the kind
    CHECK(hits[0]->message.find("anthropic") != std::string::npos);
    CHECK(hits[1]->severity == CheckSeverity::Fatal);     // nothing usable remains
}

TEST_CASE("an entry for a disabled backend plugin warns once and the rest serve",
          "[sanity_check][usable_provider][regression]") {
    // Its keys are the missing plugin's, so they are not parsed: the file
    // loads, the entry is unavailable, and the check names it once.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("providers.json",
            R"({"providers":{"fixture-main":{"backend":"fixture","url":"http://localhost:1/v1",)"
            R"("models":{"test-model":{}}},)"
            R"("claude":{"backend":"anthropic","url":"http://localhost:1/v1",)"
            R"("models":{"m":{"thinking":{"budget_tokens":1024}}}}}})");
    config::ProviderConfigExtensions extensions;
    extensions.SetLoadedBackends(f.provider_factories.kinds());

    const auto results = RunChecks(f, {}, {}, nullptr, nullptr, &extensions);
    CHECK(ByCheck(results, "config_parse").empty());
    CHECK_FALSE(HasFatal(results));
    const auto hits = ByCheck(results, "usable_provider");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("'claude'") != std::string::npos);
    CHECK(hits[0]->message.find("'anthropic'") != std::string::npos);
    CHECK(hits[0]->message.find("unavailable") != std::string::npos);
}

TEST_CASE("a default_model naming no configured model warns and falls back",
          "[sanity_check][presets]") {
    // A set-but-broken default is a typo worth naming; new sessions fall back
    // to the only model, or ask -- so it warns, never blocks.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("settings.json", R"({"default_agent_preset":"build","default_model":"ghost/nope"})");

    const auto results = RunChecks(f);
    CHECK(ByCheck(results, "usable_provider").empty());
    const auto hits = ByCheck(results, "presets");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("ghost/nope") != std::string::npos);
}

TEST_CASE("compaction_keep_recent_tokens at or above a fixed trigger warns",
          "[sanity_check][compaction_keep_recent]") {
    // THE BUG this guards against: keep_recent_tokens >= the resolved
    // trigger makes the cut selector's own token-budget walk cover the
    // whole working set every time it fires, degrading auto-compaction
    // into silent per-turn tool-result elision (agent_loop_test.cpp covers
    // the runtime half of the same fix). Only FixedTokens is checkable
    // here -- PercentOfWindow/WindowBuffer resolve against a session's
    // model, unknown at startup.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("settings.json",
            R"({"default_agent_preset":"build","compaction":{)"
            R"("context_compaction_trigger":{"tokens":1000},)"
            R"("compaction_keep_recent_tokens":1000}})");

    const auto results = RunChecks(f);

    const auto keep_recent = ByCheck(results, "compaction_keep_recent_tokens");
    REQUIRE(keep_recent.size() == 1);
    CHECK(keep_recent.front()->severity == CheckSeverity::Warning);
}

TEST_CASE("compaction_keep_recent_tokens below a fixed trigger produces no finding",
          "[sanity_check][compaction_keep_recent]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("settings.json",
            R"({"default_agent_preset":"build","compaction":{)"
            R"("context_compaction_trigger":{"tokens":10000},)"
            R"("compaction_keep_recent_tokens":1000}})");

    const auto results = RunChecks(f);
    CHECK(ByCheck(results, "compaction_keep_recent_tokens").empty());
}

TEST_CASE("compaction.compaction_model is shape- and resolution-checked at startup",
          "[sanity_check][usable_provider][compaction_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");

    // A resolvable reference is silent.
    {
        f.Write("settings.json",
                R"({"default_agent_preset":"build",
                    "compaction":{"compaction_model":"fixture-main/test-model"}})");
        const auto results = RunChecks(f);
        CHECK(ByCheck(results, "compaction_model").empty());
    }
    // A malformed reference warns.
    {
        f.Write("settings.json",
                R"({"default_agent_preset":"build",
                    "compaction":{"compaction_model":"no-slash-at-all"}})");
        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "compaction_model");
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]->severity == CheckSeverity::Warning);
        CHECK(hits[0]->message.find("no-slash-at-all") != std::string::npos);
    }
    // A well-shaped reference to nothing in providers.json warns.
    {
        f.Write("settings.json",
                R"({"default_agent_preset":"build",
                    "compaction":{"compaction_model":"fixture-main/ghost"}})");
        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "compaction_model");
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]->severity == CheckSeverity::Warning);
        CHECK(hits[0]->message.find("fixture-main/ghost") != std::string::npos);
    }
}

TEST_CASE("fallback_models entries are resolution-checked at startup",
          "[sanity_check][fallback_models]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("providers.json",
            R"({"providers":{"fixture-main":{"backend":"fixture",)"
            R"("url":"http://localhost:1/v1","models":{"test-model":{},"spare":{}}}}})");

    // A resolvable entry is silent.
    {
        f.Write("settings.json",
                R"({"default_agent_preset":"build","default_model":"fixture-main/test-model",
                    "fallback_models":["fixture-main/spare"]})");
        CHECK(ByCheck(RunChecks(f), "fallback_models").empty());
    }
    // An entry naming nothing warns, naming it; so does the default model,
    // which a turn on it would skip.
    {
        f.Write("settings.json",
                R"({"default_agent_preset":"build","default_model":"fixture-main/test-model",
                    "fallback_models":["fixture-main/ghost","fixture-main/test-model"]})");
        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "fallback_models");
        REQUIRE(hits.size() == 2);
        CHECK(hits[0]->severity == CheckSeverity::Warning);
        CHECK(hits[0]->message.find("fixture-main/ghost") != std::string::npos);
        CHECK(hits[1]->severity == CheckSeverity::Warning);
        CHECK(hits[1]->message.find("default model") != std::string::npos);
    }
}

TEST_CASE("two plugins registering one provider kind warns", "[sanity_check][provider_kinds]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    std::vector<plugins::PluginRecord> records = {
        Record("a.so", "plugin-a", plugins::Provenance::User, plugins::LoadStatus::Loaded),
        Record("b.so", "plugin-b", plugins::Provenance::User, plugins::LoadStatus::Loaded)};
    records[0].registered["provider"] = {"fixture"};
    records[1].registered["provider"] = {"fixture"};

    const auto results = RunChecks(f, records);
    const auto hits = ByCheck(results, "provider_kinds");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("plugin-a") != std::string::npos);
    CHECK(hits[0]->message.find("plugin-b") != std::string::npos);
}

TEST_CASE("two plugins registering one model catalog warns", "[sanity_check][provider_catalogs]") {
    // Track N: catalogs share the provider kind string but are a separate
    // namespace -- which plugin's catalog answers "discover": true must be loud.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    std::vector<plugins::PluginRecord> records = {
        Record("a.so", "plugin-a", plugins::Provenance::User, plugins::LoadStatus::Loaded),
        Record("b.so", "plugin-b", plugins::Provenance::User, plugins::LoadStatus::Loaded)};
    records[0].registered["catalog"] = {"fixture"};
    records[1].registered["catalog"] = {"fixture"};

    const auto results = RunChecks(f, records);
    const auto hits = ByCheck(results, "provider_catalogs");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("plugin-a") != std::string::npos);
    CHECK(hits[0]->message.find("plugin-b") != std::string::npos);
}

// --- discover-entries (track N) ----------------------------------------------------
//
// The check is STRUCTURAL: which plugins registered what, never a live probe --
// discovery is fetched lazily at first resolve, never at startup.

// A config whose only provider is a discover-entry, and whose preset names a
// model the catalog (not the file) defines.
void WriteDiscoverConfig(const std::filesystem::path& dir, const char* backend = "fixture") {
    WriteFile(dir / "settings.json",
              R"({"default_agent_preset":"build","default_model":"disc/some-model"})");
    WriteFile(dir / "providers.json",
              std::string(R"({"providers":{"disc":{"backend":")") + backend +
                          R"(","url":"http://localhost:1/v1","discover":true}}})");
    WriteFile(dir / "agents/build.md",
              "---\nname: build\nmodel: disc/some-model\nplugins:\n"
              "  tools-bash: {enabled_tools: [bash]}\n---\nYou are a test preset.\n");
    WriteFile(dir / "prompts/compression.md", "# compression\nSummarize the earlier messages.\n");
    WriteFile(dir / "prompts/compression-structured.md", "Call record_summary.\n");
}

class FakeCatalog : public llm::ModelCatalog {
public:
    std::vector<llm::DiscoveredModel> List(const llm::ProviderConfig&) const override {
        return {{"some-model", 8192, nlohmann::json::object(), std::nullopt}};
    }
};

TEST_CASE("a discover-only provider with a registered catalog is usable and silent",
          "[sanity_check][usable_provider][discover]") {
    Fixture f;
    WriteDiscoverConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.model_catalogs.Register("fixture", std::make_shared<FakeCatalog>());

    const auto results = RunChecks(f);
    // The backend is registered and the catalog exists; the one finding is the
    // heads-up that default_model is unverifiable without a network call.
    REQUIRE(results.size() == 1);
    CHECK(results[0].severity == CheckSeverity::Warning);
    CHECK(results[0].message.find("cannot verify") != std::string::npos);
}

TEST_CASE("a discover-entry whose backend registers no catalog warns",
          "[sanity_check][usable_provider][discover]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    // Has a static model (so the entry itself is usable) but no catalog exists.
    f.Write("providers.json",
            R"({"providers":{"disc":{"backend":"fixture",)"
            R"("url":"http://localhost:1/v1","discover":true,"models":{"m":{}}}}})");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "usable_provider");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("model catalog") != std::string::npos);
    CHECK(hits[0]->message.find("disc") != std::string::npos);
}

TEST_CASE("a static model the picker filters out still counts as usable",
          "[sanity_check][usable_provider][discover][regression]") {
    // Review: the check walked the picker's listing, which a blacklist
    // narrows, so an entry whose static models were all filtered (resolution
    // ignores filters) read as discover-only: a false Fatal.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("providers.json",
            R"({"providers":{"disc":{"backend":"fixture",)"
            R"("url":"http://localhost:1/v1","discover":true,"models":{"m":{}},)"
            R"("blacklist":["m"]}}})");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "usable_provider");
    CHECK(std::none_of(hits.begin(), hits.end(), [](const auto* hit) {
        return hit->severity == CheckSeverity::Fatal;
    }));
}

TEST_CASE("a discover-only provider with no catalog leaves nothing usable",
          "[sanity_check][usable_provider][discover]") {
    // It counted as usable before its catalog was checked: only a warning,
    // though no model could ever resolve.
    Fixture f;
    WriteDiscoverConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "usable_provider");
    REQUIRE_FALSE(hits.empty());
    CHECK(std::any_of(hits.begin(), hits.end(), [](const auto* hit) {
        return hit->severity == CheckSeverity::Fatal &&
               hit->message.find("no usable model") != std::string::npos &&
               hit->message.find("model catalog") != std::string::npos;
    }));
}

TEST_CASE("a compaction model under a discover-entry is unverified, not unset",
          "[sanity_check][usable_provider][discover]") {
    // The subagents plugin's default_model is its own config check's
    // (ModelRefProblem), not this one's.
    Fixture f;
    WriteDiscoverConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.model_catalogs.Register("fixture", std::make_shared<FakeCatalog>());
    f.Write("settings.json",
            R"({"default_agent_preset":"build","default_model":"disc/some-model",
                "compaction":{"compaction_model":"disc/other-model"}})");
    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "compaction_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->message.find("cannot verify") != std::string::npos);
    CHECK(hits[0]->message.find("resolves to nothing") == std::string::npos);
}

TEST_CASE("a discover-only provider with an unregistered backend is fatal",
          "[sanity_check][usable_provider][discover]") {
    Fixture f;
    WriteDiscoverConfig(f.config_dir, /*backend=*/"anthropic");
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.model_catalogs.Register("anthropic", std::make_shared<FakeCatalog>());  // catalog, not backend

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "usable_provider");
    REQUIRE(hits.size() == 3);
    CHECK(hits[0]->severity == CheckSeverity::Warning);  // names the entry and the kind
    CHECK(hits[0]->message.find("discovery") != std::string::npos);
    CHECK(hits[1]->severity == CheckSeverity::Fatal);    // nothing usable remains
    CHECK(hits[2]->message.find("cannot verify") != std::string::npos);  // default_model
}

TEST_CASE("a default_model under a discover-entry warns as unverified, not unresolvable",
          "[sanity_check][usable_provider][discover]") {
    Fixture f;
    WriteDiscoverConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.model_catalogs.Register("fixture", std::make_shared<FakeCatalog>());
    // The model names nothing static -- only the catalog would know, and the
    // check never probes -- but a typo here is exactly as likely as a typo in
    // a static reference, so this still warns; it must not say "matches no
    // configured model" (that would be wrong: it may resolve fine at first
    // use) and must not be Fatal (unverifiable, not confirmed broken).
    f.Write("settings.json", R"({"default_agent_preset":"build","default_model":"disc/other"})");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "usable_provider");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("disc/other") != std::string::npos);
    CHECK(hits[0]->message.find("matches no configured model") == std::string::npos);
    CHECK(ByCheck(results, "presets").empty());
}

// --- presets -----------------------------------------------------------------------

TEST_CASE("a cold start with no presets is fatal", "[sanity_check][presets]") {
    Fixture f;
    // Everything except agents/: the bare minimum a fresh install has.
    f.Write("settings.json", R"({})");
    f.Write("providers.json",
            R"({"providers":{"fixture-main":{"backend":"fixture",)"
            R"("url":"http://localhost:1/v1","models":{"m":{}}}}})");
    f.Write("prompts/compression.md", "# compression\nSummarize.\n");
    f.Write("prompts/compression-structured.md", "Call record_summary.\n");
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "presets");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("no agent preset") != std::string::npos);
}

TEST_CASE("broken defaults warn and fall back; unset defaults are silent",
          "[sanity_check][presets]") {
    // A default_agent_preset naming a missing file.
    {
        Fixture f;
        WriteGoodConfig(f.config_dir);
        ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
        f.Write("settings.json", R"({"default_agent_preset":"ghost"})");

        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "presets");
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]->severity == CheckSeverity::Warning);
        CHECK(hits[0]->message.find("ghost") != std::string::npos);
        CHECK_FALSE(HasFatal(results));
    }
    // A default_model naming nothing.
    {
        Fixture f;
        WriteGoodConfig(f.config_dir);
        ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
        f.Write("settings.json",
                R"({"default_agent_preset":"build","default_model":"no-such/model"})");

        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "presets");
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]->severity == CheckSeverity::Warning);
        CHECK(hits[0]->message.find("no-such/model") != std::string::npos);
        CHECK_FALSE(HasFatal(results));
    }
    // Neither set: the only preset / model is used, or the client asks.
    {
        Fixture f;
        WriteGoodConfig(f.config_dir);
        ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
        f.Write("settings.json", "{}");
        CHECK(ByCheck(RunChecks(f), "presets").empty());
    }
    // A preset's own unresolvable `model:` only affects it as a child
    // session: a warning, never fatal -- children fall back.
    {
        Fixture f;
        WriteGoodConfig(f.config_dir);
        ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
        f.Write("agents/build.md", "---\nname: build\nmodel: no-such/model\n---\nBody.\n");

        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "presets");
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]->severity == CheckSeverity::Warning);
        CHECK(hits[0]->message.find("child-session model") != std::string::npos);
        CHECK_FALSE(HasFatal(results));
    }
}

TEST_CASE("a broken non-default preset warns", "[sanity_check][presets]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    // A malformed model reference. `provider` used to be required and its
    // absence was the break here; a preset may now legally omit `model` and take
    // settings.default_model, so the broken case is one that names a model
    // WRONGLY rather than not at all.
    f.Write("agents/broken.md", "---\nname: broken\nmodel: no-slash-here\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "presets");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("broken.md") != std::string::npos);
    CHECK_FALSE(HasFatal(results));
}

TEST_CASE("an absent compression prompt is loud", "[sanity_check][presets]") {
    // The default prompt: absence degrades every session's compaction silently.
    {
        Fixture f;
        WriteGoodConfig(f.config_dir);
        ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
        std::filesystem::remove(f.config_dir / "prompts" / "compression.md");

        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "presets");
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]->severity == CheckSeverity::Warning);
        CHECK(hits[0]->message.find("compression.md") != std::string::npos);
    }
    // A preset override pointing at a missing file. The frontmatter value is
    // the stem -- ".md" is appended by the resolver (see ResolveUncached).
    {
        Fixture f;
        WriteGoodConfig(f.config_dir);
        ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
        f.Write("agents/build.md",
                "---\nname: build\nmodel: fixture-main/test-model\ncompression_prompt: custom\n---\nBody.\n");

        const auto results = RunChecks(f);
        const auto hits = ByCheck(results, "presets");
        REQUIRE(hits.size() == 1);
        CHECK(hits[0]->message.find("custom.md") != std::string::npos);
    }
}

// --- directories / session_db ---------------------------------------------------------

TEST_CASE("an unwritable data dir is fatal", "[sanity_check][directories]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    // POSIX stat/chmod: this libc++ ships no std::filesystem::permissions query
    // overload, only the setters.
    struct stat st;
    REQUIRE(::stat(f.data_dir.c_str(), &st) == 0);
    const auto previous_mode = st.st_mode;
    REQUIRE(::chmod(f.data_dir.c_str(), 0555) == 0);  // drop owner write

    const auto results = RunChecks(f);
    REQUIRE(::chmod(f.data_dir.c_str(), previous_mode) == 0);  // restore before TempDir teardown

    const auto hits = ByCheck(results, "directories");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("data dir") != std::string::npos);
}

TEST_CASE("a database newer than the binary is fatal", "[sanity_check][session_db]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    // Hand-craft a database claiming schema version 99 (same pattern as the
    // session-store migration test).
    const auto db_path = f.data_dir / "sessions.db";
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(db_path.string().c_str(), &raw) == SQLITE_OK);
    REQUIRE(sqlite3_exec(raw, "PRAGMA user_version = 99;", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(raw);

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "session_db");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("99") != std::string::npos);
}

// --- plugins ---------------------------------------------------------------------------

TEST_CASE("bundled plugin failures are fatal, user failures warn", "[sanity_check][plugins]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    std::vector<plugins::PluginRecord> records = {
        Record("tools-fs.so", "tools-fs", plugins::Provenance::Bundled, plugins::LoadStatus::OpenFailed,
               "image not found"),
        Record("custom.so", "custom", plugins::Provenance::User, plugins::LoadStatus::AbiMismatch,
               "built for 'x', host is 'y' -- rebuild the plugin"),
        // A deliberately disabled bundled plugin: the documented replacement flow,
        // not a failure.
        Record("tools-bash.so", "tools-bash", plugins::Provenance::Bundled, plugins::LoadStatus::Disabled),
    };

    const auto results = RunChecks(f, records);
    const auto hits = ByCheck(results, "plugins");
    REQUIRE(hits.size() == 2);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("tools-fs") != std::string::npos);
    CHECK(hits[1]->severity == CheckSeverity::Warning);
    CHECK(hits[1]->message.find("custom") != std::string::npos);
}

// --- name collisions / aliases -----------------------------------------------------------

TEST_CASE("a tool-name collision is fatal and names both plugins", "[sanity_check][name_collisions]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash", /*governed=*/false);
    f.RegisterTool("bash_over_ssh", "bash", /*governed=*/false);

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "name_collisions");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("tools-bash") != std::string::npos);
    CHECK(hits[0]->message.find("bash_over_ssh") != std::string::npos);
}

TEST_CASE("an alias resolves the collision before the check runs", "[sanity_check][name_collisions]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash", /*governed=*/false);
    f.RegisterTool("bash_over_ssh", "bash", /*governed=*/false);

    const auto results = RunChecks(f, {}, {{"bash_over_ssh.bash", "ssh_bash"}});
    CHECK(ByCheck(results, "name_collisions").empty());
    CHECK_FALSE(HasFatal(results));
    // Both implementations are alive under their surface names.
    CHECK(f.tool_registry.Find("bash") != nullptr);
    CHECK(f.tool_registry.Find("ssh_bash") != nullptr);
}

TEST_CASE("a service-name collision is fatal and names both plugins, with no alias escape",
          "[sanity_check][name_collisions]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.ProvideService("tools-bash", "tools-bash.session_state");
    f.ProvideService("bash_over_ssh", "tools-bash.session_state");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "name_collisions");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("service name") != std::string::npos);
    CHECK(hits[0]->message.find("tools-bash") != std::string::npos);
    CHECK(hits[0]->message.find("bash_over_ssh") != std::string::npos);
}

TEST_CASE("a service name shared with a tool name is not a collision",
          "[sanity_check][name_collisions]") {
    // Separate namespaces: services are addressed by code through Find, never
    // by the model or the user, so there is nothing to be ambiguous about.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.ProvideService("tools-bash", "bash");

    const auto results = RunChecks(f);
    CHECK(ByCheck(results, "name_collisions").empty());
    CHECK_FALSE(HasFatal(results));
}

TEST_CASE("a dangling alias warns", "[sanity_check][aliases]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    const auto results = RunChecks(f, {}, {{"no-such-plugin.tool", "x"}});
    const auto hits = ByCheck(results, "aliases");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("no-such-plugin.tool") != std::string::npos);
}

TEST_CASE("an alias into a reserved tool namespace is fatal", "[sanity_check][name_collisions]") {
    // Names under a reserved prefix are a tool group's: the plain tool list
    // never offers them, so the renamed tool would silently vanish.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.tool_registry.SetAttribution("mcp");
    REQUIRE(f.tool_registry.ReserveNamespace("mcp__"));
    f.tool_registry.ClearAttribution();
    f.RegisterTool("tools-bash", "bash");

    const auto results = RunChecks(f, {}, {{"tools-bash.bash", "mcp__bash"}});
    const auto hits = ByCheck(results, "name_collisions");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("tools-bash.bash") != std::string::npos);
    CHECK(hits[0]->message.find("plugin 'mcp'") != std::string::npos);
}

// --- naming model ------------------------------------------------------------------------

TEST_CASE("an enabled_tools name its plugin does not register warns",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash, edti]}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message ==
          "agent preset 'build': plugins: tools-bash: enabled_tools names 'edti', which the "
          "plugin does not register; it offers nothing");
    CHECK(hits[0]->message.find("split") == std::string::npos);
}

TEST_CASE("a malformed plugins.d permissions slice is one fatal finding, not one per preset",
          "[sanity_check][naming_model][regression]") {
    // Checked only inside each preset's resolve: a warning blaming every
    // agents/<preset>.md in turn, then a server whose every session failed.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.operator_slices = {{"tools-bash", {{"bash", "sometimes"}}}};
    f.Write("agents/build.md", "---\nname: build\nmodel: fixture-main/test-model\n---\nBody.\n");
    f.Write("agents/plan.md", "---\nname: plan\nmodel: fixture-main/test-model\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("plugins.d permissions") != std::string::npos);
    CHECK(ByCheck(results, "presets").empty());
}

TEST_CASE("an enabled_tools name 1.2 split warns with the tools that replaced it",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.RegisterTool("checklist", "checklist_set");
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash]}\n  checklist: {enabled_tools: [checklist]}\n"
            "---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->message.find("enabled_tools names 'checklist'") != std::string::npos);
    CHECK(hits[0]->message.find("list checklist_set, checklist_update, checklist_view instead") !=
          std::string::npos);

    // A split that kept the name is missing for its plugin's reason, not the
    // split's: no advice to list the very name that did not resolve.
    Fixture g;
    WriteGoodConfig(g.config_dir);
    g.RegisterTool("tools-bash", "bash");
    g.RegisterTool("tasks", "wait_task");
    g.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash]}\n  tasks: {enabled_tools: [wait_tasks]}\n---\n"
            "Body.\n");
    const auto kept_results = RunChecks(g);
    const auto kept = ByCheck(kept_results, "naming_model");
    REQUIRE(kept.size() == 1);
    INFO(kept[0]->message);
    CHECK(kept[0]->message.find("enabled_tools names 'wait_tasks', which the plugin does not "
                                "register") != std::string::npos);
    CHECK(kept[0]->message.find("split") == std::string::npos);
}

TEST_CASE("a tool listed under another plugin's entry fails that preset, naming the owner",
          "[sanity_check][presets]") {
    // The preset's resolve throws, so the check names it before the first
    // session does.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.RegisterTool("tools-fs", "read");
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-fs: {enabled_tools: [read, bash]}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto presets = ByCheck(results, "presets");
    REQUIRE(presets.size() == 1);
    CHECK(presets[0]->severity == CheckSeverity::Warning);
    CHECK(presets[0]->message.find("agents/build.md") != std::string::npos);
    CHECK(presets[0]->message.find("'bash' belongs to tools-bash, not tools-fs") !=
          std::string::npos);
    // Said once: not also as a name the entry's plugin does not register.
    for (const auto* naming : ByCheck(results, "naming_model")) {
        CHECK(naming->message.find("'bash'") == std::string::npos);
    }
}

TEST_CASE("a malformed preset permission slice is named against its plugin's spec",
          "[sanity_check][presets]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash], permissions: {bash: sometimes}}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto presets = ByCheck(results, "presets");
    REQUIRE(presets.size() == 1);
    CHECK(presets[0]->message.find("agents/build.md") != std::string::npos);
    CHECK(presets[0]->message.find("sometimes") != std::string::npos);
}

TEST_CASE("an operator permissions slice for a plugin that governs no tools warns",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.permission_models.SetAttribution("mcp");
    f.permission_models.Register(mcp::MakeMcpPermissionModel());
    f.permission_models.ClearAttribution();
    // mcp owns a model and tools-bash a spec; tools-webb is a typo.
    f.operator_slices = {{"mcp", {{"default", "ask"}}},
                         {"tools-bash", {{"default", "deny"}}},
                         {"tools-webb", {{"default", "deny"}}}};
    // A preset slice for a plugin that is not loaded expands to nothing --
    // the plugins-entry check names it.
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash]}\n  ghost: {permissions: deny}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 2);
    CHECK(hits[0]->message.find("plugins entry 'ghost'") != std::string::npos);
    CHECK(hits[1]->message ==
          "plugins.d/tools-webb.json: permissions governs no tool -- the plugin has none");
    CHECK(ByCheck(results, "presets").empty());
}

TEST_CASE("a preset's sdk-tools permissions are linted for toolsets never served",
          "[sanity_check][naming_model]") {
    // The model lints the entry's permissions, whatever else the entry says.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Loaded("sdk-tools");
    f.permission_models.SetAttribution("sdk-tools");
    f.permission_models.Register(sdk_tools::MakePermissionModel(
        [] { return std::optional<std::vector<std::string>>(std::vector<std::string>{"calc"}); }));
    f.permission_models.ClearAttribution();
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  sdk-tools: {permissions: {toolsets: {calc: allow, clac: ask}}}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->message.find("agent preset 'build': plugins: sdk-tools: toolset rule 'clac'") !=
          std::string::npos);
}

TEST_CASE("a registered tool no permission spec or model governs warns that it asks",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.RegisterTool("homebrew", "brew", /*governed=*/false);

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message ==
          "tool 'brew' has no permission spec or model in its plugin; every call to it asks");
}

TEST_CASE("a plugin's spec claiming another plugin's tool is fatal",
          "[sanity_check][name_collisions]") {
    // A plugin rules on its OWN tools only (PermissionModelRegistry::
    // ValidateClaims).
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash", /*governed=*/false);
    f.Govern("usurper", "bash");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "name_collisions");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    CHECK(hits[0]->message.find("plugin 'usurper'") != std::string::npos);
    CHECK(hits[0]->message.find("'bash'") != std::string::npos);
}

TEST_CASE("an aliased tool-name collision between two spec-governed plugins is not fatal",
          "[sanity_check][name_collisions]") {
    // The documented escape for two plugins providing one tool name is an
    // alias -- and every bundled plugin declares a permission spec for its
    // tools, so the escape must keep working when both sides govern theirs.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.RegisterTool("bash_over_ssh", "bash");

    const auto results = RunChecks(f, {}, {{"bash_over_ssh.bash", "ssh_bash"}});
    CHECK(ByCheck(results, "name_collisions").empty());
    CHECK_FALSE(HasFatal(results));
}

TEST_CASE("a plugin model lints its own slices: unknown skill names warn",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    // The skills model, not a spec, governs the `skill` tool.
    f.RegisterTool("skills", "skill", /*governed=*/false);
    f.Write("skills/real/SKILL.md", "---\nname: real\ndescription: A skill.\n---\nBody.\n");
    const auto skills = skills::SkillRegistry::Load(f.config_dir);
    f.permission_models.SetAttribution("skills");
    f.permission_models.Register(skills::MakeSkillsPermissionModel(&skills));
    f.permission_models.ClearAttribution();
    f.operator_slices = {{"skills", {{"*", "allow"}, {"gone", "ask"}}}};
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash]}\n  skills: {permissions: [real, ghost-skill]}\n"
            "---\nBody.\n");
    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 2);
    CHECK(hits[0]->message ==
          "plugins.d/skills.json: permissions: skill 'gone' is not a global skill (a "
          "project's skills are found per session)");
    CHECK(hits[1]->message ==
          "agent preset 'build': plugins: skills: skill 'ghost-skill' is not a global skill (a "
          "project's skills are found per session)");
}

TEST_CASE("a contested tool name is its entry's plugin's copy",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    // Two plugins provide "bash", so its permission key is qualified; the
    // good-config preset lists it under tools-bash, which names that copy.
    f.RegisterTool("tools-bash", "bash", /*governed=*/false);
    f.RegisterTool("bash_over_ssh", "bash", /*governed=*/false);

    const auto results = RunChecks(f);
    for (const auto* hit : ByCheck(results, "naming_model")) {
        CHECK(hit->message.find("enabled_tools") == std::string::npos);
    }
    CHECK(ByCheck(results, "presets").empty());
}

namespace {

// A tool source with a fixed member list, for the preset member checks.
class FixedToolSource final : public tools::ToolSource {
public:
    explicit FixedToolSource(std::vector<std::string> members) : members_(std::move(members)) {}
    std::vector<std::string> Members() const override { return members_; }
    std::vector<std::string> MembersFor(const nlohmann::json& options) const override {
        if (options.is_null()) return {};
        return options.at("servers").get<std::vector<std::string>>();
    }
    std::string GroupOf(const std::string& member) const override { return member; }
    bool Activate(const std::string&, std::string&) override { return false; }

private:
    std::vector<std::string> members_;
};

}  // namespace

TEST_CASE("a tool-source member a preset's options name that the source does not know warns",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.AddSource("mcp", "mcp", std::make_shared<FixedToolSource>(std::vector<std::string>{"off"}));
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  mcp: {options: {servers: [ghost-mcp]}}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->message.find("ghost-mcp") != std::string::npos);
}

// A configured member is fine whatever its enabled state -- a disabled MCP
// server is not a config error (the user may enable it later), and
// Members() lists it.
TEST_CASE("a tool-source member the source knows warns nothing",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.AddSource("mcp", "mcp", std::make_shared<FixedToolSource>(std::vector<std::string>{"off"}));
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  mcp: {options: {servers: [off]}}\n---\nBody.\n");

    CHECK(ByCheck(RunChecks(f), "naming_model").empty());
}

TEST_CASE("a preset naming a tool-source plugin that is not loaded warns",
          "[sanity_check][naming_model]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  mcp: {options: {servers: [x]}}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->message.find("plugins entry 'mcp' names no loaded plugin") !=
          std::string::npos);
}

// --- plugin options ------------------------------------------------------------------------

TEST_CASE("options for a loaded plugin produce no finding", "[sanity_check][plugins]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.RegisterTool("tools-python", "python_exec");
    f.AddBinder("tools-python", [](const agent::PresetStateContext&) -> config::PresetState {
        return nullptr;
    });
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash]}\n"
            "  tools-python: {enabled_tools: [], options: {packages: [impacket]}}\n---\nBody.\n");

    const auto results = RunChecks(f);
    CHECK(ByCheck(results, "naming_model").empty());
    CHECK(ByCheck(results, "presets").empty());
}

TEST_CASE("options a loaded plugin refuses, or does not read, warn naming the preset",
          "[sanity_check][plugins][preset_state]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.RegisterTool("tools-python", "python_exec");
    f.RegisterTool("subagents", "spawn_subagent");
    f.AddBinder("tools-python", [](const agent::PresetStateContext& ctx) -> config::PresetState {
        if (ctx.options != nullptr && ctx.options->contains("pakages")) {
            throw std::runtime_error("plugins: tools-python: unknown key 'pakages'");
        }
        return nullptr;
    });
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash]}\n"
            "  tools-python: {enabled_tools: [], options: {pakages: [numpy]}}\n---\nBody.\n");
    f.Write("agents/spawner.md",
            "---\nname: spawner\nmodel: fixture-main/test-model\nplugins:\n"
            "  subagents: {options: {allowed: [build]}}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "presets");
    const auto names = [&hits](const std::string& preset, const std::string& text) {
        return std::any_of(hits.begin(), hits.end(), [&](const CheckResult* hit) {
            return hit->message.find(preset) != std::string::npos &&
                   hit->message.find(text) != std::string::npos;
        });
    };
    CHECK(names("build", "unknown key 'pakages'"));
    CHECK(names("spawner", "plugins: subagents: options: the plugin reads none"));
}

TEST_CASE("options for a plugin that is not loaded warn", "[sanity_check][plugins]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\nplugins:\n"
            "  tools-bash: {enabled_tools: [bash]}\n"
            "  ghost-ns: {enabled_tools: [], options: {key: 1}}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "naming_model");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("plugins entry 'ghost-ns' names no loaded plugin") !=
          std::string::npos);
}

// --- subagent limit ------------------------------------------------------------------------

TEST_CASE("the subagent settings moved out of settings.json are fatal, naming the migration",
          "[sanity_check][subagents]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("settings.json", R"({"default_agent_preset":"build","max_concurrent_subagents":4,
                                 "default_subagent_model":"main/fast"})");
    const auto results = RunChecks(f);
    CHECK(HasFatal(results));
    const auto parse = ByCheck(results, "config_parse");
    REQUIRE(parse.size() == 1);
    const std::string& message = parse[0]->message;
    // The first key that fails names where it went and the command that moves it.
    CHECK(message.find("plugins.d/subagents.json") != std::string::npos);
    CHECK(message.find("--migrate-config") != std::string::npos);
    // The old limit warning is gone with the key.
    CHECK(ByCheck(results, "subagent_limit").empty());
}

// --- The linter property ---------------------------------------------------------------------

TEST_CASE("independent failures all appear in one RunAll result", "[sanity_check][linter]") {
    // THE property: a misconfigured setup yields one complete diagnostic, not a
    // fix-one-rerun-find-the-next loop. A regression to fail-fast would return at
    // the first Fatal and drop everything after it -- so the assertions below
    // require results from checks that run AFTER the first fatal one fires.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("settings.json", "{ not json");  // Fatal, first check to fire
    auto mcp_record =
        Record("mcp.so", "mcp", plugins::Provenance::Bundled, plugins::LoadStatus::Loaded);
    mcp_record.warnings = {"mcps.json entry 'bad': command 'no-such-mcp-binary' does not resolve"};

    std::vector<plugins::PluginRecord> records = {
        mcp_record,
        Record("tools-fs.so", "tools-fs", plugins::Provenance::Bundled, plugins::LoadStatus::OpenFailed,
               "image not found")};  // Fatal, runs after the plugin warnings

    const auto results = RunChecks(f, records);

    CHECK(ByCheck(results, "config_parse").size() == 1);
    CHECK(ByCheck(results, "plugins").size() == 1);
    REQUIRE(HasFatal(results));
    // The warning survives alongside the fatals -- nothing short-circuited.
    const auto mcp = ByCheck(results, "mcp");
    REQUIRE(mcp.size() == 1);
    CHECK(mcp[0]->severity == CheckSeverity::Warning);
}

TEST_CASE("a colliding COMMAND name is fatal and names both plugins",
          "[sanity_check][name_collisions][invariant]") {
    // CROSS-FEATURE: the sanity check predates the command system, so its
    // collision reporter walked tool attributions only -- a command collision
    // would have been reported with an empty claimant list, naming nobody to
    // disable. Tools and commands are separate namespaces, so the kind is part
    // of the answer.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    commands::CommandRegistry registry;
    registry.SetAttribution("plugin-a");
    registry.Register(std::make_unique<testing::ThrowingCommand>());
    registry.ClearAttribution();
    registry.SetAttribution("plugin-b");
    registry.Register(std::make_unique<testing::ThrowingCommand>());
    registry.ClearAttribution();

    const auto results = RunChecks(f, {}, {}, &registry);
    const auto hits = ByCheck(results, "name_collisions");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Fatal);
    INFO(hits[0]->message);
    CHECK(hits[0]->message.find("command name '/boom'") != std::string::npos);
    CHECK(hits[0]->message.find("plugin-a") != std::string::npos);
    CHECK(hits[0]->message.find("plugin-b") != std::string::npos);
}

TEST_CASE("a replaceable command named like a code command warns, naming the holder",
          "[sanity_check][name_collisions]") {
    // commands-md's global files: a user's file must not stop the server, so
    // the code's command keeps the name and the file is left out, reported.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    commands::CommandRegistry registry;
    registry.SetAttribution("plugin-a");
    registry.Register(std::make_unique<testing::ThrowingCommand>());
    registry.ClearAttribution();
    std::vector<std::unique_ptr<commands::Command>> files;
    files.push_back(std::make_unique<testing::ThrowingCommand>());
    (void)registry.OpenReplaceable("commands-md").Replace(std::move(files));

    const auto results = RunChecks(f, {}, {}, &registry);
    const auto hits = ByCheck(results, "name_collisions");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message ==
          "command name '/boom' from plugin 'commands-md' is taken by plugin 'plugin-a', whose "
          "command runs -- rename it, or give it an aliases entry");
    CHECK_FALSE(HasFatal(results));
}

TEST_CASE("a code command registered after a replaceable set was filled warns too",
          "[sanity_check][name_collisions]") {
    // A plugin loaded after commands-md: its command wins the lookup, and
    // the set learns of it only at its next rescan.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());

    commands::CommandRegistry registry;
    std::vector<std::unique_ptr<commands::Command>> files;
    files.push_back(std::make_unique<testing::ThrowingCommand>());
    (void)registry.OpenReplaceable("commands-md").Replace(std::move(files));
    registry.SetAttribution("plugin-late");
    registry.Register(std::make_unique<testing::ThrowingCommand>());
    registry.ClearAttribution();

    const auto results = RunChecks(f, {}, {}, &registry);
    const auto hits = ByCheck(results, "name_collisions");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->severity == CheckSeverity::Warning);
    CHECK(hits[0]->message.find("plugin 'plugin-late'") != std::string::npos);
}

TEST_CASE("an aliases key naming a COMMAND is not reported dangling",
          "[sanity_check][aliases][invariant]") {
    // The routing in ResolveRegistrationNames. Applying every alias as a Tool
    // alias -- as it did when commands did not exist -- makes a perfectly good
    // command alias look like a typo, which is a diagnostic pointing at nothing.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("plugins.json",
            R"({"plugins":[],"aliases":{"plugin-a.boom":"kaboom"}})");

    commands::CommandRegistry registry;
    registry.SetAliases({{"plugin-a.boom", "kaboom"}});
    registry.SetAttribution("plugin-a");
    registry.Register(std::make_unique<testing::ThrowingCommand>());
    registry.ClearAttribution();

    const auto results = RunChecks(f, {}, {{"plugin-a.boom", "kaboom"}}, &registry);
    CHECK(ByCheck(results, "aliases").empty());
    CHECK(ByCheck(results, "name_collisions").empty());
    CHECK(registry.Find("kaboom") != nullptr);
}

// --- advisor ---------------------------------------------------------------------

namespace {

// Minimal answering advisor for the registry-resolution cases.
class StubAdvisor : public tools::PermissionAdvisor {
public:
    std::optional<tools::PermissionResponse> Advise(const tools::PermissionRequest&,
                                                    const tools::AdvisorContext&) override {
        return std::nullopt;  // abstain: these tests never run a tool
    }
};

}  // namespace

TEST_CASE("an advisor naming no loaded plugin warns", "[sanity_check][advisor]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("settings.json",
            R"({"default_agent_preset":"build","default_model":"fixture-main/test-model",)"
            R"("permissions":{"advisor":"auto-approve"}})");

    const auto results = RunChecks(f);

    const auto advisor = ByCheck(results, "advisor");
    REQUIRE(advisor.size() == 1);
    CHECK(advisor.front()->severity == CheckSeverity::Warning);
    CHECK(advisor.front()->message.find("auto-approve") != std::string::npos);
}

TEST_CASE("a configured advisor that resolves produces no finding", "[sanity_check][advisor]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("settings.json",
            R"({"default_agent_preset":"build","default_model":"fixture-main/test-model",)"
            R"("permissions":{"advisor":"auto-approve"}})");

    tools::PermissionAdvisorRegistry advisors;
    advisors.SetAttribution("auto-approve");
    advisors.Register(std::make_shared<StubAdvisor>());
    advisors.ClearAttribution();

    const auto results = RunChecks(f, {}, {}, nullptr, &advisors);
    CHECK(ByCheck(results, "advisor").empty());
}

TEST_CASE("advisor_inherit without an advisor is inert and warned", "[sanity_check][advisor]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("settings.json",
            R"({"default_agent_preset":"build","default_model":"fixture-main/test-model",)"
            R"("permissions":{"advisor_inherit":true}})");

    const auto results = RunChecks(f);

    const auto advisor = ByCheck(results, "advisor");
    REQUIRE(advisor.size() == 1);
    CHECK(advisor.front()->severity == CheckSeverity::Warning);
    CHECK(advisor.front()->message.find("advisor_inherit") != std::string::npos);
}

// --- Compaction strategy (S4) -----------------------------------------------------

TEST_CASE("the default compaction strategy resolves with no compaction_strategies "
         "registry offered at all",
         "[sanity_check][compaction_strategy]") {
    // "summarize" is core's own built-in and resolves even when the registry
    // pointer itself is null (a caller that never wires the seam) -- settings
    // .json's own default names it, so a cold start with no memory.
    // compaction_strategy override must never warn.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");

    const auto results = RunChecks(f);
    CHECK(ByCheck(results, "compaction_strategy").empty());
}

TEST_CASE("a compaction_strategy naming no registered strategy warns",
         "[sanity_check][compaction_strategy]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("settings.json",
            R"({"default_agent_preset":"build","compaction":{"compaction_strategy":"drop-oldest"}})");

    const auto results = RunChecks(f);

    const auto strategy = ByCheck(results, "compaction_strategy");
    REQUIRE(strategy.size() == 1);
    CHECK(strategy.front()->severity == CheckSeverity::Warning);
    CHECK(strategy.front()->message.find("drop-oldest") != std::string::npos);
}

TEST_CASE("a compaction_strategy a plugin registered produces no finding",
         "[sanity_check][compaction_strategy]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("settings.json",
            R"({"default_agent_preset":"build","compaction":{"compaction_strategy":"drop-oldest"}})");

    agent::CompactionStrategy strategy;
    strategy.cut_selector = [](const std::vector<llm::Message>& h, std::int64_t, const agent::MessageTokenCount&) {
        return h.size();
    };
    strategy.summarize = [](std::span<const llm::Message>, llm::LlmProvider&,
                            const agent::CompactionRequest&) -> std::optional<agent::CompactionResult> {
        return std::nullopt;
    };
    f.compaction_strategies.Register("drop-oldest", std::move(strategy));

    const auto results = RunChecks(f);
    CHECK(ByCheck(results, "compaction_strategy").empty());
}

// --- Token counters ----------------------------------------------------------

namespace {

// Serves only the "anthropic" backend, as provider-anthropic's counter does.
class BackendBoundCounter final : public llm::TokenCounter {
public:
    llm::CountBasis Basis() const override { return llm::CountBasis::WholeRequest; }
    std::optional<std::int64_t> Count(const llm::TokenCountInput&) const override { return 1; }
    std::optional<std::string> CheckModel(std::string_view backend,
                                          const llm::ProviderConfig&) const override {
        if (backend == "anthropic") return std::nullopt;
        return "counts only for the anthropic backend, not '" + std::string(backend) + "'";
    }
};

class AnyCounter final : public llm::TokenCounter {
public:
    llm::CountBasis Basis() const override { return llm::CountBasis::Additive; }
    std::optional<std::int64_t> Count(const llm::TokenCountInput&) const override { return 1; }
};

}  // namespace

TEST_CASE("token counters: names nothing registers warn, never refuse",
          "[sanity_check][tokens]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    llm::TokenCounterRegistry counters;
    counters.Register("estimate", std::make_shared<AnyCounter>());
    f.token_counters = &counters;

    SECTION("the shipped default, registered: nothing to say") {
        CHECK(ByCheck(RunChecks(f), "token_counter").empty());
    }
    SECTION("an unregistered default, entry and model: one line each") {
        f.Write("settings.json",
                R"({"default_agent_preset":"build","default_model":"fixture-main/test-model",)"
                R"("tokens":{"counter":"gone"}})");
        f.Write("providers.json",
                R"({"providers":{"fixture-main":{"backend":"fixture","token_counter":"typo",)"
                R"("url":"http://localhost:1/v1","models":{"test-model":{},)"
                R"("other":{"token_counter":"also-typo"}}}}})");
        const auto results = RunChecks(f);
        CHECK_FALSE(HasFatal(results));
        const auto found = ByCheck(results, "token_counter");
        REQUIRE(found.size() == 3);
        CHECK(found[0]->severity == CheckSeverity::Warning);
        CHECK(found[0]->message.find("tokens.counter names 'gone'") != std::string::npos);
        CHECK(found[0]->message.find("loaded: estimate") != std::string::npos);
        CHECK(found[1]->message.find("provider 'fixture-main': token_counter 'typo'") !=
              std::string::npos);
        CHECK(found[2]->message.find("model 'other': token_counter 'also-typo'") !=
              std::string::npos);
    }
    SECTION("a counter that cannot serve the entry's backend says why") {
        counters.Register("anthropic", std::make_shared<BackendBoundCounter>());
        f.Write("providers.json",
                R"({"providers":{"fixture-main":{"backend":"fixture","token_counter":"anthropic",)"
                R"("url":"http://localhost:1/v1","models":{"test-model":{}}}}})");
        const auto results = RunChecks(f);
        const auto found = ByCheck(results, "token_counter");
        REQUIRE(found.size() == 1);
        CHECK(found[0]->message.find("token counter 'anthropic': counts only for the anthropic "
                                     "backend, not 'fixture'") != std::string::npos);
    }
    SECTION("\"\" counts nothing, which is not a problem") {
        f.Write("settings.json",
                R"({"default_agent_preset":"build","default_model":"fixture-main/test-model",)"
                R"("tokens":{"counter":""}})");
        CHECK(ByCheck(RunChecks(f), "token_counter").empty());
    }
}

// --- Hooks (track O) -------------------------------------------------------------

TEST_CASE("a malformed hooks.json is fatal, like settings.json", "[sanity_check][hooks]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("hooks.json", "{ not json ");

    const auto results = RunChecks(f);
    REQUIRE(HasFatal(results));
    const auto config_parse = ByCheck(results, "config_parse");
    REQUIRE(config_parse.size() == 1);
    CHECK(config_parse.front()->message.find("hooks.json") != std::string::npos);
}

TEST_CASE("hooks actions validate against registered points", "[sanity_check][hooks]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");

    f.Write("hooks.json", R"({
      "hooks": [
        {"on": "core.pre_tool_use", "filter": {"tool_name": "bash"}, "command": "exit 0"},
        {"on": "someplugin.gone", "command": "exit 0"},
        {"on": "core.pre_tool_use", "filter": {"input": "x"}, "command": "exit 0"},
        {"on": "core.post_tool_use", "command": "exit 0"}
      ]})");

    const auto results = RunChecks(f);
    const auto hooks = ByCheck(results, "hooks");
    // 4, not 3: core.post_tool_use's action has no filter AND targets an
    // observe-only point -- both are now reported (check_hooks and
    // HookDispatcher::Configure share one warning generator as of Phase 3,
    // closing a prior asymmetry where only Configure reported "no filter").
    REQUIRE(hooks.size() == 4);
    CHECK(hooks[0]->message.find("unknown hook point 'someplugin.gone'") != std::string::npos);
    CHECK(hooks[1]->message.find("does not declare filterable") != std::string::npos);
    CHECK(hooks[2]->message.find("has no filter") != std::string::npos);
    CHECK(hooks[3]->message.find("observe-only point") != std::string::npos);
}

TEST_CASE("a well-formed hooks.json produces no hook warnings", "[sanity_check][hooks]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");

    f.Write("hooks.json", R"({
      "hooks": [ {"on": "core.pre_tool_use", "filter": {"tool_name": "bash"},
                  "command": "~/bin/guard.sh", "timeout_ms": 10000} ]})");

    const auto results = RunChecks(f);
    CHECK(ByCheck(results, "hooks").empty());
}

TEST_CASE("a preset plugins: entry naming no loaded plugin, or one without tools, warns",
          "[sanity_check][naming_model][plugins]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("agents/grouped.md",
            "---\nname: grouped\nmodel: fixture-main/test-model\nplugins:\n  memory: {}\n"
            "  quiet: {}\n  disabled-one: {}\n  typo: {}\n---\nGrouped.\n");
    f.RegisterTool("memory", "memory_search");

    std::vector<plugins::PluginRecord> records = {
        Record("memory.so", "memory", plugins::Provenance::Bundled, plugins::LoadStatus::Loaded),
        Record("quiet.so", "quiet", plugins::Provenance::Bundled, plugins::LoadStatus::Loaded),
        Record("disabled.so", "disabled-one", plugins::Provenance::Bundled,
               plugins::LoadStatus::Disabled)};
    records[0].registered["tool"] = {"memory_search"};
    // The good config's build preset lists bash.
    f.RegisterTool("tools-bash", "bash");
    records.push_back(f.Loaded("tools-bash"));

    const auto results = RunChecks(f, records);
    std::vector<std::string> messages;
    for (const auto* hit : ByCheck(results, "naming_model")) {
        if (hit->message.find("plugins entry") != std::string::npos) {
            CHECK(hit->severity == CheckSeverity::Warning);
            messages.push_back(hit->message);
        }
    }
    const auto mentions = [&](const std::string& needle) {
        return std::count_if(messages.begin(), messages.end(), [&](const std::string& m) {
            return m.find(needle) != std::string::npos;
        });
    };
    CHECK(messages.size() == 3);
    CHECK(mentions("'quiet' registers no tools") == 1);
    CHECK(mentions("'disabled-one' names no loaded plugin") == 1);
    CHECK(mentions("'typo' names no loaded plugin") == 1);
    CHECK(mentions("'memory'") == 0);
}

TEST_CASE("a preset set to disable: true is not an available preset",
          "[sanity_check][presets]") {
    // Regression: a config whose only preset was disabled passed the cold-start
    // check, and every session then failed to resolve it.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.RegisterTool("tools-bash", "bash");
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\ndisable: true\nplugins:\n"
            "  test: {enabled_tools: [nosuchtool]}\n---\nBody.\n");

    const auto results = RunChecks(f);
    const auto presets = ByCheck(results, "presets");
    REQUIRE_FALSE(presets.empty());
    CHECK(std::any_of(presets.begin(), presets.end(), [](const CheckResult* r) {
        return r->severity == CheckSeverity::Fatal &&
               r->message.find("no agent preset") != std::string::npos;
    }));
    // Nor is it linted: its tools entry governs nothing.
    CHECK(ByCheck(results, "naming_model").empty());
}

TEST_CASE("a discover-entry on an unregistered backend is reported once, as a discover-entry",
          "[sanity_check][usable_provider][discover]") {
    // Regression: its static models drew the generic warning first, which
    // suppressed the one that says discovery cannot run.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("providers.json",
            R"({"providers":{"fixture-main":{"backend":"fixture","url":"http://localhost:1/v1",)"
            R"("models":{"test-model":{}}},"disc":{"backend":"gone","url":"http://localhost:1/v1",)"
            R"("discover":true,"models":{"a":{},"b":{}}}}})");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "usable_provider");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->message.find("'disc'") != std::string::npos);
    CHECK(hits[0]->message.find("discovery cannot run") != std::string::npos);
}

TEST_CASE("an unlistable agents/ directory is said as such", "[sanity_check][presets]") {
    if (::geteuid() == 0) SKIP("root lists any directory");
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    std::filesystem::permissions(f.config_dir / "agents", std::filesystem::perms::owner_write);

    const auto results = RunChecks(f);
    std::filesystem::permissions(f.config_dir / "agents", std::filesystem::perms::owner_all);
    const auto presets = ByCheck(results, "presets");
    CHECK(std::any_of(presets.begin(), presets.end(), [](const CheckResult* r) {
        return r->message.find("agents/ could not be listed") != std::string::npos;
    }));
}

TEST_CASE("a compression_prompt that is not a bare file name warns", "[sanity_check][presets]") {
    // Regression: only existence was checked, so '../x' (which exists) passed
    // while every resolve of the preset refused the name.
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("x.md", "Summarize.\n");
    f.Write("agents/build.md",
            "---\nname: build\nmodel: fixture-main/test-model\ncompression_prompt: ../x\n---\n"
            "Body.\n");

    const auto results = RunChecks(f);
    const auto hits = ByCheck(results, "presets");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]->message.find("must be a file name") != std::string::npos);
}

TEST_CASE("a hook command of carriage returns is whitespace only", "[sanity_check][hooks]") {
    Fixture f;
    WriteGoodConfig(f.config_dir);
    ScopedEnv data("XDG_DATA_HOME", f.xdg_data.string().c_str());
    f.Write("hooks.json", "{\"hooks\": [{\"on\": \"core.pre_tool_use\", \"filter\": "
                          "{\"tool_name\": \"bash\"}, \"command\": \"\\r\\n\"}]}");

    const auto results = RunChecks(f);
    const auto hooks = ByCheck(results, "hooks");
    CHECK(std::any_of(hooks.begin(), hooks.end(), [](const CheckResult* r) {
        return r->message.find("whitespace only") != std::string::npos;
    }));
}
