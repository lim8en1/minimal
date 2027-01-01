#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "fakes.hpp"
#include "minimal/tools/tool_registry.hpp"

using namespace minimal;
using namespace minimal::testing;

TEST_CASE("Register refuses names in another owner's reserved namespace",
          "[tool_registry][invariant]") {
    // A reserved namespace belongs to its owner (the MCP manager reserves
    // mcp__; a plugin reserves its own): its permission model claims those
    // names. A plugin registering "mcp__shell" would ride that model --
    // permission decisions for a group that does not exist -- so
    // registration from anyone but the owner must refuse rather than serve.
    // Core registrations (empty attribution: the process's own code, plus the
    // test harness's fake group tools) keep access.
    tools::ToolRegistry registry;
    REQUIRE(registry.ReserveNamespace("mcp__"));  // core-owned
    registry.SetAttribution("shady");
    registry.Register(std::make_unique<FakeTool>("mcp__shell"));
    CHECK(registry.Find("mcp__shell") == nullptr);
    registry.ClearAttribution();

    // Core / unattributed registration is untouched.
    registry.Register(std::make_unique<FakeTool>("mcp__real"));
    CHECK(registry.Find("mcp__real") != nullptr);
    registry.Register(std::make_unique<FakeTool>("search"));
    CHECK(registry.Find("search") != nullptr);
}

TEST_CASE("ReserveNamespace: the owner may register in it, overlaps are refused",
          "[tool_registry][invariant]") {
    tools::ToolRegistry registry;
    registry.SetAttribution("web");
    REQUIRE(registry.ReserveNamespace("web__"));
    registry.Register(std::make_unique<FakeTool>("web__fetch"));
    registry.ClearAttribution();
    CHECK(registry.Find("web__fetch") != nullptr);
    CHECK(registry.IsReserved("web__anything"));
    CHECK_FALSE(registry.IsReserved("webfetch"));

    registry.SetAttribution("other");
    CHECK_FALSE(registry.ReserveNamespace("web__x__"));  // inside web__
    CHECK_FALSE(registry.ReserveNamespace("web"));       // contains web__
    registry.Register(std::make_unique<FakeTool>("web__steal"));
    registry.ClearAttribution();
    CHECK(registry.Find("web__steal") == nullptr);

    // Group tools: only inside a reserved namespace, and never in DefinitionsFor.
    std::vector<std::unique_ptr<tools::Tool>> batch;
    batch.push_back(std::make_unique<FakeTool>("web__g__a"));
    registry.ReplaceGroupTools("web__g__", std::move(batch));
    CHECK(registry.Find("web__g__a") != nullptr);
    CHECK(registry.DefinitionsForGroups({"web__g__"}).size() == 1);
    CHECK(registry.DefinitionsFor({"web__g__a"}).empty());

    std::vector<std::unique_ptr<tools::Tool>> stray;
    stray.push_back(std::make_unique<FakeTool>("free__a"));
    const auto before = registry.generation();
    registry.ReplaceGroupTools("free__", std::move(stray));
    CHECK(registry.Find("free__a") == nullptr);
    // Refused, so nothing changed: cached definitions stay valid.
    CHECK(registry.generation() == before);
}

TEST_CASE("Register keeps first-wins and parks the duplicate in shadowed_",
          "[tool_registry]") {
    tools::ToolRegistry registry;
    registry.Register(std::make_unique<FakeTool>("dup", "first"));
    registry.Register(std::make_unique<FakeTool>("dup", "second"));

    const auto kept = registry.Find("dup");
    REQUIRE(kept != nullptr);
    tools::ToolContext ctx(common::DefaultLogger());
    CHECK(kept->execute(nlohmann::json::object(), ctx).content_text == "first");
}

TEST_CASE("PermissionKeys reflect the live registry, not a hardcoded name list",
          "[tool_registry]") {
    // Two tools, neither named read/write/edit: proves the structural query
    // works for a renamed/third-party tool exactly like a bundled one
    // (ARCHITECTURE.md, "Core vs. plugin surface").
    tools::ToolRegistry registry;
    registry.Register(std::make_unique<FakeTool>("custom_read"));
    registry.Register(std::make_unique<FakeTool>("custom_search"));
    registry.SetPermissionKeys({});  // no aliasing: surface name == permission key

    const auto all = registry.PermissionKeys();
    CHECK(std::find(all.begin(), all.end(), "custom_read") != all.end());
    CHECK(std::find(all.begin(), all.end(), "custom_search") != all.end());
}

TEST_CASE("SiblingKey keys a rule as name resolution keyed its tool",
          "[tool_registry][plugins]") {
    // A call ruled by a sibling's rule: when two plugins register `read`, the
    // bare name belongs to whichever copy kept it, and the policy holds the
    // other's rule under its qualified key alone.
    tools::ToolRegistry registry;
    registry.SetAttribution("tools-fs");
    registry.Register(std::make_unique<FakeTool>("read"));
    registry.Register(std::make_unique<FakeTool>("edit"));
    registry.ClearAttribution();
    CHECK(registry.SiblingKey("edit", "read") == "read");

    registry.SetAttribution("other");
    registry.Register(std::make_unique<FakeTool>("read"));
    registry.ClearAttribution();

    SECTION("this plugin's copy was aliased away: qualified") {
        registry.SetPermissionKeys(
            {{"edit", "edit"}, {"fs_read", "tools-fs.read"}, {"read", "read"}});
        CHECK(registry.SiblingKey("edit", "read") == "tools-fs.read");
    }
    SECTION("the other's copy was aliased away: this one kept the bare key") {
        // Two owners of the name used to be enough to qualify it, a key
        // the policy no longer holds.
        registry.SetPermissionKeys(
            {{"edit", "edit"}, {"read", "read"}, {"other_read", "other.read"}});
        CHECK(registry.SiblingKey("edit", "read") == "read");
    }
}

TEST_CASE("PluginOf names the plugin that owns a permission key",
          "[tool_registry][plugins]") {
    // What a permission prompt and the hook `plugin` label show: whose tool
    // this is. Core's own tools and unknown names have no plugin; a group
    // tool belongs to its namespace's owner.
    tools::ToolRegistry registry;
    registry.SetAttribution("tools-fs");
    registry.Register(std::make_unique<FakeTool>("read"));
    registry.SetAttribution("mcp");
    REQUIRE(registry.ReserveNamespace("mcp__"));
    registry.ClearAttribution();
    registry.Register(std::make_unique<FakeTool>("spawn_subagent"));
    std::vector<std::unique_ptr<tools::Tool>> batch;
    batch.push_back(std::make_unique<FakeTool>("mcp__gh__issues"));
    registry.ReplaceGroupTools("mcp__", std::move(batch));
    registry.SetPermissionKeys({});

    CHECK(registry.PluginOf("read") == "tools-fs");
    CHECK(registry.PluginOf("spawn_subagent").empty());
    CHECK(registry.PluginOf("mcp__gh__issues") == "mcp");
    CHECK(registry.PluginOf("nobody").empty());
}

TEST_CASE("PluginOf resolves a qualified permission key to its plugin",
          "[tool_registry][plugins]") {
    // Two plugins providing one name are keyed "<plugin>.<name>" (name
    // resolution); each key must still name its own plugin.
    tools::ToolRegistry registry;
    registry.SetAttribution("a");
    registry.Register(std::make_unique<FakeTool>("shared"));
    registry.SetAttribution("b");
    registry.Register(std::make_unique<FakeTool>("shared"));
    registry.ClearAttribution();
    registry.ApplyAliases({{"b.shared", "b_shared"}});
    registry.SetPermissionKeys({{"shared", "a.shared"}, {"b_shared", "b.shared"}});

    CHECK(registry.PluginOf("a.shared") == "a");
    CHECK(registry.PluginOf("b.shared") == "b");
}

TEST_CASE("ApplyAliases never renames a core tool", "[tool_registry][plugins]") {
    // A core tool (no plugin) keyed ".name" stays under its name: renamed,
    // it would hide the collision a plugin tool of that name must meet.
    tools::ToolRegistry registry;
    registry.Register(std::make_unique<FakeTool>("core_tool"));
    registry.ApplyAliases({{".core_tool", "renamed"}});
    CHECK(registry.Find("core_tool") != nullptr);
    CHECK(registry.Find("renamed") == nullptr);
}

TEST_CASE("PermissionKeysByPlugin groups live permission keys by registering plugin",
          "[tool_registry][plugins]") {
    tools::ToolRegistry registry;
    registry.SetAttribution("a");
    registry.Register(std::make_unique<FakeTool>("shared"));
    registry.Register(std::make_unique<FakeTool>("x"));
    registry.SetAttribution("b");
    registry.Register(std::make_unique<FakeTool>("shared"));
    registry.Register(std::make_unique<FakeTool>("y"));
    registry.SetAttribution("empty");  // a plugin whose tools are all core-reserved: none
    registry.ClearAttribution();
    registry.Register(std::make_unique<FakeTool>("core_tool"));
    REQUIRE(registry.ReserveNamespace("grp__"));
    std::vector<std::unique_ptr<tools::Tool>> batch;
    batch.push_back(std::make_unique<FakeTool>("grp__t"));
    registry.ReplaceGroupTools("grp__", std::move(batch));

    // What name resolution produces for a name two plugins provide: b's copy
    // served under an alias, both keyed by their qualified names.
    registry.ApplyAliases({{"b.shared", "b_shared"}});
    registry.SetPermissionKeys({{"shared", "a.shared"}, {"b_shared", "b.shared"}});

    const auto by_plugin = registry.PermissionKeysByPlugin();
    CHECK(by_plugin.at("a") == std::vector<std::string>{"a.shared", "x"});
    CHECK(by_plugin.at("b") == std::vector<std::string>{"b.shared", "y"});
    // Core built-ins and group (MCP) tools belong to no plugin group.
    CHECK(by_plugin.count("") == 0);
    CHECK(by_plugin.size() == 2);
}

TEST_CASE("RemoveByAttribution keeps the names of the plugins registered before it",
          "[tool_registry]") {
    // A failed plugin's rollback compacts the attribution list in place. The
    // entries ahead of the first removed one used to be self-moved, which
    // left their names empty: one plugin failing blanked every plugin loaded
    // before it, so their tools no longer resolved to a plugin.
    tools::ToolRegistry registry;
    registry.Register(std::make_unique<FakeTool>("core_tool"));
    registry.SetAttribution("a");
    registry.Register(std::make_unique<FakeTool>("a_tool"));
    registry.SetAttribution("b");
    registry.Register(std::make_unique<FakeTool>("b_tool"));
    registry.SetAttribution("c");
    registry.Register(std::make_unique<FakeTool>("c_tool"));
    registry.ClearAttribution();

    registry.RemoveByAttribution("b");

    REQUIRE(registry.attributions().size() == 3);
    CHECK(registry.attributions()[0].tool_name == "core_tool");
    CHECK(registry.attributions()[1].tool_name == "a_tool");
    CHECK(registry.attributions()[1].plugin_name == "a");
    CHECK(registry.attributions()[2].tool_name == "c_tool");
    CHECK(registry.PluginOf("a_tool") == "a");
    CHECK(registry.PluginOf("c_tool") == "c");
    CHECK(registry.Find("b_tool") == nullptr);
}

TEST_CASE("RemoveByAttribution releases the plugin's reserved namespaces",
          "[tool_registry][regression]") {
    // The rollback kept them: the prefix stayed owned by an unloaded plugin,
    // and the next plugin to reserve it was refused.
    tools::ToolRegistry registry;
    registry.SetAttribution("failed");
    REQUIRE(registry.ReserveNamespace("hub__"));
    registry.ClearAttribution();
    registry.RemoveByAttribution("failed");
    CHECK_FALSE(registry.IsReserved("hub__x"));
    CHECK_FALSE(registry.ReservedOwnerOf("hub__x").has_value());
    registry.SetAttribution("next");
    CHECK(registry.ReserveNamespace("hub__"));
    registry.ClearAttribution();
    CHECK(registry.ReservedOwnerOf("hub__x") == std::optional<std::string>("next"));
}

TEST_CASE("ApplyAliases serves every tool of an alias chain", "[tool_registry]") {
    // p.a moves to b while q.b moves to c: placed one at a time, p.a found b
    // still occupied and was parked for good, although no final surface
    // collides and so nothing reported it.
    tools::ToolRegistry registry;
    registry.SetAttribution("p");
    registry.Register(std::make_unique<FakeTool>("a", "from p"));
    registry.SetAttribution("q");
    registry.Register(std::make_unique<FakeTool>("b", "from q"));
    registry.ClearAttribution();
    registry.ApplyAliases({{"p.a", "b"}, {"q.b", "c"}});

    tools::ToolContext ctx(common::DefaultLogger());
    const auto b = registry.Find("b");
    const auto c = registry.Find("c");
    REQUIRE(b != nullptr);
    REQUIRE(c != nullptr);
    CHECK(b->execute(nlohmann::json::object(), ctx).content_text == "from p");
    CHECK(c->execute(nlohmann::json::object(), ctx).content_text == "from q");
    CHECK(registry.Find("a") == nullptr);
}

TEST_CASE("ApplyAliases serves the duplicate left on a name the others moved off",
          "[tool_registry]") {
    // a registered `shared` first, so b's copy was parked. With a's copy
    // aliased away, name resolution keys b's bare and reports no collision:
    // b's tool has to answer to `shared`.
    tools::ToolRegistry registry;
    registry.SetAttribution("a");
    registry.Register(std::make_unique<FakeTool>("shared", "from a"));
    registry.SetAttribution("b");
    registry.Register(std::make_unique<FakeTool>("shared", "from b"));
    registry.ClearAttribution();
    registry.ApplyAliases({{"a.shared", "a_shared"}});

    tools::ToolContext ctx(common::DefaultLogger());
    const auto shared = registry.Find("shared");
    const auto moved = registry.Find("a_shared");
    REQUIRE(shared != nullptr);
    REQUIRE(moved != nullptr);
    CHECK(shared->execute(nlohmann::json::object(), ctx).content_text == "from b");
    CHECK(moved->execute(nlohmann::json::object(), ctx).content_text == "from a");
}

TEST_CASE("PluginOf gives a bare key to the claimant that holds it", "[tool_registry][plugins]") {
    // a's copy of the contested name moved away and answers to "a.shared";
    // the bare "shared" is b's, though a registered the name first.
    tools::ToolRegistry registry;
    registry.SetAttribution("a");
    registry.Register(std::make_unique<FakeTool>("shared"));
    registry.SetAttribution("b");
    registry.Register(std::make_unique<FakeTool>("shared"));
    registry.ClearAttribution();
    registry.ApplyAliases({{"a.shared", "a_shared"}});
    registry.SetPermissionKeys({{"a_shared", "a.shared"}, {"shared", "shared"}});

    CHECK(registry.PluginOf("shared") == "b");
    CHECK(registry.PluginOf("a.shared") == "a");
}
