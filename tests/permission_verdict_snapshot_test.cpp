// The OLD permission engine's verdicts for every preset frozen under
// tests/data/permission_migration/old/, written out as a JSON table.
//
// A one-shot generator (hidden tag): it ran once against the category engine,
// before that engine was replaced by per-plugin permission specs, and its
// output is tests/data/permission_migration/verdicts.json. The equivalence
// test after the rewrite migrates the same presets and must reproduce the
// table, except for the intended changes it lists.
//
//   MINIMAL_VERDICT_SNAPSHOT_OUT=tests/data/permission_migration/verdicts.json \
//     build/tests/minimal_tests "[.verdict_snapshot]"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/agent/permission_resolution.hpp"
#include "minimal/config/permissions_config.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "background_registry.hpp"
#include "bash_session_state.hpp"
#include "bash_settings.hpp"
#include "bash_tool.hpp"
#include "fakes.hpp"
#include "temp_dir.hpp"

using namespace minimal;

namespace {

struct ProbeTool {
    const char* name;
    tools::ToolCategory category;
    const char* plugin;
    bool path = false;
    bool dotenv = false;
    bool network = false;
};

constexpr ProbeTool kTools[] = {
    {"read", tools::ToolCategory::ReadOnly, "tools-fs", true, true},
    {"write", tools::ToolCategory::FileWrite, "tools-fs", true, true},
    {"edit", tools::ToolCategory::FileWrite, "tools-fs", true, true},
    {"grep", tools::ToolCategory::ReadOnly, "tools-search", true, true},
    {"glob", tools::ToolCategory::ReadOnly, "tools-search", true, false},
    {"bash", tools::ToolCategory::Execute, "tools-bash"},
    {"python_exec", tools::ToolCategory::Execute, "tools-python"},
    {"python_interrupt", tools::ToolCategory::Execute, "tools-python"},
    {"memory_read", tools::ToolCategory::ReadOnly, "memory"},
    {"memory_save", tools::ToolCategory::FileWrite, "memory"},
    {"checklist", tools::ToolCategory::ReadOnly, "checklist"},
    {"ask_user", tools::ToolCategory::ReadOnly, "tool-ask"},
    {"submit_result", tools::ToolCategory::ReadOnly, "node"},
    {"report_failure", tools::ToolCategory::ReadOnly, "node"},
    {"message_session", tools::ToolCategory::FileWrite, "signals-message"},
    {"web_fetch", tools::ToolCategory::ReadOnly, "tools-web", false, false, true},
    {"web_search", tools::ToolCategory::ReadOnly, "tools-web", false, false, true},
    {"spawn_subagent", tools::ToolCategory::Execute, "core"},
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

}  // namespace

TEST_CASE("old engine verdicts for the frozen presets", "[.verdict_snapshot]") {
    const char* out_path = std::getenv("MINIMAL_VERDICT_SNAPSHOT_OUT");
    REQUIRE(out_path != nullptr);
    const std::filesystem::path old_dir =
        std::filesystem::path(MINIMAL_TESTS_DATA_DIR) / "permission_migration" / "old";

    agent::ToolVocabulary vocabulary;
    for (const auto& tool : kTools) vocabulary.permission_keys.push_back(tool.name);
    vocabulary.config_aliases = {{"webfetch", "web_fetch"}, {"websearch", "web_search"}};
    vocabulary.no_pattern_rules = {"web_fetch", "web_search"};

    std::vector<std::string> dotenv;
    for (const auto& tool : kTools) {
        if (tool.dotenv) dotenv.push_back(tool.name);
    }
    const auto global = config::LoadPermissionsConfig(old_dir / "permissions.json").global_layer;

    nlohmann::json table = nlohmann::json::object();
    for (const auto& entry : std::filesystem::directory_iterator(old_dir / "agents")) {
        const auto raw = agent::LoadAgentPresetFrontmatter(entry.path(), vocabulary);
        // Exposure: allowed_tools plus `plugins:` groups; "*" exposes everything.
        auto exposed = [&](const ProbeTool& tool) {
            for (const auto& name : raw.allowed_tools) {
                if (name == "*" || name == tool.name) return true;
            }
            for (const auto& plugin : raw.plugins) {
                if (plugin == tool.plugin) return true;
            }
            return false;
        };
        for (const bool trusted : {true, false}) {
            const auto policy =
                agent::BuildPermissionPolicy(raw.permission_mode, global, trusted, dotenv);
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
                auto fake = std::make_unique<testing::FakeTool>(tool.name, tool.category);
                if (tool.path) fake->set_path_key("path");
                fake->set_network_access_required(tool.network);
                registry.Register(std::move(fake));
            }
            testing::UnreachablePermissionChecker checker;
            tools::ToolExecutor executor(registry, checker, policy, {},
                                         tools::PermissionRunMode::Normal);
            tools::ToolContext ctx{common::DefaultLogger()};
            ctx.session_id = "s";
            ctx.project_root = dir.path();

            nlohmann::json verdicts = nlohmann::json::object();
            auto record = [&](const std::string& tool, const std::string& probe,
                              const nlohmann::json& input) {
                const auto verdict = executor.Explain(tool, input, ctx, nullptr);
                REQUIRE(verdict.has_value());
                verdicts[tool + " " + probe] = std::string(tools::mode_name(verdict->mode));
            };
            for (const auto& tool : kTools) {
                if (!exposed(tool)) continue;
                if (tool.path) {
                    for (const auto& path : kPaths) record(tool.name, path, {{"path", path}});
                } else if (std::string(tool.name) == "bash") {
                    for (const auto& command : kCommands) {
                        record(tool.name, command, {{"command", command}});
                    }
                } else if (tool.network) {
                    record(tool.name, "https://example.com",
                           {{"url", "https://example.com"}, {"query", "x"}});
                } else {
                    record(tool.name, "{}", nlohmann::json::object());
                }
            }
            table[entry.path().stem().string() + (trusted ? "" : " (project-local)")] =
                std::move(verdicts);
        }
    }
    std::ofstream(out_path) << table.dump(2) << "\n";
}
