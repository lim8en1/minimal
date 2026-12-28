// The subagents plugin's own pieces, without sessions: its config and a
// preset's allow-list, the spawn tree's limits, the spawn tool's definition
// builder (the allow-list, the default line, node contracts in the listing),
// the tool's input checks and disclosure against a scripted child-session
// service, and /subagent-model's storage. The spawn paths end to end -- real
// sessions through core.child_sessions -- are subagent_test.cpp's.

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "../plugins/server/node/contract_service.hpp"
#include "../plugins/server/node/schema_cache.hpp"
#include "../plugins/server/subagents/model_choices.hpp"
#include "../plugins/server/subagents/spawn_permission_model.hpp"
#include "../plugins/server/subagents/spawn_tool.hpp"
#include "../plugins/server/subagents/spawn_tree.hpp"
#include "../plugins/server/subagents/subagents_config.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/child_session_service.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "temp_dir.hpp"

using namespace minimal;
using Catch::Matchers::ContainsSubstring;

namespace {

struct TempConfigDir {
    testing::TempDir tempdir;
    std::filesystem::path dir = tempdir.path();

    TempConfigDir() { std::filesystem::create_directories(dir / "agents"); }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    void WriteDefaults() const {
        Write("providers.json",
              nlohmann::json{{"providers",
                              {{"openai-main",
                                {{"backend", "openai"},
                                 {"url", "https://api.openai.com/v1"},
                                 {"models",
                                  {{"gpt-4o-mini", nlohmann::json::object()},
                                   {"gpt-4.1", nlohmann::json::object()}}}}}}}}
                  .dump());
        Write("settings.json", nlohmann::json{{"default_model", "openai-main/gpt-4o-mini"}}.dump());
        Write("agents/build.md",
              "---\nname: build\nmodel: openai-main/gpt-4o-mini\n---\nYou are a build agent.\n");
    }
};

// A registry resolving with the plugin's builder, as the loader registers it.
struct BuilderFixture {
    TempConfigDir config;
    plugins::ServiceRegistry services;
    std::unique_ptr<node::ContractService> contracts =
        node::MakeContractService(std::make_shared<node::SchemaCache>());
    agent::PresetExtensionRegistry extensions;
    std::unique_ptr<agent::AgentPresetRegistry> registry;

    BuilderFixture() { config.WriteDefaults(); }

    void Build(bool with_node = true) {
        if (with_node) services.Provide(std::string(node::kContractServiceName), contracts.get());
        extensions.AddDefinitionBuilder(subagents::kSpawnToolName,
                                        subagents::MakeSpawnDefinitionBuilder(&services));
        registry = std::make_unique<agent::AgentPresetRegistry>(
            config.dir, config::LoadSettingsConfig(config.dir / "settings.json"));
        registry->SetExtensions(&extensions);
    }

    llm::ToolDefinition Definition(const std::string& preset) {
        return registry->Resolve(preset).tool_definition_overrides.at(subagents::kSpawnToolName);
    }
};

// core.child_sessions, scripted: records what the tool asked for and answers
// as told, running the callbacks the way core does (prepare, then on_started
// and on_finished for a started child).
class ScriptedChildSessions final : public agent::ChildSessionService {
public:
    agent::ChildStart Start(agent::ChildSpec spec) override {
        ++starts;
        last_task = spec.task;
        last_withheld = spec.withheld_tools;
        last_model = spec.model;
        last_fallback = spec.fallback_model;
        if (refuse != agent::ChildStartError::kNone) {
            agent::ChildStart start;
            start.error = refuse;
            start.preset_key = plan_key;
            start.detail = refuse_detail;
            return start;
        }
        if (spec.prepare) {
            agent::AgentPreset preset = plan_preset;
            if (std::string refusal = spec.prepare(agent::ChildPlan{plan_key, preset, plan_turns},
                                                   spec.task);
                !refusal.empty()) {
                agent::ChildStart start;
                start.error = agent::ChildStartError::kRefused;
                start.preset_key = plan_key;
                start.detail = std::move(refusal);
                return start;
            }
        }
        seeded_task = spec.task;
        agent::ChildStart start;
        start.child_id = "child-" + std::to_string(starts);
        start.preset_key = plan_key;
        if (spec.on_started) spec.on_started(start.child_id);
        if (spec.on_finished && outcome) spec.on_finished(*outcome);
        return start;
    }
    void Terminate(const std::string& child_id) override { terminated.push_back(child_id); }

    // What the plan says the child is.
    std::string plan_key = "worker";
    agent::AgentPreset plan_preset;
    std::optional<int> plan_turns;
    // Refuse every start like this, or start and finish with `outcome`.
    agent::ChildStartError refuse = agent::ChildStartError::kNone;
    std::string refuse_detail;
    std::optional<agent::ChildOutcome> outcome;

    int starts = 0;
    std::string last_task;
    std::string seeded_task;
    std::vector<std::string> last_withheld;
    std::optional<common::ModelRef> last_model;
    std::optional<common::ModelRef> last_fallback;
    std::vector<std::string> terminated;
};

struct ToolFixture {
    plugins::ServiceRegistry services;
    ScriptedChildSessions children;
    std::unique_ptr<node::ContractService> contracts =
        node::MakeContractService(std::make_shared<node::SchemaCache>());
    std::shared_ptr<common::LiveValue<subagents::SubagentsConfig>> config =
        std::make_shared<common::LiveValue<subagents::SubagentsConfig>>(
            subagents::SubagentsConfig{});
    std::shared_ptr<subagents::SpawnTree> tree = std::make_shared<subagents::SpawnTree>();
    std::shared_ptr<subagents::ModelChoices> choices =
        std::make_shared<subagents::ModelChoices>(nullptr);
    std::unique_ptr<tools::Tool> tool;
    tools::ToolContext ctx{common::DefaultLogger()};

    explicit ToolFixture(bool with_children = true) {
        if (with_children) {
            services.Provide(agent::kChildSessionServiceName,
                             static_cast<agent::ChildSessionService*>(&children));
        }
        services.Provide(std::string(node::kContractServiceName), contracts.get());
        subagents::SpawnDeps deps;
        deps.services = &services;
        deps.config = config;
        deps.tree = tree;
        deps.choices = choices;
        deps.system_prefix = "PREFIX";
        tool = subagents::MakeSpawnTool(std::move(deps));
        ctx.session_id = "parent";
        ctx.tool_use_id = "tu-1";
        // A finished child: the blocking wait returns at once.
        agent::ChildOutcome done;
        done.stop_reason = llm::StopReason::EndTurn;
        done.final_text = "the child's report";
        children.outcome = done;
    }

    tools::ToolResult Run(const nlohmann::json& input) { return tool->execute(input, ctx); }
};

}  // namespace

// --- config -------------------------------------------------------------------------

TEST_CASE("subagents config: defaults, and every field read", "[subagents][config]") {
    const auto defaults = subagents::ParseSubagentsConfig(nlohmann::json::object());
    CHECK(defaults.max_concurrent == 4);
    CHECK(defaults.max_depth == 1);
    CHECK(defaults.max_per_run == 8);
    CHECK_FALSE(defaults.default_model.has_value());

    const auto set = subagents::ParseSubagentsConfig({{"max_concurrent", 2},
                                                      {"max_depth", 3},
                                                      {"max_per_run", 5},
                                                      {"default_model", "main/small"}});
    CHECK(set.max_concurrent == 2);
    CHECK(set.max_depth == 3);
    CHECK(set.max_per_run == 5);
    REQUIRE(set.default_model.has_value());
    CHECK(set.default_model->str() == "main/small");
}

TEST_CASE("subagents config: refuses what cannot be meant", "[subagents][config]") {
    // 0 used to turn spawning off; disabling the plugin does that now.
    CHECK_THROWS(subagents::ParseSubagentsConfig({{"max_concurrent", 0}}));
    CHECK_THROWS(subagents::ParseSubagentsConfig({{"max_depth", 0}}));
    CHECK_THROWS(subagents::ParseSubagentsConfig({{"max_per_run", 0}}));
    CHECK_THROWS(subagents::ParseSubagentsConfig({{"max_per_run", -1}}));
    CHECK_THROWS_WITH(subagents::ParseSubagentsConfig({{"default_model", "no-slash"}}),
                      ContainsSubstring("default_model"));
    CHECK_THROWS(subagents::ParseSubagentsConfig({{"unknown", 1}}));
}

TEST_CASE("a preset's allow-list: absent and '*' are every preset, a list is exact",
          "[subagents][config]") {
    CHECK_FALSE(subagents::AllowedOf(nlohmann::json::object()).has_value());
    CHECK_FALSE(subagents::AllowedOf({{"subagents", nlohmann::json::object()}}).has_value());
    CHECK_FALSE(subagents::AllowedOf({{"subagents", {{"allowed", {"*"}}}}}).has_value());
    CHECK(*subagents::AllowedOf({{"subagents", {{"allowed", {"plan", "build"}}}}}) ==
          std::vector<std::string>{"plan", "build"});
    const auto none = subagents::AllowedOf({{"subagents", {{"allowed", nlohmann::json::array()}}}});
    REQUIRE(none.has_value());
    CHECK(none->empty());

    CHECK_THROWS(subagents::AllowedOf({{"subagents", "build"}}));
    CHECK_THROWS(subagents::AllowedOf({{"subagents", {{"allowed", "build"}}}}));
    CHECK_THROWS(subagents::AllowedOf({{"subagents", {{"allowed", {""}}}}}));
    CHECK_THROWS(subagents::AllowedOf({{"subagents", {{"allow", {"x"}}}}}));
}

// --- the spawn permission, per target preset -----------------------------------

namespace {

// An explicit allow-list naming every preset: what a trusted preset writes to
// spawn without asking.
const nlohmann::json kAllowAll = {{"allowed", {"*"}}};

// One spawn_subagent call through the plugin's model, as core's gate asks it.
tools::PermissionAnswer SpawnVerdict(const nlohmann::json& operator_slice,
                                     const nlohmann::json& preset_slice, bool trusted,
                                     const nlohmann::json& input,
                                     const std::string& caller_preset = "lead",
                                     const nlohmann::json* allow_list = &kAllowAll) {
    const auto model = subagents::MakeSpawnPermissionModel();
    REQUIRE(model->Claims("spawn_subagent"));
    const auto layer = model->BuildLayer(operator_slice, preset_slice, trusted);
    const auto tool = subagents::MakeSpawnTool(subagents::SpawnDeps{
        .config = std::make_shared<common::LiveValue<subagents::SubagentsConfig>>(
            subagents::SubagentsConfig{})});
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.preset_key = caller_preset;
    ctx.tool_config = allow_list;  // the caller's tool_config.subagents slice
    return model->Resolve(tools::PermissionQuery{*tool, "spawn_subagent", input, ctx, layer.get()});
}

}  // namespace

TEST_CASE("the spawn model claims its tool under the plugin-qualified key too",
          "[subagents][permission]") {
    // Name resolution keys the tool "subagents.spawn_subagent" when another
    // plugin also provides spawn_subagent: unclaimed, its rules (an
    // operator's deny included) would never be asked.
    const auto model = subagents::MakeSpawnPermissionModel();
    CHECK(model->Claims("spawn_subagent"));
    CHECK(model->Claims("subagents.spawn_subagent"));
    CHECK_FALSE(model->Claims("other.spawn_subagent"));
}

TEST_CASE("a trusted preset with no allow-list asks per target; its explicit list allows",
          "[subagents][permission]") {
    // No list vouches for nothing: each start asks, naming the target.
    const auto unnamed =
        SpawnVerdict(nullptr, nullptr, true, {{"agent_preset", "build"}}, "lead", nullptr);
    CHECK(unnamed.mode == tools::PermissionMode::Ask);
    CHECK(unnamed.model_why.find("`build`") != std::string::npos);
    // A slice without `allowed` is no list either.
    const nlohmann::json empty_slice = nlohmann::json::object();
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"agent_preset", "build"}}, "lead", &empty_slice)
              .mode == tools::PermissionMode::Ask);
    // A list naming the target, or naming every preset, allows.
    const nlohmann::json named = {{"allowed", {"build"}}};
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"agent_preset", "build"}}, "lead", &named).mode ==
          tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"agent_preset", "build"}}).mode ==
          tools::PermissionMode::AlwaysAllow);
    // The operator may still allow without a list.
    CHECK(SpawnVerdict("allow", nullptr, true, {{"agent_preset", "build"}}, "lead", nullptr).mode ==
          tools::PermissionMode::AlwaysAllow);
}

TEST_CASE("spawning from a trusted preset is allowed, from a project-local one it asks",
          "[subagents][permission]") {
    // A trusted preset's allow-list is the operator's own word on what it may
    // start; a repository's preset may name children, never grant them.
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"agent_preset", "explore"}}).mode ==
          tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnVerdict(nullptr, nullptr, false, {{"agent_preset", "explore"}}).mode ==
          tools::PermissionMode::Ask);
}

TEST_CASE("the operator sets the spawn permission per target", "[subagents][permission]") {
    const nlohmann::json op = {{"targets", {{"explore", "allow"}, {"general", "ask"}}},
                               {"default", "deny"}};
    CHECK(SpawnVerdict(op, nullptr, true, {{"agent_preset", "explore"}}).mode ==
          tools::PermissionMode::AlwaysAllow);
    const auto general = SpawnVerdict(op, nullptr, true, {{"agent_preset", "general"}});
    CHECK(general.mode == tools::PermissionMode::Ask);
    CHECK(general.why.find("targets.general=ask") != std::string::npos);
    // What the model reads names no config.
    CHECK(general.model_why.find("plugins.d") == std::string::npos);
    CHECK(SpawnVerdict(op, nullptr, true, {{"agent_preset", "other"}}).mode ==
          tools::PermissionMode::AlwaysDeny);
    // An omitted target is the caller's own preset.
    CHECK(SpawnVerdict(op, nullptr, true, {{"task", "x"}}, "general").mode ==
          tools::PermissionMode::Ask);
    // The operator may grant even a project-local preset's spawn.
    CHECK(SpawnVerdict(op, nullptr, false, {{"agent_preset", "explore"}}).mode ==
          tools::PermissionMode::AlwaysAllow);
}

TEST_CASE("a trusted preset's spawn rules replace the operator's; a project-local one's only "
          "narrow",
          "[subagents][permission]") {
    const nlohmann::json op = {{"targets", {{"general", "ask"}}}};
    const nlohmann::json own = {{"targets", {{"general", "allow"}, {"explore", "deny"}}}};
    CHECK(SpawnVerdict(op, own, true, {{"agent_preset", "general"}}).mode ==
          tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnVerdict(op, own, false, {{"agent_preset", "general"}}).mode ==
          tools::PermissionMode::Ask);
    CHECK(SpawnVerdict(op, own, false, {{"agent_preset", "explore"}}).mode ==
          tools::PermissionMode::AlwaysDeny);
    // Neither a project-local default nor a mode alone widens: not past the
    // untrusted default (ask), not past an operator's deny.
    CHECK(SpawnVerdict(nullptr, {{"default", "allow"}}, false, {{"agent_preset", "x"}}).mode ==
          tools::PermissionMode::Ask);
    CHECK(SpawnVerdict(nullptr, "allow", false, {{"agent_preset", "x"}}).mode ==
          tools::PermissionMode::Ask);
    CHECK(SpawnVerdict({{"targets", {{"general", "deny"}}}}, {{"targets", {{"general", "allow"}}}},
                       false, {{"agent_preset", "general"}})
              .mode == tools::PermissionMode::AlwaysDeny);
    // Nor past its own allow-list: a target it does not name is denied.
    const nlohmann::json allowed = {{"allowed", {"explore"}}};
    CHECK(SpawnVerdict(nullptr, {{"targets", {{"general", "allow"}}}}, false,
                       {{"agent_preset", "general"}}, "lead", &allowed)
              .mode == tools::PermissionMode::AlwaysDeny);
    // A project-local default narrows like a target entry does.
    CHECK(SpawnVerdict(nullptr, {{"default", "deny"}}, false, {{"agent_preset", "x"}}).mode ==
          tools::PermissionMode::AlwaysDeny);
}

TEST_CASE("a spawn with no target preset to name asks", "[subagents][permission]") {
    // The default child is the caller's own preset; one with no key (never a
    // resolved preset's) names nothing a rule could vouch for.
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"task", "x"}}, "").mode ==
          tools::PermissionMode::Ask);
}

TEST_CASE("a malformed spawn permission slice is refused, named", "[subagents][permission]") {
    const auto model = subagents::MakeSpawnPermissionModel();
    CHECK_THROWS_WITH(model->BuildLayer({{"targets", {{"x", "maybe"}}}}, nullptr, true),
                      ContainsSubstring("targets.x"));
    CHECK_THROWS_WITH(model->BuildLayer(nullptr, {{"tragets", {}}}, true),
                      ContainsSubstring("unknown key 'tragets'"));
    CHECK_THROWS(model->BuildLayer(nlohmann::json::array({"allow"}), nullptr, true));
    // A target is a preset key: "every preset" is `default`.
    CHECK_THROWS_WITH(model->BuildLayer({{"targets", {{"*", "allow"}}}}, nullptr, true),
                      ContainsSubstring("default"));
    // A mode alone is the default.
    CHECK(SpawnVerdict("ask", nullptr, true, {{"agent_preset", "explore"}}).mode ==
          tools::PermissionMode::Ask);
}

TEST_CASE("a target the caller's allow-list does not name is denied, whatever a rule says",
          "[subagents][permission]") {
    // The tool would refuse it: nobody is asked about a spawn that cannot run.
    const nlohmann::json allowed = {{"allowed", {"explore"}}};
    const auto denied = SpawnVerdict({{"default", "ask"}, {"targets", {{"general", "allow"}}}},
                                     nullptr, true, {{"agent_preset", "general"}}, "lead",
                                     &allowed);
    CHECK(denied.mode == tools::PermissionMode::AlwaysDeny);
    CHECK(denied.model_why.find("tool_config") == std::string::npos);
    CHECK(denied.model_why.find("'general' is not one this agent may spawn") != std::string::npos);
    // A named target keeps the layering: the operator's default asks.
    CHECK(SpawnVerdict({{"default", "ask"}}, nullptr, true, {{"agent_preset", "explore"}}, "lead",
                       &allowed)
              .mode == tools::PermissionMode::Ask);
    // The default child (the caller's own preset) is checked like any other.
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"task", "x"}}, "lead", &allowed).mode ==
          tools::PermissionMode::AlwaysDeny);
    // "*" names every preset.
    const nlohmann::json star = {{"allowed", {"*"}}};
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"agent_preset", "general"}}, "lead", &star)
              .mode == tools::PermissionMode::AlwaysAllow);
}

TEST_CASE("the spawn permission is described per target, to the operator and the model",
          "[subagents][permission]") {
    const auto model = subagents::MakeSpawnPermissionModel();
    const auto layer =
        model->BuildLayer({{"targets", {{"general", "ask"}}}}, {{"targets", {{"explore", "deny"}}}},
                          true);
    CHECK(model->Describe(layer.get()) ==
          "spawn_subagent: explore=deny general=ask, other listed presets=allow");
    const auto rules = model->DescribeForModel(layer.get());
    // The /config field: the slice whole, documented as layered.
    const auto field = model->DescribeSlice();
    CHECK(field.at("path") == "permissions");
    CHECK(field.at("doc").get<std::string>().find("only narrows") != std::string::npos);
    REQUIRE(rules.entries.size() == 2);
    CHECK(rules.entries[0].subject == "`explore`");
    CHECK(rules.entries[0].mode == tools::PermissionMode::AlwaysDeny);
    CHECK(rules.entries[1].subject == "`general`");
    CHECK(rules.entries[1].mode == tools::PermissionMode::Ask);
}

// --- the spawn tree ---------------------------------------------------------------

TEST_CASE("the spawn tree: depth, per-parent and per-run limits", "[subagents][tree]") {
    subagents::SpawnTree tree;
    subagents::SubagentsConfig limits;
    limits.max_concurrent = 2;
    limits.max_depth = 2;
    limits.max_per_run = 3;

    auto a = tree.Admit("root", limits);
    REQUIRE(a.ticket);
    CHECK(a.depth == 1);
    tree.Started(a.ticket, "a");
    auto b = tree.Admit("root", limits);
    REQUIRE(b.ticket);
    tree.Started(b.ticket, "b");
    // Two children of root already: the per-parent limit.
    const auto refused = tree.Admit("root", limits);
    CHECK_FALSE(refused.ticket);
    CHECK_THAT(refused.refusal, ContainsSubstring("2 concurrent"));

    // A grandchild is depth 2, and counts toward root's run.
    auto c = tree.Admit("a", limits);
    REQUIRE(c.ticket);
    CHECK(c.depth == 2);
    tree.Started(c.ticket, "c");
    CHECK(tree.DepthOf("c") == 2);
    // Three live under root: the per-run limit, though "b" has room of its own.
    const auto over_run = tree.Admit("b", limits);
    CHECK_FALSE(over_run.ticket);
    CHECK_THAT(over_run.refusal, ContainsSubstring("3 running at once"));
    // A depth-2 child spawns nothing at max_depth 2.
    const auto too_deep = tree.Admit("c", limits);
    CHECK_FALSE(too_deep.ticket);
    CHECK(too_deep.refusal == "a subagent at this depth cannot spawn subagents");

    CHECK(tree.LiveUnderRootForTesting("root") == 3);
    // Releasing frees the slots, once: a second release changes nothing.
    tree.Release(c.ticket);
    tree.Release(c.ticket);
    CHECK(tree.LiveForTesting() == 2);
    CHECK(tree.LiveUnderRootForTesting("root") == 2);
    // A finished child keeps its place while its session lives: a person may
    // go on in its tab, and it still spawns nothing at max_depth 2.
    CHECK(tree.DepthOf("c") == 2);
    CHECK_FALSE(tree.Admit("c", limits).ticket);
    // Its session ending is what drops it.
    tree.Forget("c");
    CHECK(tree.DepthOf("c") == 0);
    CHECK(tree.Admit("b", limits).ticket);
    CHECK(tree.LiveUnderRootForTesting("root") == 3);
}

TEST_CASE("the spawn tree: at max_depth 1 a child spawns nothing, and the per-run cap is off",
          "[subagents][tree]") {
    subagents::SpawnTree tree;
    subagents::SubagentsConfig limits;
    limits.max_concurrent = 10;
    limits.max_per_run = 1;  // ignored while max_depth is 1
    auto a = tree.Admit("root", limits);
    REQUIRE(a.ticket);
    tree.Started(a.ticket, "a");
    CHECK(tree.Admit("root", limits).ticket);
    const auto nested = tree.Admit("a", limits);
    CHECK_FALSE(nested.ticket);
    CHECK(nested.refusal == "a subagent cannot spawn subagents");
}

TEST_CASE("the spawn tree: a child that ends before its start is announced never enters it",
          "[subagents][tree]") {
    // Its tab closed during the start: the session-ended Forget runs before
    // Started. A late Started must not re-enter it, or its node (and depth)
    // would outlive the session for good.
    subagents::SpawnTree tree;
    subagents::SubagentsConfig limits;
    limits.max_concurrent = 10;
    auto a = tree.Admit("root", limits);
    REQUIRE(a.ticket);
    tree.Forget("a");
    tree.Started(a.ticket, "a");
    CHECK_FALSE(tree.KnowsForTesting("a"));
    CHECK(tree.DepthOf("a") == 0);
    tree.Release(a.ticket);
    CHECK(tree.LiveForTesting() == 0);

    // Once nothing is pending a start, a Forget for an unknown session
    // remembers nothing: a later child reusing nothing of it starts normally.
    tree.Forget("unrelated");
    auto b = tree.Admit("root", limits);
    REQUIRE(b.ticket);
    tree.Started(b.ticket, "unrelated");
    CHECK(tree.KnowsForTesting("unrelated"));
}

// --- the definition builder ---------------------------------------------------------

TEST_CASE("the spawn builder names the default, lists spawnable presets (hidden included), and "
          "enums them",
          "[subagents][builder]") {
    BuilderFixture fx;
    fx.config.Write("agents/researcher.md",
                    "---\nname: researcher\ndescription: Deep research.\nmodel: "
                    "openai-main/gpt-4.1\n---\nbody\n");
    // hidden and mode:subagent presets are NOT picker-listed but ARE spawnable.
    fx.config.Write("agents/secret.md",
                    "---\nname: secret\ndescription: Hidden worker.\nmodel: "
                    "openai-main/gpt-4.1\nhidden: true\n---\nbody\n");
    fx.Build();

    const auto def = fx.Definition("build");
    CHECK(def.description.find("Default subagent preset: `build`") != std::string::npos);
    CHECK(def.description.find("- `researcher` (Deep research.)") != std::string::npos);
    CHECK(def.description.find("- `secret` (Hidden worker.)") != std::string::npos);
    REQUIRE(def.input_schema["properties"]["agent_preset"].contains("enum"));
    CHECK(def.input_schema["properties"]["agent_preset"]["enum"] ==
          nlohmann::json::array({"build", "researcher", "secret"}));
    CHECK(def.input_schema["required"] == nlohmann::json::array({"task"}));
    const std::string text = def.input_schema["properties"]["agent_preset"]["description"];
    CHECK(text.find("Omitted: your own preset.") != std::string::npos);
}

TEST_CASE("the spawn builder filters by tool_config.subagents.allowed", "[subagents][builder]") {
    BuilderFixture fx;
    fx.config.Write("agents/researcher.md",
                    "---\nname: researcher\ndescription: Deep research.\nmodel: "
                    "openai-main/gpt-4.1\n---\nbody\n");

    SECTION("the allow-list filters both the listing and the enum") {
        fx.config.Write("agents/build.md",
                        "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                        "tool_config: {subagents: {allowed: [researcher]}}\n---\nYou are a "
                        "build agent.\n");
        fx.Build();
        const auto def = fx.Definition("build");
        CHECK(def.description.find("- `researcher` (Deep research.)") != std::string::npos);
        CHECK(def.description.find("`build`") == std::string::npos);
        CHECK(def.input_schema["properties"]["agent_preset"]["enum"] ==
              nlohmann::json::array({"researcher"}));
    }

    SECTION("its own preset not allowed: no default line, and agent_preset required") {
        fx.config.Write("agents/build.md",
                        "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                        "tool_config: {subagents: {allowed: [researcher]}}\n---\nbody\n");
        fx.Build();
        const auto def = fx.Definition("build");
        CHECK(def.description.find("Default subagent preset") == std::string::npos);
        CHECK(def.input_schema["required"] == nlohmann::json::array({"task", "agent_preset"}));
        const std::string text = def.input_schema["properties"]["agent_preset"]["description"];
        CHECK(text.find("Omitted") == std::string::npos);
        CHECK(text.find("one of those listed") != std::string::npos);
    }

    SECTION("an empty allow-list withholds the tool") {
        fx.config.Write("agents/build.md",
                        "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                        "tool_config: {subagents: {allowed: []}}\n---\nbody\n");
        fx.Build();
        CHECK(fx.Definition("build").name.empty());
    }

    SECTION("a malformed slice fails the preset's resolve, named") {
        fx.config.Write("agents/build.md",
                        "---\nname: build\nmodel: openai-main/gpt-4o-mini\n"
                        "tool_config: {subagents: {allowed: researcher}}\n---\nbody\n");
        fx.Build();
        CHECK_THROWS_WITH(fx.registry->Resolve("build"),
                          ContainsSubstring("tool_config.subagents.allowed"));
    }
}

TEST_CASE("the spawn builder lists a node preset's input and output schemas",
          "[subagents][builder][node]") {
    BuilderFixture fx;
    fx.config.Write("agents/review-node.md",
                    "---\nname: review-node\ndescription: Reviews one file.\nmodel: "
                    "openai-main/gpt-4.1\ntool_config:\n  node:\n    input_schema: {type: object, "
                    "required: [path], properties: {path: {type: string}}}\n    output_schema: "
                    "{type: object, properties: {ok: {type: boolean}}}\n---\nbody\n");

    SECTION("with the node plugin loaded") {
        fx.Build();
        const auto def = fx.Definition("build");
        CHECK_THAT(def.description,
                   ContainsSubstring("- `review-node` (Reviews one file.)\n  input schema: "));
        CHECK_THAT(def.description, ContainsSubstring("\"required\":[\"path\"]"));
        CHECK_THAT(def.description, ContainsSubstring("output schema: "));
        CHECK(def.input_schema["properties"].contains("input"));
    }

    SECTION("without it, no preset is a node: plain listing") {
        fx.Build(/*with_node=*/false);
        const auto def = fx.Definition("build");
        CHECK(def.description.find("input schema") == std::string::npos);
        CHECK(def.description.find("- `review-node` (Reviews one file.)") != std::string::npos);
    }
}

TEST_CASE("the spawn builder's schema listing stops at its budget, and says how to get the rest",
          "[subagents][builder][node]") {
    BuilderFixture fx;
    // One schema far past the listing budget.
    nlohmann::json big = {{"type", "object"}, {"properties", nlohmann::json::object()}};
    for (int i = 0; i < 400; ++i) {
        big["properties"]["field_number_" + std::to_string(i)] = {{"type", "string"}};
    }
    REQUIRE(big.dump().size() > subagents::kSchemaListingBytes);
    fx.config.Write("agents/big-node.md", "---\nname: big-node\nmodel: openai-main/gpt-4.1\n"
                                          "tool_config:\n  node:\n    input_schema: " +
                                              big.dump() + "\n---\nbody\n");
    fx.Build();
    const auto def = fx.Definition("build");
    CHECK(def.description.find("field_number_399") == std::string::npos);
    CHECK_THAT(def.description,
               ContainsSubstring("- `big-node`\n  takes JSON `input` (its schema is not listed"));
}

// --- the tool, against a scripted child-session service ---------------------------

TEST_CASE("spawn_subagent validates its input before anything starts", "[subagents][tool]") {
    ToolFixture fx;
    CHECK(fx.Run(nlohmann::json::object()).is_error);
    CHECK(fx.Run({{"task", 42}}).is_error);
    CHECK(fx.Run({{"task", "   \n"}}).is_error);
    CHECK(fx.Run({{"task", "x"}, {"blocking", "yes"}}).is_error);
    CHECK(fx.Run({{"task", "x"}, {"max_turns", -1}}).is_error);
    CHECK(fx.Run({{"task", "x"}, {"max_turns", 1.5}}).is_error);
    CHECK(fx.Run({{"task", "x"}, {"agent_preset", 3}}).is_error);
    CHECK(fx.Run({{"task", "x"}, {"model", 3}}).is_error);
    CHECK(fx.Run({{"task", "x"}, {"model", "no-slash"}}).is_error);
    CHECK(fx.Run({{"task", "x"}, {"input", "not an object"}}).is_error);
    CHECK(fx.children.starts == 0);
    CHECK(fx.tree->LiveForTesting() == 0);
}

TEST_CASE("spawn_subagent without core.child_sessions says subagents are unavailable",
          "[subagents][tool]") {
    ToolFixture fx(/*with_children=*/false);
    const auto result = fx.Run({{"task", "x"}});
    CHECK(result.is_error);
    CHECK_THAT(result.content_text, ContainsSubstring("not available"));
}

TEST_CASE("spawn_subagent hands core the child it means, and words the answer",
          "[subagents][tool]") {
    ToolFixture fx;
    fx.choices->Set("parent", common::SplitModelRef("main/chosen"));
    fx.config->Set(subagents::SubagentsConfig{.default_model = common::SplitModelRef("main/def")});

    auto result = fx.Run({{"task", "do it"}, {"max_turns", 7}});
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "the child's report");
    // The /subagent-model choice rides as the explicit model, default_model
    // as the fallback core applies only when the preset declares none.
    REQUIRE(fx.children.last_model.has_value());
    CHECK(fx.children.last_model->str() == "main/chosen");
    REQUIRE(fx.children.last_fallback.has_value());
    CHECK(fx.children.last_fallback->str() == "main/def");
    // max_depth 1: the child is never offered the tool.
    CHECK(fx.children.last_withheld == std::vector<std::string>{"spawn_subagent"});
    // Finished: no longer counted.
    CHECK(fx.tree->LiveForTesting() == 0);

    // The call's own model wins over the session's choice.
    (void)fx.Run({{"task", "do it"}, {"model", "other/llama-3-70b-instruct"}});
    REQUIRE(fx.children.last_model.has_value());
    CHECK(fx.children.last_model->str() == "other/llama-3-70b-instruct");

    // A child that stopped with nothing to say must not read like success.
    fx.children.outcome->final_text.clear();
    CHECK(fx.Run({{"task", "do it"}}).is_error);
}

TEST_CASE("spawn_subagent words each refusal core reports", "[subagents][tool]") {
    ToolFixture fx;
    fx.children.plan_key = "child";

    fx.children.refuse = agent::ChildStartError::kSourceUnavailable;
    fx.children.refuse_detail = "broken";
    auto result = fx.Run({{"task", "x"}, {"agent_preset", "child"}});
    CHECK(result.is_error);
    CHECK_THAT(result.content_text,
               ContainsSubstring("subagent preset 'child' needs 'broken', which is not available"));

    fx.children.refuse = agent::ChildStartError::kUnavailable;
    result = fx.Run({{"task", "x"}, {"agent_preset", "child"}, {"model", "main/ghost"}});
    CHECK_THAT(result.content_text,
               ContainsSubstring("could not start a subagent with agent preset 'child' and model "
                                 "'main/ghost' -- omit `model`"));

    fx.children.refuse = agent::ChildStartError::kParentGone;
    CHECK_THAT(fx.Run({{"task", "x"}}).content_text, ContainsSubstring("parent session is gone"));
    // Every refusal gave its admission back.
    CHECK(fx.tree->LiveForTesting() == 0);
}

TEST_CASE("spawn_subagent's allow-list refuses a preset the schema never offers",
          "[subagents][tool]") {
    ToolFixture fx;
    const nlohmann::json slice = {{"allowed", {"reader"}}};
    fx.ctx.tool_config = &slice;
    fx.children.plan_key = "parent-own";

    auto result = fx.Run({{"task", "x"}, {"agent_preset", "writer"}});
    CHECK(result.is_error);
    CHECK_THAT(result.content_text, ContainsSubstring("'writer' is not one this agent may spawn"));
    CHECK(fx.children.starts == 0);  // refused before anything was asked of core

    // The default (the parent's own preset) is checked once core names it.
    result = fx.Run({{"task", "x"}});
    CHECK(result.is_error);
    CHECK_THAT(result.content_text, ContainsSubstring("'parent-own' is not one"));

    fx.children.plan_key = "reader";
    CHECK_FALSE(fx.Run({{"task", "x"}, {"agent_preset", "reader"}}).is_error);
}

TEST_CASE("spawn_subagent seeds a node preset with its checked JSON input",
          "[subagents][tool][node]") {
    ToolFixture fx;
    fx.children.plan_preset.tool_config = {
        {"node",
         {{"input_schema",
           {{"type", "object"},
            {"required", {"path"}},
            {"properties", {{"path", {{"type", "string"}}}}}}}}}};

    SECTION("no input: refused, quoting the schema") {
        const auto result = fx.Run({{"task", "review it"}});
        CHECK(result.is_error);
        CHECK_THAT(result.content_text, ContainsSubstring("takes JSON input"));
        CHECK_THAT(result.content_text, ContainsSubstring("\"required\":[\"path\"]"));
        CHECK(fx.tree->LiveForTesting() == 0);
    }
    SECTION("an input breaking the schema: refused with the violations") {
        const auto result = fx.Run({{"task", "review it"}, {"input", {{"path", 3}}}});
        CHECK(result.is_error);
        CHECK_THAT(result.content_text, ContainsSubstring("does not match"));
        CHECK_THAT(result.content_text, ContainsSubstring("/path"));
    }
    SECTION("a valid input is the seed, alone") {
        const auto result = fx.Run({{"task", "review it"}, {"input", {{"path", "a.cpp"}}}});
        CHECK_FALSE(result.is_error);
        CHECK(nlohmann::json::parse(fx.children.seeded_task) ==
              nlohmann::json{{"path", "a.cpp"}});
    }
    SECTION("a node's submitted result is the parent's answer, as JSON") {
        agent::ChildOutcome submitted;
        submitted.stop_reason = llm::StopReason::EndTurn;
        submitted.turn_result = nlohmann::json{{"ok", true}};
        fx.children.outcome = submitted;
        const auto result = fx.Run({{"task", "review it"}, {"input", {{"path", "a.cpp"}}}});
        CHECK_FALSE(result.is_error);
        CHECK(nlohmann::json::parse(result.content_text) == nlohmann::json{{"ok", true}});
    }
    SECTION("a node's reported failure is an error with its reason") {
        agent::ChildOutcome failed;
        failed.stop_reason = llm::StopReason::EndTurn;
        failed.turn_failure = "the file does not exist";
        fx.children.outcome = failed;
        const auto result = fx.Run({{"task", "review it"}, {"input", {{"path", "a.cpp"}}}});
        CHECK(result.is_error);
        CHECK_THAT(result.content_text, ContainsSubstring("the file does not exist"));
    }
}

TEST_CASE("spawn_subagent refuses `input` for a preset that takes none, and budgets a plain one",
          "[subagents][tool][node]") {
    ToolFixture fx;
    const auto refused = fx.Run({{"task", "x"}, {"input", {{"a", 1}}}});
    CHECK(refused.is_error);
    CHECK_THAT(refused.content_text, ContainsSubstring("takes no `input`"));

    fx.children.plan_turns = 3;
    CHECK_FALSE(fx.Run({{"task", "x"}}).is_error);
    CHECK(fx.children.seeded_task ==
          "x\n\n(Budget: 3 rounds. The last one runs without tools, for your answer.)");
}

TEST_CASE("spawn_subagent disclosure carries the task's first line", "[subagents][tool]") {
    ToolFixture fx;
    // The approval always names the target: the caller's own when omitted.
    fx.ctx.preset_key = "lead";
    CHECK(fx.tool->Disclose({{"task", "x"}}, fx.ctx).summary == "spawn subagent (lead): x");
    fx.ctx.preset_key.clear();
    const auto disclosure =
        fx.tool->Disclose({{"task", "first line\nsecond line"}}, fx.ctx);
    CHECK(disclosure.summary == "spawn subagent: first line...");
    CHECK(disclosure.complete);
}

TEST_CASE("spawn_subagent disclosure names the preset, shows a node's input, and blanks "
          "control characters",
          "[subagents][tool]") {
    ToolFixture fx;
    // A node child runs on its input, not its task: the approval is of that.
    CHECK(fx.tool->Disclose({{"task", "label"}, {"agent_preset", "review-node"},
                             {"input", {{"path", "a.cpp"}}}},
                            fx.ctx)
              .summary == "spawn subagent (review-node) with input {\"path\":\"a.cpp\"}");
    // The prompt is a terminal: an escape sequence in the model's text is
    // shown as blanks, not run.
    const auto escaped = fx.tool->Disclose({{"task", "go\x1b[2Jnow"}}, fx.ctx).summary;
    CHECK(escaped == "spawn subagent: go [2Jnow");
}

TEST_CASE("spawn_subagent disclosure cuts a long task by code points and marks the cut",
          "[subagents][tool]") {
    ToolFixture fx;
    const std::string task(agent::kPermissionPreviewChars + 20, 'x');
    const auto disclosure = fx.tool->Disclose({{"task", task}}, fx.ctx);
    CHECK(disclosure.summary ==
          "spawn subagent: " + std::string(agent::kPermissionPreviewChars, 'x') + "...");
}

// --- /subagent-model's storage --------------------------------------------------------

TEST_CASE("the /subagent-model choice persists in the plugin's storage", "[subagents][choices]") {
    testing::TempDir dir;
    {
        plugins::PluginStorage storage(dir.path() / "plugins.db");
        subagents::ModelChoices choices(&storage);
        CHECK_FALSE(choices.Get("s1").has_value());
        choices.Set("s1", common::SplitModelRef("main/fast"));
        REQUIRE(choices.Get("s1").has_value());
        CHECK(choices.Get("s1")->str() == "main/fast");
        CHECK_FALSE(choices.Get("s2").has_value());
    }
    // A restart reads it back; clearing removes it.
    plugins::PluginStorage storage(dir.path() / "plugins.db");
    subagents::ModelChoices choices(&storage);
    REQUIRE(choices.Get("s1").has_value());
    CHECK(choices.Get("s1")->str() == "main/fast");
    choices.Set("s1", std::nullopt);
    CHECK_FALSE(choices.Get("s1").has_value());
}
