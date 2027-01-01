// common's NameTable: one namespace's collision/alias rule, kind-agnostic. The
// server's permission-key rule built on top of it is tested with
// ResolveRegistrationNames (name_resolution_test.cpp).

#include <catch2/catch_test_macros.hpp>

#include <array>

#include "minimal/plugins/name_table.hpp"

using namespace minimal::plugins;
using Policy = NameTable::Policy;

TEST_CASE("two plugins registering the same name collide, naming both", "[name_table]") {
    NameTable table(Policy::kName);
    table.Register("tools-bash", "bash");
    table.Register("bash_over_ssh", "bash");

    const auto result = table.Resolve();
    REQUIRE(result.collisions.size() == 1);
    CHECK(result.collisions[0].surface == "bash");
    CHECK(result.collisions[0].claimants == std::vector<std::string>{"tools-bash", "bash_over_ssh"});
}

TEST_CASE("aliasing one side resolves the collision", "[name_table]") {
    NameTable table(Policy::kName);
    table.Register("tools-bash", "bash");
    table.Register("bash_over_ssh", "bash");
    table.SetAlias("bash_over_ssh.bash", "ssh_bash");

    const auto result = table.Resolve();
    CHECK(result.collisions.empty());
    REQUIRE(result.entries.size() == 2);
    CHECK(result.entries[0].surface_name == "bash");
    CHECK_FALSE(result.entries[0].aliased);
    CHECK(result.entries[1].stable_identity == "bash_over_ssh.bash");
    CHECK(result.entries[1].surface_name == "ssh_bash");
    CHECK(result.entries[1].aliased);
}

TEST_CASE("an alias naming nothing registered is dangling", "[name_table]") {
    NameTable table(Policy::kName);
    table.Register("commands-core", "compact");
    table.SetAlias("commands-core.typo", "c");
    CHECK(table.Resolve().dangling_aliases == std::vector<std::string>{"commands-core.typo"});

    NameTable empty(Policy::kName);
    empty.SetAlias("ghost-plugin.ghost_tool", "x");
    CHECK(empty.Resolve().dangling_aliases == std::vector<std::string>{"ghost-plugin.ghost_tool"});
}

TEST_CASE("a slot table is never aliased", "[name_table]") {
    NameTable table(Policy::kSlot);
    table.Register("a", "diff");
    table.Register("b", "diff");
    table.SetAlias("b.diff", "diff2");  // ignored

    const auto result = table.Resolve();
    REQUIRE(result.collisions.size() == 1);
    CHECK(result.collisions[0].surface == "diff");
    CHECK(result.dangling_aliases.empty());
}

TEST_CASE("separate tables are separate namespaces", "[name_table]") {
    NameTable tools(Policy::kName);
    NameTable services(Policy::kSlot);
    tools.Register("tools-bash", "bash");
    services.Register("tools-bash", "bash");
    CHECK(tools.Resolve().collisions.empty());
    CHECK(services.Resolve().collisions.empty());
}

TEST_CASE("a lone dotted plugin name stays a warning, not a collision", "[name_table][dotted]") {
    NameTable table(Policy::kName);
    table.Register("a.b", "widget");
    const auto result = table.Resolve();
    CHECK(result.collisions.empty());
    CHECK(result.ambiguous_identities.empty());
}

TEST_CASE("two dotted names composing the same identity are a fatal ambiguity",
          "[name_table][dotted][invariant]") {
    // ("a.b", "c") and ("a", "b.c") both compose "a.b.c": no alias or rule can
    // address one claimant without governing both.
    NameTable table(Policy::kName);
    table.Register("a.b", "c");
    table.Register("a", "b.c");
    const auto result = table.Resolve();
    CHECK(result.ambiguous_identities == std::vector<std::string>{"a.b.c"});
    CHECK(result.collisions.empty());  // distinct names: the ambiguity is the only finding
}

TEST_CASE("RouteAliases applies an alias to every name table claiming it", "[name_table]") {
    NameTable tools(Policy::kName);
    NameTable commands(Policy::kName);
    NameTable services(Policy::kSlot);
    tools.Register("p", "x");
    commands.Register("p", "x");
    services.Register("q", "svc");
    const std::array<NameTable*, 3> tables{&tools, &commands, &services};

    const auto routing = RouteAliases(
        {{"p.x", "y"}, {"q.svc", "svc2"}, {"nobody.z", "w"}}, tables);
    CHECK(routing.dangling == std::vector<std::string>{"nobody.z"});
    CHECK(routing.targets_slot == std::vector<std::string>{"q.svc"});
    CHECK(tools.Resolve().entries[0].surface_name == "y");
    CHECK(commands.Resolve().entries[0].surface_name == "y");
    CHECK(services.Resolve().entries[0].surface_name == "svc");
}

TEST_CASE("RouteAliases never applies an alias to a core registration", "[name_table]") {
    // Core's reservation (".spawn_subagent") renamed would hide the fatal
    // collision a plugin tool of that name must meet.
    NameTable tools(Policy::kName);
    tools.Register("", "spawn_subagent");
    tools.Register("p", "spawn_subagent");
    const std::array<NameTable*, 1> tables{&tools};
    const auto routing = RouteAliases({{".spawn_subagent", "spawn"}}, tables);
    CHECK(routing.targets_core == std::vector<std::string>{".spawn_subagent"});
    CHECK(routing.dangling.empty());
    CHECK_FALSE(tools.Resolve().collisions.empty());
}

TEST_CASE("RouteAliases reports an empty alias key as dangling, not core's", "[name_table]") {
    NameTable tools(Policy::kName);
    tools.Register("", "spawn_subagent");
    const std::array<NameTable*, 1> tables{&tools};
    const auto routing = RouteAliases({{"", "x"}}, tables);
    CHECK(routing.dangling == std::vector<std::string>{""});
    CHECK(routing.targets_core.empty());
}

TEST_CASE("RouteAliases reports a core-qualified key core never registered as dangling",
          "[name_table][regression]") {
    // Every dot-prefixed key read as core's, so a typo was reported as
    // "a core registration, which cannot be aliased".
    NameTable tools(Policy::kName);
    tools.Register("", "spawn_subagent");
    const std::array<NameTable*, 1> tables{&tools};
    const auto routing = RouteAliases({{".spawn_subagnet", "x"}}, tables);
    CHECK(routing.dangling == std::vector<std::string>{".spawn_subagnet"});
    CHECK(routing.targets_core.empty());
}

TEST_CASE("RouteAliases refuses a key two plugins compose across tables",
          "[name_table][dotted][regression]") {
    // Tool ("a.b","c") and command ("a","b.c") both compose "a.b.c", but each
    // table sees one registration, so neither Resolve() called it ambiguous
    // -- and the one alias renamed both unrelated names.
    NameTable tools(Policy::kName);
    NameTable commands(Policy::kName);
    tools.Register("a.b", "c");
    commands.Register("a", "b.c");
    const std::array<NameTable*, 2> tables{&tools, &commands};

    const auto routing = RouteAliases({{"a.b.c", "renamed"}}, tables);
    CHECK(routing.ambiguous == std::vector<std::string>{"a.b.c"});
    CHECK(routing.dangling.empty());
    CHECK_FALSE(tools.Resolve().entries[0].aliased);
    CHECK_FALSE(commands.Resolve().entries[0].aliased);
    // One plugin's tool and command under one name is not ambiguous.
    NameTable more_tools(Policy::kName);
    NameTable more_commands(Policy::kName);
    more_tools.Register("p", "x");
    more_commands.Register("p", "x");
    const std::array<NameTable*, 2> same{&more_tools, &more_commands};
    CHECK(RouteAliases({{"p.x", "y"}}, same).ambiguous.empty());
}

TEST_CASE("one plugin registering a name twice is a collision, not an ambiguous identity",
          "[name_table][regression]") {
    // Registrations were counted, not distinct names: the duplicate read as
    // a dotted plugin name composing "p.x" twice.
    NameTable table(Policy::kName);
    table.Register("p", "x");
    table.Register("p", "x");
    const auto result = table.Resolve();
    CHECK(result.ambiguous_identities.empty());
    REQUIRE(result.collisions.size() == 1);
    CHECK(result.collisions[0].claimants == std::vector<std::string>{"p"});
}

TEST_CASE("RouteAliases reads core from the empty plugin name, not a leading dot",
          "[name_table][regression]") {
    // A plugin named ".foo" composes ".foo.bar": it was reported as core's
    // and left unaliased, while the hosts renamed it anyway.
    NameTable tools(Policy::kName);
    tools.Register(".foo", "bar");
    const std::array<NameTable*, 1> tables{&tools};
    const auto routing = RouteAliases({{".foo.bar", "baz"}}, tables);
    CHECK(routing.targets_core.empty());
    CHECK(routing.dangling.empty());
    CHECK(tools.Resolve().entries[0].surface_name == "baz");
}

TEST_CASE("RouteAliases refuses a key core and a dotted plugin both compose",
          "[name_table][regression]") {
    // Reported as core's, it was left "unapplied" while the hosts renamed the
    // plugin's entry anyway: both claimants make it ambiguous.
    NameTable tools(Policy::kName);
    tools.Register("", "core.pre_tool_use");
    tools.Register(".core", "pre_tool_use");
    const std::array<NameTable*, 1> tables{&tools};
    const auto routing = RouteAliases({{".core.pre_tool_use", "x"}}, tables);
    CHECK(routing.targets_core.empty());
    CHECK(routing.ambiguous == std::vector<std::string>{".core.pre_tool_use"});
}
