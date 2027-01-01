// @PLUGIN_NAME@ -- the scaffold's tests: the plugin's real registration hooks,
// called the way the server calls them at load.
//
// CMakeLists.txt builds this as @PLUGIN_NAME@-tests (minimal_add_user_plugin_test),
// linked with the plugin's own objects and Catch2's main. `make test` builds
// and runs it with the harness's tests; `ctest --preset default -L user-plugin`
// runs only user-plugin tests.
//
// The test SDK has fakes for what a plugin talks to, framework-free (see
// docs/PLUGINS.md, "Testing a plugin"):
//   minimal/testing/server/fake_provider.hpp     FakeLlmProvider, ScriptedProvider
//   minimal/testing/server/permission_fakes.hpp  permission checkers and policies
//   minimal/testing/server/fake_tool.hpp         FakeTool
//   minimal/testing/temp_dir.hpp                 TempDir
//   minimal/testing/env_guard.hpp                ScopedEnv

#include <algorithm>
#include <memory>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_context.hpp"
#include "minimal/tools/permission_spec.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "permission.hpp"

TEST_CASE("@PLUGIN_NAME@ registers a hello tool that greets", "[@PLUGIN_NAME@]") {
    minimal::tools::ToolRegistry registry;
    minimal_plugin_register_tools(registry, minimal::plugins::PluginRegistrationContext{});

    const std::shared_ptr<minimal::tools::Tool> tool = registry.Find("@PLUGIN_NAME@_hello");
    REQUIRE(tool != nullptr);

    minimal::tools::ToolContext context(minimal::common::DefaultLogger());
    const minimal::tools::ToolResult result = tool->execute({{"name", "you"}}, context);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "hello, you");
}

TEST_CASE("@PLUGIN_NAME@'s hello tool runs without asking", "[@PLUGIN_NAME@]") {
    const minimal::tools::PermissionSpec spec = MakePermissionSpec();
    const auto hello = std::find_if(spec.tools.begin(), spec.tools.end(),
                                    [](const minimal::tools::ToolPermissionSpec& rule) {
                                        return rule.tool == "@PLUGIN_NAME@_hello";
                                    });
    REQUIRE(hello != spec.tools.end());
    CHECK(hello->mode == minimal::tools::PermissionMode::AlwaysAllow);
}
