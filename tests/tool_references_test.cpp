#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "fakes.hpp"
#include "minimal/agent/agent_preset.hpp"
#include "minimal/agent/request_builder.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_references.hpp"
#include "minimal/tools/tool_registry.hpp"

using namespace minimal;
using namespace minimal::testing;

namespace {

FakeTool& Add(tools::ToolRegistry& registry, const std::string& plugin, const std::string& name,
              const std::string& description = "fake tool") {
    auto owned = std::make_unique<FakeTool>(name);
    owned->set_description(description);
    FakeTool* raw = owned.get();
    registry.SetAttribution(plugin);
    registry.Register(std::move(owned));
    registry.ClearAttribution();
    return *raw;
}

// Offered definitions, by surface name.
llm::ToolDefinition Offered(const tools::ToolRegistry& registry, const std::string& surface,
                            const agent::AgentPreset& preset = {}) {
    agent::AgentPreset all = preset;
    if (all.tools.empty()) all.tools = registry.PermissionKeys();
    for (const auto& def : agent::OfferedToolDefinitions(all, registry)) {
        if (def.name == surface) return def;
    }
    FAIL("no offered definition named " << surface);
    return {};
}

}  // namespace

TEST_CASE("RewriteToolReferences finds plain and qualified references only",
          "[tool_references]") {
    std::vector<std::pair<std::string, std::string>> seen;
    const auto render = [&](std::string_view plugin, std::string_view name) {
        seen.emplace_back(std::string(plugin), std::string(name));
        return "<" + std::string(name) + ">";
    };
    CHECK(tools::RewriteToolReferences("call {tool:wait_tasks} or {tool:tools-bash.bash}.",
                                       render) == "call <wait_tasks> or <bash>.");
    REQUIRE(seen.size() == 2);
    CHECK(seen[0] == std::pair<std::string, std::string>{"", "wait_tasks"});
    CHECK(seen[1] == std::pair<std::string, std::string>{"tools-bash", "bash"});

    // A qualified name splits at its LAST dot: plugin names may hold one.
    seen.clear();
    CHECK(tools::RewriteToolReferences("{tool:a.b.c}", render) == "<c>");
    CHECK(seen.front().first == "a.b");

    // Not references: copied through verbatim (brace globs in descriptions
    // must survive), and the scan resumes inside a broken one.
    seen.clear();
    for (const std::string text :
         {"{a,b} and **/*.{h,cpp}", "{tool:}", "{tool:a b}", "{tool:x", "{tool:.x}",
          "{tool:x.}", "{ tool:x}"}) {
        CHECK(tools::RewriteToolReferences(text, render) == text);
    }
    CHECK(seen.empty());
    CHECK(tools::RewriteToolReferences("{tool:{tool:x}}", render) == "{tool:<x>}");

    CHECK(tools::PlainToolReferences("use {tool:p.read}, then {tool:edit}") ==
          "use read, then edit");
}

TEST_CASE("a reference resolves to the surface name of the tool it names",
          "[tool_references][tool_registry]") {
    tools::ToolRegistry registry;
    Add(registry, "tools-bash", "bash",
        "Plain {tool:wait_tasks}; self {tool:bash}; unknown {tool:nope} and "
        "{tool:ghost.wait_tasks}.");
    Add(registry, "tasks", "wait_tasks");

    SECTION("unaliased: the declared name") {
        CHECK(Offered(registry, "bash").description ==
              "Plain wait_tasks; self bash; unknown nope and wait_tasks.");
    }
    SECTION("aliased target and self: the alias, resolved from the declared name") {
        registry.ApplyAliases({{"tasks.wait_tasks", "wait"}, {"tools-bash.bash", "sh"}});
        CHECK(Offered(registry, "sh").description ==
              "Plain wait; self sh; unknown nope and wait_tasks.");
        // The alias itself is not a declared name.
        CHECK(registry.ResolveToolReferences("{tool:wait}", "sh") == "wait");
    }
    SECTION("unknown references are reported once, with no claimant") {
        const auto unresolved = registry.UnresolvedToolReferences();
        REQUIRE(unresolved.size() == 2);
        CHECK(unresolved[0].tool == "bash");
        CHECK(unresolved[0].reference == "{tool:ghost.wait_tasks}");
        CHECK(unresolved[1].reference == "{tool:nope}");
        CHECK(unresolved[0].claimants.empty());
        CHECK(unresolved[1].claimants.empty());
    }
}

TEST_CASE("an alias that resolved a collision: qualify, or the own plugin wins",
          "[tool_references][tool_registry]") {
    // Two plugins declare `bash`; the operator renamed one. A bare {tool:bash}
    // from a third plugin cannot know which it meant.
    tools::ToolRegistry registry;
    Add(registry, "tools-bash", "bash");
    Add(registry, "ssh", "bash");
    Add(registry, "ssh", "ssh_put", "After {tool:bash}, copy files.");
    Add(registry, "tasks", "wait_tasks",
        "Waits for {tool:bash}, {tool:ssh.bash} or {tool:tools-bash.bash}.");
    registry.ApplyAliases({{"ssh.bash", "ssh_bash"}});

    CHECK(Offered(registry, "wait_tasks").description ==
          "Waits for bash, ssh_bash or bash.");
    // A plugin naming its own sibling means that sibling.
    CHECK(Offered(registry, "ssh_put").description == "After ssh_bash, copy files.");

    const auto unresolved = registry.UnresolvedToolReferences();
    REQUIRE(unresolved.size() == 1);
    CHECK(unresolved[0].tool == "wait_tasks");
    CHECK(unresolved[0].reference == "{tool:bash}");
    std::vector<std::string> claimants = unresolved[0].claimants;
    std::sort(claimants.begin(), claimants.end());
    CHECK(claimants == std::vector<std::string>{"ssh", "tools-bash"});
}

TEST_CASE("references inside input_schema descriptions resolve at any depth",
          "[tool_references][tool_registry]") {
    tools::ToolRegistry registry;
    auto& tool = Add(registry, "tasks", "wait_tasks");
    tool.set_input_schema(nlohmann::json::parse(R"({
        "type": "object",
        "properties": {
            "mode": {"type": "string", "description": "bg-<n> for {tool:bash}"},
            "description": {"type": "string", "description": "as {tool:bash} says",
                            "enum": ["{tool:bash}"]},
            "list": {"type": "array",
                     "items": {"type": "object", "properties": {
                         "id": {"type": "string", "description": "from {tool:bash}"}}}}
        }
    })"));
    Add(registry, "tools-bash", "bash");
    registry.ApplyAliases({{"tools-bash.bash", "sh"}});

    const auto schema = Offered(registry, "wait_tasks").input_schema;
    CHECK(schema["properties"]["mode"]["description"] == "bg-<n> for sh");
    // A property NAMED "description" is an object, walked into; values that
    // are not descriptions are data and stay as written.
    CHECK(schema["properties"]["description"]["description"] == "as sh says");
    CHECK(schema["properties"]["description"]["enum"][0] == "{tool:bash}");
    CHECK(schema["properties"]["list"]["items"]["properties"]["id"]["description"] ==
          "from sh");
}

TEST_CASE("a preset-scoped definition's references resolve like a static one",
          "[tool_references][preset]") {
    // submit_result's builder writes {tool:report_failure}: both are renamed.
    tools::ToolRegistry registry;
    Add(registry, "node", "submit_result");
    Add(registry, "node", "report_failure");
    registry.ApplyAliases({{"node.submit_result", "done"}, {"node.report_failure", "fail"}});

    agent::AgentPreset preset;
    llm::ToolDefinition scoped;
    scoped.name = "submit_result";
    scoped.description = "Submit; or call {tool:report_failure}.";
    scoped.input_schema = {{"type", "object"},
                           {"properties", {{"x", {{"description", "not {tool:submit_result}"}}}}}};
    preset.tool_definition_overrides["submit_result"] = scoped;

    const auto done = Offered(registry, "done", preset);
    CHECK(done.description == "Submit; or call fail.");
    CHECK(done.input_schema["properties"]["x"]["description"] == "not done");
}

TEST_CASE("a tool's result text resolves references through its context",
          "[tool_references][tool_executor]") {
    tools::ToolRegistry registry;
    auto owned = std::make_unique<FakeTool>("bash", "call {tool:wait_tasks}");
    owned->set_resolve_references(true);
    registry.SetAttribution("tools-bash");
    registry.Register(std::move(owned));
    registry.ClearAttribution();
    Add(registry, "tasks", "wait_tasks");
    registry.ApplyAliases({{"tasks.wait_tasks", "wait"}});

    AlwaysAllowPermissionChecker checker;
    tools::ToolExecutor executor(registry, checker, AllowAllPolicy(registry), {},
                                 tools::PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = std::filesystem::temp_directory_path();
    const auto block = executor.Run("tu1", "bash", nlohmann::json::object(), ctx);
    REQUIRE(block.content.size() == 1);
    CHECK(std::get<llm::TextBlock>(block.content.front()).text == "call wait");

    // No executor bound the context (a test driving execute() directly): the
    // reference reads as its plain name, never as raw syntax.
    tools::ToolContext bare{common::DefaultLogger()};
    CHECK(registry.Find("bash")->execute(nlohmann::json::object(), bare).content_text ==
          "call wait_tasks");
}
