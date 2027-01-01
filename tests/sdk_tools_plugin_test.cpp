// The sdk-tools plugin's hub, adapters and permission model, over core
// headers and a fake subscription sink standing in for the SDK client.
// (The extern "C" entry points in plugin.cpp stay out, like every bundled
// plugin's.)

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "permissions_brief.hpp"
#include "sdk_tools.hpp"

using namespace minimal;
using nlohmann::json;
using namespace std::chrono_literals;

namespace {

// Records pushes; a test plays the client by reading them and answering.
class FakeSink final : public plugins::PluginSubscriptionSink {
public:
    bool Push(std::string payload) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) return false;
        pushed_.push_back(json::parse(payload));
        cv_.notify_all();
        return true;
    }
    bool Closed() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return closed_;
    }
    void End() override { Close(); }
    void Close() {
        std::lock_guard<std::mutex> lock(mu_);
        closed_ = true;
        cv_.notify_all();
    }
    // The first pushed message of `type` not yet taken.
    json Next(const std::string& type, std::chrono::milliseconds timeout = 5s) {
        std::unique_lock<std::mutex> lock(mu_);
        json found;
        cv_.wait_for(lock, timeout, [&] {
            for (std::size_t i = taken_; i < pushed_.size(); ++i) {
                if (pushed_[i].value("type", "") == type) {
                    found = pushed_[i];
                    taken_ = i + 1;
                    return true;
                }
            }
            return false;
        });
        return found;
    }
    std::vector<json> All() const {
        std::lock_guard<std::mutex> lock(mu_);
        return pushed_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::vector<json> pushed_;
    std::size_t taken_ = 0;
    bool closed_ = false;
};

json CalcToolsets(const std::string& description = "adds two numbers") {
    return json{{"protocol", 1},
                {"toolsets",
                 {{{"name", "calc"},
                   {"tools",
                    {{{"name", "add"},
                      {"description", description},
                      {"input_schema",
                       {{"type", "object"},
                        {"properties", {{"a", {{"type", "number"}}}, {"b", {{"type", "number"}}}}}}}}}}}}}};
}

struct Fixture {
    tools::ToolRegistry registry;
    std::shared_ptr<sdk_tools::Hub> hub;

    explicit Fixture(sdk_tools::Settings settings = {}) {
        hub = std::make_shared<sdk_tools::Hub>(registry, settings, common::DefaultLogger());
    }
    ~Fixture() { hub->Shutdown(); }

    std::pair<std::shared_ptr<FakeSink>, std::string> Connect(const json& request = CalcToolsets()) {
        auto sink = std::make_shared<FakeSink>();
        const std::string token = hub->Serve(request, sink);
        return {sink, token};
    }

    // Runs the tool on a thread, as core's tool round would.
    std::future<tools::ToolResult> Call(const std::string& session, json input,
                                        tools::CancelTokenPtr cancel = nullptr) {
        auto tool = registry.Find("sdk__calc__add");
        REQUIRE(tool);
        return std::async(std::launch::async, [tool, session, input, cancel] {
            tools::ToolContext ctx(common::DefaultLogger());
            ctx.session_id = session;
            ctx.tool_use_id = "tu-" + session;
            ctx.cancel_token = cancel;
            return tool->execute(input, ctx);
        });
    }
};

}  // namespace

TEST_CASE("sdk-tools naming", "[sdk-tools]") {
    using namespace sdk_tools;
    CHECK(IsValidName("calc"));
    CHECK(IsValidName("my-tools_2"));
    CHECK_FALSE(IsValidName(""));
    CHECK_FALSE(IsValidName("a__b"));
    CHECK_FALSE(IsValidName("trailing_"));
    CHECK_FALSE(IsValidName("has space"));
    CHECK_FALSE(IsValidName("dot.ted"));
    CHECK(ToolName("calc", "add") == "sdk__calc__add");
    CHECK(Group("calc") == "sdk__calc__");
    CHECK(ToolsetOf("sdk__calc__add") == "calc");
    CHECK(ToolsetOf("mcp__calc__add").empty());
    CHECK(ToolsetOf("sdk__calc").empty());
    // Only a full tool name has a toolset: not a group, not a second separator.
    CHECK(ToolsetOf("sdk__calc__").empty());
    CHECK(ToolsetOf("sdk__calc__a__b").empty());
    CHECK(ToolsetOf(ToolName("calc", std::string(kMaxToolNameBytes, 'x'))).empty());  // too long
}

TEST_CASE("sdk-tools: toolset declarations are validated", "[sdk-tools]") {
    using sdk_tools::ParseToolsets;
    const auto refuse = [](const json& request) {
        CHECK_THROWS_AS(ParseToolsets(request), plugins::PluginRefusal);
    };
    refuse(json{{"toolsets", {{{"name", "bad__name"}, {"tools", json::array()}}}}});
    refuse(json{{"toolsets", {{{"name", "a"}, {"tools", json::array()}},
                              {{"name", "a"}, {"tools", json::array()}}}}});
    refuse(json{{"toolsets",
                 {{{"name", "a"}, {"tools", {{{"name", "t"}, {"input_schema", {{"type", "string"}}}}}}}}}});
    refuse(json{{"toolsets",
                 {{{"name", "a"}, {"tools", {{{"name", std::string(70, 'x')}}}}}}}});
    refuse(json{{"toolsets",
                 {{{"name", "a"}, {"tools", {{{"name", "t"}}, {{"name", "t"}}}}}}}});
    // A toolset name too long for any tool, even with no tools declared.
    refuse(json{{"toolsets", {{{"name", std::string(60, 'x')}, {"tools", json::array()}}}}});
    // A refusal quotes a client's name cut to a tool name's length.
    try {
        (void)ParseToolsets(json{{"toolsets", {{{"name", std::string(4096, '.')}, {"tools", json::array()}}}}});
        FAIL("refused");
    } catch (const plugins::PluginRefusal& refusal) {
        // The quoted name, marker included, stays within a tool name's bound.
        const std::string what = refusal.what();
        const auto open = what.find('\'');
        const auto close = what.find('\'', open + 1);
        REQUIRE(close != std::string::npos);
        CHECK(close - open - 1 <= sdk_tools::kMaxToolNameBytes);
        CHECK(what.find("…") != std::string::npos);
    }

    const auto ok = ParseToolsets(json{{"toolsets", {{{"name", "a"}, {"tools", {{{"name", "t"}}}}}}}});
    REQUIRE(ok.size() == 1);
    CHECK(ok[0].tools[0].input_schema == json{{"type", "object"}});
}

TEST_CASE("sdk-tools: serve publishes, a call round-trips through the client", "[sdk-tools]") {
    Fixture f;
    CHECK_THROWS_AS(f.hub->Serve(json{{"protocol", 99}}, std::make_shared<FakeSink>()),
                    plugins::PluginRefusal);
    auto [sink, token] = f.Connect();

    const json ready = sink->Next("ready");
    CHECK(ready["token"] == token);
    CHECK(ready["protocol"] == 1);
    auto tool = f.registry.Find("sdk__calc__add");
    REQUIRE(tool);
    CHECK(tool->spec().definition.description == "adds two numbers");
    CHECK(tool->spec().definition.input_schema["properties"].contains("a"));
    CHECK(f.hub->IsServed("calc"));
    CHECK(f.hub->KnownToolsets() == std::vector<std::string>{"calc"});

    auto result = f.Call("s1", json{{"a", 2}, {"b", 3}});
    const json call = sink->Next("call");
    REQUIRE_FALSE(call.is_null());
    CHECK(call["toolset"] == "calc");
    CHECK(call["tool"] == "add");
    CHECK(call["session_id"] == "s1");
    CHECK(call["tool_use_id"] == "tu-s1");
    CHECK(call["input"] == json{{"a", 2}, {"b", 3}});

    // Only the owning client may answer.
    CHECK_THROWS_AS(f.hub->Result(json{{"token", "someone-else"}, {"call_id", call["call_id"]},
                                       {"content", "x"}}),
                    plugins::PluginRefusal);
    f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]}, {"content", "5"},
                       {"display", {{"kind", "calc"}}}});
    const auto answer = result.get();
    CHECK_FALSE(answer.is_error);
    CHECK(answer.content_text == "5");
    CHECK(answer.display == json{{"kind", "calc"}});
    // Answered once: a second answer has no call to land on.
    CHECK_THROWS_AS(f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]}}),
                    plugins::PluginRefusal);
}

TEST_CASE("sdk-tools: a protocol refusal names what the client sent", "[sdk-tools]") {
    Fixture f;
    const auto refusal = [&](const json& request) {
        try {
            f.hub->Serve(request, std::make_shared<FakeSink>());
        } catch (const plugins::PluginRefusal& e) {
            return std::string(e.what());
        }
        return std::string("served");
    };
    const std::string expected = "\"protocol\" must be 1, the version this server speaks";
    const std::string wrong = refusal(json{{"protocol", 2}});
    CHECK(wrong.find(expected) != std::string::npos);
    CHECK(wrong.find("(got 2)") != std::string::npos);
    CHECK(refusal(json{{"protocol", 1.5}}).find("(got 1.5)") != std::string::npos);
    CHECK(refusal(json{{"protocol", "1"}}).find("(got a JSON string)") != std::string::npos);
    CHECK(refusal(json{{"toolsets", json::array()}}).find("(missing)") != std::string::npos);
    CHECK(refusal(json::array()).find("(the request is not a JSON object)") != std::string::npos);
}

TEST_CASE("sdk-tools: an error result and non-string content", "[sdk-tools]") {
    Fixture f;
    auto [sink, token] = f.Connect();
    auto result = f.Call("s1", json::object());
    const json call = sink->Next("call");
    f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]},
                       {"content", {{"why", "division by zero"}}}, {"is_error", true}});
    const auto answer = result.get();
    CHECK(answer.is_error);
    CHECK(json::parse(answer.content_text) == json{{"why", "division by zero"}});
}

TEST_CASE("sdk-tools: a cancelled turn cancels the call at the client", "[sdk-tools]") {
    Fixture f;
    auto [sink, token] = f.Connect();
    auto cancel = std::make_shared<tools::CancelToken>();
    auto result = f.Call("s1", json::object(), cancel);
    const json call = sink->Next("call");
    cancel->Cancel();
    const auto answer = result.get();
    CHECK(answer.is_error);
    CHECK(answer.content_text.find("cancelled") != std::string::npos);
    const json cancelled = sink->Next("cancel");
    CHECK(cancelled["call_id"] == call["call_id"]);
    CHECK_THROWS_AS(f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]}}),
                    plugins::PluginRefusal);
}

TEST_CASE("sdk-tools: input that is not UTF-8 is sent replaced, not thrown",
          "[sdk-tools]") {
    // Regression: the strict dump threw out of the tool call, and the
    // registered call stayed behind.
    Fixture f;
    auto [sink, token] = f.Connect();
    auto result = f.Call("s1", json{{"a", std::string("\xff")}});
    const json call = sink->Next("call");
    REQUIRE_FALSE(call.is_null());
    // The invalid byte reached the client as U+FFFD.
    CHECK(call["input"]["a"].get<std::string>() == "\xEF\xBF\xBD");
    f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]}, {"content", "ok"}});
    CHECK(result.get().content_text == "ok");
}

TEST_CASE("sdk-tools: a call cancelled before it is sent never reaches the client",
          "[sdk-tools]") {
    Fixture f;
    auto [sink, token] = f.Connect();
    auto cancel = std::make_shared<tools::CancelToken>();
    cancel->Cancel();
    const auto answer = f.Call("s1", json::object(), cancel).get();
    CHECK(answer.is_error);
    CHECK(answer.content_text.find("cancelled") != std::string::npos);
    for (const auto& pushed : sink->All()) CHECK(pushed.value("type", "") != "call");
}

TEST_CASE("sdk-tools: an unanswered call times out", "[sdk-tools]") {
    sdk_tools::Settings settings;
    settings.call_timeout = 100ms;
    Fixture f(settings);
    auto [sink, token] = f.Connect();
    auto result = f.Call("s1", json::object());
    const auto answer = result.get();
    CHECK(answer.is_error);
    CHECK(answer.content_text.find("did not answer") != std::string::npos);
    CHECK_FALSE(sink->Next("cancel").is_null());
}

TEST_CASE("sdk-tools: a client that disconnects mid-call fails it and unpublishes",
          "[sdk-tools]") {
    Fixture f;
    auto [sink, token] = f.Connect();
    auto result = f.Call("s1", json::object());
    REQUIRE_FALSE(sink->Next("call").is_null());
    sink->Close();
    f.hub->WatchOnce();
    const auto answer = result.get();
    CHECK(answer.is_error);
    CHECK(answer.content_text.find("disconnected") != std::string::npos);
    CHECK_FALSE(f.registry.Find("sdk__calc__add"));
    CHECK_FALSE(f.hub->IsServed("calc"));
    // Still a known member, so a preset naming it is not flagged.
    CHECK(f.hub->KnownToolsets() == std::vector<std::string>{"calc"});
    CHECK_THROWS_AS(f.hub->Bind(json{{"token", token}, {"session_id", "s1"}}),
                    plugins::PluginRefusal);
}

TEST_CASE("sdk-tools: no server answers a tool error", "[sdk-tools]") {
    sdk_tools::Settings settings;
    settings.bind_wait = 0ms;
    Fixture f(settings);
    auto [sink, token] = f.Connect();
    auto tool = f.registry.Find("sdk__calc__add");
    REQUIRE(tool);
    sink->Close();
    f.hub->WatchOnce();
    tools::ToolContext ctx(common::DefaultLogger());
    ctx.session_id = "s1";
    // The tool object outlives its unpublishing (an executor may hold it).
    const auto answer = tool->execute(json::object(), ctx);
    CHECK(answer.is_error);
    CHECK(answer.content_text.find("no SDK client is serving") != std::string::npos);
}

TEST_CASE("sdk-tools: several servers route by binding, then by parent", "[sdk-tools]") {
    sdk_tools::Settings settings;
    // Wide enough that "a bind that lands while the call waits" is not a race
    // against a loaded machine; the ambiguous section pays it once.
    settings.bind_wait = 500ms;
    Fixture f(settings);
    auto [a, token_a] = f.Connect();
    auto [b, token_b] = f.Connect();  // same tools: shares the toolset

    SECTION("unbound and ambiguous: a tool error") {
        const auto answer = f.Call("loose", json::object()).get();
        CHECK(answer.is_error);
        CHECK(answer.content_text.find("none of them bound") != std::string::npos);
    }
    SECTION("bound: the binding client gets it, and its children's calls too") {
        f.hub->Bind(json{{"token", token_b}, {"session_id", "s1"}});
        auto result = f.Call("s1", json::object());
        const json call = b->Next("call");
        REQUIRE_FALSE(call.is_null());
        f.hub->Result(json{{"token", token_b}, {"call_id", call["call_id"]}, {"content", "b"}});
        CHECK(result.get().content_text == "b");

        f.hub->NoteSession("child", "s1");
        auto child = f.Call("child", json::object());
        const json child_call = b->Next("call");
        REQUIRE_FALSE(child_call.is_null());
        f.hub->Result(json{{"token", token_b}, {"call_id", child_call["call_id"]}, {"content", "c"}});
        CHECK(child.get().content_text == "c");
        CHECK(a->Next("call", 50ms).is_null());
    }
    SECTION("a bind that lands while the call waits") {
        auto result = f.Call("late", json::object());
        std::this_thread::sleep_for(10ms);
        f.hub->Bind(json{{"token", token_a}, {"session_id", "late"}});
        const json call = a->Next("call");
        REQUIRE_FALSE(call.is_null());
        f.hub->Result(json{{"token", token_a}, {"call_id", call["call_id"]}, {"content", "a"}});
        CHECK(result.get().content_text == "a");
    }
    SECTION("one server leaving keeps the group for the other") {
        a->Close();
        f.hub->WatchOnce();
        CHECK(f.registry.Find("sdk__calc__add"));
        auto result = f.Call("anyone", json::object());  // b is now the only server
        const json call = b->Next("call");
        REQUIRE_FALSE(call.is_null());
        f.hub->Result(json{{"token", token_b}, {"call_id", call["call_id"]}, {"content", "b"}});
        CHECK(result.get().content_text == "b");
    }
}

TEST_CASE("sdk-tools: different tools under a served toolset name are refused", "[sdk-tools]") {
    Fixture f;
    auto [sink, token] = f.Connect();
    CHECK_THROWS_AS(f.Connect(CalcToolsets("something else")), plugins::PluginRefusal);
    // Once the first client is gone, the new declaration is accepted.
    sink->Close();
    auto [sink2, token2] = f.Connect(CalcToolsets("something else"));
    CHECK(f.registry.Find("sdk__calc__add")->spec().definition.description == "something else");
}

TEST_CASE("sdk-tools: a client that loses the race for a toolset name is refused, not left idle",
          "[sdk-tools]") {
    // Regression: the second check (after `ready` went out) only logged, so
    // the losing client kept a live subscription that served nothing.
    Fixture f;
    std::shared_ptr<FakeSink> other;
    struct EndingSink final : plugins::PluginSubscriptionSink {
        std::function<void()> on_ready;
        bool ended = false;
        bool Push(std::string payload) override {
            if (on_ready && json::parse(payload).value("type", "") == "ready") {
                auto hook = std::move(on_ready);
                hook();
            }
            return true;
        }
        void End() override { ended = true; }
    };
    auto loser = std::make_shared<EndingSink>();
    // While the loser's ready is being pushed, another client serves the
    // same name with other tools.
    loser->on_ready = [&] { other = f.Connect(CalcToolsets("something else")).first; };
    // Refused with the reason, as the first check refuses: a plain end read
    // as a clean OK stream end with the reason only in the server log.
    CHECK_THROWS_MATCHES(f.hub->Serve(CalcToolsets(), loser), plugins::PluginRefusal,
                         Catch::Matchers::MessageMatches(
                             Catch::Matchers::ContainsSubstring("already served")));
    CHECK(loser->ended);
    REQUIRE(other);
    CHECK_FALSE(other->Closed());
    CHECK(f.registry.Find("sdk__calc__add")->spec().definition.description == "something else");
}

TEST_CASE("sdk-tools endpoint and tool source", "[sdk-tools]") {
    Fixture f;
    sdk_tools::SdkEndpoint endpoint(f.hub);
    sdk_tools::SdkToolSource source(f.hub);
    CHECK(json::parse(endpoint.Call("hello", "")) == json{{"plugin", "sdk-tools"}, {"protocol", 1}});
    CHECK_THROWS_AS(endpoint.Call("nope", "{}"), plugins::PluginRefusal);
    CHECK_THROWS_AS(endpoint.Call("bind", "not json"), plugins::PluginRefusal);
    CHECK_FALSE(endpoint.Subscribe("watch", "{}", std::make_shared<FakeSink>()));

    std::string error;
    CHECK_FALSE(source.Activate("calc", error));
    CHECK(error.find("calc") != std::string::npos);
    CHECK(source.GroupOf("calc") == "sdk__calc__");

    auto sink = std::make_shared<FakeSink>();
    REQUIRE(endpoint.Subscribe("serve", CalcToolsets().dump(), sink));
    CHECK(source.Activate("calc", error));
    CHECK(source.Members() == std::vector<std::string>{"calc"});
    const std::string token = sink->Next("ready")["token"].get<std::string>();
    CHECK(endpoint.Call("bind", json{{"token", token}, {"session_id", "s1"}}.dump()) == "{}");

    // A call in flight, answered through the endpoint as a client would.
    auto result = f.Call("s1", json{{"a", 2}, {"b", 3}});
    const json call = sink->Next("call");
    REQUIRE_FALSE(call.is_null());
    // The documented status shape, with the call pending.
    const json status = json::parse(endpoint.Call("status", ""));
    CHECK(status["protocol"] == 1);
    REQUIRE(status["connections"].size() == 1);
    CHECK(status["connections"][0] == json{{"toolsets", json::array({"calc"})},
                                           {"pending_calls", 1},
                                           {"bound_sessions", 1}});
    CHECK(status["toolsets"] ==
          json{{"calc", {{"servers", 1}, {"tools", json::array({"sdk__calc__add"})}}}});
    CHECK(status["remembered"] == json::array({"calc"}));

    CHECK(endpoint.Call("result", json{{"token", token},
                                       {"call_id", call["call_id"]},
                                       {"content", "5"}}.dump()) == "{}");
    CHECK(result.get().content_text == "5");
    const json after = json::parse(endpoint.Call("status", ""));
    CHECK(after["connections"][0]["pending_calls"] == 0);
}

TEST_CASE("sdk-tools: a preset's options name its toolsets", "[sdk-tools][preset_plugins]") {
    Fixture f;
    const sdk_tools::SdkToolSource source(f.hub);
    // No toolsets named, none on.
    CHECK(source.MembersFor(nullptr).empty());
    CHECK(source.MembersFor(json::object()).empty());
    CHECK(source.MembersFor({{"toolsets", {"calc", "docs", "calc"}}}) ==
          std::vector<std::string>{"calc", "docs"});
    CHECK_THROWS_WITH(source.MembersFor(json::array()), "must be a map");
    CHECK_THROWS_WITH(source.MembersFor({{"servers", json::array({"calc"})}}),
                      "unknown key 'servers' (want toolsets)");
    CHECK_THROWS_WITH(source.MembersFor({{"toolsets", "calc"}}),
                      "toolsets must be a list of toolset names");
    // A name Serve would refuse names a group nothing publishes into.
    CHECK_THROWS_WITH(source.MembersFor({{"toolsets", {"calc__x"}}}),
                      "toolsets must contain toolset names");
    CHECK_THROWS_WITH(source.MembersFor({{"toolsets", {"*"}}}),
                      "toolsets must contain toolset names");
    // Nor one too long for any tool, which Serve refuses.
    CHECK_THROWS_WITH(source.MembersFor({{"toolsets", {std::string(60, 'x')}}}),
                      "toolsets must contain toolset names");
    CHECK_THROWS_WITH(source.MembersFor({{"toolsets", json::array({1})}}),
                      "toolsets must contain toolset names");
}

TEST_CASE("sdk-tools permission model", "[sdk-tools]") {
    const auto model = sdk_tools::MakePermissionModel();
    CHECK(model->Claims("sdk__calc__add"));
    CHECK_FALSE(model->Claims("mcp__calc__add"));
    CHECK_FALSE(model->Claims("bash"));

    tools::ToolRegistry registry;
    auto hub = std::make_shared<sdk_tools::Hub>(registry, sdk_tools::Settings{},
                                                common::DefaultLogger());
    auto sink = std::make_shared<FakeSink>();
    hub->Serve(CalcToolsets(), sink);
    const auto tool = registry.Find("sdk__calc__add");
    REQUIRE(tool);
    tools::ToolContext ctx(common::DefaultLogger());
    const json input = json::object();
    const auto resolve = [&](const tools::PermissionLayer& layer) {
        return model->Resolve(tools::PermissionQuery{*tool, "sdk__calc__add", input, ctx,
                                                     layer.get()});
    };

    CHECK(resolve(model->BuildLayer(nullptr, nullptr, true)).mode ==
          sdk_tools::kDefaultToolsetMode);
    const auto operator_slice = json{{"toolsets", {{"calc", "ask"}}}};
    CHECK(resolve(model->BuildLayer(operator_slice, nullptr, true)).mode ==
          tools::PermissionMode::Ask);
    // A tool rule beats a toolset rule.
    const auto with_tool = json{{"toolsets", {{"calc", "ask"}}},
                                {"tools", {{"sdk__calc__add", "deny"}}}};
    CHECK(resolve(model->BuildLayer(with_tool, nullptr, true)).mode ==
          tools::PermissionMode::AlwaysDeny);
    // An untrusted preset may only narrow the operator's rule.
    const auto preset = json{{"toolsets", {{"calc", "allow"}}}};
    CHECK(resolve(model->BuildLayer(operator_slice, preset, false)).mode ==
          tools::PermissionMode::Ask);
    CHECK(resolve(model->BuildLayer(operator_slice, preset, true)).mode ==
          sdk_tools::kDefaultToolsetMode);
    CHECK_THROWS(model->BuildLayer(json{{"servers", {}}}, nullptr, true));
    CHECK_THROWS(model->BuildLayer(json{{"default", "sometimes"}}, nullptr, true));
    hub->Shutdown();
}

TEST_CASE("sdk-tools settings", "[sdk-tools]") {
    const auto settings = sdk_tools::ParseSettings(json{{"call_timeout_ms", 1500}});
    CHECK(settings.call_timeout == 1500ms);
    CHECK(settings.bind_wait == sdk_tools::kDefaultBindWait);
    CHECK_THROWS(sdk_tools::ParseSettings(json{{"call_timeout_ms", 0}}));
    CHECK_THROWS(sdk_tools::ParseSettings(json{{"unknown", 1}}));
}

// --- review findings (.minimal/code-reviews/sdk-tools-plugin.md) ---------------------------

namespace {

// Pushes go to a callback before being recorded: lets a test look at the
// hub's state at the exact moment a given message is pushed.
class ObservingSink final : public plugins::PluginSubscriptionSink {
public:
    std::function<void(const json&)> on_push;
    std::vector<json> pushed;
    bool Push(std::string payload) override {
        const json message = json::parse(payload);
        if (on_push) on_push(message);
        pushed.push_back(message);
        return true;
    }
};

class ThrowingSink final : public plugins::PluginSubscriptionSink {
public:
    bool Push(std::string) override { return true; }
    bool Closed() const override { throw std::runtime_error("sink exploded"); }
};

tools::PermissionMode Resolve(const tools::PermissionModel& model, const tools::Tool& tool,
                              const json& operator_slice, const json& preset_slice,
                              bool trusted, tools::PermissionReason* why = nullptr) {
    const auto layer = model.BuildLayer(operator_slice, preset_slice, trusted);
    tools::ToolContext ctx(common::DefaultLogger());
    const json input = json::object();
    const auto answer = model.Resolve(
        tools::PermissionQuery{tool, "sdk__calc__add", input, ctx, layer.get()});
    if (why != nullptr) *why = {answer.why, answer.model_why};
    return answer.mode;
}

}  // namespace

TEST_CASE("sdk-tools: an untrusted preset never widens the operator's answer", "[sdk-tools]") {
    // Finding 1: the preset naming a key the operator did not used to win.
    Fixture f;
    auto [sink, token] = f.Connect();
    const auto model = sdk_tools::MakePermissionModel();
    const auto tool = f.registry.Find("sdk__calc__add");
    REQUIRE(tool);
    using tools::PermissionMode;
    const json deny_all = {{"default", "deny"}};
    const json calc_ask = {{"toolsets", {{"calc", "ask"}}}};

    // Operator default deny; untrusted preset allows the toolset: still deny.
    CHECK(Resolve(*model, *tool, deny_all, {{"toolsets", {{"calc", "allow"}}}}, false) ==
          PermissionMode::AlwaysDeny);
    // Operator toolset ask; untrusted preset allows the TOOL (a more specific
    // key the operator never named): still ask.
    CHECK(Resolve(*model, *tool, calc_ask, {{"tools", {{"sdk__calc__add", "allow"}}}}, false) ==
          PermissionMode::Ask);
    // Narrowing works, and says where it came from.
    tools::PermissionReason why;
    CHECK(Resolve(*model, *tool, nullptr, {{"toolsets", {{"calc", "deny"}}}}, false, &why) ==
          PermissionMode::AlwaysDeny);
    CHECK(why.text.rfind("project preset: ", 0) == 0);
    // The model reads what the rule governs, never where it is written.
    CHECK(why.model == "a rule denies the `calc` toolset");
    CHECK(Resolve(*model, *tool, {{"tools", {{"sdk__calc__add", "deny"}}}}, nullptr, true, &why) ==
          PermissionMode::AlwaysDeny);
    CHECK(why.text == "plugins.d/sdk-tools.json: sdk__calc__add=deny");
    CHECK(why.model == "a rule denies `sdk__calc__add`");
    // A trusted preset's answer wins either way.
    CHECK(Resolve(*model, *tool, deny_all, {{"toolsets", {{"calc", "allow"}}}}, true) ==
          PermissionMode::AlwaysAllow);
    CHECK(Resolve(*model, *tool, nullptr, nullptr, true, &why) == sdk_tools::kDefaultToolsetMode);
    CHECK(why.text.find("sdk-tools default") != std::string::npos);
    // Slices that cannot be built are refused, naming the side that is wrong.
    CHECK_THROWS_WITH(model->BuildLayer(nullptr, json{{"default", "allow"}}, true),
                      "plugins: sdk-tools: permissions: unknown key 'default'");
    CHECK_THROWS_WITH(model->BuildLayer(json{{"toolsets", "calc"}}, nullptr, true),
                      "plugins.d/sdk-tools.json: permissions.toolsets must be a map of "
                      "{name: mode}");
    CHECK_THROWS_WITH(model->BuildLayer(nullptr, json{{"toolsets", "calc"}}, true),
                      "plugins: sdk-tools: permissions.toolsets must be a map of {name: mode}");
    CHECK_THROWS_WITH(model->BuildLayer(json{{"default", "maybe"}}, nullptr, true),
                      "plugins.d/sdk-tools.json: permissions.default must be \"allow\", "
                      "\"ask\" or \"deny\"");
    CHECK_THROWS_WITH(model->BuildLayer(nullptr, json{{"tools", {{"sdk__calc__add", "yes"}}}}, true),
                      "plugins: sdk-tools: permissions.tools 'sdk__calc__add' must be "
                      "\"allow\", \"ask\" or \"deny\"");
    // Rules match whole names: a glob or a non-sdk key would govern nothing
    // at the gate while the brief showed it to the model.
    CHECK_THROWS_WITH(model->BuildLayer(json{{"tools", {{"sdk__calc__*", "allow"}}}}, nullptr, true),
                      Catch::Matchers::ContainsSubstring("'sdk__calc__*'"));
    CHECK_THROWS(model->BuildLayer(nullptr, json{{"tools", {{"calc_add", "deny"}}}}, true));
    CHECK_THROWS(model->BuildLayer(json{{"toolsets", {{"ca*", "deny"}}}}, nullptr, true));
    CHECK_NOTHROW(model->BuildLayer(json{{"tools", {{"sdk__calc__add", "deny"}}}}, nullptr, true));
}

TEST_CASE("sdk-tools: the model's brief names tool globs, not config keys", "[sdk-tools]") {
    const auto model = sdk_tools::MakePermissionModel();
    const json operator_slice = {{"default", "deny"}, {"toolsets", {{"calc", "ask"}}}};
    const json preset = {{"tools", {{"sdk__calc__add", "allow"}}}};
    // Each name as Resolve answers it: the trusted preset's allow wins, an
    // untrusted one cannot widen the toolset's ask.
    const auto line = [&](const json& op, const json& pr, bool trusted) {
        return permissions_brief::RenderModelRules(
            model->DescribeForModel(model->BuildLayer(op, pr, trusted).get()));
    };
    CHECK(line(operator_slice, preset, true) ==
          "`sdk__*`=deny, `sdk__calc__*`=ask, `sdk__calc__add`=allow");
    const std::string untrusted = line(operator_slice, preset, false);
    CHECK(untrusted == "`sdk__*`=deny, `sdk__calc__*`=ask, `sdk__calc__add`=ask");
    CHECK(untrusted.find("preset") == std::string::npos);
    CHECK(untrusted.find("default") == std::string::npos);
    // A key naming no sdk__ tool would match nothing at the gate: refused
    // when the layer is built, so the brief never shows it.
    CHECK_THROWS(line(json{{"tools", {{"calc_add", "deny"}}}}, nullptr, true));
}

TEST_CASE("sdk-tools: ready is pushed before any tool is reachable", "[sdk-tools]") {
    // Finding 2: a call could be routed to the client before its token.
    tools::ToolRegistry registry;
    auto hub = std::make_shared<sdk_tools::Hub>(registry, sdk_tools::Settings{},
                                                common::DefaultLogger());
    auto sink = std::make_shared<ObservingSink>();
    bool checked = false;
    sink->on_push = [&](const json& message) {
        if (message.value("type", "") != "ready") return;
        CHECK_FALSE(registry.Find("sdk__calc__add"));  // not callable yet...
        CHECK_FALSE(hub->IsServed("calc"));             // ...nor routable
        checked = true;
    };
    const std::string token = hub->Serve(CalcToolsets(), sink);
    CHECK(checked);
    CHECK(registry.Find("sdk__calc__add"));  // published right after
    CHECK(sink->pushed.front()["token"] == token);
    hub->Shutdown();
}

TEST_CASE("sdk-tools: mistyped fields are refusals, not plugin faults", "[sdk-tools]") {
    // Finding 3.
    Fixture f;
    CHECK_THROWS_AS(f.hub->Serve(json{{"protocol", "1"}}, std::make_shared<FakeSink>()),
                    plugins::PluginRefusal);
    CHECK_THROWS_AS(f.hub->Serve(json{{"toolsets", json::array()}}, std::make_shared<FakeSink>()),
                    plugins::PluginRefusal);  // protocol is required
    auto [sink, token] = f.Connect();
    auto result = f.Call("s1", json::object());
    const json call = sink->Next("call");
    CHECK_THROWS_AS(f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]},
                                       {"is_error", "yes"}}),
                    plugins::PluginRefusal);
    f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]}, {"content", "ok"}});
    CHECK(result.get().content_text == "ok");
}

TEST_CASE("sdk-tools: the call timeout starts when the client gets the call", "[sdk-tools]") {
    // Finding 4: the bind wait used to eat the client's budget.
    sdk_tools::Settings settings;
    settings.bind_wait = 2s;
    settings.call_timeout = 400ms;
    Fixture f(settings);
    auto [a, token_a] = f.Connect();
    auto [b, token_b] = f.Connect();
    auto result = f.Call("s1", json::object());
    std::this_thread::sleep_for(300ms);  // routes only once bound: 300ms of bind wait
    f.hub->Bind(json{{"token", token_a}, {"session_id", "s1"}});
    const json call = a->Next("call");
    REQUIRE_FALSE(call.is_null());
    std::this_thread::sleep_for(200ms);  // 500ms since the call began, 200ms since the push
    f.hub->Result(json{{"token", token_a}, {"call_id", call["call_id"]}, {"content", "in time"}});
    const auto answer = result.get();
    CHECK_FALSE(answer.is_error);
    CHECK(answer.content_text == "in time");
}

TEST_CASE("sdk-tools: routing fails fast, and cancels as a cancellation", "[sdk-tools]") {
    // Finding 5.
    sdk_tools::Settings settings;
    settings.bind_wait = 10s;  // long: nothing below may wait it out
    Fixture f(settings);
    auto [sink, token] = f.Connect();
    auto tool = f.registry.Find("sdk__calc__add");
    REQUIRE(tool);
    const auto timed = [&](const std::string& session, tools::CancelTokenPtr cancel) {
        const auto start = std::chrono::steady_clock::now();
        tools::ToolContext ctx(common::DefaultLogger());
        ctx.session_id = session;
        ctx.cancel_token = std::move(cancel);
        auto answer = tool->execute(json::object(), ctx);
        return std::make_pair(answer, std::chrono::steady_clock::now() - start);
    };

    SECTION("an unserved toolset fails at once") {
        sink->Close();
        f.hub->WatchOnce();
        const auto [answer, took] = timed("s1", nullptr);
        CHECK(answer.content_text.find("no SDK client is serving") != std::string::npos);
        CHECK(took < 1s);
    }
    SECTION("a cancel while waiting for a bind is a cancellation") {
        auto [sink2, token2] = f.Connect();  // two servers, nobody bound: it waits
        auto cancel = std::make_shared<tools::CancelToken>();
        auto pending = std::async(std::launch::async, [&] { return timed("s1", cancel); });
        std::this_thread::sleep_for(100ms);
        cancel->Cancel();
        const auto [answer, took] = pending.get();
        CHECK(answer.content_text.find("cancelled") != std::string::npos);
        CHECK(took < 2s);
    }
    SECTION("the last servers leaving wake a call waiting for a bind") {
        auto [sink2, token2] = f.Connect();
        auto pending = std::async(std::launch::async, [&] { return timed("s1", nullptr); });
        std::this_thread::sleep_for(100ms);
        sink->Close();
        sink2->Close();
        f.hub->WatchOnce();
        const auto [answer, took] = pending.get();
        // Woken by the first drop, the call may route to the remaining
        // (also closing) client and fail as disconnected, or find nothing
        // served: either way it fails promptly instead of sleeping out 10s.
        CHECK(answer.is_error);
        CHECK(took < 2s);
    }
}

TEST_CASE("sdk-tools: a throwing sink does not take the watcher down", "[sdk-tools]") {
    // Finding 9: an exception escaping the watcher thread is std::terminate.
    sdk_tools::Settings settings;
    settings.watch_interval = 5ms;
    tools::ToolRegistry registry;
    auto hub = std::make_shared<sdk_tools::Hub>(registry, settings, common::DefaultLogger());
    hub->Start();
    // Polled, not slept on: each wait ends as soon as the watcher acts.
    const auto dropped_by_watcher = [&hub] {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (hub->IsServed("calc") && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        return !hub->IsServed("calc");
    };
    hub->Serve(CalcToolsets(), std::make_shared<ThrowingSink>());
    // The sink whose Closed() throws is treated as closed ...
    CHECK(dropped_by_watcher());
    // ... and the watcher is still running: it drops the next gone client.
    auto next = std::make_shared<FakeSink>();
    hub->Serve(CalcToolsets(), next);
    next->Close();
    CHECK(dropped_by_watcher());
    hub->Shutdown();
    hub->Shutdown();  // idempotent
}

TEST_CASE("sdk-tools: tool order does not change a toolset's identity", "[sdk-tools]") {
    // Finding 11.
    Fixture f;
    json two = CalcToolsets();
    two["toolsets"][0]["tools"].push_back({{"name", "sub"}, {"description", "subtracts"}});
    json reversed = two;
    auto& tools_list = reversed["toolsets"][0]["tools"];
    std::reverse(tools_list.begin(), tools_list.end());
    auto [a, token_a] = f.Connect(two);
    CHECK_NOTHROW(f.Connect(reversed));
    CHECK(json::parse(sdk_tools::SdkEndpoint(f.hub).Call("status", ""))["toolsets"]["calc"]
              ["servers"] == 2);
}

TEST_CASE("sdk-tools: unbind, the session observer, and routing past a binding",
          "[sdk-tools]") {
    // Finding 16.
    sdk_tools::Settings settings;
    settings.bind_wait = 0ms;
    Fixture f(settings);
    auto [a, token_a] = f.Connect();
    auto [b, token_b] = f.Connect();
    sdk_tools::SdkEndpoint endpoint(f.hub);
    sdk_tools::SdkSessionObserver observer(f.hub);
    const auto answer_on = [&](FakeSink& sink, const std::string& token,
                               std::future<tools::ToolResult>& result) {
        const json call = sink.Next("call");
        REQUIRE_FALSE(call.is_null());
        f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]}, {"content", token}});
        return result.get().content_text;
    };

    endpoint.Call("bind", json{{"token", token_b}, {"session_id", "s1"}}.dump());
    observer.OnSessionCreated(agent::SessionInfo{"kid", "s1", "s1", 1, "", "", {}});
    auto from_child = f.Call("kid", json::object());
    CHECK(answer_on(*b, token_b, from_child) == token_b);

    endpoint.Call("unbind", json{{"token", token_b}, {"session_id", "s1"}}.dump());
    CHECK(f.Call("s1", json::object()).get().content_text.find("none of them bound") !=
          std::string::npos);

    f.hub->Bind(json{{"token", token_a}, {"session_id", "s1"}});
    observer.OnSessionEnded(agent::SessionInfo{"s1", "", "", 0, "", "", {}});
    CHECK(f.Call("s1", json::object()).get().content_text.find("none of them bound") !=
          std::string::npos);

    // A binding whose client does not serve the toolset is skipped.
    const json other_tool = {{"name", "x"}};
    const json other_set = {{"name", "other"}, {"tools", json::array({other_tool})}};
    auto [other, token_other] =
        f.Connect(json{{"protocol", 1}, {"toolsets", json::array({other_set})}});
    a->Close();
    f.hub->WatchOnce();  // calc now has one server, b
    f.hub->Bind(json{{"token", token_other}, {"session_id", "s2"}});
    auto routed = f.Call("s2", json::object());
    CHECK(answer_on(*b, token_b, routed) == token_b);
}

TEST_CASE("sdk-tools: heartbeats and remembered toolsets", "[sdk-tools]") {
    minimal::testing::TempDir dir;
    plugins::PluginStorage storage(dir.path() / "plugins.db");
    sdk_tools::Settings settings;
    settings.heartbeat_interval = 0ms;
    {
        tools::ToolRegistry registry;
        auto hub = std::make_shared<sdk_tools::Hub>(registry, settings, common::DefaultLogger(),
                                                    &storage);
        auto sink = std::make_shared<FakeSink>();
        hub->Serve(CalcToolsets(), sink);
        hub->WatchOnce();
        CHECK_FALSE(sink->Next("heartbeat").is_null());
        hub->Shutdown();
    }
    // A new hub (a server restart) still knows the toolset, before any client.
    tools::ToolRegistry registry;
    sdk_tools::Hub restarted(registry, settings, common::DefaultLogger(), &storage);
    CHECK(restarted.KnownToolsets() == std::vector<std::string>{"calc"});
    CHECK_FALSE(restarted.IsServed("calc"));
}

TEST_CASE("sdk-tools settings: bind_wait_ms", "[sdk-tools]") {
    CHECK(sdk_tools::ParseSettings(json{{"bind_wait_ms", 0}}).bind_wait == 0ms);
    CHECK(sdk_tools::ParseSettings(json{{"bind_wait_ms", 750}}).bind_wait == 750ms);
    CHECK_THROWS(sdk_tools::ParseSettings(json{{"bind_wait_ms", -1}}));
}

// --- review fixes (.minimal/code-reviews/20261231/sdk-tools.md) ---------------------------

namespace {

// A sink whose chosen method throws; the rest behave like a live client.
class FaultySink final : public plugins::PluginSubscriptionSink {
public:
    bool throw_on_push = false;
    bool refuse_calls = false;  // Push answers false for a "call" frame
    bool throw_on_closed = false;
    bool throw_on_end = false;
    bool throw_on_cancel = false;
    bool throw_other_on_call = false;  // a throw that is not a std::exception
    int ends = 0;

    bool Push(std::string payload) override {
        if (throw_on_push) throw std::runtime_error("push exploded");
        const std::string type = json::parse(payload).value("type", "");
        if (throw_on_cancel && type == "cancel") throw std::runtime_error("cancel exploded");
        if (throw_other_on_call && type == "call") throw 42;
        return !(refuse_calls && type == "call");
    }
    bool Closed() const override {
        if (throw_on_closed) throw std::runtime_error("closed exploded");
        return false;
    }
    void End() override {
        ++ends;
        if (throw_on_end) throw std::runtime_error("end exploded");
    }
};

std::size_t Connections(const sdk_tools::Hub& hub) { return hub.Status()["connections"].size(); }

}  // namespace

TEST_CASE("sdk-tools: a serve after shutdown is refused", "[sdk-tools]") {
    // M1: a Serve racing Shutdown registered after its snapshot, left live.
    // The race itself is not reproducible here; its fixed outcome is: once
    // Shutdown has begun, a Serve registers nothing.
    Fixture f;
    f.hub->Shutdown();
    auto sink = std::make_shared<FakeSink>();
    CHECK_THROWS_WITH(f.hub->Serve(CalcToolsets(), sink),
                      Catch::Matchers::ContainsSubstring("shutting down"));
    CHECK(sink->All().empty());
    CHECK(Connections(*f.hub) == 0);
    CHECK_FALSE(f.hub->IsServed("calc"));
}

TEST_CASE("sdk-tools: a serve that Shutdown drops after ready is refused", "[sdk-tools]") {
    // Shutdown dropping the connection between registration and the
    // toolsets' publishing left Serve answering with a token for a dead sink.
    Fixture f;
    struct ShutdownOnReady final : plugins::PluginSubscriptionSink {
        std::function<void()> on_ready;
        bool delivered = true;  // what the ready push answers
        bool Push(std::string payload) override {
            if (on_ready && json::parse(payload).value("type", "") == "ready") {
                auto hook = std::move(on_ready);
                hook();
            }
            return delivered;
        }
    };
    auto sink = std::make_shared<ShutdownOnReady>();
    sink->on_ready = [&] { f.hub->Shutdown(); };
    CHECK_THROWS_WITH(f.hub->Serve(CalcToolsets(), sink),
                      Catch::Matchers::ContainsSubstring("shutting down"));
    CHECK_FALSE(f.hub->IsServed("calc"));

    // The same when the ready push fails because the shutdown ended the
    // sink: not "the client left".
    Fixture g;
    auto closed = std::make_shared<ShutdownOnReady>();
    closed->delivered = false;
    closed->on_ready = [&] { g.hub->Shutdown(); };
    CHECK_THROWS_WITH(g.hub->Serve(CalcToolsets(), closed),
                      Catch::Matchers::ContainsSubstring("shutting down"));
}

TEST_CASE("sdk-tools: a sink that throws on ready leaves no connection", "[sdk-tools]") {
    // M2: the connection registered before the throwing push stayed, a ghost.
    Fixture f;
    auto sink = std::make_shared<FaultySink>();
    sink->throw_on_push = true;
    CHECK_THROWS_AS(f.hub->Serve(CalcToolsets(), sink), std::runtime_error);
    CHECK(Connections(*f.hub) == 0);
    CHECK_FALSE(f.hub->IsServed("calc"));
}

TEST_CASE("sdk-tools: a sink whose Closed throws is treated as closed", "[sdk-tools]") {
    // M2: it aborted every later Serve's and watcher pass's sweep.
    SECTION("a later serve") {
        Fixture f;
        auto broken = std::make_shared<FaultySink>();
        f.hub->Serve(CalcToolsets(), broken);
        broken->throw_on_closed = true;
        auto [sink, token] = f.Connect();
        CHECK(Connections(*f.hub) == 1);
        CHECK(broken->ends == 1);
        CHECK(f.hub->IsServed("calc"));
    }
    SECTION("a watcher pass") {
        Fixture f;
        auto broken = std::make_shared<FaultySink>();
        f.hub->Serve(CalcToolsets(), broken);
        broken->throw_on_closed = true;
        CHECK_NOTHROW(f.hub->WatchOnce());
        CHECK(Connections(*f.hub) == 0);
        CHECK_FALSE(f.hub->IsServed("calc"));
    }
    SECTION("a heartbeat that throws") {
        sdk_tools::Settings settings;
        settings.heartbeat_interval = 0ms;
        Fixture f(settings);
        auto broken = std::make_shared<FaultySink>();
        f.hub->Serve(CalcToolsets(), broken);
        broken->throw_on_push = true;
        CHECK_NOTHROW(f.hub->WatchOnce());
        CHECK(Connections(*f.hub) == 0);
    }
}

TEST_CASE("sdk-tools: a sink whose End throws does not stop a drop", "[sdk-tools]") {
    // M4: it aborted Shutdown's loop and escaped Invoke past its unregister.
    SECTION("shutdown drops every client") {
        Fixture f;
        auto first = std::make_shared<FaultySink>();
        auto second = std::make_shared<FaultySink>();
        first->throw_on_end = true;
        second->throw_on_end = true;
        f.hub->Serve(CalcToolsets(), first);
        f.hub->Serve(CalcToolsets(), second);
        CHECK_NOTHROW(f.hub->Shutdown());
        CHECK(first->ends == 1);
        CHECK(second->ends == 1);
        CHECK(Connections(*f.hub) == 0);
        CHECK_FALSE(f.hub->IsServed("calc"));
    }
    SECTION("a call whose push fails answers an error") {
        Fixture f;
        auto sink = std::make_shared<FaultySink>();
        sink->refuse_calls = true;
        sink->throw_on_end = true;
        f.hub->Serve(CalcToolsets(), sink);
        const auto answer = f.Call("s1", json::object()).get();
        CHECK(answer.is_error);
        CHECK_THAT(answer.content_text, Catch::Matchers::ContainsSubstring("disconnected"));
        CHECK(sink->ends == 1);
        CHECK(Connections(*f.hub) == 0);
    }
}

TEST_CASE("sdk-tools: a cancel push that throws still answers the call", "[sdk-tools]") {
    // Review of the fixes: the cancel push was the last unguarded sink call.
    sdk_tools::Settings settings;
    settings.call_timeout = 50ms;
    Fixture f(settings);
    auto sink = std::make_shared<FaultySink>();
    sink->throw_on_cancel = true;
    f.hub->Serve(CalcToolsets(), sink);
    const auto answer = f.Call("s1", json::object()).get();
    CHECK(answer.is_error);
    CHECK_THAT(answer.content_text, Catch::Matchers::ContainsSubstring("did not answer"));
}

TEST_CASE("sdk-tools: a call push that throws a non-exception unregisters the call",
          "[sdk-tools]") {
    // Review of the fixes: only std::exception was caught there.
    Fixture f;
    auto sink = std::make_shared<FaultySink>();
    sink->throw_other_on_call = true;
    f.hub->Serve(CalcToolsets(), sink);
    const auto answer = f.Call("s1", json::object()).get();
    CHECK(answer.is_error);
    CHECK_THAT(answer.content_text, Catch::Matchers::ContainsSubstring("could not send"));
    CHECK(f.hub->Status()["connections"][0]["pending_calls"] == 0);
}

TEST_CASE("sdk-tools: a sub-second timeout is reported in milliseconds", "[sdk-tools]") {
    // Minor 4: it read "within 0s".
    sdk_tools::Settings settings;
    settings.call_timeout = 100ms;
    Fixture f(settings);
    auto [sink, token] = f.Connect();
    const auto answer = f.Call("s1", json::object()).get();
    CHECK(answer.is_error);
    CHECK_THAT(answer.content_text, Catch::Matchers::EndsWith("within 100ms"));
}

TEST_CASE("sdk-tools: a refused result writes nothing", "[sdk-tools]") {
    // Minor 7: the content was written before is_error was checked. Not
    // observable through the hub (a later answer rewrites it); this pins
    // that a refused answer leaves the call answerable, and answered once.
    Fixture f;
    auto [sink, token] = f.Connect();
    auto result = f.Call("s1", json::object());
    const json call = sink->Next("call");
    REQUIRE_FALSE(call.is_null());
    CHECK_THROWS_AS(f.hub->Result(json{{"token", token},
                                       {"call_id", call["call_id"]},
                                       {"content", "half-written"},
                                       {"is_error", "yes"}}),
                    plugins::PluginRefusal);
    f.hub->Result(json{{"token", token}, {"call_id", call["call_id"]}});
    const auto answer = result.get();
    CHECK_FALSE(answer.is_error);
    CHECK(answer.content_text.empty());
}

TEST_CASE("sdk-tools: a tool rule longer than any tool name is refused", "[sdk-tools]") {
    // Minor 11: a key no declared tool could have was accepted.
    const auto model = sdk_tools::MakePermissionModel();
    std::string longest = "sdk__calc__";
    longest.append(sdk_tools::kMaxToolNameBytes - longest.size(), 'a');
    std::string over = longest;
    over.push_back('a');
    CHECK_NOTHROW(model->BuildLayer(json{{"tools", {{longest, "deny"}}}}, nullptr, true));
    CHECK_THROWS(model->BuildLayer(json{{"tools", {{over, "deny"}}}}, nullptr, true));
    CHECK_THROWS(model->BuildLayer(nullptr, json{{"tools", {{over, "deny"}}}}, true));
}

TEST_CASE("sdk-tools: the startup lint names toolsets never served", "[sdk-tools]") {
    // Minor 12.
    const json operator_slice = {{"default", "ask"},
                                 {"toolsets", {{"calc", "allow"}, {"clac", "deny"}}},
                                 {"tools", {{"sdk__calc__add", "deny"}, {"sdk__nope__x", "deny"}}}};
    const json preset_slice = {{"toolsets", {{"calc", "deny"}, {"other", "deny"}}}};
    const auto known = []() -> std::optional<std::vector<std::string>> {
        return std::vector<std::string>{"calc"};
    };
    const auto model = sdk_tools::MakePermissionModel(known);

    const auto ops = model->LintSlices(operator_slice, nullptr);
    REQUIRE(ops.size() == 2);
    CHECK_THAT(ops[0], Catch::Matchers::StartsWith("toolset rule 'clac' names toolset 'clac'"));
    CHECK_THAT(ops[0], Catch::Matchers::ContainsSubstring(
                           "no SDK client has served on this server yet"));
    CHECK_THAT(ops[1],
               Catch::Matchers::StartsWith("tool rule 'sdk__nope__x' names toolset 'nope'"));
    // A preset's slice is linted alone: the operator's findings are said once.
    const auto preset = model->LintSlices(operator_slice, preset_slice);
    REQUIRE(preset.size() == 1);
    CHECK_THAT(preset[0], Catch::Matchers::StartsWith("toolset rule 'other'"));

    // Nothing to lint against: no hub, or a hub whose memory is not whole.
    CHECK(sdk_tools::MakePermissionModel()->LintSlices(operator_slice, nullptr).empty());
    const auto unknown = []() -> std::optional<std::vector<std::string>> { return std::nullopt; };
    CHECK(sdk_tools::MakePermissionModel(unknown)->LintSlices(operator_slice, nullptr).empty());
}

TEST_CASE("sdk-tools: the lint rests on toolsets remembered across restarts", "[sdk-tools]") {
    // Minor 12: at startup no client is connected, so only a hub that read
    // its remembered toolsets can tell a typo from a toolset served before.
    tools::ToolRegistry registry;
    {
        sdk_tools::Hub no_storage(registry, sdk_tools::Settings{}, common::DefaultLogger());
        CHECK_FALSE(no_storage.LintableToolsets().has_value());
    }
    minimal::testing::TempDir dir;
    const auto db = dir.path() / "plugins.db";
    {
        plugins::PluginStorage storage(db);
        {
            auto hub = std::make_shared<sdk_tools::Hub>(registry, sdk_tools::Settings{},
                                                        common::DefaultLogger(), &storage);
            REQUIRE(hub->LintableToolsets().has_value());
            CHECK(hub->LintableToolsets()->empty());
            hub->Serve(CalcToolsets(), std::make_shared<FakeSink>());
            hub->Shutdown();
        }
        // A restart: no client yet, and the toolset is still known.
        sdk_tools::Hub restarted(registry, sdk_tools::Settings{}, common::DefaultLogger(),
                                 &storage);
        CHECK(restarted.LintableToolsets() == std::vector<std::string>{"calc"});
        const auto model = sdk_tools::MakePermissionModel(
            [&restarted] { return restarted.LintableToolsets(); });
        CHECK(model->LintSlices(json{{"toolsets", {{"calc", "ask"}}}}, nullptr).empty());
        CHECK(model->LintSlices(json{{"toolsets", {{"clac", "ask"}}}}, nullptr).size() == 1);
    }
    // A store the hub cannot read: nothing is linted, rather than everything.
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(db.c_str(), &raw) == SQLITE_OK);
    REQUIRE(sqlite3_exec(raw, "ALTER TABLE plugin_kv RENAME TO plugin_kv_hidden;", nullptr,
                         nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(raw) == SQLITE_OK);
    plugins::PluginStorage broken(db);
    sdk_tools::Hub unreadable(registry, sdk_tools::Settings{}, common::DefaultLogger(), &broken);
    CHECK_FALSE(unreadable.LintableToolsets().has_value());
}

TEST_CASE("sdk-tools: /permissions show marks a widening untrusted rule", "[sdk-tools]") {
    // Minor 13: the rule the gate ignores was listed as if it held.
    const auto model = sdk_tools::MakePermissionModel();
    const json operator_slice = {{"toolsets", {{"calc", "ask"}}},
                                 {"tools", {{"sdk__calc__add", "deny"}}}};
    const json preset_slice = {{"toolsets", {{"calc", "allow"}, {"other", "deny"}}},
                               {"tools", {{"sdk__calc__add", "ask"}, {"sdk__calc__sub", "deny"}}}};
    const auto describe = [&](bool trusted) {
        return model->Describe(model->BuildLayer(operator_slice, preset_slice, trusted).get());
    };
    const std::string untrusted = describe(false);
    CHECK_THAT(untrusted, Catch::Matchers::ContainsSubstring(
                              "project-preset:calc=allow (ignored: widens)"));
    CHECK_THAT(untrusted, Catch::Matchers::ContainsSubstring(
                              "project-preset:sdk__calc__add=ask (ignored: widens)"));
    CHECK_THAT(untrusted, Catch::Matchers::ContainsSubstring("project-preset:other=deny"));
    CHECK_THAT(untrusted, !Catch::Matchers::ContainsSubstring("other=deny (ignored"));
    CHECK_THAT(untrusted, !Catch::Matchers::ContainsSubstring("sub=deny (ignored"));
    CHECK(describe(true).find("ignored") == std::string::npos);

    // A toolset rule is ignored only if it widens every answer it is
    // consulted for, the operator's tool rules under the toolset included.
    const auto untrusted_line = [&](const json& op, const json& pr) {
        return model->Describe(model->BuildLayer(op, pr, false).get());
    };
    const json calc_ask = {{"toolsets", {{"calc", "ask"}}}};
    const json deny_calc_allow_add = {{"toolsets", {{"calc", "deny"}}},
                                      {"tools", {{"sdk__calc__add", "allow"}}}};
    const json deny_calc_deny_add = {{"toolsets", {{"calc", "deny"}}},
                                     {"tools", {{"sdk__calc__add", "deny"}}}};
    const std::string ignored_calc = "project-preset:calc=ask (ignored: widens)";
    // Widens the toolset's deny, narrows the add tool's allow: it holds there.
    CHECK(untrusted_line(deny_calc_allow_add, calc_ask).find("ignored") == std::string::npos);
    // Widens both the toolset's answer and the add tool's deny: ignored.
    CHECK_THAT(untrusted_line(deny_calc_deny_add, calc_ask),
               Catch::Matchers::ContainsSubstring(ignored_calc));
    // The preset's own tool rule answers add, so the toolset rule is not
    // consulted there.
    const json preset_both = {{"toolsets", {{"calc", "ask"}}},
                              {"tools", {{"sdk__calc__add", "deny"}}}};
    CHECK_THAT(untrusted_line(deny_calc_allow_add, preset_both),
               Catch::Matchers::ContainsSubstring(ignored_calc));
}
