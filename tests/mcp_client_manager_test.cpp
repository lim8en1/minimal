#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <unistd.h>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "minimal/common/logger.hpp"
#include "minimal/mcp/naming.hpp"
#include "minimal/mcp/mcp_client_manager.hpp"
#include "minimal/mcp/mcp_tool_source.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "support/deadline.hpp"
#include "minimal/testing/env_guard.hpp"
#include "support/fake_http_mcp_server.hpp"
#include "support/log_capture.hpp"
#include "minimal/testing/temp_dir.hpp"

using minimal::config::LoadMcpsConfig;
using minimal::mcp::McpClientManager;
using minimal::mcp::McpLimits;
using minimal::tools::ToolRegistry;

namespace {

constexpr const char* kFakeServer = MINIMAL_MCP_FAKE_SERVER;

std::string WriteMcpsConfig(const std::string& json) {
    const std::string path =
        "/tmp/minimal_mcp_manager_test_" + std::to_string(getpid()) + "_" +
        std::to_string(static_cast<long>(std::chrono::steady_clock::now().time_since_epoch().count() %
                                         1000000)) +
        ".json";
    auto file = std::ofstream(path);
    file << json;
    return path;
}

nlohmann::json StdioEntry(const std::string& name, const std::string& mode) {
    return {{"name", name},
            {"transport", "stdio"},
            {"command", kFakeServer},
            {"args", {mode}},
            {"enabled", true}};
}

struct Fixture {
    ToolRegistry registry;
    std::unique_ptr<McpClientManager> manager;

    explicit Fixture(const nlohmann::json& entries,
                     McpLimits timeouts = {std::chrono::seconds(10), std::chrono::seconds(10)}) {
        const std::string path = WriteMcpsConfig(entries.dump());
        manager = std::make_unique<McpClientManager>(LoadMcpsConfig(path), registry, timeouts,
                                                     minimal::common::DefaultLogger());
        std::remove(path.c_str());
    }
};

}  // namespace

TEST_CASE("McpClientManager: one shared connection, discovered tools registered", "[mcp_manager]") {
    Fixture fixture(nlohmann::json::array({StdioEntry("fake", "normal")}));

    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));

    const auto tools = fixture.registry.DefinitionsForGroups({minimal::mcp::McpGroup("fake")});
    REQUIRE(tools.size() == 4);
    CHECK(tools[0].name == "mcp__fake__echo");
    CHECK(tools[0].input_schema.is_object());

    const auto status = fixture.manager->StatusOf("fake");
    CHECK(status.configured);
    CHECK(status.alive);
    CHECK(status.generation == 1);
}

TEST_CASE("McpClientManager: repeated liveness checks do not respawn", "[mcp_manager]") {
    Fixture fixture(nlohmann::json::array({StdioEntry("fake", "normal")}));

    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    const auto first = fixture.manager->StatusOf("fake");
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    const auto second = fixture.manager->StatusOf("fake");
    CHECK(first.generation == second.generation);  // one spawn, cached discovery
}

TEST_CASE("McpClientManager: a restarted server respawns and re-discovers", "[mcp_manager]") {
    Fixture fixture(nlohmann::json::array({StdioEntry("fake", "die_after_ms:2000")}));

    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    const auto before = fixture.manager->StatusOf("fake");
    CHECK(before.alive);

    // Outlive the scripted death, then check liveness again: the manager must
    // respawn (new generation) and the tools must keep working.
    std::this_thread::sleep_for(std::chrono::seconds(3));
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    const auto after = fixture.manager->StatusOf("fake");
    CHECK(after.generation == before.generation + 1);

    const auto tools = fixture.registry.DefinitionsForGroups({minimal::mcp::McpGroup("fake")});
    CHECK(tools.size() == 4);  // re-registered, not duplicated
}

TEST_CASE("McpClientManager: a restart does not stall behind the old connection's teardown",
          "[mcp_manager]") {
    // "stubborn" ignores SIGTERM: tearing its connection down inline would
    // need the full ~5 s SIGTERM-grace-then-SIGKILL reap (mcp_connection.cpp's ReapChildWithGrace).
    // A short request timeout means the in-flight "hang" call times out
    // quickly and marks the connection dead, giving EnsureAlive a
    // deterministic reason to restart without waiting on the hang call itself.
    Fixture fixture(nlohmann::json::array({StdioEntry("fake", "stubborn")}),
                    {std::chrono::seconds(5), std::chrono::milliseconds(500)});
    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));

    auto hang_tool = fixture.registry.Find("mcp__fake__hang");
    REQUIRE(hang_tool != nullptr);
    minimal::tools::ToolContext ctx(minimal::common::DefaultLogger());
    // Occupies the connection's one worker thread for effectively ever (the
    // fake server's hang tool sleeps 10 minutes); this call itself returns in
    // ~500 ms once ITS OWN request times out, leaving the worker still stuck.
    std::thread occupy_worker(
        [hang_tool, ctx]() mutable { (void)hang_tool->execute(nlohmann::json::object(), ctx); });
    occupy_worker.detach();

    // Past kVerifiedTtl (2 s, mcp_client_manager.cpp) plus enough slack for
    // the hang call above to have actually started running on the worker.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));

    const auto started = std::chrono::steady_clock::now();
    REQUIRE(fixture.manager->EnsureAlive("fake", error));  // marked dead -> restart
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(fixture.manager->StatusOf("fake").generation == 2);

    // Bounded by the ping timeout (500 ms) plus a fresh spawn+handshake --
    // nowhere near the old (stubborn, wedged) connection's multi-second
    // teardown, which the graveyard reaper now pays instead of this call.
    CHECK(elapsed < std::chrono::seconds(3));
}

TEST_CASE("McpClientManager: a failed restart is rate-limited by the cooldown", "[mcp_manager]") {
    // "garbage" never completes the handshake: every restart attempt against
    // it fails, at the cost of a full connect-timeout wait. Without a
    // cooldown, a subagent spawn loop against a down server pays that cost
    // once per spawn, at spawn rate.
    Fixture fixture(nlohmann::json::array({StdioEntry("broken", "garbage")}),
                    {std::chrono::seconds(2), std::chrono::seconds(2)});
    std::string error;
    CHECK_FALSE(fixture.manager->EnsureAlive("broken", error));
    CHECK(error.find("cooldown") == std::string::npos);  // the real failure, not yet rate-limited

    // Immediately retrying must not pay another full attempt: the default
    // restart_cooldown_ms (30 s) refuses it fast with a distinct reason.
    const auto started = std::chrono::steady_clock::now();
    CHECK_FALSE(fixture.manager->EnsureAlive("broken", error));
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(error.find("cooldown") != std::string::npos);
    CHECK(elapsed < std::chrono::milliseconds(500));  // nowhere near a real connect attempt
}

TEST_CASE("McpClientManager: a tool call respawns a server that died mid-session",
          "[mcp_manager]") {
    // No EnsureAlive between the death and the calls below -- handle.alive
    // stays stale-true until something actually notices, which is the point:
    // the FIRST call after the death is the one that discovers it (fails,
    // transport-level) and the NEXT one is what used to require a new session
    // or an /agent switch to get, per the (until now false) header comment.
    Fixture fixture(nlohmann::json::array({StdioEntry("fake", "die_after_ms:2000")}));
    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    const auto before = fixture.manager->StatusOf("fake");

    std::this_thread::sleep_for(std::chrono::seconds(3));  // outlive the scripted death

    auto echo_tool = fixture.registry.Find("mcp__fake__echo");
    REQUIRE(echo_tool != nullptr);
    minimal::tools::ToolContext ctx(minimal::common::DefaultLogger());

    const auto first = echo_tool->execute(nlohmann::json{{"text", "hi"}}, ctx);
    CHECK(first.is_error);  // the dead-server call itself still fails

    const auto second = echo_tool->execute(nlohmann::json{{"text", "hi"}}, ctx);
    CHECK_FALSE(second.is_error);  // respawned by the call above, this one works
    CHECK(second.content_text == "hi");
    CHECK(fixture.manager->StatusOf("fake").generation == before.generation + 1);
}

TEST_CASE("McpClientManager: a failed restart on a tool call leaves the reason to the log",
          "[mcp_manager]") {
    // Why the restart failed (here an unset env variable) is the operator's:
    // the model reads that the server is unavailable and what it can do
    // (docs/PLUGINS.md "What a tool tells the model").
    nlohmann::json entry = StdioEntry("fake", "die_after_ms:1500");
    entry["env"] = {{"MCP_FAKE_MARKER", "${MINIMAL_TEST_RESTART_VAR}"}};
    Fixture fixture(nlohmann::json::array({entry}));
    // Set for the first start only: the restart must find it unset.
    std::optional<minimal::testing::ScopedEnv> restart_var(std::in_place,
                                                        "MINIMAL_TEST_RESTART_VAR", "set");
    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    auto echo_tool = fixture.registry.Find("mcp__fake__echo");
    REQUIRE(echo_tool != nullptr);
    restart_var.emplace("MINIMAL_TEST_RESTART_VAR", nullptr);

    std::this_thread::sleep_for(std::chrono::milliseconds(2500));  // outlive the scripted death
    minimal::testing::LogCapture log;
    minimal::tools::ToolContext ctx(minimal::common::DefaultLogger());
    CHECK(echo_tool->execute(nlohmann::json{{"text", "hi"}}, ctx).is_error);  // finds it dead

    const auto refused = echo_tool->execute(nlohmann::json{{"text", "hi"}}, ctx);  // restart fails
    CHECK(refused.is_error);
    CAPTURE(refused.content_text);
    CHECK(refused.content_text.find("'fake' is not available") != std::string::npos);
    CHECK(refused.content_text.find("tell the user") != std::string::npos);
    CHECK(refused.content_text.find("MINIMAL_TEST_RESTART_VAR") == std::string::npos);
    CHECK(refused.content_text.find("env") == std::string::npos);
    CHECK(refused.content_text.find("mcps.json") == std::string::npos);
    CHECK(log.Count("MINIMAL_TEST_RESTART_VAR") >= 1);
}

TEST_CASE("McpClientManager: a server that cannot start is a surfaced error", "[mcp_manager]") {
    // Garbage protocol output: the handshake never completes.
    Fixture fixture(nlohmann::json::array({StdioEntry("broken", "garbage")}),
                    {std::chrono::seconds(2), std::chrono::seconds(5)});

    std::string error = "untouched";
    CHECK_FALSE(fixture.manager->EnsureAlive("broken", error));
    CHECK(error != "untouched");
    CHECK_FALSE(fixture.manager->StatusOf("broken").alive);
    CHECK(fixture.registry.DefinitionsForGroups({minimal::mcp::McpGroup("broken")}).empty());
}

TEST_CASE("McpClientManager: unconfigured and disabled servers are not alive", "[mcp_manager]") {
    nlohmann::json disabled = StdioEntry("off", "normal");
    disabled["enabled"] = false;
    Fixture fixture(nlohmann::json::array({disabled, StdioEntry("on", "normal")}));

    std::string error;
    CHECK_FALSE(fixture.manager->EnsureAlive("missing", error));
    CHECK(error.find("not configured") != std::string::npos);
    CHECK_FALSE(fixture.manager->EnsureAlive("off", error));
    CHECK(error.find("disabled") != std::string::npos);
    CHECK(fixture.manager->StatusOf("missing").configured == false);
    CHECK(fixture.manager->IsConfigured("on"));
    // A disabled-but-present entry is still "configured" -- SetEnabled can
    // flip it live, without a restart -- distinct from an absent name.
    CHECK(fixture.manager->IsConfigured("off"));
    CHECK_FALSE(fixture.manager->StatusOf("off").enabled);
}

TEST_CASE("McpClientManager: SetEnabled toggles a server live, no restart", "[mcp_manager]") {
    nlohmann::json disabled = StdioEntry("off", "normal");
    disabled["enabled"] = false;
    Fixture fixture(nlohmann::json::array({disabled}));

    std::string error;
    CHECK(fixture.manager->SetEnabled("off", true, error));
    CHECK(fixture.manager->StatusOf("off").enabled);
    CHECK(fixture.manager->EnsureAlive("off", error));
    CHECK(fixture.manager->StatusOf("off").alive);
    CHECK_FALSE(fixture.registry.DefinitionsForGroups({minimal::mcp::McpGroup("off")}).empty());

    CHECK(fixture.manager->SetEnabled("off", false, error));
    CHECK_FALSE(fixture.manager->StatusOf("off").enabled);
    CHECK_FALSE(fixture.manager->StatusOf("off").alive);
    CHECK(fixture.registry.DefinitionsForGroups({minimal::mcp::McpGroup("off")}).empty());

    // Disabled again: the next EnsureAlive refuses to reconnect it.
    CHECK_FALSE(fixture.manager->EnsureAlive("off", error));
    CHECK(error.find("disabled") != std::string::npos);
}

TEST_CASE("McpClientManager: a failed enable restores the prior state and can be retried at once",
          "[mcp_manager]") {
    nlohmann::json off = StdioEntry("off", "garbage");
    off["enabled"] = false;
    Fixture fixture(nlohmann::json::array({off, StdioEntry("on", "garbage")}),
                    {std::chrono::seconds(1), std::chrono::seconds(1)});
    std::string error;

    // Disabled before: back to disabled, so enabling again is the retry.
    CHECK_FALSE(fixture.manager->SetEnabled("off", true, error));
    CHECK(error.find("left disabled") != std::string::npos);
    CHECK_FALSE(fixture.manager->StatusOf("off").enabled);

    // The retry is a real attempt, not refused by the restart cooldown the
    // failure above just started (default 30 s).
    error.clear();
    CHECK_FALSE(fixture.manager->SetEnabled("off", true, error));
    CHECK(error.find("cooldown") == std::string::npos);
    CHECK(error.find("left disabled") != std::string::npos);

    // Enabled before: stays enabled (respawn-on-use still applies).
    error.clear();
    CHECK_FALSE(fixture.manager->SetEnabled("on", true, error));
    CHECK(error.find("left disabled") == std::string::npos);
    CHECK(fixture.manager->StatusOf("on").enabled);
}

TEST_CASE("McpClientManager: SetEnabled on an unknown server fails", "[mcp_manager]") {
    Fixture fixture(nlohmann::json::array({StdioEntry("on", "normal")}));
    std::string error;
    CHECK_FALSE(fixture.manager->SetEnabled("nonexistent", true, error));
    CHECK(error.find("not configured") != std::string::npos);
}

TEST_CASE("McpClientManager: disabling a server does not disturb an in-flight call against it",
          "[mcp_manager]") {
    // Proves the "no new synchronization needed" claim: HandleInvoker::CallTool
    // takes its own shared_ptr copy of the connection before calling it, so a
    // concurrent SetEnabled(false) swapping handle->connection to null (via
    // the same graveyard path a restart uses) must not affect a call already
    // running against the old, still-referenced connection.
    Fixture fixture(nlohmann::json::array({StdioEntry("fake", "normal")}));
    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));

    auto slow_tool = fixture.registry.Find("mcp__fake__slow");
    REQUIRE(slow_tool != nullptr);
    minimal::tools::ToolContext ctx(minimal::common::DefaultLogger());
    auto call = minimal::testing::RunInBackground([slow_tool, ctx]() mutable {
        return slow_tool->execute(nlohmann::json{{"ms", 1500}}, ctx);
    });

    // Let the call actually start running on the connection's worker before
    // disabling out from under it.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(fixture.manager->SetEnabled("fake", false, error));
    CHECK_FALSE(fixture.manager->StatusOf("fake").alive);

    REQUIRE(call.WaitFor(std::chrono::seconds(5)));
    const auto result = call.Get();
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "done");

    // The server stays disabled afterward -- the in-flight call finishing
    // does not resurrect it.
    CHECK_FALSE(fixture.manager->EnsureAlive("fake", error));
    CHECK(error.find("disabled") != std::string::npos);
}

TEST_CASE("McpClientManager: ${ENV_VAR} interpolation reaches the child and unset vars fail", "[mcp_manager]") {
    // The fake server's getenv tool echoes the child's env, proving the
    // interpolated value crossed the spawn boundary.
    nlohmann::json entry = StdioEntry("fake", "normal");
    entry["env"] = {{"MCP_FAKE_MARKER", "${MINIMAL_TEST_MARKER_VAR}"}};
    Fixture fixture(nlohmann::json::array({entry}));

    std::string error;
    const minimal::testing::ScopedEnv marker_var("MINIMAL_TEST_MARKER_VAR", "interpolated-value-123");
    REQUIRE(fixture.manager->EnsureAlive("fake", error));

    // Prove the interpolated value reached the child: call the fake server's
    // getenv tool through the registered McpTool and read back the env value.
    auto marker_tool = fixture.registry.Find("mcp__fake__getenv");
    REQUIRE(marker_tool != nullptr);
    minimal::tools::ToolContext ctx{minimal::common::DefaultLogger()};
    const auto result = marker_tool->execute(nlohmann::json{{"name", "MCP_FAKE_MARKER"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "interpolated-value-123");

    SECTION("unset variable is a connect failure naming the entry, not a silent empty") {
        std::string error2;
        const minimal::testing::ScopedEnv unset_var("MINIMAL_TEST_MARKER_VAR", nullptr);
        // Respawn by liveness: the manager re-resolves interpolation on reconnect.
        // (The running connection stays alive, so force the error path through a
        // fresh manager instead.)
        ToolRegistry fresh_registry;
        const std::string path = WriteMcpsConfig(nlohmann::json::array({entry}).dump());
        McpClientManager fresh(LoadMcpsConfig(path), fresh_registry,
                               {std::chrono::seconds(5), std::chrono::seconds(5)},
                               minimal::common::DefaultLogger());
        std::string connect_error = "untouched";
        CHECK_FALSE(fresh.EnsureAlive("fake", connect_error));
        CHECK(connect_error.find("MCP server 'fake': env 'MCP_FAKE_MARKER' references an unset "
                                 "variable 'MINIMAL_TEST_MARKER_VAR'") != std::string::npos);
        std::remove(path.c_str());
    }

    SECTION("a set-but-empty variable is treated the same as unset, not resolved to \"\"") {
        // Phase 3: env-lookup semantics unified onto "empty = unset" everywhere
        // (providers.json's "env:" keys and $HOME/$XDG_* already worked this
        // way). A set-but-empty MCP env var used to resolve silently; it must
        // now fail the same way an unset one does.
        const minimal::testing::ScopedEnv empty_var("MINIMAL_TEST_MARKER_VAR", "");
        ToolRegistry fresh_registry;
        const std::string path = WriteMcpsConfig(nlohmann::json::array({entry}).dump());
        McpClientManager fresh(LoadMcpsConfig(path), fresh_registry,
                               {std::chrono::seconds(5), std::chrono::seconds(5)},
                               minimal::common::DefaultLogger());
        std::string connect_error = "untouched";
        CHECK_FALSE(fresh.EnsureAlive("fake", connect_error));
        CHECK(connect_error.find("MCP server 'fake': env 'MCP_FAKE_MARKER' references an unset "
                                 "variable 'MINIMAL_TEST_MARKER_VAR'") != std::string::npos);
        std::remove(path.c_str());
    }
}

TEST_CASE("McpClientManager: server names that cannot be namespaced are refused", "[mcp_manager]") {
    // Refused from the name alone: nothing reaches the server, so nothing
    // can be registered either.
    FakeHttpMcpServer server;
    nlohmann::json entry = {
        {"name", "bad__name"}, {"transport", "http"}, {"url", server.url()}, {"enabled", true}};
    Fixture fixture(nlohmann::json::array({entry}));

    std::string error = "untouched";
    CHECK_FALSE(fixture.manager->EnsureAlive("bad__name", error));
    CHECK(error.find("cannot be namespaced") != std::string::npos);
    CHECK(server.requests() == 0);
}

TEST_CASE("McpClientManager: tool names providers would reject are skipped, the rest kept",
          "[mcp_manager]") {
    // mcp__<server>__<tool> goes to the provider verbatim; one name outside
    // [A-Za-z0-9_-]{1,64} would fail every request, so it is refused alone --
    // not rewritten, where "a.b" -> "a_b" could land on the sibling "a_b".
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{
        .tool_names = {"a_b", "a.b", "get/file", std::string(60, 'x'), "fine-name"}});
    nlohmann::json entry = {
        {"name", "srv"}, {"transport", "http"}, {"url", server.url()}, {"enabled", true}};
    Fixture fixture(nlohmann::json::array({entry}));

    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("srv", error));
    std::vector<std::string> names;
    for (const auto& def : fixture.registry.DefinitionsForGroups({minimal::mcp::McpGroup("srv")})) {
        names.push_back(def.name);
    }
    CHECK(names == std::vector<std::string>{"mcp__srv__a_b", "mcp__srv__fine-name"});
}

TEST_CASE("McpClientManager: a server whose every tool is refused still connects",
          "[mcp_manager]") {
    // The refusal is per tool: the server itself is healthy, so it is alive
    // with nothing registered, not a failed connect that restarts.
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.tool_names = {"a.b", "get/file"}});
    nlohmann::json entry = {
        {"name", "srv"}, {"transport", "http"}, {"url", server.url()}, {"enabled", true}};
    Fixture fixture(nlohmann::json::array({entry}));

    std::string error;
    CHECK(fixture.manager->EnsureAlive("srv", error));
    CHECK(fixture.manager->StatusOf("srv").alive);
    CHECK(fixture.registry.DefinitionsForGroups({minimal::mcp::McpGroup("srv")}).empty());
}

TEST_CASE("McpClientManager: a server name providers would reject is refused", "[mcp_manager]") {
    FakeHttpMcpServer server;
    nlohmann::json entry = {
        {"name", "my.server"}, {"transport", "http"}, {"url", server.url()}, {"enabled", true}};
    Fixture fixture(nlohmann::json::array({entry}));

    std::string error = "untouched";
    CHECK_FALSE(fixture.manager->EnsureAlive("my.server", error));
    CHECK(error.find("cannot prefix tool names") != std::string::npos);
    CHECK(server.requests() == 0);
}

TEST_CASE("McpClientManager: a fresh verdict skips the wire ping", "[mcp_manager]") {
    // The request count is the witness: connect+discover cost 3 requests
    // (initialize, initialized, tools/list); a follow-up EnsureAlive inside
    // the verified-TTL window must NOT add a ping request.
    FakeHttpMcpServer server;
    nlohmann::json entry = {{"name", "counted"},
                            {"transport", "http"},
                            {"url", server.url()},
                            {"enabled", true}};
    Fixture fixture(nlohmann::json::array({entry}));

    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("counted", error));
    REQUIRE(server.requests() == 3);
    // Back-to-back: the second check rides the fresh verdict -- no ping
    // request reaches the server.
    REQUIRE(fixture.manager->EnsureAlive("counted", error));
    CHECK(server.requests() == 3);
    // After the TTL the check goes back to the wire: one more request (the
    // ping) and still no respawn.
    std::this_thread::sleep_for(std::chrono::seconds(3));
    REQUIRE(fixture.manager->EnsureAlive("counted", error));
    CHECK(server.requests() == 4);
    CHECK(fixture.manager->StatusOf("counted").generation == 1);
}

TEST_CASE("McpClientManager: one slow server does not block another's check", "[mcp_manager]") {
    // The gated http server parks its initialize until released; while it
    // holds, EnsureAlive for a DIFFERENT server must complete -- the
    // manager-wide lock covers only the map lookup, never network I/O.
    FakeHttpMcpServer gated(FakeHttpMcpServer::Options{.gate_initialize = true});
    nlohmann::json gated_entry = {{"name", "gated"},
                                  {"transport", "http"},
                                  {"url", gated.url()},
                                  {"enabled", true}};
    Fixture fixture(nlohmann::json::array({gated_entry, StdioEntry("fast", "normal")}),
                    {std::chrono::seconds(5), std::chrono::seconds(5)});

    const auto gated_run = minimal::testing::RunInBackground([&] {
        std::string error;
        return fixture.manager->EnsureAlive("gated", error);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // let it park on the gate

    std::string error;
    CHECK(fixture.manager->EnsureAlive("fast", error));  // must not wait behind 'gated'

    gated.ReleaseGate();
    CHECK(gated_run.WaitFor(std::chrono::seconds(5)));
    if (gated_run.Ready()) CHECK(gated_run.Get());
}

TEST_CASE("McpClientManager: a server that connected restarts at once after a later death",
          "[mcp_manager][regression]") {
    // A failed start stamped last_failure and nothing cleared it: after an
    // enable (which skips the cooldown) connected, the server's next death
    // inside the cooldown was refused a restart -- and the failed ping left
    // the dead connection installed and reported alive.
    nlohmann::json entry = StdioEntry("fake", "die_after_ms:1500");
    entry["env"] = {{"MCP_FAKE_MARKER", "${MINIMAL_TEST_COOLDOWN_VAR}"}};
    Fixture fixture(nlohmann::json::array({entry}));
    std::optional<minimal::testing::ScopedEnv> cooldown_var(std::in_place,
                                                         "MINIMAL_TEST_COOLDOWN_VAR", nullptr);
    std::string error;
    REQUIRE_FALSE(fixture.manager->EnsureAlive("fake", error));  // starts the cooldown

    cooldown_var.emplace("MINIMAL_TEST_COOLDOWN_VAR", "set");
    REQUIRE(fixture.manager->SetEnabled("fake", true, error));
    const auto connected = fixture.manager->StatusOf("fake");
    REQUIRE(connected.alive);

    // Past the scripted death and kVerifiedTtl: the check pings, finds it
    // dead, and restarts -- the default 30 s cooldown has not run out.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    error.clear();
    const bool alive = fixture.manager->EnsureAlive("fake", error);
    CAPTURE(error);
    CHECK(alive);
    CHECK(error.find("cooldown") == std::string::npos);
    CHECK(fixture.manager->StatusOf("fake").generation == connected.generation + 1);
}

TEST_CASE("McpClientManager: a call failing on a replaced connection leaves the new one alive",
          "[mcp_manager][regression]") {
    // The failing call marked the HANDLE dead, whichever connection it held
    // by then: a disable/enable while it ran left a healthy new connection
    // reported dead, and the next call tore it down to respawn it.
    Fixture fixture(nlohmann::json::array({StdioEntry("fake", "hang")}),
                    {std::chrono::seconds(10), std::chrono::seconds(3)});
    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    auto hang_tool = fixture.registry.Find("mcp__fake__hang");
    REQUIRE(hang_tool != nullptr);
    minimal::tools::ToolContext ctx(minimal::common::DefaultLogger());
    auto call = minimal::testing::RunInBackground(
        [hang_tool, ctx]() mutable { return hang_tool->execute(nlohmann::json::object(), ctx); });

    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // the call is on the wire
    REQUIRE(fixture.manager->SetEnabled("fake", false, error));
    REQUIRE(fixture.manager->SetEnabled("fake", true, error));
    const auto replaced = fixture.manager->StatusOf("fake");
    REQUIRE(replaced.alive);
    REQUIRE_FALSE(call.Ready());  // the old call fails only after the swap

    REQUIRE(call.WaitFor(std::chrono::seconds(10)));
    CHECK(call.Get().is_error);  // timed out on the old connection
    const auto after = fixture.manager->StatusOf("fake");
    CHECK(after.alive);
    CHECK(after.generation == replaced.generation);
}

TEST_CASE("McpClientManager: a check on a busy connection does not ping behind its calls",
          "[mcp_manager][regression]") {
    // The ping queued on the connection's one worker behind in-flight calls,
    // each up to a full request timeout: a healthy server under load was
    // judged dead and respawned, with every other check of it waiting.
    Fixture fixture(nlohmann::json::array({StdioEntry("fake", "hang")}),
                    {std::chrono::seconds(10), std::chrono::seconds(20)});
    std::string error;
    REQUIRE(fixture.manager->EnsureAlive("fake", error));
    auto hang_tool = fixture.registry.Find("mcp__fake__hang");
    REQUIRE(hang_tool != nullptr);
    auto cancel = std::make_shared<minimal::tools::CancelToken>();
    minimal::tools::ToolContext ctx(minimal::common::DefaultLogger());
    ctx.cancel_token = cancel;
    auto call = minimal::testing::RunInBackground(
        [hang_tool, ctx]() mutable { return hang_tool->execute(nlohmann::json::object(), ctx); });

    // Past kVerifiedTtl: the check must go beyond the recent verdict.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    CHECK(fixture.manager->EnsureAlive("fake", error));
    CHECK_FALSE(call.Ready());  // answered while the call still holds the worker
    const auto status = fixture.manager->StatusOf("fake");
    CHECK(status.alive);
    CHECK(status.generation == 1);

    cancel->Cancel();
    REQUIRE(call.WaitFor(std::chrono::seconds(10)));
}

TEST_CASE("McpToolSource: shutdown waits out an activation still connecting",
          "[mcp_manager][regression]") {
    // Core detaches an activation past the session's budget; one still
    // connecting at plugin shutdown used the manager after it was destroyed.
    minimal::testing::TempDir dir;
    const std::string pid_file = (dir.path() / "fake.pid").string();
    nlohmann::json entry = StdioEntry("slow", "hang_init");
    entry["env"] = {{"MINIMAL_FAKE_PID_FILE", pid_file}};
    Fixture fixture(nlohmann::json::array({entry}),
                    {std::chrono::seconds(2), std::chrono::seconds(10)});
    auto source = std::make_shared<minimal::mcp::McpToolSource>(*fixture.manager,
                                                                minimal::common::DefaultLogger());
    // Close() guarantees the activation's connect has returned, not that its
    // thread has: the failed connect's error is written inside Activate, and
    // Activate's in-flight release (under the source's mutex, which Close
    // waits on) orders that write before Close returns. A flag the thread
    // sets after Activate returns has no such ordering and can still read
    // false when Close did wait.
    std::string activation_error;
    std::thread activation(
        [source, &activation_error] { (void)source->Activate("slow", activation_error); });
    // The server started: the activation is connecting.
    for (int i = 0; i < 1000 && !std::filesystem::exists(pid_file); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // Asserted after the join: a failed REQUIRE with the thread joinable
    // would be std::terminate.
    const bool connecting = std::filesystem::exists(pid_file);
    source->Close();
    const std::string error_at_close = activation_error;
    activation.join();
    REQUIRE(connecting);
    CHECK_FALSE(error_at_close.empty());  // the connect had failed by the time Close returned
    // And nothing activates once closed.
    std::string error;
    CHECK_FALSE(source->Activate("slow", error));
    CHECK(error.find("shutting down") != std::string::npos);
}

TEST_CASE("McpToolSource: a preset's options name its servers", "[mcp_manager][preset_plugins]") {
    // No servers named, none on: an mcp entry alone does not hand the preset
    // every configured server.
    Fixture fixture(nlohmann::json::array());
    const minimal::mcp::McpToolSource source(*fixture.manager, minimal::common::DefaultLogger());
    CHECK(source.MembersFor(nullptr).empty());
    CHECK(source.MembersFor(nlohmann::json::object()).empty());
    // Listed order, each once.
    CHECK(source.MembersFor({{"servers", {"gh", "fs", "gh"}}}) ==
          std::vector<std::string>{"gh", "fs"});
    CHECK_THROWS_WITH(source.MembersFor(nlohmann::json::array()), "must be a map");
    CHECK_THROWS_WITH(source.MembersFor({{"server", nlohmann::json::array({"gh"})}}),
                      "unknown key 'server' (want servers)");
    CHECK_THROWS_WITH(source.MembersFor({{"servers", "gh"}}),
                      "servers must be a list of server names");
    CHECK_THROWS_WITH(source.MembersFor({{"servers", nlohmann::json::array({""})}}),
                      "servers must contain server names");
}
