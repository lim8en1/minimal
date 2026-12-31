// ReloadRegistry: the common seam reloadable caches register a refresh in,
// which core runs at every session start and on /reload.

#include <catch2/catch_test_macros.hpp>

#include <stdexcept>
#include <string>
#include <vector>

#include "minimal/agent/reload_registry.hpp"
#include "minimal/common/logger.hpp"

using namespace minimal;

TEST_CASE("ReloadRegistry runs every refresh in order with the scope, and contains a throw",
          "[reload_registry][hot_reload]") {
    agent::ReloadRegistry registry(common::DefaultLogger());
    std::vector<std::string> ran;
    registry.SetAttribution("first-plugin");
    registry.Register("first", [&ran](const agent::ReloadScope& scope) {
        ran.push_back("first " + scope.project_root.string());
        return agent::ReloadReport{{"a re-read"}, {}};
    });
    registry.ClearAttribution();
    registry.Register("broken", [](const agent::ReloadScope&) -> agent::ReloadReport {
        throw std::runtime_error("disk on fire");
    });
    registry.Register("last", [&ran](const agent::ReloadScope&) {
        ran.push_back("last");
        return agent::ReloadReport{{}, {"x not loaded"}};
    });

    const auto outcomes = registry.ReloadAll(agent::ReloadScope{"/proj"});
    CHECK(ran == std::vector<std::string>{"first /proj", "last"});
    REQUIRE(outcomes.size() == 3);
    CHECK(outcomes[0].name == "first");
    CHECK(outcomes[0].report.changed == std::vector<std::string>{"a re-read"});
    // The throw is the cache's problem, and the others still ran.
    CHECK(outcomes[1].name == "broken");
    CHECK(outcomes[1].report.changed.empty());
    CHECK(outcomes[1].report.problems ==
          std::vector<std::string>{"could not be reloaded: disk on fire"});
    CHECK(outcomes[2].report.problems == std::vector<std::string>{"x not loaded"});

    CHECK(registry.OwnedBy("first-plugin") == std::vector<std::string>{"first"});
    CHECK(registry.OwnedBy("core") == std::vector<std::string>{"broken", "last"});
    registry.RemoveByAttribution("first-plugin");
    CHECK(registry.ReloadAll({}).size() == 2);
}
