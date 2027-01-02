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
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/startup/config_migration.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "../plugins/server/checklist/permission.hpp"
#include "../plugins/server/memory/permission.hpp"
#include "../plugins/server/node/permission.hpp"
#include "../plugins/server/subagents/spawn_permission_model.hpp"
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
#include "settings.hpp"
#include "skills_model.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;

namespace {

const std::filesystem::path kData =
    std::filesystem::path(MINIMAL_TESTS_DATA_DIR) / "permission_migration";

// Every bundled plugin's spec and model, as the server registers them.
// Without memory's when its memory.json still sets `writes_prompt`: the
// plugin refuses that file, so on the config being migrated it is not loaded.
void RegisterAll(tools::PermissionModelRegistry& models, bool with_memory = true) {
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
    model("subagents", subagents::MakeSpawnPermissionModel());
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
    {"grep", true},      {"grep_files", true},     {"glob", true},     {"bash"},
    {"python_exec"},     {"python_interrupt"},     {"python_restart"},  {"memory_read"},
    {"memory_save"},     {"memory_forget"},        {"checklist_set"}, {"checklist_update"},
    {"checklist_view"},  {"ask_user"},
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
    // The permission half's rewrite carries the spawn allow-list across too.
    CHECK(agent::LoadAgentPresetFrontmatter(config.path() / "agents" / "orchestrator.md")
              .plugins.at("subagents")
              .permissions == nlohmann::json::array({"reviewer", "explore", "general"}));
    CHECK(agent::LoadAgentPresetFrontmatter(config.path() / "agents" / "reference.md")
              .plugins.at("subagents")
              .permissions == nlohmann::json::array({"explore", "general"}));
    CHECK(std::any_of(report.notes.begin(), report.notes.end(), [](const std::string& note) {
        return note.find("agents/orchestrator.md: allowed_subagents is the subagents "
                         "plugin's permissions") != std::string::npos;
    }));

    nlohmann::json expected = ReadJson(kData / "verdicts.json");
    // memory_forget was not probed when the snapshot was recorded; in the
    // old engine it had memory_save's category in every config, so its old
    // verdict is memory_save's. Derived here rather than written into the
    // recorded file, which holds only what the old engine answered.
    // A tool a release split is probed under each name that took over its
    // operations: the old verdict applies to every one of them.
    const std::map<std::string, std::vector<std::string>> splits = {
        {"checklist", {"checklist_set", "checklist_update", "checklist_view"}},
        {"python_interrupt", {"python_interrupt", "python_restart"}},
        {"grep", {"grep", "grep_files"}},
    };
    for (auto& [preset, probes] : expected.items()) {
        if (probes.contains("memory_save {}")) probes["memory_forget {}"] = probes["memory_save {}"];
        nlohmann::json renamed = nlohmann::json::object();
        for (const auto& [probe, verdict] : probes.items()) {
            const auto space = probe.find(' ');
            const auto split = splits.find(probe.substr(0, space));
            if (split == splits.end()) {
                renamed[probe] = verdict;
                continue;
            }
            for (const auto& name : split->second) renamed[name + probe.substr(space)] = verdict;
        }
        probes = std::move(renamed);
    }
    const nlohmann::json operator_slices = OperatorSlices(config.path());
    std::vector<std::string> unexpected;
    for (const auto& entry : std::filesystem::directory_iterator(config.path() / "agents")) {
        if (entry.path().extension() != ".md") continue;
        const auto raw = agent::LoadAgentPresetFrontmatter(entry.path());
        const std::string stem = entry.path().stem().string();
        const nlohmann::json slices = agent::PresetPermissionSlices(raw.plugins);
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
            // spawn_subagent left the category model: its answer is the
            // subagents plugin's per-target model now (a by-name rule carries
            // over -- tested below), pinned by subagents_plugin_test.
            if (probe.rfind("spawn_subagent ", 0) == 0) continue;
            unexpected.push_back(stem + ": " + probe + ": was " + old_mode.get<std::string>() +
                                 ", now " + now + " (" + reason + ")");
        }
        const std::string local = stem + " (project-local)";
        REQUIRE(expected.contains(local));
        const auto project = verdicts(slices, false, expected.at(local));
        const auto operator_only = verdicts(nlohmann::json::object(), true, expected.at(local));
        for (const auto& [probe, mode_reason] : project) {
            if (probe.rfind("spawn_subagent ", 0) == 0) continue;  // as above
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
    for (const auto& [path, text] : again.files) UNSCOPED_INFO(path.string() << "\n" << text);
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
    // Retiring it is no file of the report's: said, so a dry run that would
    // only retire it does not read "nothing to migrate".
    CHECK(std::any_of(report.notes.begin(), report.notes.end(), [](const std::string& note) {
        return note.starts_with("permissions.json would be retired");
    }));
}

// The 1.2 bundled presets (tests/data/preset_plugins_migration/old/, as
// 1.2.0 shipped them) against what --migrate-config makes of them (new/):
// one plugins: map, each comment kept, and a second run with nothing to do.
TEST_CASE("the 1.2 bundled presets migrate to one plugins: map, comments kept",
          "[config_migration][preset_plugins]") {
    const auto data = std::filesystem::path(MINIMAL_TESTS_DATA_DIR) / "preset_plugins_migration";
    testing::TempDir config;
    CopyTree(data / "old", config.path());
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    for (const auto& error : report.errors) UNSCOPED_INFO("error: " << error);
    for (const auto& note : report.notes) UNSCOPED_INFO("note: " << note);
    REQUIRE(report.errors.empty());
    // Only the notice that the shape changed, and the spawn allow-list's
    // new precedence: nothing was left out.
    for (const auto& note : report.notes) {
        INFO(note);
        CHECK((note.find("are one plugins: map now, an entry per plugin") != std::string::npos ||
               note.find("subagents' allowed list is its permissions now") != std::string::npos));
    }

    std::size_t presets = 0;
    for (const auto& entry : std::filesystem::directory_iterator(data / "old" / "agents")) {
        ++presets;
        const auto name = entry.path().filename();
        INFO(name.string());
        const std::string old_text = common::ReadFile(entry.path()).contents;
        const std::string migrated = common::ReadFile(config.path() / "agents" / name).contents;
        CHECK(migrated == common::ReadFile(data / "new" / "agents" / name).contents);
        // Every comment line survives the move, word for word.
        std::istringstream lines(old_text);
        for (std::string line; std::getline(lines, line);) {
            const auto hash = line.find_first_not_of(' ');
            if (hash == std::string::npos || line[hash] != '#') continue;
            INFO(line);
            CHECK(migrated.find(line.substr(hash)) != std::string::npos);
        }
        const auto raw = agent::LoadAgentPresetFrontmatter(config.path() / "agents" / name);
        CHECK_FALSE(raw.plugins.empty());
    }
    CHECK(presets == 9);

    const auto again = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(again.errors.empty());
    CHECK(again.notes.empty());
    CHECK(again.files.empty());
}

TEST_CASE("the bundled config as shipped needs no migration and draws no note",
          "[config_migration][bundled]") {
    // A fresh install's dry run told the user to fix research.md's grep slice
    // by hand: the shipped preset still read as a pre-split one. What ships
    // is already current -- nothing to rewrite, nothing to say.
    testing::TempDir config;
    CopyTree(MINIMAL_BUNDLED_DIR, config.path());
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    for (const auto& error : report.errors) UNSCOPED_INFO("error: " << error);
    for (const auto& note : report.notes) UNSCOPED_INFO("note: " << note);
    for (const auto& [path, text] : report.files) UNSCOPED_INFO(path.string() << "\n" << text);
    CHECK(report.errors.empty());
    CHECK(report.notes.empty());
    CHECK(report.files.empty());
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
        WriteFile(config.path() / "agents" / "x.md.pre-migrate",
                  "---\nname: x\nallowed_tools: [read]\n---\n");
        WriteFile(config.path() / "plugins.d" / "memory.json",
                  R"({"permissions": {"memory_save": "allow", "memory_forget": "allow"}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        REQUIRE(report.errors.empty());
        CHECK(report.files.empty());
        CHECK(modes(config) == both(PermissionMode::AlwaysAllow));
    }
    SECTION("absent, a permission-era preset backup: they keep asking") {
        // The preset backup is the earlier run's trace when it holds a
        // category-model key (MigratedBefore's PermissionEraPreset); one the
        // opencode half made is not (its own regression test).
        testing::TempDir config;
        WriteFile(config.path() / "agents" / "x.md.pre-migrate",
                  "---\nname: x\nallowed_tools: [read]\n---\n");
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"budget_tokens": 3000})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        REQUIRE(report.errors.empty());
        CHECK(modes(config) == both(PermissionMode::Ask));
    }
    SECTION("absent, a permission-era preset this run rewrites: asking from the first run") {
        // The first run's own preset backup made the second run see an old
        // config: it alone wrote the ask, so one run and two differed.
        testing::TempDir config;
        WriteFile(config.path() / "agents" / "x.md",
                  "---\nname: x\nallowed_tools: [read]\n---\nbody\n");
        WriteFile(config.path() / "plugins.d" / "memory.json", R"({"budget_tokens": 3000})");
        REQUIRE(startup::MigrateConfig(config.path(), all, false).errors.empty());
        CHECK(modes(config) == both(PermissionMode::Ask));
        const auto again = startup::MigrateConfig(config.path(), all, false);
        CHECK(again.errors.empty());
        CHECK(again.files.empty());
        CHECK(modes(config) == both(PermissionMode::Ask));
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

TEST_CASE("a permissions.json slice the migration cannot carry is an error, not a loss",
          "[config_migration][regression]") {
    // A typo'd host mode was skipped and permissions.json retired without it;
    // a plugin key became a path outside plugins.d; a string mcp slice beside
    // an mcp__ override threw a json type_error out of the whole migration.
    tools::PermissionModelRegistry all;
    RegisterAll(all);
    SECTION("a typo'd mode") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json",
                  R"({"plugins": {"tools-web": {"hosts": {"example.com": "alow"}}}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        CHECK(AnyContains(report.errors, "hosts.example.com"));
        CHECK(std::filesystem::exists(config.path() / "permissions.json"));
    }
    SECTION("a plugin name that is a path") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json",
                  R"({"plugins": {"../settings": {"default": "ask"}}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        CHECK(AnyContains(report.errors, "not a plugin name"));
        CHECK_FALSE(std::filesystem::exists(config.path() / "settings.json"));
    }
    SECTION("a whole-slice tools-web mode") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json", R"({"plugins": {"tools-web": "deny"}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        CHECK(AnyContains(report.errors, "plugins.tools-web: must be an object"));
        CHECK(std::filesystem::exists(config.path() / "permissions.json"));
    }
    SECTION("a null mcp slice says nothing") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json",
                  R"({"plugins": {"mcp": null, "tools-web": null},
                      "per_tool_overrides": {"mcp__srv__run": "deny"}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        CHECK(report.errors.empty());
        CHECK(ReadJson(config.path() / "plugins.d" / "mcp.json").at("permissions") ==
              nlohmann::json{{"tools", {{"mcp__srv__run", "deny"}}}});
    }
    SECTION("a list mcp slice") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json", R"({"plugins": {"mcp": ["ask"]}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        CHECK(AnyContains(report.errors, "plugins.mcp: must be a mode or an object"));
    }
    SECTION("a whole-slice mcp mode alone") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json", R"({"plugins": {"mcp": "deny"}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        CHECK(report.errors.empty());
        CHECK(ReadJson(config.path() / "plugins.d" / "mcp.json").at("permissions") ==
              nlohmann::json{{"default", "deny"}});
    }
    SECTION("a whole-slice mcp mode beside a per-tool override") {
        testing::TempDir config;
        WriteFile(config.path() / "permissions.json",
                  R"({"plugins": {"mcp": "allow"},
                      "per_tool_overrides": {"mcp__srv__run": "deny"}})");
        const auto report = startup::MigrateConfig(config.path(), all, false);
        CHECK(report.errors.empty());
        CHECK(ReadJson(config.path() / "plugins.d" / "mcp.json").at("permissions") ==
              nlohmann::json{{"default", "allow"}, {"tools", {{"mcp__srv__run", "deny"}}}});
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
    // Owner-only, as a file holding literal keys should be: the rewrite keeps
    // that mode (it was a fresh file at the umask's 0644).
    std::filesystem::permissions(path, std::filesystem::perms::owner_read |
                                           std::filesystem::perms::owner_write);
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
    CHECK((std::filesystem::status(path).permissions() & std::filesystem::perms::all) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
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

TEST_CASE("providers.json: a local entry discovering with no dialect is a note, not a rewrite",
          "[config_migration][providers]") {
    // Only the dialect reads a discovered model's window now. Which server
    // answers a local URL -- llama.cpp, vLLM -- the run cannot know and does
    // not probe, so it says so and leaves the entry as it is.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const std::string url :
         {"http://localhost:8000/v1", "http://127.0.0.1:8080/v1", "http://[::1]:8000/v1",
          "http://0.0.0.0:8080/v1", "http://user:secret@LOCALHOST/v1",
          "http://llama.localhost:8000/v1", "http://localhost.:8000/v1"}) {
        CAPTURE(url);
        testing::TempDir config;
        const std::string text =
            nlohmann::json{{"providers",
                            {{"local", {{"backend", "openai"}, {"url", url}, {"discover", true}}}}}}
                .dump();
        WriteFile(config.path() / "providers.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(report.errors.empty());
        CHECK(report.files.empty());
        CHECK(AnyContains(report.notes, "provider 'local': discovers its models from a local "
                                        "server with no \"dialect\""));
        CHECK(AnyContains(report.notes, "add \"dialect\": \"llamacpp\" or \"vllm\""));
        // The server is named by host and port, never with its credentials.
        CHECK_FALSE(AnyContains(report.notes, "secret"));
        CHECK_FALSE(AnyContains(report.notes, "user:"));
        CHECK(common::ReadFile(config.path() / "providers.json").contents == text);
        CHECK_FALSE(std::filesystem::exists(config.path() / "providers.json.pre-migrate"));
    }
}

TEST_CASE("providers.json: no dialect note where the window has another source",
          "[config_migration][providers]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "providers.json", R"({"providers": {
      "dialected": {"backend": "openai", "url": "http://localhost:8000/v1",
                    "dialect": "llamacpp", "discover": true},
      "remote": {"backend": "openai", "url": "https://api.example.com/v1", "discover": true},
      "lookalike": {"backend": "openai", "url": "http://localhost.example.com/v1",
                    "discover": true},
      "in-path": {"backend": "openai", "url": "https://example.com/localhost/v1",
                  "discover": true},
      "named-127": {"backend": "openai", "url": "http://127.example.com/v1",
                    "discover": true},
      "static": {"backend": "openai", "url": "http://localhost:8000/v1",
                 "models": {"m": {"context_window_tokens": 8192}}},
      "declared": {"backend": "openai", "url": "http://localhost:8000/v1", "discover": true,
                   "context_window_tokens": 8192},
      "other": {"backend": "anthropic", "url": "http://localhost:8000", "discover": true},
      "became-litellm": {"backend": "openai", "url": "http://127.0.0.1:4000/v1",
                         "discover": true, "model_info": true},
      "rewritten": {"backend": "openai", "url": "http://127.0.0.1:8080/v1", "discover": true,
                    "max_tokens_field": "max_tokens"}}})");
    for (const bool dry_run : {true, false}) {
        CAPTURE(dry_run);
        const auto report = startup::MigrateConfig(config.path(), models, dry_run);
        CHECK(report.errors.empty());
        std::size_t dialect_notes = 0;
        for (const auto& note : report.notes) {
            if (note.find("with no \"dialect\"") != std::string::npos) ++dialect_notes;
        }
        // Only the entry the rewrite left without a dialect; the one it gave
        // litellm's has its window.
        CHECK(dialect_notes == 1);
        CHECK(AnyContains(report.notes, "provider 'rewritten': discovers its models"));
        CHECK(AnyContains(report.notes, "whichever server answers 127.0.0.1:8080 "));
    }
    const auto migrated = ReadJson(config.path() / "providers.json");
    CHECK(migrated.at("providers").at("became-litellm").at("dialect") == "litellm");
    CHECK_FALSE(migrated.at("providers").at("rewritten").contains("dialect"));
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

TEST_CASE("an override on a model-governed tool is carried or said, never lost",
          "[config_migration]") {
    // web_search's override hit neither the MCP branch nor the "dropped"
    // note (it has an owner), and web_fetch's capped the whole host slice;
    // a skill deny vanished.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "permissions.json",
              R"({"per_tool_overrides": {"web_search": "deny", "skill": "deny"}})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    const auto web = ReadJson(config.path() / "plugins.d" / "tools-web.json");
    CHECK(web.at("permissions").at("default") == "deny");
    CHECK(AnyContains(report.notes, "per_tool_overrides.web_search=deny now caps both"));
    CHECK(AnyContains(report.notes, "per_tool_overrides.skill=deny was not carried over -- "
                                    "skills takes its own keys"));

    // A looser rule on one web tool keeps the other's deny.
    testing::TempDir mixed;
    WriteFile(mixed.path() / "permissions.json",
              R"({"per_tool_overrides": {"web_fetch": "allow", "web_search": "deny"}})");
    const auto mixed_report = startup::MigrateConfig(mixed.path(), models, false);
    REQUIRE(mixed_report.errors.empty());
    CHECK(ReadJson(mixed.path() / "plugins.d" / "tools-web.json").at("permissions").at("default") ==
          "deny");
    // Each rule is said as what it became: the looser one never "caps both".
    CHECK(AnyContains(mixed_report.notes, "per_tool_overrides.web_search=deny now caps both"));
    CHECK(AnyContains(mixed_report.notes, "per_tool_overrides.web_fetch=allow was not carried "
                                          "over: the rule on web_search is stricter"));
    CHECK_FALSE(AnyContains(mixed_report.notes, "web_fetch=allow now caps both"));

    // An allow alone narrows nothing.
    testing::TempDir open;
    WriteFile(open.path() / "permissions.json", R"({"per_tool_overrides": {"web_fetch": "allow"}})");
    const auto open_report = startup::MigrateConfig(open.path(), models, false);
    REQUIRE(open_report.errors.empty());
    CHECK(AnyContains(open_report.notes, "web_fetch=allow was not carried over: it narrows nothing"));

    // Review: the cap was judged against the sibling rule alone, so a rule
    // under a stricter read_only claimed to cap both. What actually caps is
    // named.
    testing::TempDir capped;
    WriteFile(capped.path() / "permissions.json",
              R"({"fallback": {"read_only": "deny"}, "per_tool_overrides": {"web_fetch": "ask"}})");
    const auto capped_report = startup::MigrateConfig(capped.path(), models, false);
    REQUIRE(capped_report.errors.empty());
    CHECK(ReadJson(capped.path() / "plugins.d" / "tools-web.json").at("permissions").at("default") ==
          "deny");
    CHECK(AnyContains(capped_report.notes, "per_tool_overrides.web_fetch=ask was not carried "
                                           "over: read_only is stricter"));
    CHECK_FALSE(AnyContains(capped_report.notes, "web_fetch=ask now caps both"));

    // A preset's rule under the operator's stricter one on the sibling.
    testing::TempDir layered;
    WriteFile(layered.path() / "permissions.json",
              R"({"per_tool_overrides": {"web_search": "deny"}})");
    WriteFile(layered.path() / "agents" / "p.md",
              "---\nname: p\nallowed_tools: [web_search, web_fetch]\n"
              "permission:\n  web_fetch: ask\n---\nBody.\n");
    const auto layered_report = startup::MigrateConfig(layered.path(), models, false);
    REQUIRE(layered_report.errors.empty());
    CHECK(AnyContains(layered_report.notes, "web_fetch=ask was not carried over: "
                                            "permissions.json's rule on web_search is stricter"));
    CHECK_FALSE(AnyContains(layered_report.notes, "web_fetch=ask now caps both"));
}

TEST_CASE("a preset's read_only meets the operator's web override, the stricter standing",
          "[config_migration][regression]") {
    // Review: WebBase took a preset's read_only without the operator's
    // per-tool override, so web_search=deny under read_only=allow migrated
    // to a preset slice ("default": "ask") that replaced the operator's deny.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "permissions.json",
              R"({"per_tool_overrides": {"web_search": "deny", "web_fetch": "deny"}})");
    WriteFile(config.path() / "agents" / "p.md",
              "---\nname: p\nallowed_tools: [web_search, web_fetch]\n"
              "permission_mode: {read_only: allow}\n---\nBody.\n");
    REQUIRE(startup::MigrateConfig(config.path(), models, false).errors.empty());
    CHECK(ReadJson(config.path() / "plugins.d" / "tools-web.json").at("permissions").at("default") ==
          "deny");
    const auto raw = agent::LoadAgentPresetFrontmatter(config.path() / "agents" / "p.md");
    const nlohmann::json slices = agent::PresetPermissionSlices(raw.plugins);
    INFO(slices.dump());
    // Nothing wider than the operator's deny: no default of its own, or deny.
    if (slices.contains("tools-web")) {
        CHECK(slices.at("tools-web").value("default", "deny") == "deny");
    }
}

TEST_CASE("a preset already half in the new shape is refused, and notes nothing",
          "[config_migration]") {
    // allowed_tools beside tools: (or plugins: entries with slices) had one
    // of the two overwritten by the rewrite. And a preset the rewrite left
    // unchanged still reported its resolution notes, as if carried over.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const std::string mixed =
        "---\nname: mixed\nallowed_tools: [read, bash]\ntools: [grep]\n"
        "permission:\n  nobody_tool: deny\n---\nBody.\n";
    const std::string slices =
        "---\nname: slices\nallowed_tools: [read]\nplugins:\n  - skills: {\"*\": allow}\n"
        "---\nBody.\n";
    WriteFile(config.path() / "agents" / "mixed.md", mixed);
    WriteFile(config.path() / "agents" / "slices.md", slices);
    // tools: with no allowed_tools: the rewrite set tools: over it.
    const std::string bare = "---\nname: bare\ntools: [grep]\npermission_mode:\n  execute: ask\n"
                             "---\nBody.\n";
    WriteFile(config.path() / "agents" / "bare.md", bare);
    const auto report = startup::MigrateConfig(config.path(), models, false);
    CHECK(AnyContains(report.errors, "agents/bare.md: has both permission-era keys and tools:"));
    CHECK(common::ReadFile(config.path() / "agents" / "bare.md").contents == bare);
    CHECK(AnyContains(report.errors, "agents/mixed.md: has both permission-era keys and tools:"));
    CHECK(AnyContains(report.errors, "agents/slices.md: its plugins: list already holds"));
    // Refused, so the tool-shape edit leaves it too, though `grep` was split.
    CHECK_FALSE(AnyContains(report.notes, "agents/mixed.md"));
    CHECK_FALSE(AnyContains(report.notes, "agents/bare.md: its tools: list"));
    CHECK(common::ReadFile(config.path() / "agents" / "mixed.md").contents == mixed);
    CHECK(common::ReadFile(config.path() / "agents" / "slices.md").contents == slices);
}

TEST_CASE("a bundled client plugin's settings file is renamed to its plugin's name, once",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    testing::TempDir bundled;
    WriteFile(bundled.path() / "chat-view" / "minimal_chat_view.so", "stub");
    WriteFile(bundled.path() / "minimal_tools_panel.so", "stub");
    WriteFile(bundled.path() / "minimal_tab_bar.so", "stub");
    const auto dir = config.path() / "client-plugins.d";
    WriteFile(dir / "minimal_chat_view.json", R"({"fold_tools": "collapsed"})");
    WriteFile(dir / "minimal_tools_panel.json", "{}");
    WriteFile(dir / "tools-panel.json", R"({"output_lines": 3})");
    WriteFile(dir / "minimal_mystery.json", "{}");  // no such bundled module: a user's
    WriteFile(dir / "minimal_tab_bar.json", "{}");
    std::filesystem::create_symlink(config.path() / "nowhere.json", dir / "tab-bar.json");
    const startup::MigrationHost host{.bundled_client_plugin_dir = bundled.path()};

    const auto dry = startup::MigrateConfig(config.path(), models, true, {}, host);
    CHECK(AnyContains(dry.notes, "client-plugins.d/minimal_chat_view.json would be renamed to "
                                 "client-plugins.d/chat-view.json"));
    CHECK(std::filesystem::exists(dir / "minimal_chat_view.json"));
    // A change like any other: listed among the files (what the install's dry
    // run reads), with what the renamed file holds.
    CHECK(std::any_of(dry.files.begin(), dry.files.end(), [&](const auto& file) {
        return file.first == dir / "chat-view.json" &&
               nlohmann::json::parse(file.second).at("fold_tools") == "collapsed";
    }));

    const auto report = startup::MigrateConfig(config.path(), models, false, {}, host);
    CHECK_FALSE(std::filesystem::exists(dir / "minimal_chat_view.json"));
    CHECK(ReadJson(dir / "chat-view.json").at("fold_tools") == "collapsed");
    // Never over an existing file: both stay, and the error says to merge.
    CHECK(AnyContains(report.errors, "client-plugins.d/tools-panel.json exists too"));
    CHECK(ReadJson(dir / "tools-panel.json").at("output_lines") == 3);
    CHECK(std::filesystem::exists(dir / "minimal_tools_panel.json"));
    CHECK(std::filesystem::exists(dir / "minimal_mystery.json"));
    // A dangling symlink at the target is something there too, never
    // replaced.
    CHECK(AnyContains(report.errors, "client-plugins.d/tab-bar.json exists too"));
    CHECK(std::filesystem::is_symlink(dir / "tab-bar.json"));
    CHECK(std::filesystem::exists(dir / "minimal_tab_bar.json"));
    // A bundled dir that cannot be read is said, never a silent skip.
    WriteFile(dir / "minimal_logo.json", "{}");
    const auto unread = startup::MigrateConfig(
        config.path(), models, true, {},
        {.bundled_client_plugin_dir = bundled.path() / "no-such-dir"});
    CHECK(AnyContains(unread.notes, "not checked for files named for a module"));
    std::filesystem::remove(dir / "minimal_logo.json");
    // Once: nothing is left to rename.
    const auto again = startup::MigrateConfig(config.path(), models, false, {}, host);
    CHECK_FALSE(AnyContains(again.notes, "renamed"));
}

TEST_CASE("with no plugin loaded only the permission migration is skipped, and says so",
          "[config_migration]") {
    tools::PermissionModelRegistry none;
    testing::TempDir config;
    const std::string permissions = R"({"per_tool_overrides": {"bash": "deny"}})";
    WriteFile(config.path() / "permissions.json", permissions);
    WriteFile(config.path() / "settings.json", R"({"small_model": "local/tiny"})");
    const auto report = startup::MigrateConfig(config.path(), none, false, {},
                                               {.plugins_loaded = false});
    CHECK(report.errors.empty());
    CHECK(AnyContains(report.notes, "the permission migration was skipped"));
    CHECK(common::ReadFile(config.path() / "permissions.json").contents == permissions);
    CHECK_FALSE(std::filesystem::exists(config.path() / "permissions.json.pre-migrate"));
    // The opencode half needs no plugin: small_model still converts.
    CHECK(ReadJson(config.path() / "settings.json").at("compaction").at("compaction_model") ==
          "local/tiny");
}

TEST_CASE("an opencode-half plugin backup is not a permission migration having run",
          "[config_migration]") {
    // The opencode half backs up a plugins.d file it rewrites for its
    // secret:opencode-compat references, on a config the permission
    // migration never touched: a re-run took that backup for the permission
    // migration's trace and gated memory's tools "ask".
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "plugins.d" / "tools-web.json",
              R"({"search": {"api_key": "secret:opencode-compat:brave"}})");
    WriteFile(config.path() / "plugins.d" / "memory.json", R"({"budget_tokens": 3000})");
    (void)startup::MigrateConfig(config.path(), models, false);
    REQUIRE(std::filesystem::exists(config.path() / "plugins.d" / "tools-web.json.pre-migrate"));
    // Under another plugin's name too: the content, not the name, decides.
    WriteFile(config.path() / "plugins.d" / "cost-tracker.json.pre-migrate",
              R"({"rate_sources": [{"api_key": "secret:opencode-compat:litellm"}]})");
    const auto rerun = startup::MigrateConfig(config.path(), models, false);
    CHECK(rerun.errors.empty());
    CHECK_FALSE(ReadJson(config.path() / "plugins.d" / "memory.json").contains("permissions"));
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

// --- coming from opencode ------------------------------------------------------------

TEST_CASE("an opencode-shaped providers.json entry becomes core's, once",
          "[config_migration][providers][opencode]") {
    testing::TempDir config;
    const auto path = config.path() / "providers.json";
    WriteFile(path, R"json({
      "providers": {
        "local": {
          "npm": "@ai-sdk/openai-compatible",
          "name": "LM Studio (local)",
          "options": {"baseURL": "http://127.0.0.1:1234/v1", "apiKey": "{env:LMSTUDIO_KEY}",
                      "headers": {"X-Oven": "hot"}, "timeout": 30000},
          "models": {
            "qwen": {"name": "Qwen", "limit": {"context": 128000, "output": 65536},
                     "options": {"provider": {"only": ["z-ai/fp8"]}, "temperature": 0.1},
                     "parameters": {"temperature": 0.7}},
            "bare": {"options": {"seed": 7}}
          }
        },
        "gateway": {"backend": "openai", "url": "http://x/v1",
                    "options": {"max_tokens_field": "max_completion_tokens"},
                    "models": {"m": {}}},
        "keyless": {"npm": "@ai-sdk/openai-compatible", "options": {"baseURL": "http://k/v1"},
                    "models": {"m": {}}}
      }
    })json");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    REQUIRE(report.files.size() == 1);
    CHECK(AnyContains(report.notes, "provider 'local': converted from opencode's provider shape"));
    CHECK(AnyContains(report.notes, "provider 'local': options.timeout was dropped"));
    // Its key was in opencode's credential store, which nothing reads: said.
    CHECK(AnyContains(report.notes, "provider 'keyless': has no api_key"));
    CHECK_FALSE(AnyContains(report.notes, "provider 'local': has no api_key"));

    // In place of what each came from; a native key already set won and wins.
    const auto migrated = nlohmann::ordered_json::parse(common::ReadFile(path).contents);
    CHECK(migrated.at("providers").at("local").dump() ==
          nlohmann::ordered_json::parse(R"({"backend": "openai",
              "url": "http://127.0.0.1:1234/v1", "api_key": "env:LMSTUDIO_KEY",
              "headers": {"X-Oven": "hot"},
              "models": {
                "qwen": {"context_window_tokens": 128000, "max_tokens": 65536,
                         "parameters": {"provider": {"only": ["z-ai/fp8"]}, "temperature": 0.7}},
                "bare": {"parameters": {"seed": 7}}}})").dump());
    // A core entry's options are its backend's: not opencode's to convert.
    CHECK(migrated.at("providers").at("gateway").at("options") ==
          nlohmann::ordered_json{{"max_tokens_field", "max_completion_tokens"}});

    // What it wrote is what core and provider-openai accept.
    plugins::ServiceRegistry services;
    services.Seal();
    config::ProviderConfigExtensions extensions;
    extensions.AddTranslator(std::make_shared<provider_openai::OpenAiEntryValidator>(&services));
    CHECK_NOTHROW(config::ParseProvidersConfig(nlohmann::json::parse(migrated.dump()), {},
                                               &extensions));

    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("opencode provider entries that cannot carry over leave providers.json unchanged",
          "[config_migration][providers][opencode]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const char* entry : {
             // The npm package names no wire shape here, and no backend is set.
             R"({"npm": "@ai-sdk/anthropic", "options": {"baseURL": "https://x/v1"}})",
             // Substitutions with no equivalent: the key would go out verbatim.
             R"({"backend": "openai", "options": {"baseURL": "http://x/v1",
                 "apiKey": "{file:~/.key}"}})",
             R"({"backend": "openai", "options": {"baseURL": "http://x/v1",
                 "apiKey": "Bearer {env:X}"}})",
             R"({"backend": "openai", "url": "http://x/v1",
                 "models": {"m": {"limit": {"context": "big"}}}})",
             // An empty {env:} names no variable.
             R"({"backend": "openai", "options": {"baseURL": "http://x/v1", "apiKey": "{env:}"}})",
             // Fields of the wrong type: refused, never guessed at.
             R"({"backend": "openai", "options": {"baseURL": 5}})",
             R"({"backend": "openai", "options": {"baseURL": "http://x/v1", "apiKey": 5}})",
             R"({"backend": "openai", "options": "http://x/v1"})",
             R"({"backend": "openai", "url": "http://x/v1",
                 "models": {"m": {"options": {"seed": 1}, "parameters": "seed=1"}}})",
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

TEST_CASE("settings.json's server lifetime keys become the pending-task lifecycle's",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const auto migrate = [&models](const std::string& text) {
        testing::TempDir config;
        const auto path = config.path() / "settings.json";
        WriteFile(path, text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        REQUIRE(report.errors.empty());
        const auto migrated = ReadJson(path);
        // What it writes is what the server reads, and a second run finds
        // nothing left to do.
        CHECK_NOTHROW(config::ParseSettingsConfig(migrated));
        const auto again = startup::MigrateConfig(config.path(), models, false);
        CHECK(again.files.empty());
        CHECK(again.errors.empty());
        return std::make_pair(migrated, report.notes);
    };

    SECTION("0 still never exits") {
        const auto [doc, notes] = migrate(R"({"server": {"idle_shutdown_seconds": 0}})");
        CHECK(doc == nlohmann::json::parse(R"({"server": {"idle_grace_ms": 0}})"));
        CHECK(AnyContains(notes, "never exits"));
    }
    SECTION("the old default gives way to the new one") {
        const auto [doc, notes] = migrate(
            R"({"default_model": "a/b", "server": {"idle_shutdown_seconds": 5}})");
        CHECK(doc == nlohmann::json::parse(R"({"default_model": "a/b"})"));
        CHECK(AnyContains(notes, "old default"));
    }
    SECTION("a chosen linger carries over as the same span") {
        const auto [doc, notes] = migrate(R"({"server": {"idle_shutdown_seconds": 60}})");
        CHECK(doc == nlohmann::json::parse(R"({"server": {"idle_grace_ms": 60000}})"));
    }
    SECTION("idle_grace_ms already set wins") {
        const auto [doc, notes] =
            migrate(R"({"server": {"idle_shutdown_seconds": 60, "idle_grace_ms": 250}})");
        CHECK(doc == nlohmann::json::parse(R"({"server": {"idle_grace_ms": 250}})"));
        // Even over an old value nothing could convert: it is only dropped.
        for (const std::string text :
             {R"({"server": {"idle_shutdown_seconds": "soon", "idle_grace_ms": 250}})",
              R"({"server": {"idle_shutdown_seconds": 18446744073709551615, "idle_grace_ms": 250}})"}) {
            const auto [dropped, dropped_notes] = migrate(text);
            CHECK(dropped == nlohmann::json::parse(R"({"server": {"idle_grace_ms": 250}})"));
        }
    }
    SECTION("a warm-up budget past what idle_grace_ms holds is still only dropped") {
        const auto [doc, notes] =
            migrate(R"({"server": {"discovery_warmup_timeout_seconds": 18446744073709551615}})");
        CHECK(doc == nlohmann::json::object());
        CHECK(AnyContains(notes, "no budget"));
    }
    SECTION("the warm-up budget goes; a disabled warm-up stays disabled") {
        const auto [kept, kept_notes] =
            migrate(R"({"server": {"discovery_warmup_timeout_seconds": 15}})");
        CHECK(kept == nlohmann::json::object());
        CHECK(AnyContains(kept_notes, "no budget"));
        const auto [off, off_notes] =
            migrate(R"({"server": {"discovery_warmup_timeout_seconds": 0}})");
        CHECK(off == nlohmann::json::parse(R"({"server": {"discovery_warmup": false}})"));
    }
    SECTION("both keys in one rewrite") {
        const auto [doc, notes] = migrate(
            R"({"server": {"idle_shutdown_seconds": 30, "discovery_warmup_timeout_seconds": 0}})");
        CHECK(doc == nlohmann::json::parse(
                         R"({"server": {"idle_grace_ms": 30000, "discovery_warmup": false}})"));
        CHECK(notes.size() == 2);
    }
    SECTION("keys already in the new shape win over the old ones") {
        const auto [doc, notes] = migrate(
            R"({"server": {"idle_shutdown_seconds": 0, "idle_grace_ms": 2000,)"
            R"( "discovery_warmup_timeout_seconds": 0, "discovery_warmup": true}})");
        CHECK(doc == nlohmann::json::parse(
                         R"({"server": {"idle_grace_ms": 2000, "discovery_warmup": true}})"));
    }
    SECTION("a settings.json another half refused is not rewritten over the refusal") {
        testing::TempDir config;
        const std::string text = R"({"small_model": "a/b", "memory": {"compaction_model": "c/d"},)"
                                 R"( "server": {"idle_shutdown_seconds": 60}})";
        WriteFile(config.path() / "settings.json", text);
        const auto refused = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(refused.errors, "settings.json left unchanged"));
        CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
    }
    SECTION("a dry run reports the rewrite and writes nothing") {
        testing::TempDir config;
        const std::string text = R"({"server": {"idle_shutdown_seconds": 0}})";
        WriteFile(config.path() / "settings.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
        REQUIRE(report.files.size() == 1);
        CHECK(nlohmann::json::parse(report.files.front().second) ==
              nlohmann::json::parse(R"({"server": {"idle_grace_ms": 0}})"));
        CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
    }
    SECTION("a value that cannot carry over leaves the whole file as it was") {
        for (const std::string text :
             {R"({"server": {"idle_shutdown_seconds": "soon"}})",
              // The second key is the bad one: the first is not half-written.
              R"({"server": {"idle_shutdown_seconds": 30, "discovery_warmup_timeout_seconds": -1}})"}) {
            testing::TempDir config;
            WriteFile(config.path() / "settings.json", text);
            const auto refused = startup::MigrateConfig(config.path(), models, false);
            CHECK(AnyContains(refused.errors, "is not a whole number of seconds"));
            CHECK(AnyContains(refused.errors, "settings.json left unchanged"));
            CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
            CHECK_FALSE(std::filesystem::exists(config.path() / "settings.json.pre-migrate"));
        }
        // Past what idle_grace_ms holds: the rewrite would not load.
        // An unsigned integer past int64 too: refused, never a raw library
        // exception.
        for (const std::string text : {R"({"server": {"idle_shutdown_seconds": 9223372036854775807}})",
                                       R"({"server": {"idle_shutdown_seconds": 18446744073709551615}})",
                                       R"({"server": {"idle_shutdown_seconds": 5000000000}})"}) {
            testing::TempDir config;
            WriteFile(config.path() / "settings.json", text);
            const auto refused = startup::MigrateConfig(config.path(), models, false);
            CHECK(AnyContains(refused.errors, "is longer than server.idle_grace_ms can hold"));
            CHECK(AnyContains(refused.errors, "settings.json left unchanged"));
            CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
        }
    }
    SECTION("the longest span that carries over loads") {
        const auto longest =
            std::chrono::duration_cast<std::chrono::seconds>(common::kMaxDeadline).count();
        testing::TempDir config;
        WriteFile(config.path() / "settings.json",
                  R"({"server": {"idle_shutdown_seconds": )" + std::to_string(longest) + "}}");
        REQUIRE(startup::MigrateConfig(config.path(), models, false).errors.empty());
        CHECK_NOTHROW(config::ParseSettingsConfig(
            nlohmann::json::parse(common::ReadFile(config.path() / "settings.json").contents)));
    }
}

TEST_CASE("settings.json's memory section becomes compaction, its page size goes to sessions",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    // The rewrite's text, its notes, and a second run finding nothing to do.
    const auto migrate = [&models](const std::string& text) {
        testing::TempDir config;
        const auto path = config.path() / "settings.json";
        WriteFile(path, text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        REQUIRE(report.errors.empty());
        CHECK(std::filesystem::exists(path.string() + ".pre-migrate"));
        const std::string migrated = common::ReadFile(path).contents;
        CHECK_NOTHROW(config::ParseSettingsConfig(nlohmann::json::parse(migrated)));
        const auto again = startup::MigrateConfig(config.path(), models, false);
        CHECK(again.files.empty());
        CHECK(again.errors.empty());
        CHECK(common::ReadFile(path).contents == migrated);
        return std::make_pair(nlohmann::ordered_json::parse(migrated), report.notes);
    };

    SECTION("the shipped section: renamed in place, order and comments kept") {
        const auto [doc, notes] = migrate(R"({"default_agent_preset": "helper",
            "memory": {"// why": "long sessions", "auto_compact": false,
                       "context_compaction_trigger": {"percent": 70},
                       "compaction_strategy": "structured", "scrollback_page_size": 50},
            "logging": {"level": "info"}})");
        CHECK(doc.dump() == nlohmann::ordered_json::parse(R"({"default_agent_preset": "helper",
            "compaction": {"// why": "long sessions", "auto_compact": false,
                           "context_compaction_trigger": {"percent": 70},
                           "compaction_strategy": "structured"},
            "sessions": {"scrollback_page_size": 50},
            "logging": {"level": "info"}})").dump());
        CHECK(AnyContains(notes, "memory is compaction now"));
        CHECK(AnyContains(notes, "sessions.scrollback_page_size now"));
    }
    SECTION("sections already there take the keys, in their own place") {
        const auto [doc, notes] = migrate(R"({"sessions": {"detached_idle_ttl_seconds": 60},
            "memory": {"auto_compact": false, "scrollback_page_size": 50},
            "compaction": {"compaction_strategy": "summarize", "auto_compact": false}})");
        CHECK(doc.dump() == nlohmann::ordered_json::parse(R"({
            "sessions": {"detached_idle_ttl_seconds": 60, "scrollback_page_size": 50},
            "compaction": {"compaction_strategy": "summarize", "auto_compact": false}})").dump());
    }
    SECTION("only the page size: no compaction section is made") {
        const auto [doc, notes] = migrate(R"({"memory": {"scrollback_page_size": 50}})");
        CHECK(doc == nlohmann::ordered_json::parse(R"({"sessions": {"scrollback_page_size": 50}})"));
        CHECK_FALSE(AnyContains(notes, "memory is compaction now"));
    }
    SECTION("an empty section goes") {
        const auto [doc, notes] = migrate(R"({"memory": {}, "default_model": "a/b"})");
        CHECK(doc == nlohmann::ordered_json::parse(R"({"default_model": "a/b"})"));
        CHECK(AnyContains(notes, "empty memory section dropped"));
    }
    SECTION("a clashing comment: the new section's stays, said") {
        const auto [doc, notes] =
            migrate(R"({"memory": {"//": "old"}, "compaction": {"//": "new"}})");
        CHECK(doc == nlohmann::ordered_json::parse(R"({"compaction": {"//": "new"}})"));
        CHECK(AnyContains(notes, "memory's comment \"//\" dropped"));
    }
    SECTION("two values for one key, or a section of the wrong shape, are refused") {
        for (const std::string text :
             {R"({"memory": {"auto_compact": false}, "compaction": {"auto_compact": true}})",
              R"({"memory": {"scrollback_page_size": 50}, "sessions": {"scrollback_page_size": 9}})",
              R"({"memory": 5})", R"({"memory": {"auto_compact": false}, "compaction": []})",
              R"({"memory": {"scrollback_page_size": 50}, "sessions": "x"})"}) {
            CAPTURE(text);
            testing::TempDir config;
            WriteFile(config.path() / "settings.json", text);
            const auto refused = startup::MigrateConfig(config.path(), models, false);
            CHECK(AnyContains(refused.errors, "settings.json left unchanged"));
            CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
            CHECK_FALSE(std::filesystem::exists(config.path() / "settings.json.pre-migrate"));
        }
        testing::TempDir config;
        WriteFile(config.path() / "settings.json",
                  R"({"memory": {"auto_compact": false}, "compaction": {"auto_compact": true}})");
        CHECK(AnyContains(startup::MigrateConfig(config.path(), models, false).errors,
                          "memory.auto_compact and compaction.auto_compact hold different values"));
    }
    SECTION("a dry run reports the rewrite and writes nothing") {
        testing::TempDir config;
        const std::string text = R"({"memory": {"auto_compact": false}})";
        WriteFile(config.path() / "settings.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
        REQUIRE(report.files.size() == 1);
        CHECK(nlohmann::json::parse(report.files.front().second) ==
              nlohmann::json::parse(R"({"compaction": {"auto_compact": false}})"));
        CHECK(AnyContains(report.notes, "memory is compaction now"));
        CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
        CHECK_FALSE(std::filesystem::exists(config.path() / "settings.json.pre-migrate"));
    }
    SECTION("after the server keys, in the same rewrite") {
        testing::TempDir config;
        WriteFile(config.path() / "settings.json",
                  R"({"memory": {"auto_compact": false}, "server": {"idle_shutdown_seconds": 0}})");
        const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
        REQUIRE(report.errors.empty());
        REQUIRE(report.files.size() == 1);
        CHECK(nlohmann::json::parse(report.files.front().second) ==
              nlohmann::json::parse(
                  R"({"compaction": {"auto_compact": false}, "server": {"idle_grace_ms": 0}})"));
    }
}

TEST_CASE("compaction.estimate_zero_usage is dropped and reported", "[config_migration][tokens]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const auto migrate = [&models](const std::string& text) {
        testing::TempDir config;
        const auto path = config.path() / "settings.json";
        WriteFile(path, text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        REQUIRE(report.errors.empty());
        const auto migrated = ReadJson(path);
        CHECK_NOTHROW(config::ParseSettingsConfig(migrated));
        CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());
        return std::make_pair(migrated, report.notes);
    };

    SECTION("on: the counter does it now") {
        const auto [doc, notes] =
            migrate(R"({"compaction": {"auto_compact": true, "estimate_zero_usage": true}})");
        CHECK(doc == nlohmann::json::parse(R"({"compaction": {"auto_compact": true}})"));
        REQUIRE(notes.size() == 1);
        CHECK(notes.front().find("compaction.estimate_zero_usage dropped (it held true)") !=
              std::string::npos);
        CHECK(notes.front().find("count nothing") == std::string::npos);
    }
    SECTION("off: reported, never turned into a counter setting") {
        const auto [doc, notes] = migrate(R"({"compaction": {"estimate_zero_usage": false}})");
        CHECK(doc == nlohmann::json::object());
        CHECK_FALSE(doc.contains("tokens"));
        REQUIRE(notes.size() == 1);
        CHECK(notes.front().find("set tokens.counter to \"\" (the migration did not)") !=
              std::string::npos);
    }
    SECTION("both sections holding it, differently: dropped, not refused") {
        const auto [doc, notes] = migrate(
            R"({"memory": {"estimate_zero_usage": false}, "compaction": {"estimate_zero_usage": true}})");
        CHECK(doc == nlohmann::json::object());
        CHECK(AnyContains(notes, "compaction.estimate_zero_usage dropped (it held true)"));
    }
    SECTION("under the old memory section, with its rename") {
        const auto [doc, notes] = migrate(R"({"memory": {"estimate_zero_usage": true}})");
        CHECK(doc == nlohmann::json::object());
        CHECK(AnyContains(notes, "compaction.estimate_zero_usage dropped"));
        CHECK(AnyContains(notes, "memory is compaction now"));
    }
}

TEST_CASE("context_contributors.disabled is dropped and what it named is reported",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const auto migrate = [&models](const std::string& text) {
        testing::TempDir config;
        const auto path = config.path() / "settings.json";
        WriteFile(path, text);
        const auto plugins_json = config.path() / "plugins.json";
        const auto report = startup::MigrateConfig(config.path(), models, false);
        REQUIRE(report.errors.empty());
        // Reported only: no plugin is disabled for the operator.
        CHECK_FALSE(std::filesystem::exists(plugins_json));
        const auto migrated = ReadJson(path);
        CHECK_NOTHROW(config::ParseSettingsConfig(migrated));
        CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());
        return std::make_pair(migrated, report.notes);
    };

    SECTION("plugin names: disable the plugin instead") {
        const auto [doc, notes] = migrate(
            R"({"context_contributors": {"disabled": ["memory", "project-context"],)"
            R"( "max_bytes_per_section": 0}})");
        CHECK(doc == nlohmann::json::parse(
                         R"({"context_contributors": {"max_bytes_per_section": 0}})"));
        REQUIRE(notes.size() == 1);
        CHECK(notes.front().find("context_contributors.disabled dropped") != std::string::npos);
        CHECK(notes.front().find("disable the plugin") != std::string::npos);
        CHECK(notes.front().find("the migration did not): memory, project-context") !=
              std::string::npos);
    }
    SECTION("core is not optional") {
        const auto [doc, notes] =
            migrate(R"({"context_contributors": {"disabled": ["core"]}, "default_model": "a/b"})");
        CHECK(doc == nlohmann::json::parse(R"({"default_model": "a/b"})"));
        REQUIRE(notes.size() == 1);
        CHECK(notes.front().find("core's sections are not optional") != std::string::npos);
        CHECK(notes.front().find("left empty, dropped") != std::string::npos);
        CHECK(notes.front().find("disable the plugin") == std::string::npos);
    }
    SECTION("a section left with comments only goes; an empty list is just dropped") {
        const auto [doc, notes] =
            migrate(R"({"context_contributors": {"// off": "noisy", "disabled": []}})");
        CHECK(doc == nlohmann::json::object());
        REQUIRE(notes.size() == 1);
        CHECK(notes.front().find("(it held [])") != std::string::npos);
        CHECK(notes.front().find("left with only comments, dropped") != std::string::npos);
    }
    SECTION("a value the server never accepted is dropped too, said") {
        const auto [doc, notes] = migrate(R"({"context_contributors": {"disabled": "memory"}})");
        CHECK(doc == nlohmann::json::object());
        CHECK(AnyContains(notes, "what was not a plugin name is ignored"));
    }
    SECTION("with the memory section, one rewrite") {
        const auto [doc, notes] = migrate(
            R"({"memory": {"auto_compact": false}, "context_contributors": {"disabled": ["x"]}})");
        CHECK(doc == nlohmann::json::parse(R"({"compaction": {"auto_compact": false}})"));
        CHECK(notes.size() == 2);
    }
}

TEST_CASE("settings.json's small_model becomes compaction.compaction_model",
          "[config_migration][opencode]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    testing::TempDir config;
    const auto path = config.path() / "settings.json";
    WriteFile(path, R"({"default_model": "main/big", "small_model": "main/fast",
                        "memory": {"auto_compact": true}})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    REQUIRE(report.files.size() == 1);
    CHECK(std::filesystem::exists(path.string() + ".pre-migrate"));
    const auto migrated = nlohmann::ordered_json::parse(common::ReadFile(path).contents);
    // Into the old section, which is then renamed in its place.
    CHECK(migrated.dump() ==
          nlohmann::ordered_json::parse(R"({"default_model": "main/big",
              "compaction": {"auto_compact": true, "compaction_model": "main/fast"}})").dump());
    CHECK_NOTHROW(config::ParseSettingsConfig(nlohmann::json::parse(migrated.dump())));
    CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());

    // The same model under both names is one setting; two are a choice to make.
    testing::TempDir same;
    WriteFile(same.path() / "settings.json",
              R"({"small_model": "a/b", "memory": {"compaction_model": "a/b"}})");
    REQUIRE(startup::MigrateConfig(same.path(), models, false).errors.empty());
    CHECK(ReadJson(same.path() / "settings.json") ==
          nlohmann::json::parse(R"({"compaction": {"compaction_model": "a/b"}})"));

    testing::TempDir clash;
    const std::string text = R"({"small_model": "a/b", "memory": {"compaction_model": "c/d"}})";
    WriteFile(clash.path() / "settings.json", text);
    const auto refused = startup::MigrateConfig(clash.path(), models, false);
    CHECK(AnyContains(refused.errors, "name different models"));
    CHECK(AnyContains(refused.errors, "settings.json left unchanged"));
    CHECK(common::ReadFile(clash.path() / "settings.json").contents == text);
}

TEST_CASE("a preset's top-level request parameters move under parameters:",
          "[config_migration][opencode]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto path = config.path() / "agents" / "writer.md";
    WriteFile(path, "---\nname: writer\ntemperature: 0.9\ntop_p: 0.5\n"
                    "parameters:\n  top_p: 0.8\n  seed: 7\ndescription: d\n---\nBody\n");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    REQUIRE(report.files.size() == 1);
    CHECK(AnyContains(report.notes, "agents/writer.md: top-level top_p was dropped"));

    const auto preset = agent::LoadAgentPresetFrontmatter(path);
    CHECK(preset.extra_parameters ==
          nlohmann::json{{"temperature", 0.9}, {"top_p", 0.8}, {"seed", 7}});
    CHECK(preset.description == "d");
    CHECK(preset.body == "Body\n");
    CHECK(std::filesystem::exists(path.string() + ".pre-migrate"));
    CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());
}

TEST_CASE("a preset backup made for opencode's parameters is no permission migration trace",
          "[config_migration][opencode][regression]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "agents" / "writer.md", "---\nname: writer\ntemperature: 0.9\n---\n");
    WriteFile(config.path() / "plugins.d" / "memory.json", R"({"budget_tokens": 3000})");
    REQUIRE(startup::MigrateConfig(config.path(), models, false).errors.empty());
    REQUIRE(std::filesystem::exists(config.path() / "agents" / "writer.md.pre-migrate"));
    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
    CHECK_FALSE(ReadJson(config.path() / "plugins.d" / "memory.json").contains("permissions"));
}

TEST_CASE("command files in opencode's syntax are rewritten as templates",
          "[config_migration][opencode]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto commands = config.path() / "commands";

    // Positionals only: the frontmatter stays byte for byte.
    const auto simple = commands / "fix.md";
    WriteFile(simple, "---\ndescription: Fix it  # inline comment\n---\n"
                      "Fix $1 because $ARGUMENTS; keep $10x and $ARGUMENTSX as they are.\n");
    // A shell injection becomes a declared source, its own $1 desugared too,
    // and skips a name already taken.
    const auto shell = commands / "review.md";
    WriteFile(shell, "---\nargs: [cmd1]\nsubtask: true\n---\n"
                     "Review !`git diff $1` against {cmd1}.\n");
    // A template already: untouched.
    const auto native = commands / "native.md";
    const std::string native_text = "---\nargs: [file]\n---\nRead {{ file }}.\n";
    WriteFile(native, native_text);
    // The placeholder syntax before templates: the body rewritten, the
    // frontmatter (comments and all) byte for byte.
    const auto braces = commands / "braces.md";
    WriteFile(braces, "---\nargs: [file]  # the input\n---\nRead {file} as {1|json}; keep {{x}}.\n");
    // opencode's layout in the config dir: converted beside the others.
    WriteFile(config.path() / ".opencode" / "commands" / "hello.md", "Say hello to $1.\n");

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(common::ReadFile(simple).contents ==
          "---\ndescription: Fix it  # inline comment\n---\n"
          "Fix {{ default(positional.0, \"\") }} because {{ args }}; keep $10x and $ARGUMENTSX as they are.\n");
    CHECK(std::filesystem::exists(simple.string() + ".pre-migrate"));
    CHECK(common::ReadFile(native).contents == native_text);
    CHECK(common::ReadFile(braces).contents ==
          "---\nargs: [file]  # the input\n---\n"
          "Read {{ file }} as {{ json.positional.0 }}; keep {{ \"{\" }}{x}}.\n");
    CHECK(std::filesystem::exists(braces.string() + ".pre-migrate"));
    CHECK(common::ReadFile(commands / "hello.md").contents ==
          "Say hello to {{ default(positional.0, \"\") }}.\n");
    CHECK(AnyContains(report.notes, "review.md: subtask was dropped"));

    const auto parsed = config::parse_frontmatter_markdown(common::ReadFile(shell).contents);
    CHECK(parsed.body == "Review {{ cmd2 }} against {{ cmd1 }}.\n");
    CHECK_FALSE(parsed.frontmatter["subtask"].IsDefined());
    // Its script a source as sources are now: /bin/sh over it, the value
    // after "--".
    REQUIRE(parsed.frontmatter["sources"]["cmd2"]["run"].IsDefined());
    CHECK(parsed.frontmatter["sources"]["cmd2"]["run"].as<std::vector<std::string>>() ==
          std::vector<std::string>{"/bin/sh", "-c", "git diff \"$1\"", "--",
                                   "{{ positional.0 }}"});
    CHECK(parsed.frontmatter["args"][0].as<std::string>() == "cmd1");

    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("a command's rewritten body does not move where its frontmatter ends",
          "[config_migration][opencode]") {
    // The comment check measured the frontmatter with the NEW body's length:
    // a body the rewrite shortened pulled the start of the old one -- here
    // its " #1" -- into the frontmatter and invented a lost-comments note.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto shell = config.path() / "commands" / "status.md";
    WriteFile(shell, "---\ndescription: Status\n---\n"
                     "A #1 !`git status --short --branch --untracked-files=no`.\n");
    // A frontmatter comment the rewrite drops is still noted.
    const auto commented = config.path() / "commands" / "diff.md";
    WriteFile(commented, "---\ndescription: Diff  # what changed\n---\nShow !`git diff`.\n");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(config::parse_frontmatter_markdown(common::ReadFile(shell).contents).body ==
          "A #1 {{ cmd1 }}.\n");
    CHECK_FALSE(AnyContains(report.notes, "status.md: its frontmatter comments"));
    CHECK(AnyContains(report.notes, "diff.md: its frontmatter comments were not carried over"));
}

TEST_CASE("command files with frontmatter keys commands-md does not read are reported, not "
          "rewritten", "[config_migration][commands]") {
    // Such a command fails to load; the migration says which key and what to
    // do instead, and leaves the file as the author wrote it. The keys
    // commands-md reads are the ones its own test loads.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    testing::TempDir project;
    const auto claude = config.path() / "commands" / "claude.md";
    const std::string claude_text =
        "---\ndescription: d\nallowed-tools: Bash(git:*)\nargument-hint: <file>\n---\nGo.\n";
    WriteFile(claude, claude_text);
    const auto source = config.path() / "commands" / "source.md";
    const std::string source_text =
        "---\nsources:\n  s:\n    run: [\"true\"]\n    timout: 5\n---\n{{ s }}\n";
    WriteFile(source, source_text);
    const auto native = config.path() / "commands" / "native.md";
    WriteFile(native, "---\ndescription: d\nargs: [a]\noptional: [b]\nmodel: p/m\nagent: x\n"
                      "sources:\n  s:\n    run: [echo]\n    output: {type: text}\n"
                      "    timeout: 5\n    output_cap: {max: 10, on_exceed: fail}\n---\n{{ a }}\n");
    const auto local = project.path() / ".minimal" / "commands" / "local.md";
    WriteFile(local, "---\nsubtask: false\n---\nGo.\n");
    WriteFile(config.path() / "commands" / "complex.md", "---\n? [a, b]\n: x\n---\nGo.\n");

    const auto report = startup::MigrateConfig(config.path(), models, false, project.path());
    CHECK(report.errors.empty());
    CHECK(report.files.empty());
    CHECK(AnyContains(report.notes, "commands/claude.md: frontmatter key 'allowed-tools' is not "
                                    "read and the command does not load; remove it (a command "
                                    "grants no tools here"));
    CHECK(AnyContains(report.notes, "commands/claude.md: frontmatter key 'argument-hint'"));
    CHECK(AnyContains(report.notes, "commands/source.md: source 's' key 'timout' is not read"));
    CHECK(AnyContains(report.notes, "local.md: frontmatter key 'subtask' is not read"));
    CHECK(AnyContains(report.notes, "commands/complex.md: frontmatter key '[a, b]'"));
    CHECK_FALSE(AnyContains(report.notes, "native.md"));
    CHECK(common::ReadFile(claude).contents == claude_text);
    CHECK(common::ReadFile(source).contents == source_text);
    CHECK_FALSE(std::filesystem::exists(claude.string() + ".pre-migrate"));
}

TEST_CASE("preset frontmatter keys starting with // are reported, at any depth, not rewritten",
          "[config_migration][agent_preset]") {
    // Such a key is a comment in a JSON file, not in YAML, and the preset
    // parser refuses it: the migration names each one and where it sits, and
    // leaves the file as written -- only its author can make it a # comment.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    testing::TempDir project;
    const auto top = config.path() / "agents" / "top.md";
    const std::string top_text = "---\nname: top\n\"// why\": a note\n---\nGo.\n";
    WriteFile(top, top_text);
    WriteFile(config.path() / "agents" / "nested.md",
              "---\nname: nested\nplugins:\n"
              "  tools-bash: {permissions: {default: ask, \"// note\": x}}\n"
              "  tools-python:\n    options:\n      \"// pin\": later\n---\nGo.\n");
    // A value that starts with // is not a key, and a # comment is fine.
    WriteFile(config.path() / "agents" / "clean.md",
              "---\nname: clean\n# a comment\ndescription: \"// not a key\"\n"
              "plugins: {tools-bash: {permissions: {default: deny, allow: [\"rm -* //*\"]}}}\n"
              "---\nGo.\n");
    // One key written twice is said twice; an alias repeating it, once.
    WriteFile(config.path() / "agents" / "twice.md",
              "---\nname: twice\nparameters:\n  a: &x {\"// same\": 1}\n  b: *x\n"
              "plugins:\n  tools-python: {options: {\"// same\": 2}}\n---\nGo.\n");
    // A // key's value is part of its comment: what is under it is not said.
    WriteFile(config.path() / "agents" / "outer.md",
              "---\nname: outer\n\"// outer\": {\"// inner\": 1}\n---\nGo.\n");
    // Aliases past what a preset may lower to: the walk stops, and says so.
    std::string bomb = "---\nname: bomb\n\"// first\": x\nparameters:\n  l0: &l0 [x, x, x, x, x, x, x, x, x, x]\n";
    for (int level = 1; level <= 8; ++level) {
        const std::string prev = "*l" + std::to_string(level - 1);
        bomb += "  l" + std::to_string(level) + ": &l" + std::to_string(level) + " [";
        for (int i = 0; i < 10; ++i) bomb += (i == 0 ? "" : ", ") + prev;
        bomb += "]\n";
    }
    WriteFile(config.path() / "agents" / "bomb.md", bomb + "---\nGo.\n");
    const auto local = project.path() / ".minimal" / "agents" / "local.md";
    const std::string local_text = "---\nname: local\n\"//\": x\n---\nGo.\n";
    WriteFile(local, local_text);

    for (const bool dry_run : {true, false}) {
        INFO(dry_run);
        const auto report = startup::MigrateConfig(config.path(), models, dry_run, project.path());
        CHECK(report.errors.empty());
        CHECK(report.files.empty());
        CHECK(AnyContains(report.notes, "agents/top.md: frontmatter key '// why' starts with //, "
                                        "which marks a comment in a JSON file, not in YAML, and "
                                        "the preset does not load; write it as a # comment"));
        CHECK(AnyContains(report.notes,
                          "agents/nested.md: frontmatter key '// note' (under "
                          "plugins.tools-bash.permissions)"));
        CHECK(AnyContains(report.notes,
                          "agents/nested.md: frontmatter key '// pin' (under "
                          "plugins.tools-python.options)"));
        CHECK(AnyContains(report.notes, "local.md: frontmatter key '//' starts with //"));
        CHECK(AnyContains(report.notes, "(project files are not rewritten)"));
        CHECK_FALSE(AnyContains(report.notes, "clean.md"));
        CHECK(AnyContains(report.notes, "twice.md: frontmatter key '// same' (under parameters.a)"));
        CHECK(AnyContains(report.notes,
                          "twice.md: frontmatter key '// same' (under "
                          "plugins.tools-python.options)"));
        CHECK_FALSE(AnyContains(report.notes, "(under parameters.b)"));
        CHECK(AnyContains(report.notes, "outer.md: frontmatter key '// outer'"));
        CHECK_FALSE(AnyContains(report.notes, "// inner"));
        CHECK(AnyContains(report.notes, "bomb.md: frontmatter key '// first'"));
        CHECK(AnyContains(report.notes, "bomb.md: its frontmatter is too large to look through "
                                        "for // keys in full; only part of it was"));
        CHECK_FALSE(AnyContains(report.notes, "top.md: its frontmatter is too large"));
    }
    CHECK(common::ReadFile(top).contents == top_text);
    CHECK(common::ReadFile(local).contents == local_text);
    CHECK_FALSE(std::filesystem::exists(top.string() + ".pre-migrate"));
}

TEST_CASE("the // key report on presets is bounded however many keys a file writes",
          "[config_migration][agent_preset]") {
    // A project's preset is untrusted: many direct // keys cost their notes'
    // bytes and stop with a note, and a file over the size a preset is read
    // at is left to the registry, which refuses it at load.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    std::string many = "---\nname: many\n";
    for (int i = 0; i < 40000; ++i) many += "\"//" + std::to_string(i) + "\": 1\n";
    WriteFile(config.path() / "agents" / "many.md", many + "---\nGo.\n");
    // Appended, not concatenated: GCC 13 misreads the long temporary's copy
    // as out of bounds (-Warray-bounds).
    std::string big = "---\nname: big\n\"// x\": 1\ndescription: \"";
    big.append(common::kMaxConfigFileBytes, 'x');
    big += "\"\n---\nGo.\n";
    WriteFile(config.path() / "agents" / "big.md", big);

    const auto report = startup::MigrateConfig(config.path(), models, true, {});
    std::size_t said = 0;
    for (const auto& note : report.notes) said += note.starts_with("agents/many.md: frontmatter key");
    CHECK(said > 0);
    CHECK(said < 40000);
    CHECK(AnyContains(report.notes, "agents/many.md: its frontmatter is too large to look "
                                    "through for // keys in full"));
    CHECK_FALSE(AnyContains(report.notes, "agents/big.md"));
}

TEST_CASE("a dry run reports a key commands-md does not read in a command it would convert",
          "[config_migration][commands][opencode]") {
    // The converted file is only in the dry run's report, not on disk: the
    // note must not depend on the write.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / ".opencode" / "commands" / "keep.md",
              "---\nsubtask: false\n---\nGo $ARGUMENTS.\n");
    for (const bool dry_run : {true, false}) {
        INFO(dry_run);
        const auto report = startup::MigrateConfig(config.path(), models, dry_run, {});
        CHECK(AnyContains(report.notes, "commands/keep.md: frontmatter key 'subtask' is not read"));
    }
}

TEST_CASE("a project's opencode-shaped files are reported, never rewritten",
          "[config_migration][opencode]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    testing::TempDir project;
    const auto preset = project.path() / ".minimal" / "agents" / "local.md";
    const std::string preset_text = "---\nname: local\ntop_p: 0.5\n---\n";
    WriteFile(preset, preset_text);
    const auto command = project.path() / ".minimal" / "commands" / "go.md";
    WriteFile(command, "Go $ARGUMENTS\n");
    WriteFile(project.path() / ".opencode" / "commands" / "old.md", "Old $1\n");
    const auto braces = project.path() / ".minimal" / "commands" / "braces.md";
    WriteFile(braces, "Go {args}\n");
    WriteFile(project.path() / ".minimal" / "commands" / "template.md", "Go {{ args }}\n");
    // One whose rewrite would not compile (a name no template reads): said
    // all the same.
    WriteFile(project.path() / ".minimal" / "commands" / "spaced.md",
              "---\nargs: [first name]\n---\nHi {first name}\n");

    const auto report = startup::MigrateConfig(config.path(), models, false, project.path());
    CHECK(report.errors.empty());
    CHECK(report.files.empty());
    CHECK(AnyContains(report.notes, "local.md: top-level top_p no longer loads"));
    CHECK(AnyContains(report.notes, "go.md: uses opencode's command syntax"));
    CHECK_FALSE(AnyContains(report.notes, "go.md: its body uses the placeholder syntax"));
    CHECK(AnyContains(report.notes, "braces.md: its body uses the placeholder syntax bodies had "
                                    "before they were templates"));
    CHECK_FALSE(AnyContains(report.notes, "template.md"));
    CHECK(AnyContains(report.notes, "spaced.md: its body uses the placeholder syntax"));
    CHECK(AnyContains(report.notes, "spaced.md: the name 'first name' cannot be read"));
    CHECK(common::ReadFile(braces).contents == "Go {args}\n");
    CHECK(AnyContains(report.notes, "opencode's command directory is no longer read"));
    CHECK(common::ReadFile(preset).contents == preset_text);
    CHECK(common::ReadFile(command).contents == "Go $ARGUMENTS\n");
    CHECK(common::ReadFile(project.path() / ".opencode" / "commands" / "old.md").contents ==
          "Old $1\n");
    // Nothing under the project was backed up either: nothing was written.
    for (const auto& entry : std::filesystem::recursive_directory_iterator(project.path())) {
        CAPTURE(entry.path().string());
        CHECK(entry.path().extension() != ".pre-migrate");
    }
}

TEST_CASE("a native key beside its opencode spelling wins, and what that drops is noted",
          "[config_migration][providers][opencode]") {
    testing::TempDir config;
    const auto path = config.path() / "providers.json";
    WriteFile(path, R"json({
      "providers": {
        "p": {
          "npm": "@ai-sdk/openai-compatible",
          "url": "http://native/v1", "api_key": "env:NATIVE_KEY", "headers": {"X-A": "native"},
          "options": {"baseURL": "http://oc/v1", "apiKey": "oc-key", "headers": {"X-A": "oc"}},
          "models": {
            "m": {"context_window_tokens": 1000, "max_tokens": 100,
                  "limit": {"context": 2000, "output": 200},
                  "options": {"seed": 1, "temperature": 0.1},
                  "parameters": {"temperature": 0.7}}
          }
        }
      }
    })json");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    for (const char* dropped : {"options.baseURL was dropped -- \"url\" is set",
                                "options.apiKey was dropped -- \"api_key\" is set",
                                "options.headers was dropped -- \"headers\" is set",
                                "limit.context was dropped -- \"context_window_tokens\" is set",
                                "limit.output was dropped -- \"max_tokens\" is set",
                                "options.temperature was dropped -- parameters.temperature is set"}) {
        CAPTURE(dropped);
        CHECK(AnyContains(report.notes, dropped));
    }
    // A key only opencode's spelling had is carried; an equal one is no news.
    CHECK_FALSE(AnyContains(report.notes, "options.seed"));
    const auto migrated = nlohmann::ordered_json::parse(common::ReadFile(path).contents);
    CHECK(migrated.at("providers").at("p").dump() ==
          nlohmann::ordered_json::parse(R"json({"backend": "openai",
              "url": "http://native/v1", "api_key": "env:NATIVE_KEY",
              "headers": {"X-A": "native"},
              "models": {"m": {"context_window_tokens": 1000, "max_tokens": 100,
                               "parameters": {"seed": 1, "temperature": 0.7}}}})json")
              .dump());
}

TEST_CASE("a reference to opencode's secret store becomes one to the operator's",
          "[config_migration][opencode]") {
    // secret:opencode-compat:<name> named the removed plugin's live read of
    // opencode's auth.json; the resolver now refuses it at bind, which would
    // fail every startup. It becomes secret:<name>, with the command that
    // stores the key.
    testing::TempDir config;
    const auto providers = config.path() / "providers.json";
    WriteFile(providers, R"json({
      "providers": {
        "claude": {"backend": "anthropic", "url": "https://api.anthropic.com",
                   "api_key": "secret:opencode-compat:anthropic", "models": {"m": {}}},
        "gw": {"backend": "openai", "url": "http://gw.example:8080/v1",
               "api_key": "secret:opencode-compat:a b", "models": {"m": {}}},
        "local": {"npm": "@ai-sdk/openai-compatible",
                  "options": {"baseURL": "http://127.0.0.1:1234/v1",
                              "apiKey": "secret:opencode-compat:lmstudio"},
                  "models": {"m": {}}}
      }
    })json");
    const auto web = config.path() / "plugins.d" / "tools-web.json";
    WriteFile(web, R"json({"search": {"api_key": "secret:opencode-compat:brave"}})json");
    const auto untouched = config.path() / "plugins.d" / "memory.json";
    const std::string memory_text = R"json({"budget_tokens": 3000})json";
    WriteFile(untouched, memory_text);
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    const auto doc = ReadJson(providers);
    CHECK(doc.at("providers").at("claude").at("api_key") == "secret:anthropic");
    // Not a valid secret name: the provider's, prefixed.
    CHECK(doc.at("providers").at("gw").at("api_key") == "secret:opencode-gw");
    CHECK(doc.at("providers").at("local").at("api_key") == "secret:lmstudio");
    CHECK(AnyContains(report.notes, "provider 'claude': its key was opencode's -- store it once "
                                    "with /secret set anthropic <key> --host api.anthropic.com"));
    CHECK(AnyContains(report.notes, "/secret set opencode-gw <key> --host gw.example:8080"));
    // Its key was referenced: not also told it has none.
    CHECK_FALSE(AnyContains(report.notes, "provider 'local': has no api_key"));
    CHECK(ReadJson(web).at("search").at("api_key") == "secret:brave");
    CHECK(AnyContains(report.notes, "plugins.d/tools-web.json: its key was opencode's"));
    // A plugin's settings without such a reference are not rewritten.
    CHECK(common::ReadFile(untouched).contents == memory_text);

    // What it wrote binds: no reference names the removed namespace.
    CHECK(common::ReadFile(providers).contents.find("opencode-compat") == std::string::npos);
    CHECK_NOTHROW(config::ParseProvidersConfig(ReadJson(providers)));

    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("a dry run of the opencode half reports every change and writes nothing",
          "[config_migration][opencode]") {
    testing::TempDir config;
    std::map<std::filesystem::path, std::string> before;
    const auto write = [&](const std::filesystem::path& relative, const std::string& text) {
        WriteFile(config.path() / relative, text);
        before[config.path() / relative] = text;
    };
    write("providers.json", R"json({"providers": {"local": {
        "npm": "@ai-sdk/openai-compatible", "options": {"baseURL": "http://k/v1"},
        "models": {"m": {}}}}})json");
    write("settings.json", R"json({"small_model": "local/m"})json");
    write("agents/w.md", "---\nname: w\ntemperature: 0.9\n---\nBody\n");
    write("commands/c.md", "C $1\n");
    write(".opencode/commands/h.md", "Hello $1\n");
    write("plugins.d/tools-web.json", R"json({"search": {"api_key": "secret:opencode-compat:x"}})json");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    REQUIRE(report.errors.empty());
    std::set<std::filesystem::path> listed;
    for (const auto& [path, text] : report.files) listed.insert(path);
    for (const char* relative : {"providers.json", "settings.json", "agents/w.md", "commands/c.md",
                                 "commands/h.md", "plugins.d/tools-web.json"}) {
        CAPTURE(relative);
        CHECK(listed.count(config.path() / relative) == 1);
    }
    CHECK(report.files.size() == listed.size());  // one entry per file
    // Disk as it was: no rewrite, no backup, no new command.
    for (const auto& [path, text] : before) {
        CAPTURE(path.string());
        CHECK(common::ReadFile(path).contents == text);
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(config.path())) {
        CAPTURE(entry.path().string());
        CHECK(entry.path().extension() != ".pre-migrate");
    }
    CHECK_FALSE(std::filesystem::exists(config.path() / "commands" / "h.md"));

    // The real run writes what the dry run showed.
    const auto real = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(real.errors.empty());
    for (const auto& [path, text] : report.files) {
        CAPTURE(path.string());
        CHECK(common::ReadFile(path).contents == text);
    }
}

TEST_CASE("a preset both halves migrate is rewritten once, from one backup",
          "[config_migration][opencode]") {
    // A category-model key and a top-level parameter in one preset: the
    // permission half moves both (it validates the preset as it now loads),
    // and the opencode half finds nothing left -- one report entry, one
    // backup holding the original.
    testing::TempDir config;
    const auto path = config.path() / "agents" / "x.md";
    const std::string original =
        "---\nname: x\nallowed_tools: [read]\ntemperature: 0.5\n---\nBody\n";
    WriteFile(path, original);
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    INFO([&] {
        std::string out;
        for (const auto& error : report.errors) out += "error: " + error + "\n";
        return out;
    }());
    REQUIRE(report.errors.empty());
    CHECK(std::count_if(report.files.begin(), report.files.end(),
                        [&](const auto& file) { return file.first == path; }) == 1);
    CHECK(common::ReadFile(path.string() + ".pre-migrate").contents == original);
    const auto preset = agent::LoadAgentPresetFrontmatter(path);
    CHECK(preset.extra_parameters == nlohmann::json{{"temperature", 0.5}});
    CHECK(preset.plugins.at("tools-fs").enabled_tools == std::vector<std::string>{"read"});
    CHECK(preset.body == "Body\n");

    // Nothing left for either half in that preset on a re-run.
    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(std::none_of(again.files.begin(), again.files.end(),
                       [&](const auto& file) { return file.first == path; }));
}

TEST_CASE("a preset the permission half cannot migrate is reported once",
          "[config_migration][opencode]") {
    // Its permission rewrite fails (here, a malformed permission_mode); the
    // opencode half leaves the preset to it rather than adding a second
    // error for the same file.
    testing::TempDir config;
    const auto path = config.path() / "agents" / "x.md";
    const std::string original =
        "---\nname: x\nallowed_tools: [read]\npermission_mode: {read_only: sometimes}\n"
        "top_p: 0.5\n---\n";
    WriteFile(path, original);
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    CHECK(std::count_if(report.errors.begin(), report.errors.end(), [](const std::string& error) {
              return error.find("agents/x.md") != std::string::npos;
          }) == 1);
    CHECK_FALSE(AnyContains(report.notes, "agents/x.md: top-level"));
    CHECK(common::ReadFile(path).contents == original);
}

TEST_CASE("opencode refusals in settings.json and presets leave the file as it was",
          "[config_migration][opencode]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const char* text : {R"json({"small_model": 5})json",
                             R"json({"small_model": "a/b", "memory": "fast"})json"}) {
        CAPTURE(text);
        testing::TempDir config;
        WriteFile(config.path() / "settings.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(report.errors, "settings.json left unchanged"));
        CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
    }

    // A small_model alone: a compaction section is made for it.
    testing::TempDir alone;
    WriteFile(alone.path() / "settings.json", R"json({"small_model": "a/b"})json");
    REQUIRE(startup::MigrateConfig(alone.path(), models, false).errors.empty());
    CHECK(ReadJson(alone.path() / "settings.json") ==
          nlohmann::json::parse(R"json({"compaction": {"compaction_model": "a/b"}})json"));

    // parameters: that is not a map has nowhere to take a moved key.
    testing::TempDir preset;
    const std::string bad = "---\nname: p\ntemperature: 0.5\nparameters: [seed]\n---\n";
    WriteFile(preset.path() / "agents" / "p.md", bad);
    const auto refused = startup::MigrateConfig(preset.path(), models, false);
    CHECK(AnyContains(refused.errors, "agents/p.md"));
    CHECK(common::ReadFile(preset.path() / "agents" / "p.md").contents == bad);

    // reasoningEffort moves as written, with a note on the backend's name.
    testing::TempDir effort;
    WriteFile(effort.path() / "agents" / "e.md", "---\nname: e\nreasoningEffort: high\n---\n");
    const auto moved = startup::MigrateConfig(effort.path(), models, false);
    REQUIRE(moved.errors.empty());
    CHECK(AnyContains(moved.notes, "parameters.reasoningEffort is sent as written"));
    CHECK(agent::LoadAgentPresetFrontmatter(effort.path() / "agents" / "e.md")
              .extra_parameters == nlohmann::json{{"reasoningEffort", "high"}});
}

TEST_CASE("an opencode command file never replaces a commands/ file of its name",
          "[config_migration][opencode]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto commands = config.path() / "commands";
    const auto opencode = config.path() / ".opencode" / "commands";
    // Different: the one that has been running stays, and the clash is said.
    WriteFile(commands / "a.md", "Mine {{ default(positional.0, \"\") }}\n");
    WriteFile(opencode / "a.md", "Theirs $1\n");
    // The same once converted: nothing to say.
    WriteFile(commands / "b.md", "B {{ default(positional.0, \"\") }}\n");
    WriteFile(opencode / "b.md", "B $1\n");
    // The same once BOTH are converted (commands/c.md is migrated in the same
    // run): a dry run must say what the real run does -- nothing.
    WriteFile(commands / "c.md", "C $1\n");
    WriteFile(opencode / "c.md", "C $1\n");

    for (const bool dry_run : {true, false}) {
        CAPTURE(dry_run);
        const auto report = startup::MigrateConfig(config.path(), models, dry_run);
        REQUIRE(report.errors.empty());
        CHECK(AnyContains(report.notes, ".opencode/commands/a.md was not converted: commands/a.md "
                                        "already exists; merge them by hand"));
        CHECK_FALSE(AnyContains(report.notes, "b.md was not converted"));
        CHECK_FALSE(AnyContains(report.notes, "c.md was not converted"));
        CHECK(common::ReadFile(commands / "a.md").contents == "Mine {{ default(positional.0, \"\") }}\n");
        CHECK(common::ReadFile(commands / "b.md").contents == "B {{ default(positional.0, \"\") }}\n");
    }
    CHECK(common::ReadFile(commands / "c.md").contents == "C {{ default(positional.0, \"\") }}\n");
    CHECK(common::ReadFile(opencode / "a.md").contents == "Theirs $1\n");  // left in place
}

TEST_CASE("a renamed bundled plugin keeps its settings file and its plugins.json choice",
          "[config_migration][plugin_rename]") {
    testing::TempDir config;
    const auto old_settings = config.path() / "plugins.d" / "session-titler.json";
    const auto new_settings = config.path() / "plugins.d" / "auto-naming.json";
    const auto plugins_json = config.path() / "plugins.json";
    WriteFile(old_settings, R"({"model": "local/small", "max_tokens": 128})");
    WriteFile(plugins_json, R"({
      "plugins": [
        {"file": "tools-fs.so", "provenance": "bundled", "enabled": true},
        {"file": "session-titler.dylib", "provenance": "bundled", "enabled": true}
      ],
      "retire_missing_bundled": true
    })");
    const std::string old_text = common::ReadFile(old_settings).contents;
    const std::string old_plugins = common::ReadFile(plugins_json).contents;
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    // A dry run says what it would write and writes none of it.
    const auto dry = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    REQUIRE(dry.errors.empty());
    REQUIRE(dry.files.size() == 2);
    CHECK(dry.files[0].first == new_settings);
    CHECK(dry.files[1].first == plugins_json);
    CHECK(dry.files[1].second.find("auto-naming.dylib") != std::string::npos);
    CHECK(std::filesystem::exists(old_settings));
    CHECK_FALSE(std::filesystem::exists(new_settings));
    CHECK(common::ReadFile(plugins_json).contents == old_plugins);
    CHECK_FALSE(std::filesystem::exists(plugins_json.string() + ".pre-migrate"));

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    // The settings file moves as it was.
    CHECK_FALSE(std::filesystem::exists(old_settings));
    CHECK(common::ReadFile(new_settings).contents == old_text);
    // The bundled entry takes the new name, extension kept, and the user's
    // choice; the original is the backup.
    const auto plugins = ReadJson(plugins_json).at("plugins");
    REQUIRE(plugins.size() == 2);
    CHECK(plugins[1] == nlohmann::json::parse(
                            R"({"file": "auto-naming.dylib", "provenance": "bundled",
                                "enabled": true})"));
    CHECK(common::ReadFile(plugins_json.string() + ".pre-migrate").contents == old_plugins);

    // Once only.
    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("a renamed plugin's settings move with no plugins.json, and every module entry goes",
          "[config_migration][plugin_rename]") {
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    SECTION("no plugins.json: the settings file alone") {
        WriteFile(config.path() / "plugins.d" / "session-titler.json", R"({"max_tokens": 32})");
        const auto report = startup::MigrateConfig(config.path(), models, false);
        REQUIRE(report.errors.empty());
        CHECK(common::ReadFile(config.path() / "plugins.d" / "auto-naming.json").contents ==
              R"({"max_tokens": 32})");
        CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.json"));
    }
    SECTION("a .so and a .dylib entry, one with no enabled: one entry, the user's choice") {
        WriteFile(config.path() / "plugins.json", R"({
          "plugins": [
            {"file": "session-titler.so", "provenance": "bundled"},
            {"file": "session-titler.dylib", "enabled": true}
          ]
        })");
        const auto report = startup::MigrateConfig(config.path(), models, false);
        REQUIRE(report.errors.empty());
        const auto plugins = ReadJson(config.path() / "plugins.json").at("plugins");
        REQUIRE(plugins.size() == 1);
        CHECK(plugins[0].at("file") == "auto-naming.so");
        CHECK(plugins[0].at("enabled") == true);
    }
}

TEST_CASE("a user plugin that shares the old name keeps its entry and its settings",
          "[config_migration][plugin_rename]") {
    testing::TempDir config;
    const auto settings = config.path() / "plugins.d" / "session-titler.json";
    const auto plugins_json = config.path() / "plugins.json";
    WriteFile(settings, R"({"mine": true})");
    WriteFile(plugins_json, R"({
      "plugins": [
        {"file": "session-titler.so", "provenance": "user", "enabled": false}
      ]
    })");
    const std::string before = common::ReadFile(plugins_json).contents;
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    CHECK(report.errors.empty());
    CHECK(report.files.empty());
    CHECK(common::ReadFile(plugins_json).contents == before);
    CHECK(common::ReadFile(settings).contents == R"({"mine": true})");
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" / "auto-naming.json"));
}

TEST_CASE("an unreadable plugins.json leaves a renamed plugin's files for the re-run",
          "[config_migration][plugin_rename]") {
    testing::TempDir config;
    const auto settings = config.path() / "plugins.d" / "session-titler.json";
    WriteFile(settings, R"({"max_tokens": 32})");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    SECTION("malformed") { WriteFile(config.path() / "plugins.json", "{ not json"); }
    SECTION("a plugins member that is no list") {
        WriteFile(config.path() / "plugins.json", R"({"plugins": {"file": "x.so"}})");
    }
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.size() == 1);
    CHECK(report.errors[0].rfind("plugins.json: ", 0) == 0);
    CHECK(std::filesystem::exists(settings));
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" / "auto-naming.json"));
}

TEST_CASE("a renamed plugin already listed under its new name takes the old entry's choice",
          "[config_migration][plugin_rename]") {
    testing::TempDir config;
    const auto plugins_json = config.path() / "plugins.json";
    // retire_missing_bundled: false kept the old entry beside the one a
    // server of this release appended with the plugin's disabled default.
    WriteFile(plugins_json, R"({
      "plugins": [
        {"file": "session-titler.so", "provenance": "bundled", "enabled": true},
        {"file": "auto-naming.so", "provenance": "bundled", "enabled": false}
      ],
      "retire_missing_bundled": false
    })");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    const auto plugins = ReadJson(plugins_json).at("plugins");
    REQUIRE(plugins.size() == 1);
    CHECK(plugins[0].at("file") == "auto-naming.so");
    CHECK(plugins[0].at("enabled") == true);
}

TEST_CASE("a renamed plugin whose new settings file exists too is left for the user",
          "[config_migration][plugin_rename]") {
    testing::TempDir config;
    const auto old_settings = config.path() / "plugins.d" / "session-titler.json";
    const auto new_settings = config.path() / "plugins.d" / "auto-naming.json";
    WriteFile(old_settings, R"({"model": "local/old"})");
    WriteFile(new_settings, R"({"model": "local/new"})");
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.size() == 1);
    CHECK(report.errors[0].find("auto-naming.json exists too") != std::string::npos);
    CHECK(common::ReadFile(old_settings).contents == R"({"model": "local/old"})");
    CHECK(common::ReadFile(new_settings).contents == R"({"model": "local/new"})");
}

// --- subagents: core's spawn policy moved into the subagents plugin ----------------

TEST_CASE("the subagent settings move to plugins.d/subagents.json", "[config_migration][subagents]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto path = config.path() / "settings.json";
    WriteFile(path, R"({"default_model": "main/big", "max_concurrent_subagents": 6,
                        "default_subagent_model": "main/fast"})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(ReadJson(path) == nlohmann::json::parse(R"({"default_model": "main/big"})"));
    CHECK_NOTHROW(config::ParseSettingsConfig(ReadJson(path)));
    CHECK(ReadJson(config.path() / "plugins.d" / "subagents.json") ==
          nlohmann::json::parse(R"({"max_concurrent": 6, "default_model": "main/fast"})"));
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.json"));
    // A re-run finds nothing left to move.
    CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());
}

TEST_CASE("a rule written for spawn_subagent by name becomes its spawn default",
          "[config_migration][subagents]") {
    // spawn_subagent is the subagents plugin's per-target model now: the old
    // by-name mode is its `default`, for the operator and for a preset alike.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "permissions.json",
              R"({"per_tool_overrides": {"spawn_subagent": "ask"}})");
    WriteFile(config.path() / "agents" / "lead.md",
              "---\nname: lead\nallowed_tools: [read, spawn_subagent]\n"
              "permission_mode:\n  overrides:\n    spawn_subagent: deny\n---\nLead.\n");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    INFO([&] {
        std::string out;
        for (const auto& error : report.errors) out += "error: " + error + "\n";
        return out;
    }());
    REQUIRE(report.errors.empty());
    CHECK(ReadJson(config.path() / "plugins.d" / "subagents.json").at("permissions") == "ask");
    const auto raw = agent::LoadAgentPresetFrontmatter(config.path() / "agents" / "lead.md");
    CHECK(raw.plugins.at("subagents").permissions == "deny");
    // Both slices are the model's own shape.
    const auto model = subagents::MakeSpawnPermissionModel();
    CHECK_NOTHROW(model->BuildLayer("ask", raw.plugins.at("subagents").permissions, true));
    // Carried over, so never reported as dropped.
    CHECK_FALSE(AnyContains(report.notes, "spawn_subagent=ask was not carried over"));
    CHECK_FALSE(AnyContains(report.notes, "spawn_subagent=deny was not carried over"));
}

TEST_CASE("a subagent setting the plugin would refuse leaves settings.json as it is",
          "[config_migration][subagents]") {
    // Moved as it was, a value the plugin's parser refuses would stop it
    // loading once settings.json's copy is gone.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const std::string text : {R"({"max_concurrent_subagents": "four"})",
                                   R"({"max_concurrent_subagents": 2.5})",
                                   R"({"max_concurrent_subagents": 18446744073709551615})",
                                   R"({"default_subagent_model": 7})",
                                   R"({"default_subagent_model": "no-slash"})",
                                   // Null too: the migration marks a key it did not
                                   // move with null, so no moved value may be one.
                                   R"({"max_concurrent_subagents": null})",
                                   R"({"default_subagent_model": null})"}) {
        INFO(text);
        testing::TempDir config;
        WriteFile(config.path() / "settings.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(AnyContains(report.errors, "settings.json"));
        CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
        CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" / "subagents.json"));
        CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.json"));
    }
}

TEST_CASE("a value plugins.d/subagents.json already holds wins over settings.json's",
          "[config_migration][subagents]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "settings.json", R"({"max_concurrent_subagents": 6})");
    WriteFile(config.path() / "plugins.d" / "subagents.json", R"({"max_concurrent": 2})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(ReadJson(config.path() / "plugins.d" / "subagents.json").at("max_concurrent") == 2);
    CHECK(AnyContains(report.notes, "max_concurrent is already 2; settings.json's 6 was dropped"));
    CHECK(ReadJson(config.path() / "settings.json") == nlohmann::json::object());
}

TEST_CASE("a plugins.d/subagents.json that cannot take the settings says they are gone",
          "[config_migration][subagents]") {
    // settings.json's keys are already erased when the plugin file refuses
    // them: the error says where they went (nowhere) so they can be set by
    // hand.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "settings.json", R"({"max_concurrent_subagents": 6})");
    WriteFile(config.path() / "plugins.d" / "subagents.json", "[1, 2]");  // not an object
    const auto report = startup::MigrateConfig(config.path(), models, false);
    CHECK(AnyContains(report.errors, "plugins.d/subagents.json left unchanged"));
    CHECK(AnyContains(report.errors, "set them there by hand"));
    CHECK(ReadJson(config.path() / "settings.json") == nlohmann::json::object());
    CHECK(common::ReadFile(config.path() / "plugins.d" / "subagents.json").contents == "[1, 2]");
}

TEST_CASE("a subagent limit of 0 becomes the subagents plugin disabled",
          "[config_migration][subagents]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "settings.json", R"({"max_concurrent_subagents": 0})");
    WriteFile(config.path() / "plugins.json",
              R"({"plugins": [{"file": "tools-fs.so", "provenance": "bundled", "enabled": true}],
                  "retire_missing_bundled": true})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(AnyContains(report.notes, "subagents plugin is disabled"));
    CHECK(ReadJson(config.path() / "settings.json") == nlohmann::json::object());
    const auto plugins = ReadJson(config.path() / "plugins.json");
    REQUIRE(plugins["plugins"].size() == 2);
    CHECK(plugins["plugins"][1] == nlohmann::json::parse(
                                       R"({"file": "subagents.so", "provenance": "bundled",
                                           "enabled": false})"));
    CHECK(plugins["retire_missing_bundled"] == true);
    // 0 is no limit the plugin takes: nothing is written for it.
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" / "subagents.json"));

    // An entry already there is switched off, not doubled.
    testing::TempDir listed;
    WriteFile(listed.path() / "settings.json", R"({"max_concurrent_subagents": 0})");
    WriteFile(listed.path() / "plugins.json",
              R"({"plugins": [{"file": "subagents.so", "provenance": "bundled", "enabled": true}]})");
    REQUIRE(startup::MigrateConfig(listed.path(), models, false).errors.empty());
    const auto relisted = ReadJson(listed.path() / "plugins.json");
    REQUIRE(relisted["plugins"].size() == 1);
    CHECK(relisted["plugins"][0]["enabled"] == false);
}

TEST_CASE("a preset's allowed_subagents becomes the subagents plugin's permissions",
          "[config_migration][subagents]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto path = config.path() / "agents" / "lead.md";
    WriteFile(path, "---\nname: lead\nallowed_subagents: [explore, general]\n"
                    "tool_config:\n  python: {venv: .venv}\ndescription: d\n---\nBody\n");
    const auto empty_path = config.path() / "agents" / "solo.md";
    WriteFile(empty_path, "---\nname: solo\nallowed_subagents: []\n---\nBody\n");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(AnyContains(report.notes,
                      "agents/lead.md: allowed_subagents is the subagents plugin's "
                      "permissions now"));
    CHECK(std::filesystem::exists(path.string() + ".pre-migrate"));

    const auto lead = agent::LoadAgentPresetFrontmatter(path);
    CHECK(lead.plugins.at("tools-python").options ==
          nlohmann::json::parse(R"({"venv": ".venv"})"));
    // The list form: those presets allowed, every other denied.
    CHECK(lead.plugins.at("subagents").permissions ==
          nlohmann::json::array({"explore", "general"}));
    CHECK(lead.plugins.at("subagents").options.is_null());
    CHECK(lead.description == "d");
    CHECK(lead.body == "Body\n");
    const auto solo = agent::LoadAgentPresetFrontmatter(empty_path);
    // No spawns at all: every target denied.
    CHECK(solo.plugins.at("subagents").permissions == "deny");
    CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());

    // A preset setting both is the user's to settle.
    testing::TempDir both;
    const std::string text = "---\nname: x\nallowed_subagents: [a]\n"
                             "tool_config: {subagents: {allowed: [b]}}\n---\nBody\n";
    WriteFile(both.path() / "agents" / "x.md", text);
    const auto refused = startup::MigrateConfig(both.path(), models, false);
    CHECK(AnyContains(refused.errors, "keep one"));
    CHECK(common::ReadFile(both.path() / "agents" / "x.md").contents == text);
}

TEST_CASE("hooks.json's core subagent points become the plugin's", "[config_migration][subagents]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto path = config.path() / "hooks.json";
    WriteFile(path, R"({"hooks": [{"on": "core.subagent_started", "command": "a"},
                                  {"on": "core.stop", "command": "b"},
                                  {"on": "core.subagent_completed", "command": "c",
                                   "filter": {"stop_reason": "error"}}]})");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(AnyContains(report.notes, "core.subagent_started is subagents.started now"));
    const auto hooks = ReadJson(path);
    CHECK(hooks["hooks"][0]["on"] == "subagents.started");
    CHECK(hooks["hooks"][1]["on"] == "core.stop");
    CHECK(hooks["hooks"][2]["on"] == "subagents.completed");
    CHECK(hooks["hooks"][2]["filter"]["stop_reason"] == "error");
    CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());
}

TEST_CASE("a dry run of the subagents half writes nothing", "[config_migration][subagents]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const std::string settings = R"({"max_concurrent_subagents": 2})";
    WriteFile(config.path() / "settings.json", settings);
    WriteFile(config.path() / "agents" / "lead.md", "---\nname: lead\nallowed_subagents: [a]\n---\nB\n");
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    REQUIRE(report.errors.empty());
    CHECK(report.files.size() == 3);  // settings.json, plugins.d/subagents.json, the preset
    CHECK(common::ReadFile(config.path() / "settings.json").contents == settings);
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" / "subagents.json"));
}

TEST_CASE("a project's allowed_subagents is reported, never rewritten",
          "[config_migration][subagents]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    testing::TempDir project;
    std::filesystem::create_directories(project.path() / ".git");
    const auto preset = project.path() / ".minimal" / "agents" / "local.md";
    const std::string text = "---\nname: local\nallowed_subagents: [a]\n---\nB\n";
    WriteFile(preset, text);
    const auto report = startup::MigrateConfig(config.path(), models, false, project.path());
    CHECK(AnyContains(report.notes, "local.md: allowed_subagents no longer loads"));
    CHECK(common::ReadFile(preset).contents == text);
}

// A flow list over several lines is not edited; it is said only for a split
// name whose successors are missing -- read from the whole list, not its
// first line (a 1.2 preset listing wait_tasks and wait_task is no news).
TEST_CASE("a tools: list over several lines is said only for what it misses",
          "[config_migration][tool_shapes]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const std::string current = "---\nname: current\ntools: [ask_user, wait_tasks, wait_task,\n"
                                "        checklist_view]\n---\nB\n";
    const std::string old = "---\nname: old\ntools: [ask_user,\n        checklist]\n---\nB\n";
    // A removed name beside every tool that replaced it still names no tool.
    const std::string dead = "---\nname: dead\ntools: [checklist, checklist_set,\n"
                             "        checklist_update, checklist_view]\n---\nB\n";
    WriteFile(config.path() / "agents" / "current.md", current);
    WriteFile(config.path() / "agents" / "old.md", old);
    WriteFile(config.path() / "agents" / "dead.md", dead);
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    INFO([&] {
        std::string out;
        for (const auto& note : report.notes) out += "note: " + note + "\n";
        return out;
    }());
    CHECK(report.errors.empty());
    CHECK_FALSE(AnyContains(report.notes, "agents/current.md: its tools: list may name"));
    CHECK(AnyContains(report.notes, "agents/old.md: its tools: list may name checklist"));
    CHECK(AnyContains(report.notes, "agents/dead.md: its tools: list may name checklist"));
}

// A project's presets are its repository's, so they are not rewritten; the
// report names the exact tools to list, since the startup check never sees a
// project's presets.
TEST_CASE("a project's split tool names are reported with their replacements, never rewritten",
          "[config_migration][tool_shapes]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    testing::TempDir project;
    std::filesystem::create_directories(project.path() / ".git");
    const auto preset = project.path() / ".minimal" / "agents" / "local.md";
    const std::string text =
        "---\nname: local\ntools:\n  - checklist\n  - grep: {call: allow}\n  - wait_tasks\n"
        "  - wait_task\n---\nB\n";
    WriteFile(preset, text);
    const auto report = startup::MigrateConfig(config.path(), models, false, project.path());
    CHECK(report.errors.empty());
    CHECK(report.files.empty());
    CHECK(AnyContains(report.notes, "local.md: tools: lists 'checklist', which 1.2 split -- no "
                                    "tool has that name now: list checklist_set, "
                                    "checklist_update, checklist_view instead"));
    CHECK(AnyContains(report.notes, "local.md: tools: lists 'grep', which 1.2 split -- it keeps "
                                    "part of its work; grep_files took over the rest"));
    // wait_task is listed beside it already: nothing to say.
    CHECK_FALSE(AnyContains(report.notes, "lists 'wait_tasks'"));
    CHECK(common::ReadFile(preset).contents == text);

    // A removed name beside every tool that replaced it is still a dead
    // entry; a name listed twice is said once.
    const auto both = project.path() / ".minimal" / "agents" / "both.md";
    WriteFile(both, "---\nname: both\ntools: [checklist, checklist_set, checklist_update, "
                    "checklist_view, grep, grep]\n---\nB\n");
    const auto again = startup::MigrateConfig(config.path(), models, true, project.path());
    CHECK(AnyContains(again.notes, "both.md: tools: lists 'checklist', which 1.2 split -- no tool "
                                   "has that name now, and the tools that replaced it are listed: "
                                   "remove it"));
    CHECK(std::count_if(again.notes.begin(), again.notes.end(), [](const std::string& note) {
              return note.find("both.md: tools: lists 'grep'") != std::string::npos;
          }) == 1);
}

TEST_CASE("a preset carrying an opencode parameter and allowed_subagents migrates in one rewrite",
          "[config_migration][subagents][opencode]") {
    // Each half checks the preset as it now loads, where the other half's old
    // key is an error too: the two moves are one rewrite.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto path = config.path() / "agents" / "both.md";
    WriteFile(path, "---\nname: both\ntemperature: 0.2\nallowed_subagents: [explore]\n---\nB\n");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    REQUIRE(report.errors.empty());
    const auto preset = agent::LoadAgentPresetFrontmatter(path);
    CHECK(preset.extra_parameters == nlohmann::json{{"temperature", 0.2}});
    CHECK(preset.plugins.at("subagents").permissions == nlohmann::json::array({"explore"}));
    CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());
}

TEST_CASE("a settings.json the subagents half cannot rewrite moves nothing",
          "[config_migration][subagents]") {
    // The rewrite fails (its backup cannot be made: a link at the backup's
    // path into a directory that does not exist): the keys stay in
    // settings.json, so nothing may be copied out or disabled.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const std::string text = R"({"max_concurrent_subagents": 0, "default_subagent_model": "a/b"})";
    WriteFile(config.path() / "settings.json", text);
    std::filesystem::create_symlink(config.path() / "absent" / "backup",
                                    config.path() / "settings.json.pre-migrate");
    const auto report = startup::MigrateConfig(config.path(), models, false);
    CHECK(AnyContains(report.errors, "settings.json"));
    CHECK(common::ReadFile(config.path() / "settings.json").contents == text);
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" / "subagents.json"));
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.json"));
}

TEST_CASE("a hooks.json with nothing to rename is left alone, an empty one included",
          "[config_migration][subagents]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    for (const std::string& text : {std::string(""), std::string("  \n"),
                                    std::string(R"({"hooks": [{"on": "core.stop", "command": "x"}]})")}) {
        testing::TempDir config;
        WriteFile(config.path() / "hooks.json", text);
        const auto report = startup::MigrateConfig(config.path(), models, false);
        CHECK(report.errors.empty());
        CHECK(report.files.empty());
        CHECK_FALSE(std::filesystem::exists(config.path() / "hooks.json.pre-migrate"));
    }
    testing::TempDir broken;
    WriteFile(broken.path() / "hooks.json", "{ not json");
    CHECK(AnyContains(startup::MigrateConfig(broken.path(), models, false).errors, "hooks.json"));
}

TEST_CASE("the timeouts the tool plugins no longer read are removed, saying what replaced them",
          "[config_migration][tool_shapes]") {
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    WriteFile(config.path() / "plugins.d" / "tools-bash.json",
              R"({"timeout_s": 300, "max_timeout_s": 600, "background_max_timeout_s": 3600,
                  "max_output_bytes": 4096})");
    WriteFile(config.path() / "plugins.d" / "tools-python.json",
              R"({"sync_wait_ceiling_s": 60, "background_max_runtime_s": 0, "grace_s": 3})");

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    REQUIRE(report.errors.empty());
    CHECK(ReadJson(config.path() / "plugins.d" / "tools-bash.json") ==
          nlohmann::json{{"max_output_bytes", 4096}});
    CHECK(ReadJson(config.path() / "plugins.d" / "tools-python.json") ==
          nlohmann::json{{"grace_s", 3}});
    std::string notes;
    for (const auto& note : report.notes) notes += note + "\n";
    CHECK(notes.find("tools-bash.json: timeout_s removed") != std::string::npos);
    CHECK(notes.find("tools.max_runtime_s") != std::string::npos);
    // The backup is the file as it was.
    CHECK(ReadJson(config.path() / "plugins.d" / "tools-bash.json.pre-migrate") ==
          nlohmann::json{{"timeout_s", 300},
                         {"max_timeout_s", 600},
                         {"background_max_timeout_s", 3600},
                         {"max_output_bytes", 4096}});

    // Only the two files: the backups it wrote do not make the config look
    // migrated before (which would write a memory.json nobody asked for).
    CHECK(report.files.size() == 2);
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" / "memory.json"));

    // A re-run has nothing left to do.
    const auto again = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(again.files.empty());
}

TEST_CASE("a rule or a preset naming a split tool is carried to the tools that replaced it",
          "[config_migration][tool_shapes]") {
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    WriteFile(config.path() / "plugins.d" / "checklist.json",
              R"({"permissions": {"checklist": "ask"}})");
    WriteFile(config.path() / "plugins.d" / "tools-search.json",
              R"({"permissions": {"grep": {"deny": ["**/secrets/**"]}}})");
    WriteFile(config.path() / "agents" / "flow.md",
              "---\nname: flow\n# a comment that survives\ntools: [ask_user, checklist, grep]\n"
              "---\nBody.\n");
    WriteFile(config.path() / "agents" / "block.md",
              "---\nname: block\ntools:\n  - read\n  - wait_tasks   # waits\n"
              "  - python_interrupt: allow\nplugins:\n  - checklist\n---\nBody.\n");

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    INFO([&] {
        std::string out;
        for (const auto& error : report.errors) out += "error: " + error + "\n";
        for (const auto& note : report.notes) out += "note: " + note + "\n";
        return out;
    }());
    REQUIRE(report.errors.empty());
    CHECK(ReadJson(config.path() / "plugins.d" / "checklist.json") ==
          nlohmann::json{{"permissions",
                          {{"checklist_set", "ask"},
                           {"checklist_update", "ask"},
                           {"checklist_view", "ask"}}}});
    // A rule on a kept name (grep) stays on it alone; its sibling is named.
    CHECK(ReadJson(config.path() / "plugins.d" / "tools-search.json") ==
          nlohmann::json{{"permissions", {{"grep", {{"deny", {"**/secrets/**"}}}}}}});
    CHECK_FALSE(
        std::filesystem::exists(config.path() / "plugins.d" / "tools-search.json.pre-migrate"));
    CHECK(AnyContains(report.notes, "plugins.d/tools-search.json: the permissions rule on grep "
                                    "stays on grep"));

    // A removed name (checklist) is replaced; one the split kept (grep)
    // stays as listed, and its new sibling is only named. Then the list is
    // one plugins: map, its comments kept.
    CHECK(common::ReadFile(config.path() / "agents" / "flow.md").contents ==
          "---\nname: flow\n# a comment that survives\nplugins:\n"
          "  tool-ask:\n    enabled_tools: [ask_user]\n"
          "  checklist:\n    enabled_tools: [checklist_set, checklist_update, checklist_view]\n"
          "  tools-search:\n    enabled_tools: [grep]\n---\nBody.\n");
    // A kept name in a block list, bare or carrying permissions, is left
    // too; a plugins: entry is a plugin's name, not a tool's.
    CHECK(common::ReadFile(config.path() / "agents" / "block.md").contents ==
          "---\nname: block\nplugins:\n  tools-fs:\n    enabled_tools: [read]\n  # waits\n"
          "  tasks:\n    enabled_tools: [wait_tasks]\n"
          "  tools-python:\n    enabled_tools: [python_interrupt]\n"
          "    permissions:\n      python_interrupt: allow\n  checklist: {}\n---\nBody.\n");
    std::string notes;
    for (const auto& note : report.notes) notes += note + "\n";
    CHECK(notes.find("agents/flow.md: tools: lists 'grep', which 1.2 split") != std::string::npos);
    CHECK(notes.find("grep_files took over the rest: list grep_files beside it") !=
          std::string::npos);
    CHECK(notes.find("agents/block.md: tools: lists 'wait_tasks'") != std::string::npos);
    CHECK(notes.find("list python_restart beside it, with the permissions it should have,") !=
          std::string::npos);
    // Every migrated preset still loads, and lists the new names.
    const auto raw = agent::LoadAgentPresetFrontmatter(config.path() / "agents" / "flow.md");
    REQUIRE(raw.plugins.at("checklist").enabled_tools.has_value());
    const auto& checklist = *raw.plugins.at("checklist").enabled_tools;
    CHECK(std::find(checklist.begin(), checklist.end(), "checklist_update") != checklist.end());
    CHECK(std::find(checklist.begin(), checklist.end(), "checklist") == checklist.end());
    CHECK_NOTHROW(agent::PresetPermissionSlices(raw.plugins));

    // A re-run has nothing left to rewrite, and no tools: list left to
    // name a split sibling in.
    const auto again = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(again.files.empty());
    CHECK_FALSE(AnyContains(again.notes, "agents/flow.md"));
}

TEST_CASE("a preset listing a kept split name alone keeps it alone",
          "[config_migration][tool_shapes]") {
    // The user's call: a preset naming grep alone may be one written for 1.2
    // that wants only that half; adding grep_files re-added a sibling the
    // user had taken out. Reported, not added -- and the list is moved into
    // the plugins: map once, as it is.
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    WriteFile(config.path() / "agents" / "lines.md",
              "---\nname: lines\ntools: [read, grep]\n---\nBody.\n");
    const std::string moved = "---\nname: lines\nplugins:\n  tools-fs:\n    enabled_tools: [read]\n"
                              "  tools-search:\n    enabled_tools: [grep]\n---\nBody.\n";
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(report.errors.empty());
    CHECK(common::ReadFile(config.path() / "agents" / "lines.md").contents == moved);
    CHECK(AnyContains(report.notes, "agents/lines.md: tools: lists 'grep', which 1.2 split"));
    CHECK(AnyContains(report.notes, "not added for you"));
    // A later install has nothing to move, nor to say.
    const auto again = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(again.files.empty());
    CHECK_FALSE(AnyContains(again.notes, "lines.md"));
    CHECK(common::ReadFile(config.path() / "agents" / "lines.md").contents == moved);
}

TEST_CASE("a permissions rule on a kept split name is left as it is, every install",
          "[config_migration][tool_shapes]") {
    // The user's call, as for a preset's tools: list: a rule on grep is not
    // copied to grep_files, or a grep_files rule the user deleted came back
    // on every install. A removed name's rule (checklist) still moves.
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const std::string search = R"({"permissions": {"grep": "deny", "glob": "allow"}})";
    const std::string tasks = R"({"permissions": {"wait_tasks": "ask"}})";
    WriteFile(config.path() / "plugins.d" / "tools-search.json", search);
    WriteFile(config.path() / "plugins.d" / "tasks.json", tasks);
    WriteFile(config.path() / "plugins.d" / "checklist.json",
              R"({"permissions": {"checklist": "ask"}})");
    for (int install = 0; install < 2; ++install) {
        INFO("install " << install);
        const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
        for (const auto& error : report.errors) UNSCOPED_INFO(error);
        CHECK(report.errors.empty());
        CHECK(common::ReadFile(config.path() / "plugins.d" / "tools-search.json").contents ==
              search);
        CHECK(common::ReadFile(config.path() / "plugins.d" / "tasks.json").contents == tasks);
        CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" /
                                            "tools-search.json.pre-migrate"));
        CHECK(AnyContains(report.notes, "plugins.d/tools-search.json: the permissions rule on "
                                        "grep stays on grep -- 1.2 split it, and grep_files"));
        CHECK(AnyContains(report.notes, "plugins.d/tasks.json: the permissions rule on "
                                        "wait_tasks stays on wait_tasks"));
        CHECK(ReadJson(config.path() / "plugins.d" / "checklist.json") ==
              nlohmann::json{{"permissions",
                              {{"checklist_set", "ask"},
                               {"checklist_update", "ask"},
                               {"checklist_view", "ask"}}}});
        // Only the removed name's file was ever rewritten, on the first run.
        CHECK(report.files.size() == (install == 0 ? 1U : 0U));
    }
    // Once the sibling has a rule of its own, nothing is said.
    WriteFile(config.path() / "plugins.d" / "tools-search.json",
              R"({"permissions": {"grep": "deny", "grep_files": "allow"}})");
    const auto ruled = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(ruled.files.empty());
    CHECK_FALSE(AnyContains(ruled.notes, "tools-search.json"));
}

TEST_CASE("a split name the preset migration cannot edit is reported, and dry-run agrees",
          "[config_migration][tool_shapes]") {
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    // Nothing else in the preset changes: the note must still reach the user.
    WriteFile(config.path() / "agents" / "slice.md",
              "---\nname: slice\ntools:\n  - python_interrupt: allow\n---\nBody.\n");
    WriteFile(config.path() / "plugins.d" / "checklist.json",
              R"({"permissions": {"checklist": "ask"}})");

    // Under dry-run the rewritten checklist.json is only in the report; the
    // permission half must read it from there, not trip on the old name.
    const auto dry = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    INFO([&] {
        std::string out;
        for (const auto& error : dry.errors) out += "error: " + error + "\n";
        return out;
    }());
    CHECK(dry.errors.empty());
    CHECK(ReadJson(config.path() / "plugins.d" / "checklist.json")["permissions"].contains(
        "checklist"));  // nothing written
    CHECK_FALSE(std::filesystem::exists(config.path() / "plugins.d" / "checklist.json.pre-migrate"));
    CHECK_FALSE(std::filesystem::exists(config.path() / "agents" / "slice.md.pre-migrate"));
    // What it would write is in the report.
    const auto planned = std::find_if(dry.files.begin(), dry.files.end(), [&](const auto& file) {
        return file.first == config.path() / "plugins.d" / "checklist.json";
    });
    REQUIRE(planned != dry.files.end());
    CHECK(nlohmann::json::parse(planned->second)["permissions"].contains("checklist_update"));

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    REQUIRE(report.errors.empty());
    std::string notes;
    for (const auto& note : report.notes) notes += note + "\n";
    CHECK(notes.find("agents/slice.md: tools: lists 'python_interrupt', which 1.2 split") !=
          std::string::npos);
    CHECK(common::ReadFile(config.path() / "agents" / "slice.md").contents ==
          "---\nname: slice\nplugins:\n  tools-python:\n    enabled_tools: [python_interrupt]\n"
          "    permissions:\n      python_interrupt: allow\n---\nBody.\n");
}

TEST_CASE("the preset edit reads quoted names, nested slices, repeats and CRLF line ends",
          "[config_migration][tool_shapes]") {
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    // Quoted names keep their quotes.
    WriteFile(config.path() / "agents" / "quoted.md",
              "---\nname: quoted\ntools: [\"checklist\", 'grep']\n---\nBody.\n");
    WriteFile(config.path() / "agents" / "quoted-block.md",
              "---\nname: quoted-block\ntools:\n  - \"wait_tasks\"\n---\nBody.\n");
    // A slice's own list is the slice's, not the tools: list's items.
    WriteFile(config.path() / "agents" / "nested.md",
              "---\nname: nested\ntools:\n  - read\n  - bash:\n      allow:\n        - grep *\n"
              "  - grep\n---\nBody.\n");
    // A split name listed twice expands once.
    WriteFile(config.path() / "agents" / "twice.md",
              "---\nname: twice\ntools:\n  - checklist\n  - checklist\n---\nBody.\n");
    // CRLF: edited, and written back with its own line ends.
    WriteFile(config.path() / "agents" / "crlf.md",
              "---\r\nname: crlf\r\ntools: [python_output]\r\n---\r\nBody.\r\n");
    // A slice on a new name is no split name: nothing to tell.
    WriteFile(config.path() / "agents" / "new-slice.md",
              "---\nname: new-slice\ntools: [read, {grep_files: allow}]\n---\nBody.\n");

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    INFO([&] {
        std::string out;
        for (const auto& error : report.errors) out += "error: " + error + "\n";
        for (const auto& note : report.notes) out += "note: " + note + "\n";
        return out;
    }());
    REQUIRE(report.errors.empty());
    const auto read = [&](const char* name) {
        return common::ReadFile(config.path() / "agents" / name).contents;
    };
    // Kept split names (grep, wait_tasks, python_output) stay as listed,
    // each on its plugin's entry now.
    CHECK(read("quoted.md") ==
          "---\nname: quoted\nplugins:\n"
          "  checklist:\n    enabled_tools: [checklist_set, checklist_update, checklist_view]\n"
          "  tools-search:\n    enabled_tools: [grep]\n---\nBody.\n");
    CHECK(read("quoted-block.md") ==
          "---\nname: quoted-block\nplugins:\n  tasks:\n    enabled_tools: [wait_tasks]\n"
          "---\nBody.\n");
    CHECK(read("nested.md") ==
          "---\nname: nested\nplugins:\n  tools-fs:\n    enabled_tools: [read]\n"
          "  tools-bash:\n    enabled_tools: [bash]\n    permissions:\n      bash:\n"
          "        allow:\n          - grep *\n"
          "  tools-search:\n    enabled_tools: [grep]\n---\nBody.\n");
    const auto split_notes = [&](const std::string& file) {
        return std::count_if(report.notes.begin(), report.notes.end(), [&](const std::string& note) {
            return note.find(file) != std::string::npos &&
                   note.find("which 1.2 split") != std::string::npos;
        });
    };
    // Named once, though the slice's own list says grep too.
    CHECK(split_notes("nested.md") == 1);
    CHECK(read("twice.md") ==
          "---\nname: twice\nplugins:\n"
          "  checklist:\n    enabled_tools: [checklist_set, checklist_update, checklist_view]\n"
          "---\nBody.\n");
    CHECK(read("crlf.md") ==
          "---\r\nname: crlf\r\nplugins:\r\n  tools-python:\r\n"
          "    enabled_tools: [python_output]\r\n---\r\nBody.\r\n");
    CHECK(read("new-slice.md") ==
          "---\nname: new-slice\nplugins:\n  tools-fs:\n    enabled_tools: [read]\n"
          "  tools-search:\n    enabled_tools: [grep_files]\n    permissions:\n"
          "      grep_files: allow\n---\nBody.\n");
    CHECK(split_notes("new-slice.md") == 0);

    // A re-run has nothing left to rewrite, and no tools: list to say
    // anything about.
    const auto again = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(again.files.empty());
    CHECK(again.notes.empty());
}

TEST_CASE("a plugins.d file both halves rewrite is reported once, and dry-run agrees",
          "[config_migration][tool_shapes]") {
    // The tool-shape half drops tools-bash.json's old timeout, then the
    // permission half adds its "permissions": one entry, the final text.
    const auto setup = [](const std::filesystem::path& dir) {
        WriteFile(dir / "plugins.d" / "tools-bash.json", R"({"timeout_s": 300})");
        WriteFile(dir / "permissions.json", R"({"per_tool_overrides": {"bash": "allow"}})");
    };
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir dry_dir;
    testing::TempDir real_dir;
    setup(dry_dir.path());
    setup(real_dir.path());
    const auto entries = [](const startup::MigrationReport& report, const std::string& name) {
        std::vector<std::string> texts;
        for (const auto& [path, text] : report.files) {
            if (path.filename() == name) texts.push_back(text);
        }
        return texts;
    };
    const auto dry = startup::MigrateConfig(dry_dir.path(), models, /*dry_run=*/true);
    const auto real = startup::MigrateConfig(real_dir.path(), models, /*dry_run=*/false);
    REQUIRE(dry.errors.empty());
    REQUIRE(real.errors.empty());
    const auto dry_bash = entries(dry, "tools-bash.json");
    const auto real_bash = entries(real, "tools-bash.json");
    REQUIRE(real_bash.size() == 1);
    REQUIRE(dry_bash.size() == 1);
    CHECK(dry_bash.front() == real_bash.front());
    const auto written = ReadJson(real_dir.path() / "plugins.d" / "tools-bash.json");
    CHECK(nlohmann::json::parse(real_bash.front()) == written);
    CHECK_FALSE(written.contains("timeout_s"));
    CHECK(written.contains("permissions"));
}

TEST_CASE("keybindings.json: group.* become member.*, the tab filters go, once",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "keybindings.json",
              R"({"tab.next": "alt+down", "group.next": "alt+j", "group.previous": "alt+k",
                  "tab.filter_group": "alt+v", "tab.filter_agents": "alt+o", "my.view": "alt+t"})");
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    REQUIRE(report.errors.empty());
    const auto keys = ReadJson(config.path() / "keybindings.json");
    CHECK(keys.at("member.next") == "alt+j");   // the user's keys kept
    CHECK(keys.at("member.previous") == "alt+k");
    CHECK_FALSE(keys.contains("group.next"));
    CHECK_FALSE(keys.contains("tab.filter_group"));
    CHECK_FALSE(keys.contains("tab.filter_agents"));
    CHECK(keys.at("tab.next") == "alt+down");
    CHECK(keys.at("my.view") == "alt+t");
    CHECK(AnyContains(report.notes, "'group.next' is now 'member.next' (its key 'alt+j' kept)"));
    CHECK(AnyContains(report.notes, "'tab.filter_agents' removed"));
    CHECK_FALSE(AnyContains(report.notes, "only one of them fires"));
    CHECK(std::filesystem::exists(config.path() / "keybindings.json.pre-migrate"));

    // Again: nothing left to do.
    const auto again = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("keybindings.json: a // comment is kept as it is, whatever it holds",
          "[config_migration]") {
    // A comment with a non-string value failed the whole step ("not a
    // string"), and one with a string one was compared as a key.
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "keybindings.json",
              R"({"//": ["my keys", "alt+j"], "// note": "alt+j", "group.next": "alt+j"})");
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    REQUIRE(report.errors.empty());
    const auto keys = ReadJson(config.path() / "keybindings.json");
    CHECK(keys.at("member.next") == "alt+j");
    CHECK(keys.at("//") == nlohmann::json::array({"my keys", "alt+j"}));
    CHECK(keys.at("// note") == "alt+j");
    CHECK_FALSE(AnyContains(report.notes, "only one of them fires"));
}

// 1.1's first run seeded every default, so a line still on its 1.1 default
// is no choice of the user's -- and alt+left / alt+right / alt+b are the
// prompt's word motion, which 1.2's defaults moved off.
TEST_CASE("keybindings.json: a 1.1 default takes the 1.2 default, a chosen key stays",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "keybindings.json",
              R"({"group.previous": "alt+left", "group.next": "alt+right",
                  "tab.filter_group": "alt+f", "turn.background": "alt+b",
                  "app.quit": "ctrl+q"})");
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    REQUIRE(report.errors.empty());
    const auto keys = ReadJson(config.path() / "keybindings.json");
    CHECK(keys.at("member.previous") == "alt+,");
    CHECK(keys.at("member.next") == "alt+.");
    CHECK(keys.at("turn.background") == "ctrl+alt+b");
    CHECK(keys.at("app.quit") == "ctrl+q");
    CHECK_FALSE(keys.contains("tab.filter_group"));
    // In the file's own order, the renamed lines where the old ones stood.
    const auto in_order = nlohmann::ordered_json::parse(
        common::ReadFile(config.path() / "keybindings.json").contents);
    std::vector<std::string> order;
    for (auto it = in_order.begin(); it != in_order.end(); ++it) order.push_back(it.key());
    CHECK(order == std::vector<std::string>{"member.previous", "member.next", "turn.background",
                                            "app.quit"});
    CHECK(AnyContains(report.notes,
                      "'group.next' is now 'member.next' on its new default 'alt+.'"));
    CHECK(AnyContains(report.notes, "'turn.background' is on its new default 'ctrl+alt+b'"));
    CHECK_FALSE(AnyContains(report.notes, "word motion, which a global action takes"));

    // Done once: a 1.2 file that binds alt+b to turn.background on purpose
    // keeps it.
    WriteFile(config.path() / "keybindings.json",
              R"({"member.next": "alt+.", "turn.background": "alt+b"})");
    const auto again = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
    CHECK(ReadJson(config.path() / "keybindings.json").at("turn.background") == "alt+b");
}

TEST_CASE("keybindings.json: a key the migration sets that clashes is said, not changed",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    // The user put alt+. on a view of their own; group.previous on alt+f, the
    // prompt's word-right, is their choice too.
    WriteFile(config.path() / "keybindings.json",
              R"({"group.next": "alt+right", "my.view": "alt+.", "group.previous": "alt+f"})");
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    REQUIRE(report.errors.empty());
    REQUIRE(report.files.size() == 1);
    const auto keys = nlohmann::json::parse(report.files.front().second);
    CHECK(keys.at("member.next") == "alt+.");
    CHECK(keys.at("my.view") == "alt+.");
    CHECK(keys.at("member.previous") == "alt+f");
    CHECK(AnyContains(report.notes, "'alt+.' for 'member.next' is bound to 'my.view' too"));
    CHECK(AnyContains(report.notes, "'alt+f' for 'member.previous' is the prompt's word motion"));
    CHECK(AnyContains(report.notes, "'group.previous' is now 'member.previous' (its key 'alt+f' kept)"));
}

TEST_CASE("keybindings.json: a new name already bound wins over the old one's key",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "keybindings.json",
              R"({"member.next": "alt+.", "group.next": "alt+right"})");
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/true);
    REQUIRE(report.errors.empty());
    REQUIRE(report.files.size() == 1);
    const auto keys = nlohmann::json::parse(report.files.front().second);
    CHECK(keys.at("member.next") == "alt+.");
    CHECK_FALSE(keys.contains("group.next"));
    CHECK(AnyContains(report.notes, "'member.next', which replaced it, has its own entry already"));
    // A dry run: the file on disk is as it was.
    CHECK(ReadJson(config.path() / "keybindings.json").contains("group.next"));
}

TEST_CASE("keybindings.json the TUI cannot load is left as it is, with the reason",
          "[config_migration]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    WriteFile(config.path() / "keybindings.json", R"({"group.next": 3})");
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    REQUIRE(report.errors.size() == 1);
    CHECK(report.errors.front().find("'group.next' is not a string") != std::string::npos);
    CHECK(ReadJson(config.path() / "keybindings.json").contains("group.next"));
}

// --- decision-advisor: the hazard questions replace the single rubric ----------

namespace {

nlohmann::ordered_json OldDecisionSeed() {
    std::ifstream in(std::filesystem::path(DECISION_ADVISOR_FIXTURE_DIR) /
                     "seeded-before-1.3.json");
    REQUIRE(in.good());
    return nlohmann::ordered_json::parse(in);
}

void WriteJson(const std::filesystem::path& path, const nlohmann::ordered_json& doc) {
    WriteFile(path, doc.dump(2) + "\n");
}

}  // namespace

TEST_CASE("decision-advisor.json's untouched rubric becomes the hazard blocks",
          "[config_migration][decision_advisor]") {
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    testing::TempDir config;
    const auto path = config.path() / "decision-advisor.json";
    // The seed as 1.2 shipped it, with a backend the operator pointed
    // elsewhere: edits outside the rubric do not make it unconvertible.
    auto seed = OldDecisionSeed();
    seed["backend"] = "llama";
    seed.at("backends").at("llama")["endpoint"] = "http://[::1]:9000/v1/systemone";
    WriteJson(path, seed);

    const auto report = startup::MigrateConfig(config.path(), models, false);
    for (const auto& error : report.errors) UNSCOPED_INFO("error: " << error);
    REQUIRE(report.errors.empty());
    // Untouched floors and deny text go without a word.
    CHECK(report.notes.empty());
    const auto migrated = ReadJson(path);
    CHECK_FALSE(migrated.contains("questions"));
    CHECK_FALSE(migrated.contains("deny_message"));
    CHECK_FALSE(migrated.at("backends").at("llama").contains("min_margin"));
    CHECK(migrated.at("backend") == "llama");
    CHECK(migrated.at("backends").at("llama").at("endpoint") == "http://[::1]:9000/v1/systemone");
    CHECK(std::filesystem::exists(config.path() / "decision-advisor.json.pre-migrate"));
    // The llama note no longer speaks of thresholds.
    CHECK(nlohmann::json(migrated.at("backends").at("llama").at("//")) ==
          nlohmann::json::parse(std::ifstream(std::filesystem::path(MINIMAL_BUNDLED_DIR) /
                                              "decision-advisor.json"))
              .at("backends")
              .at("llama")
              .at("//"));

    // The frozen blocks are this release's seed: a change to the bundled
    // file is a change to what the migration writes.
    std::ifstream bundled_in(std::filesystem::path(MINIMAL_BUNDLED_DIR) / "decision-advisor.json");
    const auto bundled = nlohmann::json::parse(bundled_in);
    for (const char* key : {"bands", "hazards", "asked_for", "conditional", "deny_when",
                            "state_fields", "never_auto_allow_outside_writes"}) {
        INFO(key);
        CHECK(nlohmann::json(migrated.at(key)) == bundled.at(key));
    }
    // ...and the plugin loads it.
    CHECK_NOTHROW(decision_advisor::ParseSettings(
        decision_advisor::LoadBundledSettings(path), nlohmann::json::object()));

    // Done once.
    const auto again = startup::MigrateConfig(config.path(), models, false);
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("decision-advisor's tuned floors are dropped with a note, an edited rubric refused",
          "[config_migration][decision_advisor]") {
    using Catch::Matchers::ContainsSubstring;
    tools::PermissionModelRegistry models;
    RegisterAll(models);

    testing::TempDir tuned;
    auto seed = OldDecisionSeed();
    seed.at("backends").at("llama")["min_margin"] = 0.3;
    seed["deny_message"] = "house rule: ask first";
    WriteJson(tuned.path() / "decision-advisor.json", seed);
    // The operator's overrides: the same keys, dropped the same way.
    WriteJson(tuned.path() / "plugins.d" / "decision-advisor.json",
              {{"backend", "llama"}, {"min_probability_allow", 0.6}});
    const auto report = startup::MigrateConfig(tuned.path(), models, false);
    REQUIRE(report.errors.empty());
    CHECK(AnyContains(report.notes, "decision-advisor.json: backends.llama.min_margin 0.3 was dropped"));
    CHECK(AnyContains(report.notes, "decision-advisor.json: deny_message \"house rule: ask first\" "
                                    "was dropped"));
    CHECK(AnyContains(report.notes,
                      "plugins.d/decision-advisor.json: min_probability_allow 0.6 was dropped"));
    CHECK(ReadJson(tuned.path() / "plugins.d" / "decision-advisor.json") ==
          nlohmann::json{{"backend", "llama"}});

    // An edited rubric is what the operator wanted judged: refused, the file
    // as it was.
    testing::TempDir edited;
    auto own = OldDecisionSeed();
    own.at("questions").at("action")["instructions"] = "House rules: approve this?";
    WriteJson(edited.path() / "decision-advisor.json", own);
    WriteJson(edited.path() / "plugins.d" / "decision-advisor.json",
              {{"questions", {{"action", {{"type", "choice"}}}}}});
    const auto refused = startup::MigrateConfig(edited.path(), models, false);
    REQUIRE(refused.errors.size() == 2);
    CHECK_THAT(refused.errors[0],
               ContainsSubstring("decision-advisor.json: questions: an edited rubric cannot "
                                 "become hazard questions"));
    CHECK_THAT(refused.errors[0], ContainsSubstring("left unchanged"));
    CHECK_THAT(refused.errors[1], ContainsSubstring("plugins.d/decision-advisor.json: questions"));
    CHECK(ReadJson(edited.path() / "decision-advisor.json") == nlohmann::json(own));

    // Converted by hand as that error advises, one seeded floor left: only
    // the floor goes, the operator's hazards stay as written.
    testing::TempDir by_hand;
    std::ifstream bundled_in(std::filesystem::path(MINIMAL_BUNDLED_DIR) / "decision-advisor.json");
    auto converted = nlohmann::ordered_json::parse(bundled_in);
    converted.at("hazards").at("reads_secrets").at("question")["instructions"] = "Own wording?";
    converted.at("backends").at("llama")["min_margin"] = 0.2;
    WriteJson(by_hand.path() / "decision-advisor.json", converted);
    const auto kept = startup::MigrateConfig(by_hand.path(), models, false);
    REQUIRE(kept.errors.empty());
    CHECK(kept.notes.empty());  // the floor was the seed's own
    converted.at("backends").at("llama").erase("min_margin");
    CHECK(ReadJson(by_hand.path() / "decision-advisor.json") == nlohmann::json(converted));
    // Both at once is refused.
    testing::TempDir both;
    converted["questions"] = OldDecisionSeed().at("questions");
    WriteJson(both.path() / "decision-advisor.json", converted);
    const auto refused_both = startup::MigrateConfig(both.path(), models, false);
    REQUIRE(refused_both.errors.size() == 1);
    CHECK_THAT(refused_both.errors[0], ContainsSubstring("holds both questions and hazards"));
}

TEST_CASE("the plugins: map step refuses what it cannot read and says what it drops",
          "[config_migration][preset_plugins]") {
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    // Refused: which of two rules the preset meant is not the migration's to pick.
    const std::string twice = "---\nname: twice\ntools: [{bash: allow}, {bash: deny}]\n---\nB\n";
    const std::string scalar = "---\nname: scalar\ntool_sources: {mcp: github}\n---\nB\n";
    WriteFile(config.path() / "agents" / "twice.md", twice);
    WriteFile(config.path() / "agents" / "scalar.md", scalar);
    // A commented-out item after the last stays, above the entry that item
    // fed; a dropped tool's comment is said to be lost.
    WriteFile(config.path() / "agents" / "kept.md",
              "---\nname: kept\ntools:\n  - read\n  # - bash\n---\nB\n");
    WriteFile(config.path() / "agents" / "ghost.md",
              "---\nname: ghost\ntools:\n  - read\n  # why ghost\n  - ghost_tool\n---\nB\n");

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    INFO([&] {
        std::string out;
        for (const auto& error : report.errors) out += "error: " + error + "\n";
        for (const auto& note : report.notes) out += "note: " + note + "\n";
        return out;
    }());
    CHECK(AnyContains(report.errors, "agents/twice.md: tools: lists 'bash' twice with permissions"));
    CHECK(AnyContains(report.errors, "agents/scalar.md: tool_sources.mcp must be a list of members"));
    for (const auto& [name, text] : {std::pair{"twice.md", twice}, std::pair{"scalar.md", scalar}}) {
        INFO(name);
        CHECK(common::ReadFile(config.path() / "agents" / name).contents == text);
        auto backup = config.path() / "agents" / name;
        backup += ".pre-migrate";
        CHECK_FALSE(std::filesystem::exists(backup));
    }
    CHECK(common::ReadFile(config.path() / "agents" / "kept.md").contents ==
          "---\nname: kept\nplugins:\n  # - bash\n  tools-fs:\n    enabled_tools: [read]\n"
          "---\nB\n");
    CHECK_FALSE(AnyContains(report.notes, "agents/kept.md: some comments"));
    CHECK(AnyContains(report.notes, "agents/ghost.md: tools: 'ghost_tool' is registered by no "
                                    "loaded or bundled plugin"));
    CHECK(AnyContains(report.notes, "agents/ghost.md: some comments"));
}

// --- subagents' allow-list becomes its permissions ------------------------------

TEST_CASE("the interim subagents options.allowed becomes its permissions, comments kept",
          "[config_migration][preset_plugins][subagents]") {
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const auto agents = config.path() / "agents";
    WriteFile(agents / "lead.md",
              "---\nname: lead\nplugins:\n  # who it may start\n  subagents:\n"
              "    enabled_tools: [spawn_subagent]\n    options:\n"
              "      allowed: [explore, general]  # the two helpers\n"
              "  tools-fs: {enabled_tools: [read]}\n---\nBody\n");
    WriteFile(agents / "any.md",
              "---\nname: any\nplugins:\n  subagents:\n    options: {allowed: ['*']}\n---\nB\n");
    WriteFile(agents / "none.md",
              "---\nname: none\nplugins:\n  subagents:\n    options: {allowed: []}\n---\nB\n");
    WriteFile(agents / "ruled.md",
              "---\nname: ruled\nplugins:\n  subagents:\n"
              "    permissions: {default: ask, targets: {explore: allow, general: deny}}\n"
              "    options: {allowed: [explore, review]}\n---\nB\n");
    // Another option is the user's: kept, and said to block the preset.
    WriteFile(agents / "extra.md",
              "---\nname: extra\nplugins:\n  subagents:\n"
              "    options: {allowed: [explore], max: 2}\n---\nB\n");
    // A flow plugins map is no layout the line edit reads: emitted whole.
    WriteFile(agents / "flow.md",
              "---\nname: flow\nplugins: {subagents: {options: {allowed: [explore]}}}\n---\nB\n");

    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    INFO([&] {
        std::string out;
        for (const auto& error : report.errors) out += "error: " + error + "\n";
        for (const auto& note : report.notes) out += "note: " + note + "\n";
        return out;
    }());
    REQUIRE(report.errors.empty());

    CHECK(common::ReadFile(agents / "lead.md").contents ==
          "---\nname: lead\nplugins:\n  # who it may start\n  # the two helpers\n  subagents:\n"
          "    enabled_tools: [spawn_subagent]\n    permissions: [explore, general]\n"
          "  tools-fs: {enabled_tools: [read]}\n---\nBody\n");
    CHECK(std::filesystem::exists(agents / "lead.md.pre-migrate"));
    CHECK(AnyContains(report.notes, "agents/lead.md: subagents' allowed list is its permissions "
                                    "now: a preset it names starts without asking even where "
                                    "plugins.d/subagents.json asks or denies (the preset's rule "
                                    "wins), and every other is denied"));
    const auto permissions = [&agents](const char* name) {
        return agent::LoadAgentPresetFrontmatter(agents / name).plugins.at("subagents").permissions;
    };
    CHECK(permissions("any.md") == nlohmann::json::array({"*"}));
    CHECK(permissions("none.md") == "deny");
    // A rule for a listed target stays; one for a target the list left out
    // never applied (it was refused), so it goes, said; the default denies.
    CHECK(permissions("ruled.md") ==
          nlohmann::json::parse(R"({"default": "deny", "targets": {"explore": "allow",
                                                                   "review": "ask"}})"));
    CHECK(AnyContains(report.notes, "agents/ruled.md: subagents permissions.targets.general was "
                                    "dropped"));
    CHECK(permissions("flow.md") == nlohmann::json::array({"explore"}));
    CHECK(permissions("extra.md") == nlohmann::json::array({"explore"}));
    CHECK(agent::LoadAgentPresetFrontmatter(agents / "extra.md").plugins.at("subagents").options ==
          nlohmann::json{{"max", 2}});
    CHECK(AnyContains(report.notes, "agents/extra.md: subagents options other than allowed were "
                                    "kept, but the plugin reads none"));
    CHECK(AnyContains(report.notes, "agents/any.md: subagents' allowed list is its permissions "
                                    "now: a preset it names starts without asking even where "
                                    "plugins.d/subagents.json asks or denies (the preset's rule "
                                    "wins), and \"*\" starts every other preset the operator's "
                                    "rules do not decide without asking"));
    for (const char* name : {"lead.md", "any.md", "none.md", "ruled.md", "flow.md"}) {
        INFO(name);
        CHECK(agent::LoadAgentPresetFrontmatter(agents / name)
                  .plugins.at("subagents")
                  .options.is_null());
    }
    // Nothing left to do.
    CHECK(startup::MigrateConfig(config.path(), models, false).files.empty());
}

TEST_CASE("1.2's tool_config.subagents.allowed joins the subagents permissions it sat beside",
          "[config_migration][preset_plugins][subagents]") {
    testing::TempDir config;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    const auto path = config.path() / "agents" / "old.md";
    WriteFile(path, "---\nname: old\nplugins:\n  - subagents: {default: ask}\n"
                    "tool_config:\n  subagents: {allowed: [explore]}\n---\nB\n");
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    for (const auto& error : report.errors) UNSCOPED_INFO("error: " << error);
    REQUIRE(report.errors.empty());
    const auto preset = agent::LoadAgentPresetFrontmatter(path);
    CHECK(preset.plugins.at("subagents").permissions ==
          nlohmann::json::parse(R"({"default": "deny", "targets": {"explore": "ask"}})"));
    CHECK(preset.plugins.at("subagents").options.is_null());
}

TEST_CASE("a project preset's interim subagents options.allowed is reported, not rewritten",
          "[config_migration][preset_plugins][subagents]") {
    testing::TempDir config;
    testing::TempDir project;
    tools::PermissionModelRegistry models;
    RegisterAll(models);
    std::filesystem::create_directories(project.path() / ".git");
    const auto path = project.path() / ".minimal" / "agents" / "mine.md";
    const std::string text =
        "---\nname: mine\nplugins:\n  subagents: {options: {allowed: [explore]}}\n---\nB\n";
    WriteFile(path, text);
    const auto report =
        startup::MigrateConfig(config.path(), models, /*dry_run=*/false, project.path());
    CHECK(AnyContains(report.notes, "its subagents options.allowed no longer loads -- list "
                                    "those presets as the entry's permissions instead"));
    CHECK(common::ReadFile(path).contents == text);
}
