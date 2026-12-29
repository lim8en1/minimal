// `minimal plugin set/unset` through a running server: when a failed call may
// fall back to editing the file here.

#include <catch2/catch_test_macros.hpp>

#include "minimal/client/plugin_command.hpp"

using minimal::client::PluginEditFallsBack;

TEST_CASE("a plugin edit falls back to the file only when the server refused it unrun",
          "[plugin_command]") {
    // No endpoint there (another build), or a request it would not take.
    CHECK(PluginEditFallsBack(grpc::StatusCode::UNIMPLEMENTED));
    CHECK(PluginEditFallsBack(grpc::StatusCode::NOT_FOUND));
    CHECK(PluginEditFallsBack(grpc::StatusCode::INVALID_ARGUMENT));
    // Cut off or failed partway: the server's handler may have written, or
    // still be writing, the same file -- a second writer here raced it.
    CHECK_FALSE(PluginEditFallsBack(grpc::StatusCode::DEADLINE_EXCEEDED));
    CHECK_FALSE(PluginEditFallsBack(grpc::StatusCode::UNAVAILABLE));
    CHECK_FALSE(PluginEditFallsBack(grpc::StatusCode::INTERNAL));
    CHECK_FALSE(PluginEditFallsBack(grpc::StatusCode::CANCELLED));
}
