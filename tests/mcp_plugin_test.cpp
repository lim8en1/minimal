// The mcp plugin's own pieces, over core headers: config validation, the
// manager limits, the client endpoint, and the channel glue to core.signals.
// (The extern "C" entry points in plugin.cpp stay out, like every bundled
// plugin's.)

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "mcp_channels.hpp"
#include "mcp_plugin_endpoint.hpp"
#include "mcp_settings.hpp"
#include "mcp_validation.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/mcp/channels_config.hpp"
#include "minimal/mcp/mcp_client_manager.hpp"
#include "minimal/mcp/mcps_config.hpp"
#include "minimal/mcp/mcp_tool_source.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/tools/tool_registry.hpp"

using namespace minimal;

namespace {

// Records what the glue hands core.signals.
class RecordingSignals final : public agent::SignalService {
public:
    agent::SignalDelivery DeliverInternal(const std::string&, const std::string&,
                                          const std::string&) override {
        return agent::SignalDelivery::kInvalid;
    }
    bool RegisterExternalChannel(const agent::ExternalChannel& channel,
                                 agent::ExternalChannelSource* source,
                                 std::string&) override {
        registered.push_back(channel.name);
        sources.push_back(source);
        return true;
    }
    void SetChannelInstructions(const std::string& channel,
                                const std::string& text) override {
        instructions[channel] = text;
    }
    agent::SignalDelivery DeliverExternal(const std::string& channel, const std::string& signal,
                                          const std::string& content,
                                          const std::map<std::string, std::string>& meta) override {
        delivered.push_back({channel, signal, content, meta});
        return agent::SignalDelivery::kDelivered;
    }
    bool AddDefaultSubscription(const std::string&, std::string&) override { return true; }

    struct Delivery {
        std::string channel, signal, content;
        std::map<std::string, std::string> meta;
    };
    std::vector<std::string> registered;
    std::vector<agent::ExternalChannelSource*> sources;
    std::map<std::string, std::string> instructions;
    std::vector<Delivery> delivered;
};

bool Mentions(const std::vector<std::string>& lines, const std::string& needle) {
    for (const auto& line : lines) {
        if (line.find(needle) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("ValidateMcpConfig: per transport, disabled skipped, channel conflicts",
          "[mcp_plugin]") {
    const auto servers = config::ParseMcpsConfig(nlohmann::json::array({
        {{"name", "good-stdio"}, {"transport", "stdio"}, {"command", "/bin/echo"}},
        {{"name", "bad-stdio"}, {"transport", "stdio"}, {"command", "definitely-not-a-binary"}},
        {{"name", "good-http"}, {"transport", "http"}, {"url", "https://mcp.example.com/sse"}},
        {{"name", "bad-http"}, {"transport", "http"}, {"url", "ftp://nope"}},
        {{"name", "off"}, {"transport", "stdio"}, {"command", "definitely-not-a-binary"},
         {"enabled", false}},
        {{"name", "my.server"}, {"transport", "stdio"}, {"command", "/bin/echo"}},
        {{"name", "bad__name"}, {"transport", "stdio"}, {"command", "/bin/echo"}},
    }));
    const auto channels = config::ParseChannelsConfig(nlohmann::json{
        {"good-stdio", {{"mode", "extended"}, {"command", "/bin/echo"}}},
        {"ci", {{"mode", "extended"}, {"command", "no-such-channel-binary"}}},
    });

    const auto warnings = mcp::ValidateMcpConfig(servers, channels);
    CHECK(Mentions(warnings, "'bad-stdio'"));
    CHECK(Mentions(warnings, "'bad-http'"));
    CHECK_FALSE(Mentions(warnings, "'good-stdio': command"));
    CHECK_FALSE(Mentions(warnings, "'good-http'"));
    CHECK_FALSE(Mentions(warnings, "'off'"));  // disabled: never spawns
    // In the words the connect refusal uses, one per broken rule.
    CHECK(Mentions(warnings, "'my.server': name cannot prefix tool names"));
    CHECK(Mentions(warnings, "'bad__name': name cannot be namespaced"));
    CHECK_FALSE(Mentions(warnings, "'good-stdio': name"));
    // Labelled by file like the server warnings above.
    CHECK(Mentions(warnings, "channels.json: channel 'ci': command"));
    CHECK(Mentions(warnings, "also an mcps.json server name"));
}

TEST_CASE("ValidateMcpConfig: a url with no host or a control byte is not well-formed",
          "[mcp_plugin]") {
    const auto servers = config::ParseMcpsConfig(nlohmann::json::array({
        {{"name", "no-host"}, {"transport", "http"}, {"url", "http://:80/mcp"}},
        {{"name", "space"}, {"transport", "http"}, {"url", "https://mcp.example .com/mcp"}},
        {{"name", "control"}, {"transport", "http"}, {"url", "https://mcp\x01.example.com/"}},
        {{"name", "fine"}, {"transport", "http"}, {"url", "https://mcp.example.com:8443/mcp"}},
    }));
    const auto warnings = mcp::ValidateMcpConfig(servers, config::ChannelsConfig{});
    CHECK(Mentions(warnings, "'no-host'"));
    CHECK(Mentions(warnings, "'space'"));
    CHECK(Mentions(warnings, "'control'"));
    CHECK_FALSE(Mentions(warnings, "'fine'"));
}

TEST_CASE("ValidateMcpConfig: a bad url is described, never echoed", "[mcp_plugin]") {
    // A url can carry a token or userinfo: the warning reaches logs.
    const auto servers = config::ParseMcpsConfig(nlohmann::json::array({
        {{"name", "leaky"}, {"transport", "http"}, {"url", "ftp://user:sk-secret@host/"}},
    }));
    const auto warnings = mcp::ValidateMcpConfig(servers, config::ChannelsConfig{});
    CHECK(Mentions(warnings, "'leaky': url is not a well-formed"));
    CHECK_FALSE(Mentions(warnings, "sk-secret"));
}

TEST_CASE("mcps.json and channels.json: a name with a line break stays off the diagnostic",
          "[mcp_plugin]") {
    // The name was the diagnostic's path verbatim: a CR/LF split the line.
    const auto servers = config::ParseMcpsConfig(nlohmann::json::array({
        {{"name", "a\nforged: line"}, {"transport", "stdio"}, {"command", "/bin/echo"}},
    }));
    CHECK(servers.entries.empty());
    REQUIRE(servers.errors.size() == 1);
    CHECK(servers.errors[0].find('\n') == std::string::npos);
    CHECK(servers.errors[0].find("#0") != std::string::npos);
    const auto channels =
        config::ParseChannelsConfig(nlohmann::json{{"c\nforged", {{"command", "/bin/echo"}}}});
    CHECK(channels.entries.empty());
    REQUIRE(channels.errors.size() == 1);
    CHECK(channels.errors[0].find('\n') == std::string::npos);
    // Nor a non-object entry's, nor a bad signal name's.
    const auto other = config::ParseChannelsConfig(nlohmann::json{
        {"d\nforged", 7},
        {"ok", {{"mode", "restricted"}, {"signals", {"a\nforged"}}, {"command", "/bin/echo"}}}});
    REQUIRE(other.errors.size() == 2);
    CHECK(other.errors[0].find('\n') == std::string::npos);
    CHECK(other.errors[1].find('\n') == std::string::npos);
    // Nor an unknown field's name, which the unknown-field message quotes.
    const auto field_channels = config::ParseChannelsConfig(nlohmann::json{
        {"ci", {{"mode", "extended"}, {"command", "/bin/echo"}, {"x\ny", 1}}}});
    REQUIRE(field_channels.errors.size() == 1);
    CHECK(field_channels.errors[0].find('\n') == std::string::npos);
    const auto field_servers = config::ParseMcpsConfig(nlohmann::json::array({
        {{"name", "s"}, {"transport", "stdio"}, {"command", "/bin/echo"}, {"x\ny", 1}},
    }));
    REQUIRE(field_servers.errors.size() == 1);
    CHECK(field_servers.errors[0].find('\n') == std::string::npos);
    // A comment key is never quoted, so its bytes are its own business.
    const auto commented_channels = config::ParseChannelsConfig(nlohmann::json{
        {"ci", {{"mode", "extended"}, {"command", "/bin/echo"}, {"// a\nnote", 1}}}});
    CHECK(commented_channels.errors.empty());
    const auto commented_servers = config::ParseMcpsConfig(nlohmann::json::array({
        {{"name", "s"}, {"transport", "stdio"}, {"command", "/bin/echo"}, {"// a\nnote", 1}},
    }));
    CHECK(commented_servers.errors.empty());
}

TEST_CASE("ValidateMcpConfig passes a parse error through with its one file name",
          "[mcp_plugin]") {
    // Regression: "mcps.json: mcps.json: ..." -- the parser already labels.
    const auto servers = config::ParseMcpsConfig(nlohmann::json::array({42}));
    const auto channels = config::ParseChannelsConfig(nlohmann::json{{"ci", 7}});
    const auto warnings = mcp::ValidateMcpConfig(servers, channels);
    REQUIRE(warnings.size() == 2);
    CHECK(warnings[0].rfind("mcps.json: ", 0) == 0);
    CHECK(warnings[0].find("mcps.json: mcps.json") == std::string::npos);
    CHECK(warnings[1].rfind("channels.json: ", 0) == 0);
    CHECK(warnings[1].find("channels.json: channels.json") == std::string::npos);
}

TEST_CASE("ParseMcpLimits: plugin config over defaults", "[mcp_plugin]") {
    const auto defaults = mcp::ParseMcpLimits(nlohmann::json::object());
    CHECK(defaults.connect.count() == 10000);
    CHECK(defaults.max_list_pages == 100);

    const auto from_config = mcp::ParseMcpLimits({{"max_list_pages", 3}});
    CHECK(from_config.max_list_pages == 3);
    CHECK(from_config.connect.count() == 10000);  // untouched keys keep the default

    CHECK_THROWS(mcp::ParseMcpLimits({{"max_list_pages", 0}}));
    // Bounded like the other limits: a huge cap is no cap.
    CHECK(mcp::ParseMcpLimits({{"max_list_pages", mcp::kMaxListPagesCeiling}}).max_list_pages ==
          mcp::kMaxListPagesCeiling);
    CHECK_THROWS(mcp::ParseMcpLimits({{"max_list_pages", mcp::kMaxListPagesCeiling + 1}}));
    CHECK_THROWS(mcp::ParseMcpLimits({{"restart_cooldown_ms", -1}}));
    CHECK_THROWS(mcp::ParseMcpLimits({{"connect_timeout_ms", "soon"}}));
}

TEST_CASE("mcp.endpoint: list and set_enabled over the manager", "[mcp_plugin]") {
    tools::ToolRegistry registry;
    auto servers = config::ParseMcpsConfig(nlohmann::json::array({
        {{"name", "zeta"}, {"transport", "stdio"}, {"command", "/bin/echo"}, {"enabled", false}},
        {{"name", "alpha"}, {"transport", "http"}, {"url", "https://x.example"}, {"enabled", false}},
    }));
    mcp::McpClientManager manager(std::move(servers), registry, mcp::McpLimits{},
                                  common::DefaultLogger());
    mcp::McpPluginEndpoint endpoint(manager);

    auto list = nlohmann::json::parse(endpoint.Call("list", "{}"));
    REQUIRE(list["servers"].size() == 2);
    CHECK(list["servers"][0]["name"] == "alpha");  // sorted
    CHECK(list["servers"][0]["transport"] == "http");
    CHECK(list["servers"][1]["enabled"] == false);

    // Enabling connects: /bin/echo is no MCP server, so the answer carries
    // the connect failure and the server stays disabled (toggling again is
    // the retry).
    auto toggled =
        nlohmann::json::parse(endpoint.Call("set_enabled", R"({"name":"zeta","enabled":true})"));
    CHECK(toggled["ok"] == false);
    CHECK_FALSE(toggled["error"].get<std::string>().empty());
    CHECK_FALSE(manager.StatusOf("zeta").enabled);
    CHECK_FALSE(manager.StatusOf("zeta").alive);

    auto disabled =
        nlohmann::json::parse(endpoint.Call("set_enabled", R"({"name":"zeta","enabled":false})"));
    CHECK(disabled["ok"] == true);
    CHECK_FALSE(manager.StatusOf("zeta").enabled);

    auto unknown =
        nlohmann::json::parse(endpoint.Call("set_enabled", R"({"name":"ghost","enabled":true})"));
    CHECK(unknown["ok"] == false);
    CHECK_FALSE(unknown["error"].get<std::string>().empty());

    // A bad request is refused (an answer), never a plugin fault.
    CHECK_THROWS_AS(endpoint.Call("set_enabled", "{}"), plugins::PluginRefusal);
    // A request without "enabled" must not connect the server.
    CHECK_THROWS_AS(endpoint.Call("set_enabled", R"({"name":"zeta"})"), plugins::PluginRefusal);
    CHECK_THROWS_AS(endpoint.Call("set_enabled", "not json"), plugins::PluginRefusal);
    CHECK_THROWS_AS(endpoint.Call("set_enabled", R"({"name":"zeta","enabled":"yes"})"),
                    plugins::PluginRefusal);
    CHECK_THROWS_AS(endpoint.Call("frobnicate", "{}"), plugins::PluginRefusal);
    CHECK_FALSE(endpoint.Subscribe("list", "{}", nullptr));
}

TEST_CASE("channel glue: decode, deliver, instructions", "[mcp_plugin][signals]") {
    RecordingSignals signals;
    const auto wiring = mcp::MakeChannelWiring(config::ChannelsConfig{}, &signals);

    wiring.on_notification(
        "ci", nlohmann::json{{"method", "notifications/minimal/signal"},
                             {"params",
                              {{"signal", "build.completed"},
                               {"content", "ok"},
                               {"meta", {{"run", "7"}}}}}}
                  .dump());
    wiring.on_notification("ci", R"({"method":"notifications/tools/list_changed"})");
    wiring.on_notification("ci", "not json");
    REQUIRE(signals.delivered.size() == 1);
    CHECK(signals.delivered[0].channel == "ci");
    CHECK(signals.delivered[0].signal == "build.completed");
    CHECK(signals.delivered[0].meta.at("run") == "7");

    wiring.on_connected("ci", "Build events.");
    CHECK(signals.instructions.at("ci") == "Build events.");

    // No signal service in the host: no sink at all, so no per-frame work or
    // log line on the read thread (the plugin warns once at load).
    const auto orphan = mcp::MakeChannelWiring(config::ChannelsConfig{}, nullptr);
    CHECK_FALSE(orphan.on_notification);
    CHECK_FALSE(orphan.on_connected);
}

TEST_CASE("RegisterChannels: every channel the manager built, with the manager as source",
          "[mcp_plugin][signals]") {
    tools::ToolRegistry registry;
    auto channels = config::ParseChannelsConfig(nlohmann::json{
        {"ci", {{"mode", "restricted"}, {"signals", {"build.done"}}, {"command", "/bin/echo"}}},
        {"off", {{"mode", "extended"}, {"command", "/bin/echo"}, {"enabled", false}}},
    });
    RecordingSignals signals;
    mcp::McpClientManager manager(config::McpsConfig{}, registry, mcp::McpLimits{},
                                  common::DefaultLogger(),
                                  mcp::MakeChannelWiring(channels, &signals));
    mcp::McpChannelSource source(manager);
    std::vector<std::string> warnings;
    mcp::RegisterChannels(channels, manager, signals, source,
                          [&](const std::string& w) { warnings.push_back(w); });

    // The disabled channel too: `/mcp off enable` connects it later, and its
    // signals must be deliverable then without a restart.
    std::sort(signals.registered.begin(), signals.registered.end());
    CHECK(signals.registered == std::vector<std::string>{"ci", "off"});
    REQUIRE(signals.sources.size() == 2);
    CHECK(signals.sources[0] == &source);
    CHECK(signals.sources[1] == &source);
    CHECK(warnings.empty());
    std::string error;
    CHECK_FALSE(source.EnsureAlive("off", error));
    CHECK(error.find("disabled") != std::string::npos);
}

TEST_CASE("McpToolSource: a channel named as a preset's server is refused, never spawned",
          "[mcp_plugin][signals][regression]") {
    // A channel shares the handle map: Activate spawned it for a group it
    // never fills, instead of failing it as an unknown member.
    tools::ToolRegistry registry;
    auto channels = config::ParseChannelsConfig(nlohmann::json{
        {"ci", {{"mode", "extended"}, {"command", "/definitely/not/a/binary"}}},
    });
    RecordingSignals signals;
    mcp::McpClientManager manager(config::McpsConfig{}, registry, mcp::McpLimits{},
                                  common::DefaultLogger(),
                                  mcp::MakeChannelWiring(channels, &signals));
    mcp::McpToolSource source(manager, common::DefaultLogger());
    std::string error;
    CHECK_FALSE(source.Activate("ci", error));
    CHECK(error.find("signal channel") != std::string::npos);
    CHECK(manager.StatusOf("ci").generation == 0);  // nothing was started
}
