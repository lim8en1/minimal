// `minimal-server --migrate-config` against the presets and permissions.json
// frozen under tests/data/permission_migration/old/ -- every bundled and
// example preset as the category engine knew them.
//
// The guard: after migration, the per-plugin engine must give the verdicts the
// category engine gave (tests/data/permission_migration/verdicts.json, recorded
// from it before it was replaced), except where the redesign changes them on
// purpose -- listed below, each with its reason.
//
// A project-local copy of a preset is held to the rule that replaced the old
// one: its answer is the narrower of what the preset says and what the
// operator alone allows. The old engine instead clamped by the preset's
// CATEGORY and ignored its patterns, which denied the carve-outs a preset
// writes (plan's .minimal/plans/) and skipped the deny rules it adds (`rm *`).

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/permission.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/startup/config_migration.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "../plugins/server/checklist/permission.hpp"
#include "../plugins/server/memory/permission.hpp"
#include "../plugins/server/node/permission.hpp"
#include "../plugins/server/signals-message/permission.hpp"
#include "../plugins/server/tool-ask/permission.hpp"
#include "../plugins/server/tools-bash/permission.hpp"
#include "../plugins/server/tools-fs/permission.hpp"
#include "../plugins/server/tools-python/permission.hpp"
#include "../plugins/server/tools-search/permission.hpp"
#include "background_registry.hpp"
#include "bash_session_state.hpp"
#include "bash_settings.hpp"
#include "bash_tool.hpp"
#include "fakes.hpp"
#include "host_permission_model.hpp"
#include "openai-openrouter/openrouter_dialect.hpp"
#include "openai_options.hpp"
#include "skills_model.hpp"
#include "temp_dir.hpp"

using namespace minimal;

namespace {

const std::filesystem::path kData =
    std::filesystem::path(MINIMAL_TESTS_DATA_DIR) / "permission_migration";

// Every bundled plugin's spec and model, as the server registers them.
// Without memory's when its memory.json still sets `writes_prompt`: the
// plugin refuses that file, so on the config being migrated it is not loaded.
void RegisterAll(tools::PermissionModelRegistry& models, bool with_memory = true) {
    models.RegisterSpec(agent::MakePermissionSpec());  // core
    const auto spec = [&models](const char* plugin, tools::PermissionSpec value) {
        models.SetAttribution(plugin);
        models.RegisterSpec(std::move(value));
        models.ClearAttribution();
    };
    spec("tools-fs", tools_fs::MakePermissionSpec());
    spec("tools-search", tools_search::MakePermissionSpec());
    spec("tools-bash", tools_bash::MakePermissionSpec());
    spec("tools-python", tools_python::MakePermissionSpec());
    if (with_memory) spec("memory", memory::MakePermissionSpec());
    spec("checklist", checklist::MakePermissionSpec());
    spec("tool-ask", tool_ask::MakePermissionSpec());
    spec("node", node::MakePermissionSpec());
    spec("signals-message", signals_message::MakePermissionSpec());
    const auto model = [&models](const char* plugin,
                                 std::shared_ptr<const tools::PermissionModel> value) {
        models.SetAttribution(plugin);
        models.Register(std::move(value));
        models.ClearAttribution();
    };
    model("tools-web", tools_web::MakeHostPermissionModel(tools_web::WebSettings{}));
    model("skills", skills::MakeSkillsPermissionModel());
    model("mcp", mcp::MakeMcpPermissionModel());
}

struct ProbeTool {
    const char* name;
    bool path = false;
    bool web = false;
};

// The tools and probes the old engine was asked about (the snapshot
// generator's, verbatim), plus memory_forget, which the generator never
// probed: its expected verdicts are memory_save's (see the test below).
constexpr ProbeTool kTools[] = {
    {"read", true},      {"write", true},          {"edit", true},
    {"grep", true},      {"glob", true},           {"bash"},
    {"python_exec"},     {"python_interrupt"},     {"memory_read"},
    {"memory_save"},     {"memory_forget"},        {"checklist"},     {"ask_user"},
    {"submit_result"},   {"report_failure"},       {"message_session"},
    {"web_fetch", false, true}, {"web_search", false, true}, {"spawn_subagent"},
};

const std::vector<std::string> kPaths = {
    "src/a.cpp",          ".env",
    "sub/.env.local",     "/etc/hosts",
    ".minimal/plans/x.md", ".minimal/code-reviews/x.md",
};

const std::vector<std::string> kCommands = {
    "git status",         "git log --oneline",  "git diff HEAD~1",   "git diff --output=x",
    "git push origin main", "rm -rf build",     "ls | wc -l",        "ls > out.txt",
    "make test",          "pytest -q",          "cat README.md",     "rg foo src",
    "npm install",        "curl https://example.com",
};

nlohmann::json ReadJson(const std::filesystem::path& path) {
    auto file = common::ReadFile(path);
    REQUIRE(file.ok());
    return nlohmann::json::parse(file.contents);
}

// plugin -> the "permissions" member of its plugins.d file, as the loader
// lifts it out.
nlohmann::json OperatorSlices(const std::filesystem::path& config) {
    nlohmann::json out = nlohmann::json::object();
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(config / "plugins.d", ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto doc = ReadJson(it->path());
        if (doc.contains("permissions")) out[it->path().stem().string()] = doc.at("permissions");
    }
    return out;
}

void CopyTree(const std::filesystem::path& from, const std::filesystem::path& to) {
    std::filesystem::copy(from, to, std::filesystem::copy_options::recursive);
}

}  // namespace

TEST_CASE("migrated presets keep the category engine's verdicts", "[config_migration]") {
    testing::TempDir config;
    CopyTree(kData / "old", config.path());
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    INFO([&] {
        std::string out;
        for (const auto& error : report.errors) out += "error: " + error + "\n";
        for (const auto& note : report.notes) out += "note: " + note + "\n";
        return out;
    }());
    REQUIRE(report.errors.empty());
    CHECK_FALSE(std::filesystem::exists(config.path() / "permissions.json"));
    CHECK(std::filesystem::exists(config.path() / "permissions.json.pre-migrate"));

    nlohmann::json expected = ReadJson(kData / "verdicts.json");
    // memory_forget was not probed when the snapshot was recorded; in the
    // old engine it had memory_save's category in every config, so its old
    // verdict is memory_save's. Derived here rather than written into the
    // recorded file, which holds only what the old engine answered.
    for (auto& [preset, probes] : expected.items()) {
        if (probes.contains("memory_save {}")) probes["memory_forget {}"] = probes["memory_save {}"];
    }
    const nlohmann::json operator_slices = OperatorSlices(config.path());
    std::vector<std::string> unexpected;
    for (const auto& entry : std::filesystem::directory_iterator(config.path() / "agents")) {
        if (entry.path().extension() != ".md") continue;
        const auto raw = agent::LoadAgentPresetFrontmatter(entry.path());
        const std::string stem = entry.path().stem().string();
        const nlohmann::json slices = agent::PresetPermissionSlices(models, raw);
        // Verdicts per probe for one binding of the preset's slices.
        const auto verdicts = [&](const nlohmann::json& preset_slices, bool trusted,
                                  const nlohmann::json& probes) {
            const auto policy = models.BuildPolicy(operator_slices, preset_slices, trusted);
            const auto bound = models.Bind(operator_slices, preset_slices, trusted);

            testing::TempDir dir;
            tools_bash::BashSessionStateStore store;
            tools_bash::BackgroundTaskRegistry background;
            tools::ToolRegistry registry;
            for (const auto& tool : kTools) {
                if (std::string(tool.name) == "bash") {
                    registry.Register(
                        tools_bash::MakeBashTool(tools_bash::BashSettings{}, store, background));
                    continue;
                }
                auto fake = std::make_unique<testing::FakeTool>(tool.name);
                if (tool.path) fake->set_path_key("path");
                registry.Register(std::move(fake));
            }
            testing::UnreachablePermissionChecker checker;
            tools::ToolExecutor executor(registry, checker, policy, bound,
                                         tools::PermissionRunMode::Normal);
            tools::ToolContext ctx{common::DefaultLogger()};
            ctx.session_id = "s";
            ctx.project_root = dir.path();

            std::map<std::string, std::pair<tools::PermissionMode, std::string>> out;
            for (const auto& [probe, unused] : probes.items()) {
                (void)unused;
                const auto space = probe.find(' ');
                const std::string tool = probe.substr(0, space);
                const std::string subject = probe.substr(space + 1);
                nlohmann::json input = nlohmann::json::object();
                if (tool == "bash") {
                    input = {{"command", subject}};
                } else if (tool == "web_fetch" || tool == "web_search") {
                    input = {{"url", subject}, {"query", "x"}};
                } else if (subject != "{}") {
                    input = {{"path", subject}};
                }
                const auto verdict = executor.Explain(tool, input, ctx, nullptr);
                REQUIRE(verdict.has_value());
                out[probe] = {verdict->mode, verdict->reason};
            }
            return out;
        };
        const auto& probes = expected.at(stem);
        const auto trusted = verdicts(slices, true, probes);
        for (const auto& [probe, old_mode] : probes.items()) {
            const auto& [mode, reason] = trusted.at(probe);
            const std::string now(tools::mode_name(mode));
            if (now == old_mode.get<std::string>()) continue;
            // Intended: spawning is allowed by default now -- a child is
            // clamped to its parent, so asking added nothing but a prompt.
            if (probe.rfind("spawn_subagent ", 0) == 0 && now == "allow") continue;
            unexpected.push_back(stem + ": " + probe + ": was " + old_mode.get<std::string>() +
                                 ", now " + now + " (" + reason + ")");
        }
        const std::string local = stem + " (project-local)";
        REQUIRE(expected.contains(local));
        const auto project = verdicts(slices, false, expected.at(local));
        const auto operator_only = verdicts(nlohmann::json::object(), true, expected.at(local));
        for (const auto& [probe, mode_reason] : project) {
            const auto narrowest =
                tools::most_restrictive(trusted.at(probe).first, operator_only.at(probe).first);
            if (mode_reason.first == narrowest) continue;
            unexpected.push_back(local + ": " + probe + ": " +
                                 std::string(tools::mode_name(mode_reason.first)) +
                                 ", expected the narrower of preset and operator: " +
                                 std::string(tools::mode_name(narrowest)));
        }
    }
    INFO([&] {
        std::string out;
        for (const auto& line : unexpected) out += line + "\n";
        return out;
    }());
    CHECK(unexpected.empty());
}

TEST_CASE("migration is a no-op on a migrated config", "[config_migration]") {
    testing::TempDir config;
    CopyTree(kData / "old", config.path());
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    REQUIRE(startup::MigrateConfig(config.path(), models, false).errors.empty());
    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("a dry run writes nothing", "[config_migration]") {
    testing::TempDir config;
    CopyTree(kData / "old", config.path());
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    CHECK(report.errors.empty());
    CHECK_FALSE(report.files.empty());
    CHECK(std::filesystem::exists(config.path() / "permissions.json"));
    CHECK_FALSE(std::filesystem::exists(config.path() / "agents" / "plan.md.pre-migrate"));
}

namespace {

void WriteFile(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

bool AnyContains(const std::vector<std::string>& lines, const std::string& needle) {
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) {
        return line.find(needle) != std::string::npos;
    });
}

}  // namespace

TEST_CASE("a migration with errors keeps permissions.json for the re-run", "[config_migration]") {
    // Renaming it anyway lost the rules the failed part never carried over,
    // and made the re-run a no-op.
    testing::TempDir config;
    CopyTree(kData / "old", config.path());
    WriteFile(config.path() / "agents" / "broken.md",
              "---\nname: broken\npermission_mode:\n  execute: sometimes\n---\nBody.\n");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto first = startup::MigrateConfig(config.path(), models, false);
    REQUIRE_FALSE(first.errors.empty());
    CHECK(std::filesystem::exists(config.path() / "permissions.json"));
    CHECK_FALSE(std::filesystem::exists(config.path() / "permissions.json.pre-migrate"));
    CHECK(AnyContains(first.notes, "permissions.json was kept"));

    // Fixed, the re-run finishes the job and keeps the first run's backups.
    const auto plan_backup = config.path() / "agents" / "plan.md.pre-migrate";
    REQUIRE(std::filesystem::exists(plan_backup));
    const std::string original_plan = common::ReadFile(plan_backup).contents;
    std::filesystem::remove(config.path() / "agents" / "broken.md");
    const auto second = startup::MigrateConfig(config.path(), models, false);
    CHECK(second.errors.empty());
    CHECK_FALSE(std::filesystem::exists(config.path() / "permissions.json"));
    CHECK(std::filesystem::exists(config.path() / "permissions.json.pre-migrate"));
    CHECK(common::ReadFile(plan_backup).contents == original_plan);
}

TEST_CASE("retiring a re-created permissions.json keeps the original backup",
          "[config_migration][regression]") {
    // The bug: the retirement renamed over an existing .pre-migrate, the
    // user's original file, which Backup() otherwise never replaces.
    testing::TempDir config;
    CopyTree(kData / "old", config.path());
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    REQUIRE(startup::MigrateConfig(config.path(), models, false).errors.empty());
    const auto backup = config.path() / "permissions.json.pre-migrate";
    REQUIRE(std::filesystem::exists(backup));
    const std::string original = common::ReadFile(backup).contents;

    WriteFile(config.path() / "permissions.json", "{}");
    const auto rerun = startup::MigrateConfig(config.path(), models, false);
    CHECK(rerun.errors.empty());
    CHECK_FALSE(std::filesystem::exists(config.path() / "permissions.json"));
    CHECK(common::ReadFile(backup).contents == original);
}

TEST_CASE("an empty permissions.json still keeps learned skills denied", "[config_migration]") {
    // No `plugins.skills` meant no learned skill loads; `{}` says it as much
    // as a file with other keys does.
    testing::TempDir config;
    WriteFile(config.path() / "permissions.json", "{}");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    CHECK(report.errors.empty());
    CHECK(OperatorSlices(config.path())["skills"] == nlohmann::json{{"@learned", "deny"}});
}

namespace {

// What plugins.d alone answers for `tool` after a migration.
tools::PermissionMode OperatorMode(const tools::PermissionModelRegistry& models,
                                   const std::filesystem::path& config, const std::string& tool) {
    const auto policy = models.BuildPolicy(OperatorSlices(config), nlohmann::json::object(), true);
    return policy.mode_for(tool, tools::PatternSubjects{}, false);
}

}  // namespace

TEST_CASE("memory's removed writes_prompt keeps its old answer and leaves the file",
          "[config_migration]") {
    // `writes_prompt: false` made memory_save and memory_forget free; true
    // (the default, so also an unset key) made them file writes, asked by
    // default. Both are allowed by default now, and the plugin refuses a file
    // that still sets the key -- so on such a config it is not loaded while
    // the migration runs (`loaded_without_memory`).
    tools::PermissionModelRegistry all;
    RegisterAll(all);
    tools::PermissionModelRegistry without_memory;
    RegisterAll(without_memory, /*with_memory=*/false);
    const auto memory_json = [](const testing::TempDir& config) {
        return ReadJson(config.path() / "plugins.d" / "memory.json");
    };
    using tools::PermissionMode;
    const auto modes = [&](const testing::TempDir& config) {
        return std::pair{OperatorMode(all, config.path(), "memory_save"),
                         OperatorMode(all, config.path(), "memory_forget")};
    };
    const auto both = [](PermissionMode mode) { return std::pair{mode, mode}; };

    SECTION("false, with permissions.json: they stay allowed") {
        testing::TempDir config;
        CopyTree(kData / "old", config.path());
        WriteFile(config.path() / "plugins.d" / "memory.json",
                  R"({"budget_tokens": 3000, "writes_prompt": false})");
        const auto report = startup::MigrateConfig(config.path(), without_memory, false);
        REQUIRE(report.errors.empty());
        CHECK(AnyContains(report.notes, "dropped the removed writes_prompt (false)"));
        CHECK_FALSE(AnyContains(report.notes, "drop the prompt"));
        const auto doc = memory_json(config);
        CHECK_FALSE(doc.contains("writes_prompt"));
        CHECK(doc.at("budget_tokens") == 3000);
        CHECK(modes(config) == both(PermissionMode::AlwaysAllow));
        // The explicit rules keep a re-run from taking the unset tools for
        // asking ones.
        CHECK(startup::MigrateConfig(config.path(), all, false).files.empty());
        CHECK(modes(config) == both(PermissionMode::AlwaysAllow));
    }
    SECTION("false, with permissions.json: read_only's answer is what they had") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json",
                  R"({"fallback": {"read_only": "ask"}, "plugins": {"skills": {"@learned": "allow"}}})");
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"writes_prompt": false})");
        const auto report = startup::MigrateConfig(config.path(), without_memory, false);
        REQUIRE(report.errors.empty());
        CHECK(modes(config) == both(PermissionMode::Ask));
        CHECK(AnyContains(report.notes, R"(memory_save: {"default":"ask"})"));
    }
    SECTION("false, with a per-tool override: the override is kept") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json",
                  R"({"per_tool_overrides": {"memory_forget": "deny"}})");
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"writes_prompt": false})");
        REQUIRE(startup::MigrateConfig(config.path(), without_memory, false).errors.empty());
        CHECK(modes(config) == std::pair{PermissionMode::AlwaysAllow, PermissionMode::AlwaysDeny});
    }
    SECTION("true, with permissions.json: file_write's ask is kept") {
        testing::TempDir config;
        CopyTree(kData / "old", config.path());
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"writes_prompt": true})");
        const auto report = startup::MigrateConfig(config.path(), without_memory, false);
        REQUIRE(report.errors.empty());
        CHECK_FALSE(memory_json(config).contains("writes_prompt"));
        CHECK(modes(config) == both(PermissionMode::Ask));
        CHECK(AnyContains(report.notes, "drop the prompt"));
    }
    SECTION("absent, with permissions.json: the default true, so file_write's ask") {
        testing::TempDir config;
        CopyTree(kData / "old", config.path());
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"budget_tokens": 3000})");
        REQUIRE(startup::MigrateConfig(config.path(), all, false).errors.empty());
        CHECK(modes(config) == both(PermissionMode::Ask));
        CHECK(memory_json(config).at("budget_tokens") == 3000);
    }
    SECTION("absent, no memory.json, with permissions.json: the same") {
        testing::TempDir config;
        CopyTree(kData / "old", config.path());
        REQUIRE(startup::MigrateConfig(config.path(), all, false).errors.empty());
        CHECK(modes(config) == both(PermissionMode::Ask));
    }
    SECTION("true, migrated before: the ask the plugin's default gave is written out") {
        testing::TempDir config;
        WriteFile(config.path() / "plugins.d" / "memory.json",
                  R"({"writes_prompt": true, "permissions": {"memory_forget": "deny"}})");
        REQUIRE(startup::MigrateConfig(config.path(), without_memory, false).errors.empty());
        const auto doc = memory_json(config);
        CHECK_FALSE(doc.contains("writes_prompt"));
        CHECK(doc.at("permissions") ==
              nlohmann::json{{"memory_forget", "deny"}, {"memory_save", "ask"}});
        CHECK(modes(config) == std::pair{PermissionMode::Ask, PermissionMode::AlwaysDeny});
        // And the re-run has nothing left to do.
        CHECK(startup::MigrateConfig(config.path(), all, false).files.empty());
    }
    SECTION("false, migrated before: the key goes, the allow is written") {
        testing::TempDir config;
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"writes_prompt": false})");
        REQUIRE(startup::MigrateConfig(config.path(), without_memory, false).errors.empty());
        CHECK(memory_json(config) ==
              nlohmann::json{{"permissions", {{"memory_save", "allow"}, {"memory_forget", "allow"}}}});
        CHECK(modes(config) == both(PermissionMode::AlwaysAllow));
        CHECK(startup::MigrateConfig(config.path(), all, false).files.empty());
    }
    SECTION("absent, migrated by an earlier run: they keep asking") {
        // An earlier migration (against a memory spec that asked by default)
        // wrote no rule for them; its backups say it ran.
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json.pre-migrate", "{}");
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"budget_tokens": 3000})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        REQUIRE(report.errors.empty());
        CHECK(AnyContains(report.notes, "writes_prompt was removed"));
        CHECK(modes(config) == both(PermissionMode::Ask));
        CHECK(memory_json(config).at("budget_tokens") == 3000);
        CHECK(startup::MigrateConfig(config.path(), all, false).files.empty());
    }
    SECTION("absent, migrated before, a rule already there: left as it is") {
        testing::TempDir config;
        WriteFile(config.path() / "agents" / "x.md.pre-migrate", "---\nname: x\n---\n");
        WriteFile(config.path() / "plugins.d" / "memory.json",
                  R"({"permissions": {"memory_save": "allow", "memory_forget": "allow"}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        REQUIRE(report.errors.empty());
        CHECK(report.files.empty());
        CHECK(modes(config) == both(PermissionMode::AlwaysAllow));
    }
    SECTION("absent, never migrated: a new config is not touched") {
        testing::TempDir config;
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"budget_tokens": 3000})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        CHECK(report.errors.empty());
        CHECK(report.files.empty());
        CHECK(modes(config) == both(PermissionMode::AlwaysAllow));
    }
    SECTION("a malformed key is one error, named by its config-relative path") {
        testing::TempDir config;
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"writes_prompt": "yes"})");
        const auto report = startup::MigrateConfig(config.path(), without_memory, false);
        REQUIRE(report.errors.size() == 1);
        CHECK(report.errors.front().rfind("plugins.d/memory.json: ", 0) == 0);
        CHECK(memory_json(config).at("writes_prompt") == "yes");
    }
    SECTION("an unreadable memory.json is reported once") {
        testing::TempDir config;
        WriteFile(config.path() / "plugins.d" / "memory.json", "{not json");
        const auto report = startup::MigrateConfig(config.path(), without_memory, false);
        CHECK(report.errors.size() == 1);
    }
}

TEST_CASE("pattern rules the new layout cannot hold are reported", "[config_migration]") {
    testing::TempDir config;
    WriteFile(config.path() / "permissions.json",
              R"({"plugins": {"skills": {"@learned": "allow"}},
                  "pattern_overrides": {"web_fetch": {"https://example.com/*": "allow"},
                                        "no_such_tool": {"x*": "deny"}}})");
    WriteFile(config.path() / "agents" / "p.md",
              "---\nname: p\nallowed_tools: [web_search]\npermission_mode:\n  patterns:\n"
              "    web_search:\n      \"rust *\": allow\n---\nBody.\n");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    CHECK(AnyContains(report.notes, "permissions.json: pattern rules on 'web_fetch'"));
    CHECK(AnyContains(report.notes, "'no_such_tool' were not carried over -- no loaded plugin"));
    CHECK(AnyContains(report.notes, "agents/p.md: pattern rules on 'web_search'"));
}

TEST_CASE("providers.json's platform keys move to dialect and options, once",
          "[config_migration][providers]") {
    testing::TempDir config;
    const auto path = config.path() / "providers.json";
    WriteFile(path, R"({
      "providers": {
        "router": {"backend": "openai", "url": "https://openrouter.ai/api/v1",
                   "openrouter_app_id": true, "max_tokens_field": "max_completion_tokens",
                   "models": {"glm": {}}},
        "gateway": {"backend": "openai", "url": "http://proxy/v1", "discover": true,
                    "model_info": true, "options": {"//": "kept"}},
        "plain": {"backend": "openai", "url": "http://local/v1", "model_info": false,
                  "models": {"m": {}}},
        "claude": {"backend": "anthropic", "url": "https://api.anthropic.com",
                   "max_tokens_field": "max_tokens", "openrouter_app_id": true,
                   "model_info": true, "models": {"c": {}}},
        "classic": {"backend": "openai", "url": "http://c/v1", "max_tokens_field": "max_tokens",
                    "models": {"m": {}}},
        "anonymous": {"backend": "openai", "url": "http://r/v1", "openrouter_app_id": false,
                      "models": {"m": {}}},
        "untouched": {"backend": "openai", "url": "http://x/v1", "models": {"m": {}}}
      }
    })");
    const std::string original = common::ReadFile(path).contents;
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto dry = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    REQUIRE(dry.errors.empty());
    REQUIRE(dry.files.size() == 1);
    CHECK_FALSE(std::filesystem::exists(config.path() / "providers.json.pre-migrate"));

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    REQUIRE(report.files.size() == 1);
    CHECK(report.files[0].first == path);
    CHECK(common::ReadFile(config.path() / "providers.json.pre-migrate").contents == original);
    // Another backend has no dialect to take them: each is dropped, with a note.
    for (const char* key : {"max_tokens_field", "openrouter_app_id", "model_info"}) {
        CAPTURE(key);
        CHECK(AnyContains(report.notes,
                          std::string("provider 'claude': \"") + key + "\" was dropped"));
    }

    // The new keys stand where the first old one stood; the rest keeps its order.
    const auto migrated = nlohmann::ordered_json::parse(common::ReadFile(path).contents);
    const auto& providers = migrated.at("providers");
    CHECK(providers.at("router").dump() ==
          nlohmann::ordered_json::parse(R"({"backend": "openai",
              "url": "https://openrouter.ai/api/v1", "dialect": "openrouter",
              "options": {"app_id": true, "max_tokens_field": "max_completion_tokens"},
              "models": {"glm": {}}})").dump());
    CHECK(providers.at("gateway").dump() ==
          nlohmann::ordered_json::parse(R"({"backend": "openai", "url": "http://proxy/v1",
              "discover": true, "dialect": "litellm", "options": {"//": "kept"}})").dump());
    CHECK(providers.at("plain").dump() ==
          nlohmann::ordered_json::parse(R"({"backend": "openai", "url": "http://local/v1",
              "models": {"m": {}}})").dump());
    CHECK(providers.at("classic").dump() ==
          nlohmann::ordered_json::parse(R"({"backend": "openai", "url": "http://c/v1",
              "options": {"max_tokens_field": "max_tokens"}, "models": {"m": {}}})").dump());
    // false is an answer too: the dialect that reads it, told not to send it.
    CHECK(providers.at("anonymous").dump() ==
          nlohmann::ordered_json::parse(R"({"backend": "openai", "url": "http://r/v1",
              "dialect": "openrouter", "options": {"app_id": false},
              "models": {"m": {}}})").dump());
    for (const char* key : {"max_tokens_field", "openrouter_app_id", "model_info", "options",
                            "dialect"}) {
        CAPTURE(key);
        CHECK_FALSE(providers.at("claude").contains(key));
    }

    // What it wrote is what provider-openai and its dialect accept.
    openai_openrouter::OpenRouterDialect openrouter;
    plugins::ServiceRegistry services;
    services.Provide("provider-openai.dialect.openrouter", &openrouter);
    services.Seal();
    config::ProviderConfigExtensions extensions;
    extensions.AddTranslator(std::make_shared<provider_openai::OpenAiEntryValidator>(&services));
    CHECK_NOTHROW(config::ParseProvidersConfig(nlohmann::json::parse(migrated.dump()), {},
                                               &extensions));

    // A re-run finds nothing left to move.
    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("providers.json keys that cannot move exactly leave the file unchanged",
          "[config_migration][providers]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const char* entry : {
             // Two dialects for one entry.
             R"({"backend": "openai", "url": "u", "openrouter_app_id": true, "model_info": true})",
             // A dialect already chosen, and another one asked for.
             R"({"backend": "openai", "url": "u", "dialect": "litellm", "openrouter_app_id": true})",
             // An option already set to something else.
             R"({"backend": "openai", "url": "u", "max_tokens_field": "max_tokens",
                 "options": {"max_tokens_field": "max_completion_tokens"}})",
             R"({"backend": "openai", "url": "u", "openrouter_app_id": "yes"})",
             R"({"backend": "openai", "url": "u", "model_info": true, "options": []})",
             // provider-openai refuses these at startup: the migration must too.
             R"({"backend": "openai", "url": "u", "max_tokens_field": 5})",
             R"({"backend": "openai", "url": "u", "max_tokens_field": "max_output_tokens"})",
         }) {
        CAPTURE(entry);
        testing::TempDir config;
        const std::string text = std::string(R"({"providers": {"p": )") + entry + "}}";
        WriteFile(config.path() / "providers.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(report.errors, "provider 'p'"));
        CHECK(AnyContains(report.errors, "providers.json left unchanged"));
        CHECK(common::ReadFile(config.path() / "providers.json").contents == text);
    }
}

TEST_CASE("providers.json notes of a migration that failed are not reported",
          "[config_migration][providers]") {
    // The file is left as it was, so a note describing a change to it would
    // describe nothing.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "providers.json", R"({"providers": {
      "claude": {"backend": "anthropic", "url": "https://api.anthropic.com",
                 "max_tokens_field": "max_tokens"},
      "p": {"backend": "openai", "url": "u", "max_tokens_field": 5}}})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    CHECK(AnyContains(report.errors, "providers.json left unchanged"));
    CHECK_FALSE(AnyContains(report.notes, "provider 'claude'"));
}

TEST_CASE("providers.json: only openrouter.ai and its subdomains are OpenRouter's",
          "[config_migration][providers]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const auto& [url, openrouter] : std::vector<std::pair<std::string, bool>>{
             {"https://api.openrouter.ai/v1", true},
             {"https://user@OPENROUTER.AI:443/api/v1", true},
             {"https://openrouter.ai.example.com/v1", false},
             {"https://notopenrouter.ai/v1", false},
             {"https://example.com/openrouter.ai/v1", false}}) {
        CAPTURE(url);
        testing::TempDir config;
        WriteFile(config.path() / "providers.json",
                  nlohmann::json{{"providers", {{"p", {{"backend", "openai"}, {"url", url}}}}}}.dump());
        REQUIRE(startup::MigrateConfig(config.path(), models, false).errors.empty());
        const auto migrated =
            nlohmann::json::parse(common::ReadFile(config.path() / "providers.json").contents);
        CHECK(migrated.at("providers").at("p").contains("dialect") == openrouter);
    }
}

TEST_CASE("a lone tools-web.json backup is not a permission migration having run",
          "[config_migration]") {
    // The search migration backs tools-web.json up on a config the
    // permission migration never touched; taken for that migration's trace,
    // it would gate memory's tools as on a migrated config.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "plugins.d" / "tools-web.json.pre-migrate", "{}");
    WriteFile(config.path() / "plugins.d" / "memory.json", R"({"budget_tokens": 3000})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    CHECK(report.errors.empty());
    CHECK(report.files.empty());

    // Another plugin's backup still is that trace: memory's tools keep the
    // answer they had before it.
    WriteFile(config.path() / "plugins.d" / "tools-fs.json.pre-migrate", "{}");
    const auto traced = startup::MigrateConfig(config.path(), models, false);
    CHECK(traced.errors.empty());
    const auto memory = ReadJson(config.path() / "plugins.d" / "memory.json");
    REQUIRE(memory.contains("permissions"));
    CHECK(memory.at("permissions").at("memory_save") == "ask");
    CHECK(memory.at("permissions").at("memory_forget") == "ask");
}

TEST_CASE("providers.json: what the openai backend did for every entry stays where it is needed",
          "[config_migration][providers]") {
    testing::TempDir config;
    const auto path = config.path() / "providers.json";
    WriteFile(path, R"({
      "providers": {
        "router": {"backend": "openai", "url": "https://OpenRouter.ai/api/v1",
                   "parameters": {"cache_control": true, "session_id": false},
                   "models": {"glm": {}}},
        "local": {"backend": "openai", "url": "http://localhost:8000/v1",
                  "parameters": {"session_id": false, "cache_ttl": "1h", "temperature": 0.2},
                  "models": {"m": {"parameters": {"session_id": "static-key",
                                                  "cache_control": false}}}},
        "picked": {"backend": "openai", "url": "https://openrouter.ai/api/v1",
                   "dialect": "litellm", "parameters": {"session_id": true}},
        "claude": {"backend": "anthropic", "url": "https://openrouter.ai/api",
                   "parameters": {"session_id": false}, "models": {"c": {}}}
      }
    })");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    REQUIRE(report.files.size() == 1);
    CHECK(AnyContains(report.notes, "provider 'router': \"dialect\": \"openrouter\" was added"));
    CHECK(AnyContains(report.notes, "provider 'local': parameters.session_id was dropped"));
    CHECK(AnyContains(report.notes, "provider 'local': parameters.cache_ttl was dropped"));
    CHECK(AnyContains(report.notes,
                      "provider 'local': models.m.parameters.cache_control was dropped"));

    const auto migrated = nlohmann::ordered_json::parse(common::ReadFile(path).contents);
    const auto& providers = migrated.at("providers");
    // OpenRouter's url: the dialect, right after it; its parameters are its own.
    CHECK(providers.at("router").dump() ==
          nlohmann::ordered_json::parse(R"({"backend": "openai",
              "url": "https://OpenRouter.ai/api/v1", "dialect": "openrouter",
              "parameters": {"cache_control": true, "session_id": false},
              "models": {"glm": {}}})").dump());
    // Elsewhere they would be body fields now; a string session_id always was.
    CHECK(providers.at("local").dump() ==
          nlohmann::ordered_json::parse(R"({"backend": "openai",
              "url": "http://localhost:8000/v1", "parameters": {"temperature": 0.2},
              "models": {"m": {"parameters": {"session_id": "static-key"}}}})").dump());
    // A dialect chosen is the operator's: not replaced by the url's.
    CHECK(providers.at("picked").at("dialect") == "litellm");
    CHECK_FALSE(providers.at("picked").at("parameters").contains("session_id"));
    // Another backend's parameters are its own business.
    CHECK(providers.at("claude").at("parameters").at("session_id") == false);

    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("tools-web's search API gets the searxng backend and its auth option, once",
          "[config_migration][tools_web]") {
    testing::TempDir config;
    const auto path = config.path() / "plugins.d" / "tools-web.json";
    WriteFile(path, R"({
      "fetch": {"timeout_ms": 5000},
      "search": {"api_url": "https://searx.example/search?format=json", "auth": "basic",
                 "api_key": "secret:searx", "max_results": 10},
      "permissions": {"default": "ask"}
    })");
    const std::string original = common::ReadFile(path).contents;
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto dry = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    REQUIRE(dry.errors.empty());
    REQUIRE(dry.files.size() == 1);
    CHECK_FALSE(std::filesystem::exists(path.string() + ".pre-migrate"));

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    REQUIRE(report.files.size() == 1);
    CHECK(report.files[0].first == path);
    CHECK(common::ReadFile(path.string() + ".pre-migrate").contents == original);

    // The backend right after the URL, the auth option where auth stood.
    const auto migrated = nlohmann::ordered_json::parse(common::ReadFile(path).contents);
    CHECK(migrated.dump() == nlohmann::ordered_json::parse(R"({
      "fetch": {"timeout_ms": 5000},
      "search": {"api_url": "https://searx.example/search?format=json", "backend": "searxng",
                 "options": {"auth": "basic"}, "api_key": "secret:searx", "max_results": 10},
      "permissions": {"default": "ask"}
    })").dump());
    // What it wrote is what tools-web accepts. The key reference stays: it
    // binds without the secret being set (that fails only at use).
    nlohmann::json settings = nlohmann::json::parse(migrated.dump());
    settings.erase("permissions");  // core's member, lifted out before the plugin parses
    CHECK_NOTHROW(tools_web::ParseWebSettings(settings));

    // A re-run finds nothing left to move.
    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("providers.json: cache markers only the openrouter dialect sends are not dropped silently",
          "[config_migration][providers]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const char* entry : {
             R"({"backend": "openai", "url": "http://proxy/v1", "parameters": {"cache_control": true}})",
             R"({"backend": "openai", "url": "http://proxy/v1", "dialect": "litellm",
                 "models": {"m": {"parameters": {"cache_control": true}}}})",
         }) {
        CAPTURE(entry);
        testing::TempDir config;
        const std::string text = std::string(R"({"providers": {"p": )") + entry + "}}";
        WriteFile(config.path() / "providers.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(report.errors, "cache_control asks for cache markers only the openrouter "
                                         "dialect sends"));
        CHECK(common::ReadFile(config.path() / "providers.json").contents == text);
    }
}

TEST_CASE("tools-web's search migration leaves alone what needs nothing",
          "[config_migration][tools_web]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const char* text : {
             R"({"fetch": {"timeout_ms": 5000}})",
             R"({"search": {"api_url": ""}})",
             R"({"search": {"max_results": 3}})",
             R"({"search": {"api_url": "https://api.search.brave.com/res/v1/web/search",
                            "backend": "brave"}})",
         }) {
        CAPTURE(text);
        testing::TempDir config;
        WriteFile(config.path() / "plugins.d" / "tools-web.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(report.errors.empty());
        CHECK(report.files.empty());
    }
    // auth alone (no api_url yet) still moves: it is the searxng option now.
    testing::TempDir config;
    const auto path = config.path() / "plugins.d" / "tools-web.json";
    WriteFile(path, R"({"search": {"auth": "bearer", "options": {"//": "kept"}}})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(common::ReadFile(path).contents ==
          nlohmann::ordered_json::parse(R"({"search": {"options": {"//": "kept",
              "auth": "bearer"}}})").dump(2) + "\n");
}

TEST_CASE("tools-web's empty search.backend is filled in as a missing one",
          "[config_migration][tools_web]") {
    // The host refuses "" beside an api_url, so it cannot be left as written.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto path = config.path() / "plugins.d" / "tools-web.json";
    WriteFile(path, R"({"search": {"api_url": "https://s.example/search", "backend": "",
                                   "auth": "basic"}})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(nlohmann::ordered_json::parse(common::ReadFile(path).contents).dump() ==
          nlohmann::ordered_json::parse(R"({"search": {"api_url": "https://s.example/search",
              "backend": "searxng", "options": {"auth": "basic"}}})").dump());

    // Without an api_url there is nothing to fill in: it stays as written
    // while auth still moves.
    testing::TempDir bare;
    const auto bare_path = bare.path() / "plugins.d" / "tools-web.json";
    WriteFile(bare_path, R"({"search": {"backend": "", "auth": "basic"}})");
    REQUIRE(startup::MigrateConfig(bare.path(), models, false).errors.empty());
    CHECK(nlohmann::ordered_json::parse(common::ReadFile(bare_path).contents).dump() ==
          nlohmann::ordered_json::parse(R"({"search": {"backend": "",
              "options": {"auth": "basic"}}})").dump());
}

TEST_CASE("tools-web.json touched by both migrations: one entry, and an honest failure",
          "[config_migration][tools_web]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const char* permissions = R"({"plugins": {"tools-web": {"default": "allow"}}})";

    SECTION("both apply: the report holds the file once, as it ends up") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json", permissions);
        const auto path = config.path() / "plugins.d" / "tools-web.json";
        WriteFile(path, R"({"search": {"api_url": "https://s.example/search"}})");
        for (const bool dry_run : {true, false}) {
            CAPTURE(dry_run);
            const auto report = startup::MigrateConfig(config.path(), models, dry_run);
            REQUIRE(report.errors.empty());
            const auto entries = std::count_if(report.files.begin(), report.files.end(),
                                               [&](const auto& file) { return file.first == path; });
            CHECK(entries == 1);
            const auto it = std::find_if(report.files.begin(), report.files.end(),
                                         [&](const auto& file) { return file.first == path; });
            REQUIRE(it != report.files.end());
            const auto text = nlohmann::json::parse(it->second);
            CHECK(text.at("search").at("backend") == "searxng");
            CHECK(text.contains("permissions"));
        }
    }
    SECTION("the search half fails: the error says the permission half's rewrite stands") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json", permissions);
        const auto path = config.path() / "plugins.d" / "tools-web.json";
        WriteFile(path, R"({"search": {"api_url": "u", "backend": "ateve", "auth": "basic"}})");
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(report.errors, "keeps only the permission migration's rewrite"));
        CHECK_FALSE(AnyContains(report.errors, "left unchanged"));
        const auto on_disk = nlohmann::json::parse(common::ReadFile(path).contents);
        CHECK(on_disk.contains("permissions"));
        CHECK(on_disk.at("search").contains("auth"));
        CHECK(std::filesystem::exists(path.string() + ".pre-migrate"));
    }
}

TEST_CASE("tools-web's search keys that cannot move exactly leave the file unchanged",
          "[config_migration][tools_web]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const char* text : {
             // auth was SearXNG's; another backend has no such option.
             R"({"search": {"api_url": "u", "backend": "ateve", "auth": "basic"}})",
             // An auth option already set to something else.
             R"({"search": {"api_url": "u", "auth": "basic", "options": {"auth": "bearer"}}})",
             R"({"search": {"api_url": "u", "auth": "basic", "options": []}})",
             // A backend other than searxng, of any type.
             R"({"search": {"api_url": "u", "backend": 5, "auth": "basic"}})",
         }) {
        CAPTURE(text);
        testing::TempDir config;
        const auto path = config.path() / "plugins.d" / "tools-web.json";
        WriteFile(path, text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(report.errors, "plugins.d/tools-web.json"));
        CHECK(AnyContains(report.errors, "left unchanged"));
        CHECK(common::ReadFile(path).contents == text);
        CHECK_FALSE(std::filesystem::exists(path.string() + ".pre-migrate"));
    }
}

TEST_CASE("providers.json and permissions.json fail independently",
          "[config_migration][providers][regression]") {
    // The bug: a providers.json error kept permissions.json, whose rules had
    // all been carried over; the next run then asked to hand-merge them all.
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    SECTION("a bad providers.json entry still retires permissions.json") {
        testing::TempDir config;
        const std::string providers =
            R"({"providers": {"p": {"backend": "openai", "url": "u", "max_tokens_field": 5}}})";
        WriteFile(config.path() / "providers.json", providers);
        WriteFile(config.path() / "permissions.json",
                  R"({"plugins": {"tools-web": {"default": "allow"}}})");
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(report.errors, "providers.json left unchanged"));
        CHECK(common::ReadFile(config.path() / "providers.json").contents == providers);
        CHECK_FALSE(AnyContains(report.notes, "permissions.json was kept"));
        CHECK_FALSE(std::filesystem::exists(config.path() / "permissions.json"));
        CHECK(std::filesystem::exists(config.path() / "permissions.json.pre-migrate"));
        CHECK(ReadJson(config.path() / "plugins.d" / "tools-web.json").contains("permissions"));
    }
    SECTION("a broken permissions.json still lets providers.json migrate") {
        testing::TempDir config;
        WriteFile(config.path() / "providers.json",
                  R"({"providers": {"p": {"backend": "openai", "url": "http://x/v1",
                      "model_info": false, "models": {"m": {}}}}})");
        WriteFile(config.path() / "permissions.json", "{");
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(report.errors, "permissions.json"));
        CHECK(AnyContains(report.errors, "no permissions migrated"));
        CHECK(std::filesystem::exists(config.path() / "permissions.json"));
        CHECK(std::filesystem::exists(config.path() / "providers.json.pre-migrate"));
        CHECK_FALSE(ReadJson(config.path() / "providers.json")
                        .at("providers").at("p").contains("model_info"));
    }
}
