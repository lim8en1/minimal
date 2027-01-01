#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <set>
#include <stdexcept>

#include "fakes.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/permission_model_util.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "permissions_brief.hpp"

using namespace minimal;
using namespace minimal::testing;
using minimal::tools::PermissionMode;
using minimal::tools::PermissionRunMode;

namespace {

// A model's layer: the mode it answers for every claimed tool.
struct FakeLayer {
    PermissionMode base = PermissionMode::Ask;
};

class FakeModel final : public tools::PermissionModel {
public:
    explicit FakeModel(std::set<std::string> claims) : claims_(std::move(claims)) {}

    bool Claims(std::string_view key) const override {
        return claims_.count(std::string(key)) != 0;
    }

    // operator/preset: {"base": mode}; an untrusted preset may only narrow
    // the operator's answer.
    tools::PermissionLayer BuildLayer(const nlohmann::json& operator_slice,
                                      const nlohmann::json& preset_slice,
                                      bool preset_trusted) const override {
        FakeLayer layer;
        auto read = [](const nlohmann::json& slice) {
            if (!slice.is_object() || !slice.contains("base")) return std::optional<PermissionMode>{};
            auto mode = tools::mode_from_name(slice.at("base").get<std::string>());
            if (!mode) throw std::runtime_error("bad base");
            return mode;
        };
        if (auto o = read(operator_slice)) layer.base = *o;
        if (auto p = read(preset_slice)) {
            layer.base = preset_trusted ? *p : tools::most_restrictive(*p, layer.base);
        }
        return std::make_shared<const FakeLayer>(layer);
    }

    tools::PermissionAnswer Resolve(const tools::PermissionQuery& query) const override {
        if (throws) throw std::runtime_error("boom");
        const FakeLayer layer =
            query.layer != nullptr ? *static_cast<const FakeLayer*>(query.layer) : FakeLayer{};
        return {layer.base, "fake " + std::string(tools::mode_name(layer.base)), {}};
    }

    // Non-tool subjects of kind "thing" resolve to the layer's base mode;
    // any other kind has no rule here.
    std::optional<tools::PermissionAnswer> ResolveSubject(
        const tools::SubjectQuery& query) const override {
        if (throws) throw std::runtime_error("boom");
        if (query.subject.kind != "thing") return std::nullopt;
        const FakeLayer layer =
            query.layer != nullptr ? *static_cast<const FakeLayer*>(query.layer) : FakeLayer{};
        return tools::PermissionAnswer{layer.base,
                                       "fake thing " + std::string(tools::mode_name(layer.base)),
                                       {}};
    }

    bool throws = false;

private:
    std::set<std::string> claims_;
};

tools::BoundPermissionModel Bound(std::shared_ptr<const FakeModel> model, FakeLayer layer) {
    return {"fake", std::move(model), std::make_shared<const FakeLayer>(layer)};
}

struct Fixture {
    tools::ToolRegistry registry;
    FakeTool* tool = nullptr;

    FakeTool& AddTool(std::string name) {
        auto owned = std::make_unique<FakeTool>(std::move(name));
        tool = owned.get();
        registry.Register(std::move(owned));
        return *tool;
    }

    tools::ToolContext Context() {
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = std::filesystem::temp_directory_path();
        return ctx;
    }
};

// No spec rules at all: every unclaimed tool asks.
tools::PermissionPolicy AskAll() { return {}; }

}  // namespace

TEST_CASE("PermissionModel: a claimed tool's mode comes from the model", "[permission_model]") {
    Fixture f;
    f.AddTool("fetch");
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{"fetch"});
    UnreachablePermissionChecker checker;
    // No spec rule (an unruled tool asks); the model claims it and allows.
    tools::ToolExecutor executor(f.registry, checker, AskAll(),
                                 tools::PermissionModels{Bound(model, {PermissionMode::AlwaysAllow})},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto verdict = executor.Explain(*f.registry.Find("fetch"), nlohmann::json::object(), ctx);
    CHECK(verdict.mode == PermissionMode::AlwaysAllow);
    CHECK(verdict.reason == "fake allow");
    CHECK_FALSE(executor.Run("t1", "fetch", nlohmann::json::object(), ctx).is_error);
    CHECK_FALSE(checker.called);
}

TEST_CASE("PermissionModel: an unclaimed tool still resolves through the spec rules",
          "[permission_model]") {
    Fixture f;
    f.AddTool("write");
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{"fetch"});
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker,
                                 Rules({{"write", PermissionMode::AlwaysDeny}}),
                                 tools::PermissionModels{Bound(model, {PermissionMode::AlwaysAllow})},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK(executor.ResolveMode(*f.registry.Find("write"), nlohmann::json::object(), ctx) ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("PermissionModel: a claimed tool's rule is the model's alone", "[permission_model]") {
    // A model OWNS its tools' verdict: a spec rule under the same key (there
    // should never be one -- ValidateClaims refuses two claimants) is not
    // consulted, so the two can never disagree silently.
    Fixture f;
    f.AddTool("fetch");
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{"fetch"});
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker,
                                 Rules({{"fetch", PermissionMode::AlwaysDeny}}),
                                 tools::PermissionModels{Bound(model, {PermissionMode::AlwaysAllow})},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto verdict = executor.Explain(*f.registry.Find("fetch"), nlohmann::json::object(), ctx);
    CHECK(verdict.mode == PermissionMode::AlwaysAllow);
    CHECK(verdict.reason == "fake allow");
}

TEST_CASE("PermissionModel: a throwing model fails closed", "[permission_model]") {
    Fixture f;
    f.AddTool("fetch");
    auto model = std::make_shared<FakeModel>(std::set<std::string>{"fetch"});
    model->throws = true;
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry),
                                 tools::PermissionModels{Bound(model, {})},
                                 PermissionRunMode::Bypass);
    auto ctx = f.Context();
    const auto verdict = executor.Explain(*f.registry.Find("fetch"), nlohmann::json::object(), ctx);
    // Deny survives Bypass: the run mode only washes Ask.
    CHECK(verdict.mode == PermissionMode::AlwaysDeny);
    CHECK(verdict.reason == "permission model 'fake' failed: boom");
    // The model reads that the check failed, not whose or how.
    CHECK(verdict.model_reason == "the permission check for this call failed");
}

TEST_CASE("PermissionModel: a mode outside the enum fails closed", "[permission_model]") {
    // Matching none of the Deny/Ask checks, it used to run the call unprompted.
    Fixture f;
    f.AddTool("fetch");
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{"fetch"});
    UnreachablePermissionChecker checker;
    const auto bogus = static_cast<PermissionMode>(7);
    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry),
                                 tools::PermissionModels{Bound(model, {bogus})},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto verdict = executor.Explain(*f.registry.Find("fetch"), nlohmann::json::object(), ctx);
    CHECK(verdict.mode == PermissionMode::AlwaysDeny);
    CHECK(verdict.reason == "permission model 'fake' answered an unknown mode (7)");
    CHECK(verdict.model_reason == "the permission check for this call failed");
    CHECK(executor.Run("t1", "fetch", nlohmann::json::object(), ctx).is_error);
    CHECK(f.tool->calls.empty());
    CHECK_FALSE(checker.called);

    // A subject's answer the same way.
    tools::ToolExecutor subjects(f.registry, checker, AskAll(),
                                 tools::PermissionModels{Bound(model, {bogus})},
                                 PermissionRunMode::Normal);
    const auto subject = subjects.CheckSubject(
        {"fake", tools::PermissionSubject{"thing", "x"}, "thing x", PermissionMode::Ask}, ctx);
    CHECK_FALSE(subject.allowed);
    CHECK(subject.why == "permission model 'fake' answered an unknown mode (7)");
    CHECK_FALSE(checker.called);
}

TEST_CASE("PermissionModel: a model that gives no model text still tells the model a rule "
          "decided",
          "[permission_model]") {
    Fixture f;
    f.AddTool("fetch");
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{"fetch"});
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry),
                                 tools::PermissionModels{Bound(model, {PermissionMode::AlwaysDeny})},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto verdict = executor.Explain(*f.registry.Find("fetch"), nlohmann::json::object(), ctx);
    CHECK(verdict.reason == "fake deny");
    CHECK(verdict.model_reason == "a rule denies this call");
}

TEST_CASE("PermissionModel: run modes still wrap the model's answer", "[permission_model]") {
    Fixture f;
    f.AddTool("fetch");
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{"fetch"});
    UnreachablePermissionChecker checker;
    auto ctx = f.Context();
    const tools::PermissionModels models{Bound(model, {PermissionMode::Ask})};

    tools::ToolExecutor bypass(f.registry, checker, AskAll(), models, PermissionRunMode::Bypass);
    CHECK(bypass.ResolveMode(*f.registry.Find("fetch"), nlohmann::json::object(), ctx) ==
          PermissionMode::AlwaysAllow);
    tools::ToolExecutor allow_only(f.registry, checker, AskAll(), models,
                                   PermissionRunMode::AllowOnly);
    CHECK(allow_only.ResolveMode(*f.registry.Find("fetch"), nlohmann::json::object(), ctx) ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("PermissionModel: a reserved-namespace tool no model governs asks",
          "[permission_model][mcp]") {
    // A dynamic tool in a plugin's reserved namespace (an MCP server's) with
    // no bound model must reach a human -- never an allow-all spec policy.
    Fixture f;
    tools::ToolRegistry& registry = f.registry;
    std::vector<std::unique_ptr<tools::Tool>> batch;
    batch.push_back(std::make_unique<FakeTool>("mcp__gh__get_issue"));
    registry.ReserveNamespace("mcp__");
    registry.ReplaceGroupTools("mcp__gh__", std::move(batch));
    UnreachablePermissionChecker checker;
    tools::PermissionPolicy allow_all = AllowAllPolicy(registry);
    allow_all.tools["mcp__gh__get_issue"].call.mode = PermissionMode::AlwaysAllow;
    tools::ToolExecutor executor(registry, checker, allow_all, tools::PermissionModels{},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto verdict =
        executor.Explain(*registry.Find("mcp__gh__get_issue"), nlohmann::json::object(), ctx);
    CHECK(verdict.mode == PermissionMode::Ask);
    CHECK(verdict.reason == "no permission model governs mcp__gh__get_issue");
}

TEST_CASE("PermissionModelRegistry: keyed by plugin, one model each", "[permission_model]") {
    tools::PermissionModelRegistry registry;
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{});
    CHECK_FALSE(registry.Register(model));  // no attribution: no owner to key on

    registry.SetAttribution("tools-web");
    CHECK(registry.Register(model));
    CHECK_FALSE(registry.Register(model));
    registry.ClearAttribution();
    REQUIRE(registry.collisions().size() == 1);
    CHECK(registry.collisions().front().kind == "tools-web");
}

TEST_CASE("PermissionModelRegistry: Bind hands each model its slices", "[permission_model]") {
    tools::PermissionModelRegistry registry;
    registry.SetAttribution("tools-web");
    registry.Register(std::make_shared<const FakeModel>(std::set<std::string>{}));
    registry.ClearAttribution();

    const nlohmann::json operators = {{"tools-web", {{"base", "ask"}}},
                                      {"other", {{"base", "deny"}}}};
    const nlohmann::json preset = {{"tools-web", {{"base", "allow"}}}};

    auto layer_of = [](const tools::PermissionModels& models) {
        REQUIRE(models.size() == 1);
        CHECK(models.front().name == "tools-web");
        return *static_cast<const FakeLayer*>(models.front().layer.get());
    };
    CHECK(layer_of(registry.Bind(operators, preset, true)).base == PermissionMode::AlwaysAllow);
    // A project preset may only narrow the operator's slice.
    CHECK(layer_of(registry.Bind(operators, preset, false)).base == PermissionMode::Ask);
    // No slices at all: the model's own defaults.
    CHECK(layer_of(registry.Bind(nullptr, nullptr, true)).base == PermissionMode::Ask);

    const nlohmann::json bad = {{"tools-web", {{"base", "sometimes"}}}};
    try {
        registry.Bind(operators, bad, true);
        FAIL("expected a throw");
    } catch (const std::exception& e) {
        CHECK(std::string(e.what()) == "permissions for 'tools-web': bad base");
    }
}

namespace {

// Plugin code that throws where the core calls it: a non-standard exception
// out of BuildLayer, and one out of DescribeForModel.
class ThrowingModel final : public tools::PermissionModel {
public:
    bool Claims(std::string_view key) const override { return key == "spawn"; }
    tools::PermissionLayer BuildLayer(const nlohmann::json&, const nlohmann::json& preset_slice,
                                      bool) const override {
        if (preset_slice.is_object()) throw 42;
        return std::make_shared<int>(0);
    }
    tools::PermissionAnswer Resolve(const tools::PermissionQuery&) const override { return {}; }
    tools::ModelRules DescribeForModel(const void*) const override {
        throw std::runtime_error("describe failed");
    }
};

}  // namespace

TEST_CASE("PermissionModelRegistry: a non-standard throw from BuildLayer is named",
          "[permission_model]") {
    tools::PermissionModelRegistry registry;
    registry.SetAttribution("spawner");
    registry.Register(std::make_shared<const ThrowingModel>());
    registry.ClearAttribution();
    try {
        registry.Bind(nullptr, nlohmann::json{{"spawner", nlohmann::json::object()}}, true);
        FAIL("expected a throw");
    } catch (const std::runtime_error& e) {
        CHECK(std::string(e.what()) == "permissions for 'spawner': unrecognized exception");
    }
}

TEST_CASE("RulesForModel: a throwing model loses only its own line", "[permission_model]") {
    // Its keys stay named (undescribed), and the spec's keys still come back:
    // the throw used to take the whole brief down with it.
    const auto throwing = std::make_shared<ThrowingModel>();
    const tools::PermissionModels models{
        {"spawner", throwing, throwing->BuildLayer(nullptr, nullptr, true)}};
    tools::ModelFacingRules rules;
    REQUIRE_NOTHROW(rules = tools::RulesForModel(models, {"spawn", "read"}));
    CHECK(rules.spec_keys == std::vector<std::string>{"read"});
    CHECK(rules.undescribed_keys == std::vector<std::string>{"spawn"});
}

TEST_CASE("PermissionModelRegistry: a model may only claim its own plugin's tools",
          "[permission_model]") {
    tools::ToolRegistry tools;
    tools.SetAttribution("tools-web");
    tools.Register(std::make_unique<FakeTool>("web_fetch"));
    tools.ClearAttribution();
    tools.SetAttribution("tools-bash");
    tools.Register(std::make_unique<FakeTool>("bash"));
    tools.ClearAttribution();

    tools::PermissionModelRegistry models;
    SECTION("its own tool: clean") {
        models.SetAttribution("tools-web");
        models.Register(std::make_shared<const FakeModel>(std::set<std::string>{"web_fetch"}));
        models.ClearAttribution();
        CHECK(models.ValidateClaims(tools).empty());
        CHECK(models.OwnerOfTool("web_fetch") == "tools-web");
        CHECK_FALSE(models.OwnerOfTool("bash").has_value());
        CHECK(models.UnclaimedTools(tools) == std::vector<std::string>{"bash"});
    }
    SECTION("a foreign tool: refused, naming both") {
        models.SetAttribution("tools-web");
        models.Register(
            std::make_shared<const FakeModel>(std::set<std::string>{"web_fetch", "bash"}));
        models.ClearAttribution();
        const auto errors = models.ValidateClaims(tools);
        REQUIRE(errors.size() == 1);
        CHECK(errors.front() ==
              "permission model 'tools-web' (plugin 'tools-web') claims tool 'bash' registered "
              "by plugin 'tools-bash' -- a plugin may only govern its own tools");
    }
    SECTION("two claimants: refused") {
        models.SetAttribution("tools-web");
        models.Register(std::make_shared<const FakeModel>(std::set<std::string>{"web_fetch"}));
        models.ClearAttribution();
        models.SetAttribution("sneaky");
        models.Register(std::make_shared<const FakeModel>(std::set<std::string>{"web_fetch"}));
        models.ClearAttribution();
        const auto errors = models.ValidateClaims(tools);
        REQUIRE(errors.size() == 1);
        CHECK(errors.front().find("tool 'web_fetch' is claimed by several") != std::string::npos);
        CHECK(errors.front().find("permission model 'sneaky'") != std::string::npos);
        CHECK(errors.front().find("permission model 'tools-web'") != std::string::npos);
    }
}

TEST_CASE("PermissionModelRegistry: claims are checked under each tool's runtime key",
          "[permission_model]") {
    // a and b both register `foo`; a's copy was aliased away and answers to
    // "a.foo", b's keeps "foo", which b's model claims. Checked under the
    // bare name, a's registration looked claimed by b's model as well as a's
    // spec: a false fatal at startup.
    tools::ToolRegistry tools;
    for (const std::string plugin : {"a", "b"}) {
        tools.SetAttribution(plugin);
        tools.Register(std::make_unique<FakeTool>("foo"));
        tools.ClearAttribution();
    }
    tools.ApplyAliases({{"a.foo", "a_foo"}});
    tools.SetPermissionKeys({{"a_foo", "a.foo"}, {"foo", "foo"}});

    tools::PermissionModelRegistry models;
    models.SetAttribution("a");
    REQUIRE(models.RegisterSpec({.tools = {{"foo", PermissionMode::Ask}}}));
    models.ClearAttribution();
    models.SetAttribution("b");
    models.Register(std::make_shared<const FakeModel>(std::set<std::string>{"foo"}));
    models.ClearAttribution();

    CHECK(models.ValidateClaims(tools).empty());
    CHECK(models.UnclaimedTools(tools).empty());

    SECTION("a bare key whose holder nobody governs is unclaimed") {
        // Without b's model, a's spec naming `foo` must not count as
        // governing b's bare `foo`: that tool asks, and the check says so.
        tools::PermissionModelRegistry spec_only;
        spec_only.SetAttribution("a");
        REQUIRE(spec_only.RegisterSpec({.tools = {{"foo", PermissionMode::Ask}}}));
        spec_only.ClearAttribution();
        CHECK(spec_only.UnclaimedTools(tools) == std::vector<std::string>{"foo"});
    }
    SECTION("a model claiming another plugin's qualified key is reported") {
        models.SetAttribution("c");
        models.Register(std::make_shared<const FakeModel>(std::set<std::string>{"a.foo"}));
        models.ClearAttribution();
        const auto errors = models.ValidateClaims(tools);
        REQUIRE(errors.size() == 1);
        CHECK(errors.front().find("tool 'foo' is claimed by several") != std::string::npos);
        CHECK(errors.front().find("permission model 'c'") != std::string::npos);
    }
}

TEST_CASE("MCP permission model: operator and preset slices build the server policy",
          "[permission_model][mcp]") {
    const auto model = mcp::MakeMcpPermissionModel();
    auto policy_of = [&](const nlohmann::json& operator_slice, const nlohmann::json& preset,
                         bool trusted) {
        const auto layer = model->BuildLayer(operator_slice, preset, trusted);
        return *static_cast<const mcp::McpPermissionPolicy*>(layer.get());
    };
    const nlohmann::json operator_slice = {{"default", "deny"}};
    const nlohmann::json preset = {{"servers", {{"gh", "allow"}}}};

    const auto trusted = policy_of(operator_slice, preset, true);
    CHECK(trusted.default_mode == PermissionMode::AlwaysDeny);
    CHECK(mcp::ResolveMcpToolMode(trusted, "gh", "mcp__gh__get_issue") ==
          PermissionMode::AlwaysAllow);
    // An untrusted preset's server rule is kept as written and narrowed when a
    // tool resolves: it cannot widen the operator's deny.
    CHECK(mcp::ResolveMcpToolMode(policy_of(operator_slice, preset, false), "gh",
                                  "mcp__gh__get_issue") == PermissionMode::AlwaysDeny);
    // The operator reads where the deciding rule is written; the model only
    // what it governs.
    tools::PermissionReason why;
    mcp::ResolveMcpToolMode(policy_of({{"tools", {{"mcp__gh__get_issue", "deny"}}}}, nullptr, true),
                            "gh", "mcp__gh__get_issue", &why);
    CHECK(why.text == "plugins.d/mcp.json: mcp__gh__get_issue=deny");
    CHECK(why.model == "a rule denies `mcp__gh__get_issue`");
    mcp::ResolveMcpToolMode(policy_of(operator_slice, preset, true), "gh", "mcp__gh__get_issue",
                            &why);
    CHECK(why.text == "preset mcp server: gh=allow");
    CHECK(why.model == "a rule allows the `gh` server's tools");
    CHECK(policy_of(nullptr, nullptr, true).default_mode == mcp::kDefaultServerMode);
    CHECK_THROWS(policy_of({{"default", "maybe"}}, nullptr, true));
    CHECK(model->Claims("mcp__gh__get_issue"));
    CHECK_FALSE(model->Claims("bash"));
    CHECK(model->Describe(model->BuildLayer(operator_slice, preset, true).get()) ==
          "default=deny gh=allow");
    // The operator's display shows what an untrusted preset's rules resolve
    // to, tool and signal rules included, not the allows it wrote.
    const nlohmann::json untrusted = {{"servers", {{"gh", "allow"}}},
                                      {"tools", {{"mcp__gh__x", "allow"}}},
                                      {"signals", {{"ci", "allow"}}}};
    CHECK(model->Describe(
              model->BuildLayer({{"default", "deny"}, {"signals", {{"*", "ask"}}}}, untrusted, false)
                  .get()) == "default=deny gh=deny tool mcp__gh__x=deny signal *=ask signal ci=ask");
}

TEST_CASE("MCP permission model: the model's brief names tools, not config keys",
          "[permission_model][mcp]") {
    const auto model = mcp::MakeMcpPermissionModel();
    const nlohmann::json operator_slice = {{"default", "deny"},
                                           {"tools", {{"mcp__gh__get_issue", "allow"}}}};
    const nlohmann::json preset = {{"servers", {{"gh", "allow"}}}};

    const auto trusted = model->BuildLayer(operator_slice, preset, true);
    CHECK(permissions_brief::RenderModelRules(model->DescribeForModel(trusted.get())) ==
          "`mcp__*`=deny, `mcp__gh__*`=allow, `mcp__gh__get_issue`=allow");
    // An untrusted preset's server rule only narrows: deny stands.
    const auto untrusted = model->BuildLayer(operator_slice, preset, false);
    CHECK(permissions_brief::RenderModelRules(model->DescribeForModel(untrusted.get())) ==
          "`mcp__*`=deny, `mcp__gh__*`=deny, `mcp__gh__get_issue`=allow");
    // A server's transport rule is the operator's answer the preset folds
    // with, as at the gate: ask does not widen a local server's deny.
    const auto local = mcp::MakeMcpPermissionModel(
        [](std::string_view) { return std::optional<std::string>("local"); });
    const auto by_transport =
        local->BuildLayer({{"default", "allow"}, {"transport", {{"local", "deny"}}}},
                          {{"servers", {{"gh", "ask"}}}}, false);
    CHECK(permissions_brief::RenderModelRules(local->DescribeForModel(by_transport.get())) ==
          "`mcp__*`=allow, tools of local servers=deny, `mcp__gh__*`=deny");

    // The brief carries that line as written: no plugin name, no key.
    const tools::PermissionModels models{tools::BoundPermissionModel{"mcp", model, trusted}};
    const tools::ModelFacingRules rules = tools::RulesForModel(models, {"mcp__gh__get_issue"});
    CHECK(rules.spec_keys.empty());  // claimed: the model's line describes it
    const std::string brief = permissions_brief::DescribeDenied(
        tools::PermissionPolicy{}, rules.spec_keys, rules.model_rules, false);
    CAPTURE(brief);
    CHECK(brief.find("- `mcp__*`=deny, `mcp__gh__*`=allow") != std::string::npos);
    CHECK(brief.find("mcp: ") == std::string::npos);
    CHECK(brief.find("default=") == std::string::npos);
}

TEST_CASE("MCP permission model: slice keys are strict per layer", "[permission_model][mcp]") {
    // A typo'd rule silently ignored is less protection than written; and
    // each layer has its own vocabulary -- servers are a preset's choice,
    // the default and transports the operator's.
    const auto model = mcp::MakeMcpPermissionModel();
    CHECK_NOTHROW(model->BuildLayer(
        {{"default", "ask"}, {"transport", {{"local", "allow"}}}, {"tools", nlohmann::json::object()},
         {"signals", nlohmann::json::object()}},
        {{"servers", nlohmann::json::object()}, {"tools", nlohmann::json::object()},
         {"signals", nlohmann::json::object()}},
        true));
    CHECK_THROWS(model->BuildLayer({{"servers", {{"gh", "allow"}}}}, nullptr, true));
    CHECK_THROWS(model->BuildLayer(nullptr, {{"default", "allow"}}, true));
    CHECK_THROWS(model->BuildLayer({{"defualt", "ask"}}, nullptr, true));
    CHECK(model->DescribeSlice().at("path") == "permissions");
}

TEST_CASE("MCP permission model: a rule on a tool's full name beats its server's",
          "[permission_model][mcp]") {
    Fixture f;
    f.AddTool("mcp__gh__get_issue");
    f.AddTool("mcp__gh__delete_repo");
    f.AddTool("mcp__gh__list");
    const auto model = mcp::MakeMcpPermissionModel();
    auto ctx = f.Context();
    const auto resolve = [&](const tools::PermissionLayer& layer, const std::string& key) {
        return model
            ->Resolve(tools::PermissionQuery{*f.registry.Find(key), key, nlohmann::json::object(),
                                             ctx, layer.get()})
            .mode;
    };

    // The preset's layer over the operator's, as everywhere: its server rule
    // (gh=ask) answers for delete_repo over the operator's tool rule, and its
    // tool rule (list=allow) is the most specific statement of all. With no
    // preset rule, the operator's tool rule beats its default.
    const auto layer = model->BuildLayer(
        {{"default", "allow"}, {"tools", {{"mcp__gh__delete_repo", "deny"},
                                          {"mcp__gh__list", "deny"}}}},
        {{"servers", {{"gh", "ask"}}}, {"tools", {{"mcp__gh__list", "allow"}}}},
        /*preset_trusted=*/true);
    CHECK(resolve(layer, "mcp__gh__get_issue") == PermissionMode::Ask);
    CHECK(resolve(layer, "mcp__gh__delete_repo") == PermissionMode::Ask);
    CHECK(resolve(layer, "mcp__gh__list") == PermissionMode::AlwaysAllow);
    const auto operator_only = model->BuildLayer(
        {{"default", "allow"}, {"tools", {{"mcp__gh__delete_repo", "deny"}}}}, nullptr, true);
    CHECK(resolve(operator_only, "mcp__gh__get_issue") == PermissionMode::AlwaysAllow);
    CHECK(resolve(operator_only, "mcp__gh__delete_repo") == PermissionMode::AlwaysDeny);

    // An untrusted preset's tool rule only narrows the operator's.
    const auto untrusted = model->BuildLayer(
        {{"tools", {{"mcp__gh__delete_repo", "deny"}}}},
        {{"tools", {{"mcp__gh__delete_repo", "allow"}}}}, /*preset_trusted=*/false);
    CHECK(resolve(untrusted, "mcp__gh__delete_repo") == PermissionMode::AlwaysDeny);

    // ...and its server rule cannot widen the operator's transport rule either.
    const auto by_transport = model->BuildLayer(
        {{"default", "allow"}, {"transport", {{"local", "deny"}}}},
        {{"servers", {{"gh", "allow"}}}}, /*preset_trusted=*/false);
    CHECK(mcp::ResolveMcpToolMode(*static_cast<const mcp::McpPermissionPolicy*>(by_transport.get()),
                                  "gh", "mcp__gh__get_issue", nullptr, "local") ==
          PermissionMode::AlwaysDeny);
}

// --- non-tool subjects (ToolExecutor::CheckSubject) -----------------------------

namespace {

tools::SubjectCheck Thing(std::string key = "x",
                                        PermissionMode fallback = PermissionMode::Ask) {
    return {"fake", tools::PermissionSubject{"thing", std::move(key)}, "thing x", fallback};
}

}  // namespace

TEST_CASE("CheckSubject: the owner's model decides, no rule leaves the caller's default",
          "[permission_model][subject]") {
    Fixture f;
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{});
    UnreachablePermissionChecker checker;
    auto ctx = f.Context();
    tools::ToolExecutor allow(f.registry, checker, AskAll(),
                              tools::PermissionModels{Bound(model, {PermissionMode::AlwaysAllow})},
                              PermissionRunMode::Normal);
    CHECK(allow.CheckSubject(Thing(), ctx).allowed);
    tools::ToolExecutor deny(f.registry, checker, AskAll(),
                             tools::PermissionModels{Bound(model, {PermissionMode::AlwaysDeny})},
                             PermissionRunMode::Normal);
    CHECK_FALSE(deny.CheckSubject(Thing(), ctx).allowed);
    // Another kind: no rule, so the default decides (allow here, no prompt).
    auto other = Thing();
    other.subject.kind = "other";
    other.default_mode = PermissionMode::AlwaysAllow;
    CHECK(deny.CheckSubject(other, ctx).allowed);
    // Only the OWNER's model is consulted: a subject claiming another owner
    // gets the default, not "fake"'s rule.
    auto foreign = Thing("x", PermissionMode::AlwaysDeny);
    foreign.owner = "someone-else";
    CHECK_FALSE(allow.CheckSubject(foreign, ctx).allowed);
    CHECK_FALSE(checker.called);
}

TEST_CASE("CheckSubject: a throwing model denies", "[permission_model][subject]") {
    Fixture f;
    auto model = std::make_shared<FakeModel>(std::set<std::string>{});
    UnreachablePermissionChecker checker;
    auto ctx = f.Context();
    const tools::PermissionModels allows{Bound(model, {PermissionMode::AlwaysAllow})};

    model->throws = true;
    tools::ToolExecutor broken(f.registry, checker, AskAll(), allows, PermissionRunMode::Bypass);
    const auto failed = broken.CheckSubject(Thing(), ctx);
    CHECK_FALSE(failed.allowed);  // Bypass only washes Ask
    CHECK(failed.why == "permission model 'fake' failed: boom");
    CHECK_FALSE(checker.called);
}

TEST_CASE("CheckSubject: an Ask prompts once; the grant answers later checks",
          "[permission_model][subject]") {
    Fixture f;
    auto model = std::make_shared<const FakeModel>(std::set<std::string>{});
    GrantingPermissionChecker checker;
    auto ctx = f.Context();
    tools::ToolExecutor executor(f.registry, checker, AskAll(),
                                 tools::PermissionModels{Bound(model, {PermissionMode::Ask})},
                                 PermissionRunMode::Normal);
    CHECK(executor.CheckSubject(Thing(), ctx).allowed);
    REQUIRE(checker.seen.size() == 1);
    CHECK(checker.seen[0].tool_name == "fake:thing");
    REQUIRE(checker.seen[0].disclosure.grants.size() == 1);
    CHECK(checker.seen[0].disclosure.grants[0].key == "fake:thing:x");
    CHECK(executor.CheckSubject(Thing(), ctx).allowed);
    CHECK(checker.seen.size() == 1);  // answered by the grant, no second prompt

    AlwaysDenyPermissionChecker denier;
    tools::ToolExecutor denied(f.registry, denier, AskAll(),
                               tools::PermissionModels{Bound(model, {PermissionMode::Ask})},
                               PermissionRunMode::Normal);
    CHECK_FALSE(denied.CheckSubject(Thing(), ctx).allowed);
    tools::ToolExecutor allow_only(f.registry, denier, AskAll(),
                                   tools::PermissionModels{Bound(model, {PermissionMode::Ask})},
                                   PermissionRunMode::AllowOnly);
    CHECK_FALSE(allow_only.CheckSubject(Thing(), ctx).allowed);
    CHECK(denier.seen.size() == 1);  // allow-only denied without asking
}

TEST_CASE("the mcp model gates channel signals by key, channel, then wildcard",
          "[permission_model][subject][mcp]") {
    const auto model = mcp::MakeMcpPermissionModel();
    const auto layer = model->BuildLayer(
        {{"signals", {{"ci", "ask"}, {"*", "deny"}}}},
        {{"signals", {{"ci/build.completed", "allow"}}}}, /*preset_trusted=*/true);
    const auto mode = [&](const std::string& key) -> std::optional<PermissionMode> {
        const tools::PermissionSubject subject{"signal", key};
        const auto answer = model->ResolveSubject(tools::SubjectQuery{subject, layer.get()});
        return answer ? std::optional<PermissionMode>(answer->mode) : std::nullopt;
    };
    CHECK(mode("ci/build.completed") == PermissionMode::AlwaysAllow);
    CHECK(mode("ci/build.failed") == PermissionMode::Ask);
    CHECK(mode("pager/alert") == PermissionMode::AlwaysDeny);

    // A trusted preset's rule replaces the operator's for the same key.
    const auto replaced = model->BuildLayer({{"signals", {{"ci", "deny"}}}},
                                            {{"signals", {{"ci", "allow"}}}},
                                            /*preset_trusted=*/true);
    const tools::PermissionSubject ci_x{"signal", "ci/x"};
    CHECK(model->ResolveSubject(tools::SubjectQuery{ci_x, replaced.get()})->mode ==
          PermissionMode::AlwaysAllow);

    // No signal rules at all: no answer (delivered, the subscription consented).
    const auto bare = model->BuildLayer(nullptr, nullptr, true);
    const tools::PermissionSubject subject{"signal", "ci/x"};
    CHECK_FALSE(model->ResolveSubject(tools::SubjectQuery{subject, bare.get()}).has_value());

    // A project preset may only narrow the operator's rule for a key.
    const auto narrowed = model->BuildLayer({{"signals", {{"ci", "deny"}}}},
                                            {{"signals", {{"ci", "allow"}}}},
                                            /*preset_trusted=*/false);
    const tools::PermissionSubject ci{"signal", "ci/x"};
    CHECK(model->ResolveSubject(tools::SubjectQuery{ci, narrowed.get()})->mode ==
          PermissionMode::AlwaysDeny);

    // ...against whichever operator rule governs the signal, not only one
    // written under the same key: a more specific preset key used to win
    // outright over the operator's wildcard.
    const auto specific = model->BuildLayer({{"signals", {{"*", "deny"}}}},
                                            {{"signals", {{"ci/build.completed", "allow"}}}},
                                            /*preset_trusted=*/false);
    const tools::PermissionSubject build{"signal", "ci/build.completed"};
    CHECK(model->ResolveSubject(tools::SubjectQuery{build, specific.get()})->mode ==
          PermissionMode::AlwaysDeny);
    // And a preset wildcard still narrows the operator's channel allow.
    const auto wildcard = model->BuildLayer({{"signals", {{"ci", "allow"}}}},
                                            {{"signals", {{"*", "deny"}}}},
                                            /*preset_trusted=*/false);
    CHECK(model->ResolveSubject(tools::SubjectQuery{ci, wildcard.get()})->mode ==
          PermissionMode::AlwaysDeny);
}

TEST_CASE("the mcp model's transport default splits local and remote servers",
          "[permission_model][mcp]") {
    Fixture f;
    f.AddTool("mcp__gh__get");
    f.AddTool("mcp__fs__read");
    const auto model = mcp::MakeMcpPermissionModel([](std::string_view server) {
        return std::optional<std::string>(server == "fs" ? "local" : "remote");
    });
    const auto layer = model->BuildLayer(
        {{"default", "ask"}, {"transport", {{"local", "allow"}, {"remote", "deny"}}}},
        {{"servers", {{"gh", "ask"}}}}, /*preset_trusted=*/true);
    auto ctx = f.Context();
    const auto resolve = [&](const std::string& key) {
        return model
            ->Resolve(tools::PermissionQuery{*f.registry.Find(key), key, nlohmann::json::object(),
                                             ctx, layer.get()})
            .mode;
    };
    CHECK(resolve("mcp__fs__read") == PermissionMode::AlwaysAllow);  // local
    CHECK(resolve("mcp__gh__get") == PermissionMode::Ask);           // the server rule beats remote
    CHECK_THROWS(model->BuildLayer({{"transport", {{"lan", "allow"}}}}, nullptr, true));
}

TEST_CASE("PermissionModel: a by-name dry run hands the model the tool's plugin state",
          "[permission_model]") {
    // /permissions check explains by name, outside a turn: the state the
    // live gate passes (what the preset bound for the plugin that registered
    // the tool, and the whole map for another plugin's contract) must reach
    // the model there too, or a rule that reads it answers differently from
    // the real gate.
    class SliceModel final : public tools::PermissionModel {
    public:
        bool Claims(std::string_view key) const override { return key == "fetch"; }
        tools::PermissionLayer BuildLayer(const nlohmann::json&, const nlohmann::json&,
                                          bool) const override {
            return nullptr;
        }
        tools::PermissionAnswer Resolve(const tools::PermissionQuery& query) const override {
            const auto* state = static_cast<const nlohmann::json*>(query.ctx.preset_state);
            const bool open = state != nullptr && query.ctx.preset_states != nullptr &&
                              state->value("open", false);
            return {open ? PermissionMode::AlwaysAllow : PermissionMode::AlwaysDeny, "slice", {}};
        }
    };
    tools::ToolRegistry registry;
    registry.SetAttribution("fake");
    registry.Register(std::make_unique<FakeTool>("fetch"));
    registry.ClearAttribution();
    auto model = std::make_shared<const SliceModel>();
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(registry, checker, AskAll(),
                                 tools::PermissionModels{{"fake", model, nullptr}},
                                 PermissionRunMode::Normal);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    config::PresetStates states;
    states["fake"] = std::make_shared<const nlohmann::json>(nlohmann::json{{"open", true}});
    states["other"] = std::make_shared<const nlohmann::json>(nlohmann::json{{"open", false}});
    const auto with_slice = executor.Explain(std::string("fetch"), nlohmann::json::object(), ctx,
                                             nullptr, &states);
    REQUIRE(with_slice.has_value());
    CHECK(with_slice->mode == PermissionMode::AlwaysAllow);
    const auto without = executor.Explain(std::string("fetch"), nlohmann::json::object(), ctx);
    REQUIRE(without.has_value());
    CHECK(without->mode == PermissionMode::AlwaysDeny);
}

TEST_CASE("the mcp model skips comment keys and names rules that govern nothing",
          "[permission_model][mcp][regression]") {
    const auto model = mcp::MakeMcpPermissionModel([](std::string_view server) {
        return server == "fs" ? std::optional<std::string>("local") : std::nullopt;
    });
    // A "//" note inside a rule map is a comment, not a rule with a bad mode.
    CHECK_NOTHROW(model->BuildLayer(
        {{"tools", {{"//", "why fs reads are open"}, {"mcp__fs__read", "allow"}}},
         {"transport", {{"//", "note"}, {"local", "allow"}}},
         {"signals", {{"//", "note"}}}},
        {{"servers", {{"//", "note"}, {"fs", "ask"}}}}, true));
    // A server that is not configured, or a key that is no MCP tool name,
    // would be accepted and match nothing: the startup check names it.
    const auto operator_findings = model->LintSlices(
        {{"tools", {{"//", "x"}, {"mcp__fs__read", "allow"}, {"mcp__gone__x", "deny"},
                    {"read", "deny"}, {"mcp__fs__", "deny"}, {"mcp__fs__a__b", "deny"},
                    {"mcp__fs__caf\xc3\xa9", "deny"}}}},
        nullptr);
    // In key order; a tool part the manager would never register (a '__'
    // in it, or a name providers refuse) governs nothing either.
    REQUIRE(operator_findings.size() == 5);
    CHECK(operator_findings[0].find("'mcp__fs__'") != std::string::npos);  // no tool in it
    CHECK(operator_findings[0].find("not an MCP tool name") != std::string::npos);
    CHECK(operator_findings[1].find("not an MCP tool name") != std::string::npos);
    CHECK(operator_findings[2].find("not an MCP tool name") != std::string::npos);
    CHECK(operator_findings[3].find("'gone'") != std::string::npos);
    CHECK(operator_findings[4].find("not an MCP tool name") != std::string::npos);
    const auto preset_findings =
        model->LintSlices(nullptr, {{"servers", {{"fs", "ask"}, {"gh", "allow"}}}});
    REQUIRE(preset_findings.size() == 1);
    CHECK(preset_findings[0] == "server 'gh' is not configured");
}

TEST_CASE("the mcp model names signal rules no signal can match",
          "[permission_model][mcp][regression]") {
    // A signals key of the wrong shape, or naming a channel that is not
    // configured, was accepted and did nothing.
    const auto model = mcp::MakeMcpPermissionModel(
        [](std::string_view name) {
            return name == "ci" ? std::optional<std::string>("remote") : std::nullopt;
        },
        [](std::string_view name) { return name == "ci"; });
    const nlohmann::json signals = {
        {"//", "note"},   {"*", "ask"},     {"ci", "allow"}, {"ci/build.done", "deny"},
        {"gone", "deny"}, {"gone/x", "deny"}, {"ci/*", "deny"}, {"a/b/c", "deny"},
        {"CI", "deny"},   {"/x", "deny"},   {"ci/", "deny"}};
    const auto check = [](const std::vector<std::string>& findings) {
        // nlohmann orders keys: "/x", "CI", "a/b/c", "ci/", "ci/*", "gone", "gone/x".
        REQUIRE(findings.size() == 7);
        for (const char* key : {"/x", "CI", "a/b/c", "ci/", "ci/*"}) {
            CHECK(std::count(findings.begin(), findings.end(),
                             "signal rule '" + std::string(key) +
                                 "' is not <channel>/<signal>, <channel> or *") == 1);
        }
        CHECK(findings[5] == "signal rule 'gone' names 'gone', which is not a configured channel");
        CHECK(findings[6] ==
              "signal rule 'gone/x' names 'gone', which is not a configured channel");
    };
    check(model->LintSlices({{"signals", signals}}, nullptr));
    check(model->LintSlices(nullptr, {{"signals", signals}}));
}

TEST_CASE("the mcp lint tells channels and tool servers apart",
          "[permission_model][mcp][regression]") {
    // Channels and servers share the locality lookup, which answers for both:
    // a rule naming the tool server `fs` passed the lint and governs no signal.
    // So does a channel skipped for colliding with a server (absent from the
    // channel set, its name answered by the server's locality).
    const auto locality = [](std::string_view name) -> std::optional<std::string> {
        if (name == "ci" || name == "fs") return std::string("local");
        return std::nullopt;
    };
    const nlohmann::json signals = {{"ci", "allow"}, {"fs", "deny"}, {"fs/changed", "deny"}};
    const auto model =
        mcp::MakeMcpPermissionModel(locality, [](std::string_view name) { return name == "ci"; });
    for (const auto& findings : {model->LintSlices({{"signals", signals}}, nullptr),
                                 model->LintSlices(nullptr, {{"signals", signals}})}) {
        REQUIRE(findings.size() == 2);
        CHECK(findings[0] == "signal rule 'fs' names 'fs', which is not a configured channel");
        CHECK(findings[1] ==
              "signal rule 'fs/changed' names 'fs', which is not a configured channel");
    }
    // The other way round: a channel registers no tools, so a tool or server
    // rule naming one governs nothing.
    const auto tool_findings =
        model->LintSlices({{"tools", {{"mcp__ci__run", "allow"}, {"mcp__fs__read", "allow"}}}},
                          nullptr);
    REQUIRE(tool_findings.size() == 1);
    CHECK(tool_findings[0].find("'ci'") != std::string::npos);
    const auto server_findings =
        model->LintSlices(nullptr, {{"servers", {{"ci", "allow"}, {"fs", "allow"}}}});
    REQUIRE(server_findings.size() == 1);
    CHECK(server_findings[0] == "server 'ci' is not configured");
    // With no channel set the lint checks only a key's shape.
    CHECK(mcp::MakeMcpPermissionModel(locality)
              ->LintSlices({{"signals", {{"gone", "deny"}, {"ci/*", "deny"}}}}, nullptr)
              .size() == 1);
}
