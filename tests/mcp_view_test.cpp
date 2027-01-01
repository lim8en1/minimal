#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/testing/client/ftxui_harness.hpp"
#include "mcp_picker.hpp"
#include "mcp_picker_model.hpp"
#include "widget_kit_fixture.hpp"
#include "minimal/v1/session_service.pb.h"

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
        frame = minimal::testing::RenderFrame(component, 100, 20);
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
    minimal::testing::SendEvent(component, ftxui::Event::Return);   // alpha: enable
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
    minimal::testing::SendEvent(component, ftxui::Event::Return);   // alpha: enable
    CHECK(FrameWith(component, "could not enable alpha").find("could not enable alpha: refused") !=
          std::string::npos);
    api.mistyped = false;
    api.refuse = true;
    minimal::testing::SendEvent(component, ftxui::Event::Return);   // runs: nothing is in flight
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
    minimal::testing::SendEvent(component, ftxui::Event::Character("zz"));
    (void)minimal::testing::RenderFrame(component, 100, 20);
    CHECK(aware->WantsEscape());
    CHECK(minimal::testing::RenderFrame(component, 100, 20).find("(no server matches)") !=
          std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::Escape);
    CHECK_FALSE(aware->WantsEscape());
}

TEST_CASE("mcp-view: a multi-line server error stays on its row", "[mcp_view]") {
    const auto rows = BuildMcpPickerRows(
        {{.name = "x", .transport = "stdio", .enabled = true, .alive = false,
          .error = "spawn failed\nline two\r\n"}},
        "");
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].label.find('\n') == std::string::npos);
    CHECK(rows[0].label.find("spawn failed line two") != std::string::npos);
}

namespace {

// Each call parks until released (by index): the test sets the order. The
// answers are whatever the test last set; payloads are recorded.
class GatedEndpoint final : public minimal::client::plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    std::optional<std::string> PluginCall(const std::string&, const std::string& method,
                                          const std::string& payload) override {
        std::unique_lock<std::mutex> lock(mtx_);
        const std::size_t index = calls_.size();
        calls_.push_back(method + " " + payload);
        cv_.notify_all();
        cv_.wait_for(lock, 5s, [&] { return released_ > index; });
        if (method == "set_enabled" && throw_set) throw std::runtime_error("the channel broke");
        const auto& answer = method == "list" ? list : set_enabled;
        return answer;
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
    bool DeleteSession(const std::string&, std::string*) override { return false; }
    minimal::client::SubscribeOutcome PluginSubscribe(
        const std::string&, const std::string&, const std::string&,
        const std::function<bool(const std::string&)>&) override {
        return minimal::client::SubscribeOutcome::kError;
    }

    void Release(std::size_t through) {
        std::lock_guard<std::mutex> lock(mtx_);
        released_ = std::max(released_, through + 1);
        cv_.notify_all();
    }
    // Call `index` has been made, so every earlier task is done (one worker).
    bool WaitCalled(std::size_t index) {
        std::unique_lock<std::mutex> lock(mtx_);
        return cv_.wait_for(lock, 5s, [&] { return calls_.size() > index; });
    }
    std::vector<std::string> Calls() {
        std::lock_guard<std::mutex> lock(mtx_);
        return calls_;
    }
    // Set before the call they answer is released.
    void Answer(std::optional<std::string> list_answer, std::optional<std::string> set_answer) {
        std::lock_guard<std::mutex> lock(mtx_);
        list = std::move(list_answer);
        set_enabled = std::move(set_answer);
    }

    std::atomic<bool> throw_set{false};

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<std::string> calls_;
    std::size_t released_ = 0;
    std::optional<std::string> list =
        R"({"servers":[{"name":"alpha","transport":"stdio","enabled":false}]})";
    std::optional<std::string> set_enabled = R"({"ok":true})";
};

template <typename Done>
bool WaitUntil(const Done& done) {
    for (int i = 0; i < 1000 && !done(); ++i) std::this_thread::sleep_for(5ms);
    return done();
}

}  // namespace

// The toggle stays in flight until its refetch lands: a second Enter before
// then flipped the flag from the snapshot the first toggle had already acted on.
TEST_CASE("mcp-view: a toggle holds the next one off until its refetch lands", "[mcp_view]") {
    GatedEndpoint api;
    McpFeed feed(&api);
    api.Release(1);  // the list and the set_enabled; the refetch parks
    feed.Refresh();
    REQUIRE(WaitUntil([&] { return !feed.snapshot().empty(); }));
    feed.Toggle("alpha");
    REQUIRE(api.WaitCalled(2));
    CHECK(feed.pending() == "alpha");
    feed.Toggle("alpha");  // refused: one at a time
    api.Release(10);
    REQUIRE(WaitUntil([&] { return feed.pending().empty(); }));
    const auto calls = api.Calls();
    CHECK(std::count_if(calls.begin(), calls.end(), [](const std::string& c) {
              return c.rfind("set_enabled", 0) == 0;
          }) == 1);
}

// The flag flipped is the newest one when the toggle runs, not the one on
// screen at Enter: a list already queued ahead of it may change it.
TEST_CASE("mcp-view: a toggle flips the flag the newest list reports", "[mcp_view]") {
    GatedEndpoint api;
    McpFeed feed(&api);
    api.Release(0);
    feed.Refresh();  // call 0: alpha disabled
    REQUIRE(WaitUntil([&] { return !feed.snapshot().empty(); }));
    api.Answer(R"({"servers":[{"name":"alpha","transport":"stdio","enabled":true}]})",
               R"({"ok":true})");
    feed.Refresh();        // call 1: alpha now enabled, parked
    feed.Toggle("alpha");  // call 2
    api.Release(10);
    REQUIRE(api.WaitCalled(2));
    const auto calls = api.Calls();
    CHECK(nlohmann::json::parse(calls[2].substr(calls[2].find(' ') + 1)).at("enabled") == false);
    REQUIRE(WaitUntil([&] { return feed.pending().empty(); }));
}

TEST_CASE("mcp-view: a toggle answer that is not an object is a failure", "[mcp_view]") {
    GatedEndpoint api;
    McpFeed feed(&api);
    api.Release(10);
    feed.Refresh();
    REQUIRE(WaitUntil([&] { return !feed.snapshot().empty(); }));
    api.Answer(R"({"servers":[{"name":"alpha","transport":"stdio","enabled":false}]})", "[]");
    feed.Toggle("alpha");
    REQUIRE(WaitUntil([&] { return feed.pending().empty() && !feed.action_error().empty(); }));
    CHECK(feed.action_error() == "could not enable alpha: bad answer");

    api.Answer(R"({"servers":[{"name":"alpha","transport":"stdio","enabled":false}]})",
               R"({"ok":false,"error":""})");
    feed.Toggle("alpha");
    REQUIRE(WaitUntil([&] { return feed.pending().empty() && !feed.action_error().empty(); }));
    CHECK(feed.action_error() == "could not enable alpha: refused");
}

TEST_CASE("mcp-view: a toggle of a server gone from the list names no direction", "[mcp_view]") {
    GatedEndpoint api;
    McpFeed feed(&api);
    api.Release(100);
    feed.Refresh();
    REQUIRE(WaitUntil([&] { return !feed.snapshot().empty(); }));
    api.Answer(R"({"servers":[]})", R"({"ok":true})");
    feed.Refresh();
    REQUIRE(WaitUntil([&] { return feed.snapshot().empty(); }));
    feed.Toggle("alpha");
    REQUIRE(WaitUntil([&] { return feed.pending().empty() && !feed.action_error().empty(); }));
    CHECK(feed.action_error() == "could not toggle alpha: no longer listed");
}

TEST_CASE("mcp-view: an unreadable list is not reported as a missing plugin", "[mcp_view]") {
    GatedEndpoint api;
    McpFeed feed(&api);
    api.Answer(R"({"servers":"nope"})", R"({"ok":true})");
    api.Release(10);
    feed.Refresh();
    REQUIRE(WaitUntil([&] { return feed.status() != "loading" && !feed.status().empty(); }));
    CHECK(feed.status() == "mcp plugin sent an unreadable list");
}

TEST_CASE("mcp-view: a refused toggle stays on screen when its refetch fails too", "[mcp_view]") {
    GatedEndpoint api;
    McpPickerView view(&api, &minimal_test::CoreWidgetKit());
    auto component = view.component();
    api.Release(100);
    view.OnShow();
    REQUIRE(FrameWith(component, "alpha").find("alpha") != std::string::npos);
    api.Answer(std::nullopt, R"({"ok":false,"error":"spawn refused"})");
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    std::string frame;
    for (int i = 0; i < 500; ++i) {
        frame = minimal::testing::RenderFrame(component, 160, 20);
        if (frame.find("unavailable") != std::string::npos) break;
        std::this_thread::sleep_for(5ms);
    }
    CHECK(frame.find("unavailable") != std::string::npos);
    CHECK(frame.find("spawn refused") != std::string::npos);
}

TEST_CASE("mcp-view: a fresh open starts with a fresh filter", "[mcp_view]") {
    McpEndpoint api;
    McpPickerView view(&api, &minimal_test::CoreWidgetKit());
    auto component = view.component();
    view.OnShow();
    REQUIRE(FrameWith(component, "beta").find("beta") != std::string::npos);
    auto* aware = dynamic_cast<minimal::client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    minimal::testing::SendEvent(component, ftxui::Event::Character("zz"));
    (void)minimal::testing::RenderFrame(component, 100, 20);
    REQUIRE(aware->WantsEscape());
    view.OnShow();  // closed and opened again
    CHECK(FrameWith(component, "beta").find("beta") != std::string::npos);
    CHECK_FALSE(aware->WantsEscape());
}

TEST_CASE("mcp-view: a toggle whose call throws ends, and the next toggle runs", "[mcp_view]") {
    GatedEndpoint api;
    McpFeed feed(&api);
    api.Release(100);
    feed.Refresh();
    REQUIRE(WaitUntil([&] { return !feed.snapshot().empty(); }));
    api.throw_set = true;
    feed.Toggle("alpha");
    REQUIRE(WaitUntil([&] { return feed.pending().empty() && !feed.action_error().empty(); }));
    CHECK(feed.action_error() == "could not enable alpha: no answer");
}

TEST_CASE("mcp-view: a multi-line refusal stays one line", "[mcp_view]") {
    GatedEndpoint api;
    McpFeed feed(&api);
    api.Release(100);
    feed.Refresh();
    REQUIRE(WaitUntil([&] { return !feed.snapshot().empty(); }));
    api.Answer(R"({"servers":[{"name":"alpha","transport":"stdio","enabled":false}]})",
               R"({"ok":false,"error":"line one\nline two"})");
    feed.Toggle("alpha");
    REQUIRE(WaitUntil([&] { return feed.pending().empty() && !feed.action_error().empty(); }));
    CHECK(feed.action_error().find('\n') == std::string::npos);
    CHECK(feed.action_error() == "could not enable alpha: line one line two");
}
