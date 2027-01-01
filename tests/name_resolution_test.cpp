// The server's permission-key rule (ResolveRegistrationNames), built on
// common's NameTable: permission rules / preset `tools:` reference the
// non-alias key, bare unless another registration contests the name.

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>

#include "fakes.hpp"
#include "minimal/plugins/name_resolution.hpp"

using namespace minimal;
using minimal::testing::FakeTool;

namespace {

void RegisterTool(tools::ToolRegistry& registry, const std::string& plugin, const std::string& name) {
    registry.SetAttribution(plugin);
    registry.Register(std::make_unique<FakeTool>(name));
    registry.ClearAttribution();
}

}  // namespace

TEST_CASE("the permission key stays bare when the original name is unambiguous",
          "[name_resolution]") {
    tools::ToolRegistry registry;
    RegisterTool(registry, "tools-bash", "bash");
    const auto names = plugins::ResolveRegistrationNames(registry, {});
    CHECK(names.permission_keys.at("bash") == "bash");
}

TEST_CASE("aliasing away one half of a collision lets the other keep its bare key",
          "[name_resolution][invariant]") {
    // Aliasing is the documented remedy for a same-name collision; it must not
    // detach an existing `"bash": ...` rule from the untouched entry. Only the
    // entry that moved away (still a distinct tool that once shared the name)
    // needs the qualified key.
    tools::ToolRegistry registry;
    RegisterTool(registry, "tools-bash", "bash");
    RegisterTool(registry, "bash_over_ssh", "bash");
    const auto names =
        plugins::ResolveRegistrationNames(registry, {{"bash_over_ssh.bash", "ssh_bash"}});
    CHECK(names.collisions.empty());
    CHECK(names.permission_keys.at("bash") == "bash");
    CHECK(names.permission_keys.at("ssh_bash") == "bash_over_ssh.bash");
}

TEST_CASE("a self-alias is no move: the entry that kept its name keeps the bare key",
          "[name_resolution]") {
    // tools-bash.bash -> "bash" leaves the tool where it was; its key was
    // qualified while its surface stayed bare.
    tools::ToolRegistry registry;
    RegisterTool(registry, "tools-bash", "bash");
    RegisterTool(registry, "bash_over_ssh", "bash");
    const auto names = plugins::ResolveRegistrationNames(
        registry, {{"tools-bash.bash", "bash"}, {"bash_over_ssh.bash", "ssh_bash"}});
    CHECK(names.collisions.empty());
    CHECK(names.permission_keys.at("bash") == "bash");
    CHECK(names.permission_keys.at("ssh_bash") == "bash_over_ssh.bash");
}

TEST_CASE("aliasing a single, non-colliding tool keeps its bare permission key",
          "[name_resolution]") {
    // An alias for typing convenience must not detach the per-tool rule keyed
    // on the bare original name.
    tools::ToolRegistry registry;
    RegisterTool(registry, "tools-bash", "bash");
    const auto names = plugins::ResolveRegistrationNames(registry, {{"tools-bash.bash", "sh"}});
    CHECK(names.permission_keys.at("sh") == "bash");
}

TEST_CASE("an alias claimed only by a service is reported as a slot alias, not dangling",
          "[name_resolution]") {
    tools::ToolRegistry registry;
    plugins::ServiceRegistry services;
    int service = 0;
    services.SetAttribution("p");
    services.Provide("svc", &service);
    services.ClearAttribution();
    const auto names =
        plugins::ResolveRegistrationNames(registry, {{"p.svc", "x"}}, nullptr, &services);
    CHECK(names.dangling_aliases.empty());
    CHECK(names.slot_aliases == std::vector<std::string>{"p.svc"});
}

TEST_CASE("a tool sharing a compaction strategy's request-tool name is a fatal collision",
          "[name_resolution]") {
    // Strategy tools ride every request outside the registry; a registered
    // tool of the same name used to be advertised twice and answered with the
    // strategy's stray-call reply instead of running.
    tools::ToolRegistry registry;
    RegisterTool(registry, "notes", "record_summary");
    RegisterTool(registry, "tools-bash", "bash");
    const auto names = plugins::ResolveRegistrationNames(
        registry, {}, nullptr, nullptr, nullptr,
        {{"compaction-structured", "record_summary"}});
    REQUIRE(names.collisions.size() == 1);
    CHECK(names.collisions[0].space == plugins::NameSpace::kTool);
    CHECK(names.collisions[0].surface == "record_summary");

    // A plugin that registers the tool and declares the name is named once.
    const auto self = plugins::ResolveRegistrationNames(registry, {}, nullptr, nullptr, nullptr,
                                                        {{"notes", "record_summary"}});
    REQUIRE(self.collisions.size() == 1);
    CHECK(self.collisions[0].claimants == std::vector<std::string>{"notes"});

    // Alone, a declared name collides with nothing.
    tools::ToolRegistry clean;
    RegisterTool(clean, "tools-bash", "bash");
    CHECK(plugins::ResolveRegistrationNames(clean, {}, nullptr, nullptr, nullptr,
                                            {{"compaction-structured", "record_summary"}})
              .collisions.empty());
}

TEST_CASE("a declared request-tool name cannot be aliased away, nor taken by an alias",
          "[name_resolution]") {
    // The strategy's tool reaches the model under its declared name whatever
    // plugins.json says, so an alias keyed on it must not hide the clash.
    tools::ToolRegistry registry;
    RegisterTool(registry, "notes", "record_summary");
    const std::vector<plugins::DeclaredToolName> declared = {
        {"compaction-structured", "record_summary"}};
    const auto hidden = plugins::ResolveRegistrationNames(
        registry, {{"compaction-structured.record_summary", "renamed"}}, nullptr, nullptr,
        nullptr, declared);
    REQUIRE(hidden.collisions.size() == 1);
    CHECK(hidden.collisions[0].surface == "record_summary");
    CHECK(hidden.dangling_aliases ==
          std::vector<std::string>{"compaction-structured.record_summary"});
    // Not a registry tool: no permission key is minted for it.
    CHECK(hidden.permission_keys.count("renamed") == 0);

    // Moving the registered tool away is the remedy...
    CHECK(plugins::ResolveRegistrationNames(registry, {{"notes.record_summary", "note_summary"}},
                                            nullptr, nullptr, nullptr, declared)
              .collisions.empty());
    // ...and aliasing another tool onto the declared name collides.
    tools::ToolRegistry other;
    RegisterTool(other, "tools-bash", "bash");
    CHECK(plugins::ResolveRegistrationNames(other, {{"tools-bash.bash", "record_summary"}},
                                            nullptr, nullptr, nullptr, declared)
              .collisions.size() == 1);
    // Two plugins declaring one name collide with each other.
    CHECK(plugins::ResolveRegistrationNames(other, {}, nullptr, nullptr, nullptr,
                                            {{"a", "record_summary"}, {"b", "record_summary"}})
              .collisions.size() == 1);
}

TEST_CASE("a declared name two registered tools already share is one collision",
          "[name_resolution][regression]") {
    // The table's collision and the declared-name one were both reported:
    // two fatal findings for one surface.
    tools::ToolRegistry registry;
    RegisterTool(registry, "a", "record_summary");
    RegisterTool(registry, "b", "record_summary");
    const auto names = plugins::ResolveRegistrationNames(
        registry, {}, nullptr, nullptr, nullptr, {{"compaction-structured", "record_summary"}});
    REQUIRE(names.collisions.size() == 1);
    CHECK(names.collisions[0].claimants ==
          std::vector<std::string>{"a", "b", "compaction-structured"});
}
