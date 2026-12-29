// The sdk-tools plugin's hub, adapters and permission model, over core
// headers and a fake subscription sink standing in for the SDK client.
// (The extern "C" entry points in plugin.cpp stay out, like every bundled
// plugin's.)

#include <catch2/catch_test_macros.hpp>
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

#include "minimal/common/logger.hpp"
#include "temp_dir.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/plugins/plugin_storage.hpp"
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

TEST_CASE("sdk-tools: input that is not UTF-8 is sent replaced, not thrown",
          "[sdk-tools]") {
    // Regression: the strict dump threw out of the tool call, and the
    // registered call stayed behind.
    Fixture f;
    auto [sink, token] = f.Connect();
    auto result = f.Call("s1", json{{"a", std::string("\xff")}});
    const json call = sink->Next("call");
    REQUIRE_FALSE(call.is_null());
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
    f.hub->Serve(CalcToolsets(), loser);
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
    // Slices that cannot be built are refused.
    CHECK_THROWS(model->BuildLayer(nullptr, json{{"default", "allow"}}, true));
    CHECK_THROWS(model->BuildLayer(json{{"toolsets", "calc"}}, nullptr, true));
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
    hub->Serve(CalcToolsets(), std::make_shared<ThrowingSink>());
    std::this_thread::sleep_for(100ms);  // ~20 failing passes
    CHECK(hub->IsServed("calc"));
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
