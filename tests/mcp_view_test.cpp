#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#include "ftxui_harness.hpp"
#include "mcp_picker.hpp"
#include "mcp_picker_model.hpp"
#include "widget_kit_fixture.hpp"

using namespace minimal::mcp_view;
using namespace std::chrono_literals;

TEST_CASE("mcp-view: the endpoint's list decodes; other shapes do not", "[mcp_view]") {
    const auto servers = ParseServerList(
        R"({"servers":[{"name":"b","transport":"http","enabled":true,"alive":true,"error":""},)"
        R"({"name":"a","transport":"stdio","enabled":false},{"transport":"stdio"}]})");
    REQUIRE(servers.has_value());
    REQUIRE(servers->size() == 2);  // the nameless entry is skipped
    CHECK((*servers)[0].name == "b");
    CHECK((*servers)[0].alive);

    CHECK_FALSE(ParseServerList("[]").has_value());
    CHECK_FALSE(ParseServerList("not json").has_value());
}

TEST_CASE("mcp-view: rows are sorted, filtered, and say the live status", "[mcp_view]") {
    std::vector<McpServerStatus> servers = {
        {"zeta", "stdio", true, false, "spawn failed"},
        {"alpha", "http", false, false, ""},
        {"Beta", "stdio", true, true, ""},
        {"gamma", "stdio", true, false, ""},
    };
    const auto rows = BuildMcpPickerRows(servers, "");
    REQUIRE(rows.size() == 4);
    CHECK(rows[0].label == "Beta  [stdio, enabled, connected]");
    CHECK(rows[1].label == "alpha  [http, disabled]");
    CHECK(rows[2].label == "gamma  [stdio, enabled, not yet connected]");
    CHECK(rows[3].label == "zeta  [stdio, enabled, error: spawn failed]");

    const auto filtered = BuildMcpPickerRows(servers, "BET");
    REQUIRE(filtered.size() == 1);
    CHECK(filtered[0].name == "Beta");
}

namespace {

// The mcp plugin's endpoint in miniature: `list` answers two servers (or
// nothing while `down`), `set_enabled` refuses while `refuse`.
class McpEndpoint final : public minimal::client::plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    std::optional<std::string> PluginCall(const std::string&, const std::string& method,
                                          const std::string&) override {
        if (down) return std::nullopt;
        if (method == "list") {
            return R"({"servers":[{"name":"alpha","transport":"stdio","enabled":false},)"
                   R"({"name":"beta","transport":"http","enabled":true,"alive":true}]})";
        }
        if (method == "set_enabled") {
            if (mistyped) return R"({"ok":"no","error":42})";
            return refuse ? R"({"ok":false,"error":"spawn refused"})" : R"({"ok":true})";
        }
        return std::nullopt;
    }
    std::optional<minimal::v1::ListModelsResponse> ListModels(bool, std::string*) override {
        return std::nullopt;
    }
    std::optional<minimal::v1::ListAgentPresetsResponse> ListAgentPresets(std::string*) override {
        return std::nullopt;
    }
    std::optional<minimal::v1::ListSessionsResponse> ListSessions(const SessionQuery&,
                                                                  std::string*) override {
        return std::nullopt;
    }
    std::optional<std::vector<minimal::v1::SessionSummary>> ListChildren(const std::string&,
                                                                          std::string*) override {
        return std::nullopt;
    }
    bool DeleteSession(const std::string&, std::string*) override { return false; }
    minimal::client::SubscribeOutcome PluginSubscribe(
        const std::string&, const std::string&, const std::string&,
        const std::function<bool(const std::string&)>&) override {
        return minimal::client::SubscribeOutcome::kError;
    }

    std::atomic<bool> down{false};
    std::atomic<bool> refuse{false};
    std::atomic<bool> mistyped{false};
};

// Renders until `needle` shows (the feed answers on its own thread).
std::string FrameWith(const ftxui::Component& component, const std::string& needle) {
    std::string frame;
    for (int i = 0; i < 500; ++i) {
        frame = minimal_test::RenderFrame(component, 100, 20);
        if (frame.find(needle) != std::string::npos) break;
        std::this_thread::sleep_for(5ms);
    }
    return frame;
}

}  // namespace

TEST_CASE("mcp-view: a refused toggle says why on screen", "[mcp_view]") {
    McpEndpoint api;
    McpPickerView view(&api, &minimal_test::CoreWidgetKit());
    auto component = view.component();
    view.OnShow();
    REQUIRE(FrameWith(component, "alpha").find("alpha") != std::string::npos);
    api.refuse = true;
    minimal_test::SendEvent(component, ftxui::Event::Return);   // alpha: enable
    const auto frame = FrameWith(component, "spawn refused");
    CHECK(frame.find("could not enable alpha: spawn refused") != std::string::npos);
}

TEST_CASE("mcp-view: a mistyped toggle answer is a failure, and the next toggle still runs",
          "[mcp_view]") {
    // json::value() threw on a non-bool `ok` inside the worker's task, before
    // the in-flight toggle cleared: every later toggle was refused as "one at
    // a time" and the row read "switching..." for good.
    McpEndpoint api;
    McpPickerView view(&api, &minimal_test::CoreWidgetKit());
    auto component = view.component();
    view.OnShow();
    REQUIRE(FrameWith(component, "alpha").find("alpha") != std::string::npos);
    api.mistyped = true;
    minimal_test::SendEvent(component, ftxui::Event::Return);   // alpha: enable
    CHECK(FrameWith(component, "could not enable alpha").find("could not enable alpha: refused") !=
          std::string::npos);
    api.mistyped = false;
    api.refuse = true;
    minimal_test::SendEvent(component, ftxui::Event::Return);   // runs: nothing is in flight
    CHECK(FrameWith(component, "spawn refused").find("spawn refused") != std::string::npos);

    CHECK_NOTHROW(ParseServerList(R"({"servers":[{"name":"x","enabled":"yes","error":1}]})"));
    const auto mistyped = ParseServerList(R"({"servers":[{"name":"x","enabled":"yes","error":1}]})");
    REQUIRE(mistyped.has_value());
    REQUIRE(mistyped->size() == 1);
    CHECK_FALSE(mistyped->front().enabled);
    CHECK(mistyped->front().error.empty());
}

TEST_CASE("mcp-view: a failed fetch is an error, and leaves no stale rows", "[mcp_view]") {
    McpEndpoint api;
    McpPickerView view(&api, &minimal_test::CoreWidgetKit());
    auto component = view.component();
    view.OnShow();
    REQUIRE(FrameWith(component, "beta").find("beta") != std::string::npos);
    api.down = true;
    view.OnShow();
    const auto frame = FrameWith(component, "unavailable");
    CHECK(frame.find("could not load: mcp plugin unavailable") != std::string::npos);
    CHECK(frame.find("beta") == std::string::npos);
}

TEST_CASE("mcp-view: Escape clears a typed filter before the host may close the view",
          "[mcp_view]") {
    McpEndpoint api;
    McpPickerView view(&api, &minimal_test::CoreWidgetKit());
    auto component = view.component();
    view.OnShow();
    REQUIRE(FrameWith(component, "beta").find("beta") != std::string::npos);
    auto* aware = dynamic_cast<minimal::client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    CHECK_FALSE(aware->WantsEscape());
    minimal_test::SendEvent(component, ftxui::Event::Character("zz"));
    (void)minimal_test::RenderFrame(component, 100, 20);
    CHECK(aware->WantsEscape());
    CHECK(minimal_test::RenderFrame(component, 100, 20).find("(no server matches)") !=
          std::string::npos);
    minimal_test::SendEvent(component, ftxui::Event::Escape);
    CHECK_FALSE(aware->WantsEscape());
}
