// The peek plugin: its text format, and its endpoint against a scripted
// core.session_events -- argument refusals, the JSON and text relays, where a
// watch ends (the turn, or with follow the session), and a subscriber that
// leaves while the session sits idle.

#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <nlohmann/json.hpp>

#include "minimal/agent/session_event_service.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "peek_endpoint.hpp"
#include "peek_text.hpp"

using namespace minimal;
using namespace std::chrono_literals;
using nlohmann::json;

namespace {

json TextDelta(const std::string& text) {
    return {{"stream_event", {{"text_delta", {{"text", text}}}}}};
}

// A watch that hands out a script, then idles (or ends, if told to).
class ScriptedWatch final : public agent::SessionWatch {
public:
    struct NotStd {};  // a throw that is not a std::exception

    ScriptedWatch(std::deque<std::string> events, bool end_after, bool throw_after)
        : events_(std::move(events)), end_after_(end_after), throw_after_(throw_after) {}
    Next Wait(std::chrono::milliseconds wait) override {
        if (!events_.empty()) {
            Next next{Status::kEvent, events_.front()};
            events_.pop_front();
            return next;
        }
        if (throw_after_) throw NotStd{};
        if (end_after_) return {Status::kEnded, {}};
        std::this_thread::sleep_for(std::min(wait, std::chrono::milliseconds(5)));
        return {Status::kIdle, {}};
    }

private:
    std::deque<std::string> events_;
    bool end_after_;
    bool throw_after_;
};

class ScriptedEvents final : public agent::SessionEventService {
public:
    std::deque<std::string> script;
    bool end_after = false;
    bool throw_after = false;
    std::unique_ptr<agent::SessionWatch> Watch(const std::string& session_id) override {
        if (session_id != "live") return nullptr;
        return std::make_unique<ScriptedWatch>(script, end_after, throw_after);
    }
};

class RecordingSink final : public plugins::PluginSubscriptionSink {
public:
    bool Push(std::string payload) override {
        std::lock_guard lock(mu);
        if (closed) return false;
        pushed.push_back(std::move(payload));
        return true;
    }
    bool Closed() const override { return closed.load(); }
    void End() override { ended = true; }

    bool WaitEnded() const {
        for (int i = 0; i < 400 && !ended.load(); ++i) std::this_thread::sleep_for(5ms);
        return ended.load();
    }
    std::vector<std::string> Pushed() {
        std::lock_guard lock(mu);
        return pushed;
    }

    std::mutex mu;
    std::vector<std::string> pushed;
    std::atomic<bool> closed{false};
    std::atomic<bool> ended{false};
};

struct Fixture {
    ScriptedEvents events;
    plugins::ServiceRegistry services;
    peek::PeekEndpoint endpoint{&services};
    Fixture() { services.Provide(agent::kSessionEventServiceName, &events); }
};

}  // namespace

TEST_CASE("peek text: the assistant's words in whole lines, notes for the rest", "[peek]") {
    peek::TextFormatter text;
    CHECK(text.Feed({{"resync_required", {{"reason", "late_attach"}}}}) ==
          std::vector<std::string>{"[joined mid-run: earlier output is in the transcript]\n"});
    CHECK(text.Feed(TextDelta("Hel")).empty());   // held: no line yet
    CHECK(text.Feed(TextDelta("lo\nwor")) == std::vector<std::string>{"Hello\n"});
    // A note flushes the held part first, so the order reads right.
    CHECK(text.Feed({{"subagent_started", {{"child_session_id", "c1"}}}}) ==
          std::vector<std::string>{"wor\n", "[subagent c1 started]\n"});
    CHECK(text.Feed({{"error", {{"message", "rate limited"}}}}) ==
          std::vector<std::string>{"error: rate limited\n"});
    CHECK(text.Feed(TextDelta("tail")).empty());
    CHECK(text.Feed({{"turn_completed", json::object()}}) == std::vector<std::string>{"tail\n"});
    CHECK(text.Flush().empty());
    CHECK(text.Feed({{"tool_execution", {{"tool_name", "bash"}}}}).empty());   // not words
}

TEST_CASE("peek watch: refusals name what is wrong", "[peek]") {
    Fixture f;
    auto sink = std::make_shared<RecordingSink>();
    // Every refusal is a PluginRefusal: the subscriber reads the reason, and
    // nothing is logged as a plugin fault.
    CHECK_FALSE(f.endpoint.Subscribe("frobnicate", "{}", sink));
    CHECK_THROWS_AS(f.endpoint.Subscribe("watch", "{}", sink), plugins::PluginRefusal);
    CHECK_THROWS_AS(f.endpoint.Subscribe("watch", "not json", sink), plugins::PluginRefusal);
    CHECK_THROWS_AS(
        f.endpoint.Subscribe("watch", R"({"session_id": "live", "format": "xml"})", sink),
        plugins::PluginRefusal);
    CHECK_THROWS_AS(
        f.endpoint.Subscribe("watch", R"({"session_id": "live", "follow": "yes"})", sink),
        plugins::PluginRefusal);
    // A misspelt key is named, not silently ignored.
    CHECK_THROWS_WITH(
        f.endpoint.Subscribe("watch", R"({"session_id": "live", "folow": true})", sink),
        "unknown key \"folow\" (takes session_id, follow, format)");
    CHECK_THROWS_WITH(f.endpoint.Subscribe("watch", R"({"session_id": "gone"})", sink),
                      "session gone is not running (peek watches live sessions)");
    CHECK_THROWS_AS(f.endpoint.Call("watch", "{}"), plugins::PluginRefusal);

    peek::PeekEndpoint hostless(nullptr);
    CHECK_THROWS_AS(hostless.Subscribe("watch", R"({"session_id": "live"})", sink),
                    plugins::PluginRefusal);
}

TEST_CASE("peek watch: JSON events as sent, ending with the turn", "[peek]") {
    Fixture f;
    f.events.script = {R"({"resync_required":{"reason":"late_attach"}})", TextDelta("hi").dump(),
                       R"({"turn_completed":{}})", TextDelta("next turn").dump()};
    auto sink = std::make_shared<RecordingSink>();
    REQUIRE(f.endpoint.Subscribe("watch", R"({"session_id": "live"})", sink));
    REQUIRE(sink->WaitEnded());
    const auto pushed = sink->Pushed();
    REQUIRE(pushed.size() == 3);   // nothing past the turn's end
    CHECK(json::parse(pushed[1]) == TextDelta("hi"));
    CHECK(json::parse(pushed[2]).contains("turn_completed"));
}

TEST_CASE("peek watch: follow keeps going until the session ends; text comes in lines",
          "[peek]") {
    Fixture f;
    f.events.script = {TextDelta("one\ntw").dump(), R"({"turn_completed":{}})",
                       TextDelta("three").dump()};
    f.events.end_after = true;
    auto sink = std::make_shared<RecordingSink>();
    REQUIRE(f.endpoint.Subscribe(
        "watch", R"({"session_id": "live", "follow": true, "format": "text"})", sink));
    REQUIRE(sink->WaitEnded());
    CHECK(sink->Pushed() == std::vector<std::string>{"one\n", "tw\n", "three\n"});
}

TEST_CASE("peek watch: a subscriber that leaves an idle session ends the watch", "[peek]") {
    Fixture f;   // empty script: the session sits idle
    auto sink = std::make_shared<RecordingSink>();
    REQUIRE(f.endpoint.Subscribe("watch", R"({"session_id": "live"})", sink));
    sink->closed = true;   // Ctrl-C on `minimal plugin subscribe`
    CHECK(sink->WaitEnded());
}

TEST_CASE("peek watch: a non-standard throw ends the stream, not the server", "[peek]") {
    // The relay thread is detached: anything escaping it is std::terminate.
    Fixture f;
    f.events.throw_after = true;
    auto sink = std::make_shared<RecordingSink>();
    REQUIRE(f.endpoint.Subscribe("watch", R"({"session_id": "live"})", sink));
    CHECK(sink->WaitEnded());
}
