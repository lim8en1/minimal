// The sdk-tools plugin's hub, adapters and permission model, over core
// headers and a fake subscription sink standing in for the SDK client.
// (The extern "C" entry points in plugin.cpp stay out, like every bundled
// plugin's.)

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/tools/tool_registry.hpp"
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
    settings.bind_wait = 50ms;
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
    const json status = json::parse(endpoint.Call("status", ""));
    CHECK(status["toolsets"]["calc"]["servers"] == 1);
    CHECK(status["toolsets"]["calc"]["tools"] == json{"sdk__calc__add"});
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
