// @PLUGIN_NAME@ -- the scaffold's tests: the plugin's real registration hook,
// called the way the client calls it at load.
//
// CMakeLists.txt builds this as @PLUGIN_NAME@-tests (minimal_add_user_plugin_test),
// linked with the plugin's own objects and Catch2's main. `make test` builds
// and runs it with the harness's tests; `ctest --preset default -L user-plugin`
// runs only user-plugin tests.
//
// The test SDK has helpers for a client plugin, framework-free (see
// docs/PLUGINS.md, "Testing a plugin"):
//   minimal/testing/client/ftxui_harness.hpp     RenderFrame, SendEvent: drive a view headless
//   minimal/testing/temp_dir.hpp                 TempDir
//   minimal/testing/env_guard.hpp                ScopedEnv

#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "minimal/client/sdk/client_plugin_abi.h"

namespace plugins = minimal::client::plugins;

TEST_CASE("@PLUGIN_NAME@ registers a clock segment on the right of the bar", "[@PLUGIN_NAME@]") {
    plugins::StatusSegmentRegistry registry;
    minimal_client_plugin_register_status_segments(registry,
                                                   plugins::ClientPluginRegistrationContext{});

    const plugins::StatusSegment* segment = registry.Find("@PLUGIN_NAME@");
    REQUIRE(segment != nullptr);

    const std::optional<plugins::StatusPlacement> placement = segment->placement();
    REQUIRE(placement.has_value());
    CHECK(placement->side == plugins::StatusPlacement::Side::kRight);
    CHECK(placement->order == 100);

    // HH:MM:SS, whatever the time.
    const plugins::StatusValue value = segment->Render(plugins::TabStatus{});
    REQUIRE(value.text.size() == 8);
    CHECK(value.text[2] == ':');
    CHECK(value.text[5] == ':');
}
