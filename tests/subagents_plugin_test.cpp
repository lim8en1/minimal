// The subagents plugin's own pieces, without sessions: its config and a
// preset's allow-list, the spawn tree's limits, the spawn tool's definition
// builder (the allow-list, the enum, node input schemas as task forms), the
// tool's input checks, continue rules and disclosure against a scripted
// child-session service (which ends every child inside Start), and
// /subagent-model's storage. The spawn and continue paths end to end -- real
// sessions through core.child_sessions -- are subagent_test.cpp's.

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "../plugins/server/node/contract_service.hpp"
#include "../plugins/server/node/node_config.hpp"
#include "minimal/common/json_schema.hpp"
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
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_references.hpp"

using namespace minimal;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
using Catch::Matchers::StartsWith;

namespace {

// A spawn's answer without the continue line it ends with.
std::string AnswerOf(const std::string& text) {
    const auto at = text.rfind("\n\n[to continue this child: ");
    return at == std::string::npos ? text : text.substr(0, at);
}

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
        node::MakeContractService(std::make_shared<common::SchemaCache>());
    agent::PresetExtensionRegistry extensions;
    tools::PermissionModelRegistry models;
    std::unique_ptr<agent::AgentPresetRegistry> registry;

    BuilderFixture() { config.WriteDefaults(); }

    void Build(bool with_node = true) {
        if (with_node) {
            // The node plugin binds each preset's contract; subagents reads
            // it through node's contract service.
            services.Provide(std::string(node::kContractServiceName), contracts.get());
            extensions.SetAttribution("node");
            extensions.SetStateBinder(node::MakeNodeBinder(std::make_shared<common::SchemaCache>()));
            extensions.ClearAttribution();
        }
        // Attributed as the loader does: the builder reads the preset's
        // bound spawn permissions.
        extensions.SetAttribution("subagents");
        extensions.AddDefinitionBuilder(subagents::kSpawnToolName,
                                        subagents::MakeSpawnDefinitionBuilder(&services));
        extensions.ClearAttribution();
        models.SetAttribution("subagents");
        REQUIRE(models.Register(subagents::MakeSpawnPermissionModel()));
        models.ClearAttribution();
        registry = std::make_unique<agent::AgentPresetRegistry>(
            config.dir, config::LoadSettingsConfig(config.dir / "settings.json"));
        registry->SetPermissionModels(&models);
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
    agent::ChildStart Continue(const std::string& child_id, agent::ChildSpec spec) override {
        continued.push_back(child_id);
        continuing = child_id;
        agent::ChildStart start = Start(std::move(spec));
        continuing.clear();
        return start;
    }
    std::optional<agent::LaunchPlace> PlaceOf(const std::string& session_id) const override {
        if (const auto it = places.find(session_id); it != places.end()) return it->second;
        if (session_id == "parent") return agent::LaunchPlace{"parent", 0};
        return std::nullopt;
    }
    agent::ChildStart Start(agent::ChildSpec spec) override {
        ++starts;
        last_task = spec.task;
        last_withheld = spec.withheld_tools;
        last_model = spec.model;
        last_default_model = spec.default_model;
        last_preset = spec.agent_preset;
        last_parent = spec.parent_session_id;
        last_max_turns = spec.max_turns;
        last_prefix = spec.system_prefix_prompt;
        last_title = spec.title;
        last_focus = spec.focus;
        // The plan names the preset the spec asked for, as core resolves it.
        const std::string plan_key = spec.agent_preset.empty() ? this->plan_key : spec.agent_preset;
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
        start.child_id = continuing.empty() ? "child-" + std::to_string(starts) : continuing;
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
    std::optional<common::ModelRef> last_default_model;
    std::string last_preset;
    std::string last_parent;
    std::optional<int> last_max_turns;
    std::string last_prefix;
    std::string last_title;
    bool last_focus = false;
    std::vector<std::string> terminated;
    std::vector<std::string> continued;
    std::string continuing;  // the id a Continue passes through Start
    // Where sessions sit, beyond the parent (a top-level session).
    std::map<std::string, agent::LaunchPlace> places;
};

struct ToolFixture {
    plugins::ServiceRegistry services;
    ScriptedChildSessions children;
    std::unique_ptr<node::ContractService> contracts =
        node::MakeContractService(std::make_shared<common::SchemaCache>());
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
        tool = subagents::MakeSpawnTool(std::move(deps));
        ctx.session_id = "parent";
        ctx.tool_use_id = "tu-1";
        // A non-blocking spawn needs a channel for its result.
        ctx.schedule_injection = [](llm::Message) { return true; };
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

// --- the spawn permission, per target preset -----------------------------------

namespace {

// One spawn_subagent call through the plugin's model, as core's gate asks it.
tools::PermissionAnswer SpawnVerdict(const nlohmann::json& operator_slice,
                                     const nlohmann::json& preset_slice, bool trusted,
                                     const nlohmann::json& input,
                                     const std::string& caller_preset = "lead") {
    const auto model = subagents::MakeSpawnPermissionModel();
    REQUIRE(model->Claims("spawn_subagent"));
    const auto layer = model->BuildLayer(operator_slice, preset_slice, trusted);
    const auto tool = subagents::MakeSpawnTool(subagents::SpawnDeps{
        .config = std::make_shared<common::LiveValue<subagents::SubagentsConfig>>(
            subagents::SubagentsConfig{})});
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.preset_key = caller_preset;
    return model->Resolve(tools::PermissionQuery{*tool, "spawn_subagent", input, ctx, layer.get()});
}

tools::PermissionMode SpawnMode(const nlohmann::json& operator_slice,
                                const nlohmann::json& preset_slice, bool trusted,
                                const std::string& target) {
    return SpawnVerdict(operator_slice, preset_slice, trusted, {{"agent_preset", target}}).mode;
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

TEST_CASE("with no rule each start asks, naming the target", "[subagents][permission]") {
    const auto unnamed = SpawnVerdict(nullptr, nullptr, true, {{"agent_preset", "build"}});
    CHECK(unnamed.mode == tools::PermissionMode::Ask);
    CHECK(unnamed.model_why.find("`build`") != std::string::npos);
    CHECK(SpawnMode(nullptr, nlohmann::json::object(), true, "build") ==
          tools::PermissionMode::Ask);
    // The operator may allow without any preset saying so.
    CHECK(SpawnMode("allow", nullptr, true, "build") == tools::PermissionMode::AlwaysAllow);
}

TEST_CASE("a preset's permissions list allows the presets it names and denies every other",
          "[subagents][permission]") {
    const nlohmann::json list = nlohmann::json::array({"explore", "research"});
    CHECK(SpawnMode(nullptr, list, true, "explore") == tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnMode(nullptr, list, true, "research") == tools::PermissionMode::AlwaysAllow);
    const auto other = SpawnVerdict(nullptr, list, true, {{"agent_preset", "general"}});
    CHECK(other.mode == tools::PermissionMode::AlwaysDeny);
    // The caller's own preset, named, is a target like any other.
    CHECK(SpawnMode(nullptr, list, true, "lead") == tools::PermissionMode::AlwaysDeny);
    // What the model reads names no config.
    for (const char* word : {"plugins", "permissions", "options", ".json", "entry"}) {
        INFO(word);
        CHECK(other.model_why.find(word) == std::string::npos);
    }
    // "*" names every preset -- as the plugin's default, raised: it names
    // no target, so the operator's rules still decide those they name (as
    // its default does), and a project-local list's "*" grants nothing.
    const nlohmann::json star = nlohmann::json::array({"*"});
    CHECK(SpawnMode(nullptr, star, true, "general") == tools::PermissionMode::AlwaysAllow);
    const nlohmann::json op = {{"targets", {{"general", "deny"}}}, {"default", "ask"}};
    CHECK(SpawnMode(op, star, true, "general") == tools::PermissionMode::AlwaysDeny);
    CHECK(SpawnMode(op, star, true, "other") == tools::PermissionMode::Ask);
    const nlohmann::json star_and = nlohmann::json::array({"*", "general"});
    CHECK(SpawnMode(op, star_and, true, "general") == tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnMode(nullptr, star, false, "general") == tools::PermissionMode::Ask);
    // The operator's own list: "*" is its default, nothing sits below it.
    CHECK(SpawnMode(star, nullptr, true, "general") == tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnMode(nlohmann::json::array({"explore"}), nullptr, true, "general") ==
          tools::PermissionMode::AlwaysDeny);
    CHECK(SpawnMode(star, nlohmann::json::array({"explore"}), false, "general") ==
          tools::PermissionMode::AlwaysDeny);
    CHECK(SpawnMode(star, nlohmann::json::array({"explore"}), false, "explore") ==
          tools::PermissionMode::AlwaysAllow);
    // [] and "deny": none at all.
    CHECK(SpawnMode(nullptr, nlohmann::json::array(), true, "explore") ==
          tools::PermissionMode::AlwaysDeny);
    CHECK(SpawnMode(nullptr, "deny", true, "explore") == tools::PermissionMode::AlwaysDeny);
    // A list entry that is no preset name is refused.
    const auto model = subagents::MakeSpawnPermissionModel();
    CHECK_THROWS_WITH(model->BuildLayer(nullptr, nlohmann::json::array({"explore", 3}), true),
                      ContainsSubstring("not a preset name"));
    CHECK_THROWS(model->BuildLayer(nullptr, nlohmann::json::array({""}), true));
}

TEST_CASE("a trusted preset's list beats the operator's rule on a target; a project-local one "
          "only narrows",
          "[subagents][permission]") {
    // The operator asks for general and denies everything else; the preset
    // lists explore and general.
    const nlohmann::json op = {{"targets", {{"general", "ask"}}}, {"default", "deny"}};
    const nlohmann::json list = nlohmann::json::array({"explore", "general"});
    // Trusted (the operator's own preset file): its word wins, per target --
    // an operator's deny included -- and for the rest.
    CHECK(SpawnMode(op, list, true, "explore") == tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnMode(op, list, true, "general") == tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnMode({{"targets", {{"general", "deny"}}}}, list, true, "general") ==
          tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnMode(op, list, true, "other") == tools::PermissionMode::AlwaysDeny);
    const auto why = SpawnVerdict(op, list, true, {{"agent_preset", "general"}}).why;
    CHECK(why.find("the preset's subagents entry") != std::string::npos);
    // Project-local: the list may only take away.
    CHECK(SpawnMode(op, list, false, "explore") == tools::PermissionMode::AlwaysDeny);
    CHECK(SpawnMode(op, list, false, "general") == tools::PermissionMode::Ask);
    CHECK(SpawnMode(nullptr, list, false, "explore") == tools::PermissionMode::Ask);
    CHECK(SpawnMode(nullptr, list, false, "other") == tools::PermissionMode::AlwaysDeny);
    CHECK(SpawnMode("allow", list, false, "explore") == tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnMode("allow", list, false, "other") == tools::PermissionMode::AlwaysDeny);
}

TEST_CASE("the operator sets the spawn permission per target", "[subagents][permission]") {
    const nlohmann::json op = {{"targets", {{"explore", "allow"}, {"general", "ask"}}},
                               {"default", "deny"}};
    CHECK(SpawnMode(op, nullptr, true, "explore") == tools::PermissionMode::AlwaysAllow);
    const auto general = SpawnVerdict(op, nullptr, true, {{"agent_preset", "general"}});
    CHECK(general.mode == tools::PermissionMode::Ask);
    CHECK(general.why.find("targets.general=ask") != std::string::npos);
    // What the model reads names no config.
    CHECK(general.model_why.find("plugins.d") == std::string::npos);
    CHECK(SpawnMode(op, nullptr, true, "other") == tools::PermissionMode::AlwaysDeny);
    // An omitted target is no target -- never the caller's own preset (which
    // asks here): the tool refuses the call, so nobody is asked.
    CHECK(SpawnVerdict(op, nullptr, true, {{"task", "x"}}, "general").mode ==
          tools::PermissionMode::AlwaysAllow);
    // The operator may grant even a project-local preset's spawn.
    CHECK(SpawnMode(op, nullptr, false, "explore") == tools::PermissionMode::AlwaysAllow);
}

TEST_CASE("a trusted preset's spawn rules replace the operator's; a project-local one's only "
          "narrow",
          "[subagents][permission]") {
    const nlohmann::json op = {{"targets", {{"general", "ask"}}}};
    const nlohmann::json own = {{"targets", {{"general", "allow"}, {"explore", "deny"}}}};
    CHECK(SpawnMode(op, own, true, "general") == tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnMode(op, own, false, "general") == tools::PermissionMode::Ask);
    CHECK(SpawnMode(op, own, false, "explore") == tools::PermissionMode::AlwaysDeny);
    // Neither a project-local default nor a mode alone widens: not past the
    // untrusted default (ask), not past an operator's deny.
    CHECK(SpawnMode(nullptr, {{"default", "allow"}}, false, "x") == tools::PermissionMode::Ask);
    CHECK(SpawnMode(nullptr, "allow", false, "x") == tools::PermissionMode::Ask);
    CHECK(SpawnMode({{"targets", {{"general", "deny"}}}}, {{"targets", {{"general", "allow"}}}},
                    false, "general") == tools::PermissionMode::AlwaysDeny);
    // A project-local default narrows like a target entry does.
    CHECK(SpawnMode(nullptr, {{"default", "deny"}}, false, "x") ==
          tools::PermissionMode::AlwaysDeny);
}

TEST_CASE("a spawn with no target preset asks nobody: the tool refuses it",
          "[subagents][permission]") {
    // The preset is required: a call naming none starts nothing, whatever
    // the caller runs, so no one is asked to approve it -- the tool's own
    // refusal is the answer.
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"task", "x"}}, "").mode ==
          tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnVerdict(nullptr, "deny", true, {{"task", "x"}}, "lead").mode ==
          tools::PermissionMode::AlwaysAllow);
    CHECK(SpawnVerdict(nullptr, nullptr, true, {{"agent_preset", 42}, {"task", "x"}}, "lead")
              .mode == tools::PermissionMode::AlwaysAllow);
    ToolFixture fx;
    CHECK_THAT(fx.Run({{"agent_preset", 42}, {"task", "x"}}).content_text,
               ContainsSubstring("requires \"agent_preset\""));
}

TEST_CASE("a malformed spawn permission slice is refused, named", "[subagents][permission]") {
    const auto model = subagents::MakeSpawnPermissionModel();
    CHECK_THROWS_WITH(model->BuildLayer({{"targets", {{"x", "maybe"}}}}, nullptr, true),
                      ContainsSubstring("targets.x"));
    CHECK_THROWS_WITH(model->BuildLayer(nullptr, {{"tragets", {}}}, true),
                      ContainsSubstring("unknown key 'tragets'"));
    CHECK_THROWS(model->BuildLayer(42, nullptr, true));
    // A target is a preset key: "every preset" is `default` (or "*" in a
    // list).
    CHECK_THROWS_WITH(model->BuildLayer({{"targets", {{"*", "allow"}}}}, nullptr, true),
                      ContainsSubstring("default"));
    // A mode alone is the default.
    CHECK(SpawnMode("ask", nullptr, true, "explore") == tools::PermissionMode::Ask);
}

TEST_CASE("the spawn permission is described per target, to the operator and the model",
          "[subagents][permission]") {
    const auto model = subagents::MakeSpawnPermissionModel();
    const auto layer =
        model->BuildLayer({{"targets", {{"general", "ask"}}}}, {{"targets", {{"explore", "deny"}}}},
                          true);
    CHECK(model->Describe(layer.get()) == "spawn_subagent: explore=deny general=ask, other presets=ask");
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

    // A list: its targets, and every other preset denied.
    const auto listed = model->BuildLayer(nullptr, nlohmann::json::array({"explore"}), true);
    CHECK(model->Describe(listed.get()) == "spawn_subagent: explore=allow, other presets=deny");
    const auto listed_rules = model->DescribeForModel(listed.get());
    REQUIRE(listed_rules.entries.size() == 2);
    CHECK(listed_rules.entries[1].subject == "other presets");
    CHECK(listed_rules.entries[1].mode == tools::PermissionMode::AlwaysDeny);
}

// --- the spawn tree ---------------------------------------------------------------

TEST_CASE("the spawn tree: depth, per-owner and per-run limits", "[subagents][tree]") {
    subagents::SpawnTree tree;
    subagents::SubagentsConfig limits;
    limits.max_concurrent = 2;
    limits.max_depth = 2;
    limits.max_per_run = 3;

    auto a = tree.Admit("root", "root", 1, limits);
    REQUIRE(a.ticket);
    auto b = tree.Admit("root", "root", 1, limits);
    REQUIRE(b.ticket);
    // Two tasks for root already: the per-owner limit.
    const auto refused = tree.Admit("root", "root", 1, limits);
    CHECK_FALSE(refused.ticket);
    CHECK_THAT(refused.refusal, ContainsSubstring("2 concurrent"));

    // A grandchild runs at depth 2, and counts toward root's run.
    auto c = tree.Admit("a", "root", 2, limits);
    REQUIRE(c.ticket);
    // Three live under root: the per-run limit, though "b" has room of its own.
    const auto over_run = tree.Admit("b", "root", 2, limits);
    CHECK_FALSE(over_run.ticket);
    CHECK_THAT(over_run.refusal, ContainsSubstring("3 running at once"));
    // Past max_depth 2: refused, whatever the counts.
    const auto too_deep = tree.Admit("c", "root", 3, limits);
    CHECK_FALSE(too_deep.ticket);
    CHECK(too_deep.refusal == "a subagent at this depth cannot spawn subagents");

    CHECK(tree.LiveUnderRootForTesting("root") == 3);
    // Releasing frees the slots, once: a second release changes nothing.
    tree.Release(c.ticket);
    tree.Release(c.ticket);
    CHECK(tree.LiveForTesting() == 2);
    CHECK(tree.LiveUnderRootForTesting("root") == 2);
    CHECK(tree.Admit("b", "root", 2, limits).ticket);
    CHECK(tree.LiveUnderRootForTesting("root") == 3);
}

TEST_CASE("the spawn tree: at max_depth 1 a child spawns nothing, and the per-run cap is off",
          "[subagents][tree]") {
    subagents::SpawnTree tree;
    subagents::SubagentsConfig limits;
    limits.max_concurrent = 10;
    limits.max_per_run = 1;  // ignored while max_depth is 1
    auto a = tree.Admit("root", "root", 1, limits);
    REQUIRE(a.ticket);
    CHECK(tree.Admit("root", "root", 1, limits).ticket);
    const auto nested = tree.Admit("a", "root", 2, limits);
    CHECK_FALSE(nested.ticket);
    CHECK(nested.refusal == "a subagent cannot spawn subagents");
}

// --- the definition builder ---------------------------------------------------------

TEST_CASE("the spawn builder lists spawnable presets (hidden included), enums them, and "
          "requires the preset",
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
    // No default: the preset that runs the task is always named.
    CHECK(def.description.find("Default") == std::string::npos);
    CHECK(def.description.find("- `researcher`: Deep research.") != std::string::npos);
    CHECK(def.description.find("- `secret`: Hidden worker.") != std::string::npos);
    REQUIRE(def.input_schema["properties"]["agent_preset"].contains("enum"));
    CHECK(def.input_schema["properties"]["agent_preset"]["enum"] ==
          nlohmann::json::array({"build", "researcher", "secret"}));
    CHECK(def.input_schema["required"] == nlohmann::json::array({"agent_preset", "task"}));
    // Plain presets only: the task is a brief.
    CHECK(def.input_schema["properties"]["task"]["type"] == "string");
    CHECK_FALSE(def.input_schema["properties"]["task"].contains("anyOf"));
    CHECK_FALSE(def.input_schema["properties"].contains("input"));
    CHECK(def.input_schema["properties"].contains("session_id"));
    // What the model reads names no config file, key or plugin.
    const std::string all = def.description + def.input_schema.dump();
    for (const char* word : {"plugins.d", ".json", "default_model", "subagent-model", "/subagent",
                             "configured"}) {
        INFO(word);
        CHECK(all.find(word) == std::string::npos);
    }
    CHECK(def.input_schema["properties"]["model"]["description"].get<std::string>().find(
              "Omitted: the default model for subagents.") != std::string::npos);
}

TEST_CASE("the spawn builder lists only the targets its permissions do not deny",
          "[subagents][builder]") {
    BuilderFixture fx;
    fx.config.Write("agents/researcher.md",
                    "---\nname: researcher\ndescription: Deep research.\nmodel: "
                    "openai-main/gpt-4.1\n---\nbody\n");

    SECTION("the list filters both the listing and the enum") {
        fx.config.Write("agents/build.md",
                        "---\nname: build\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                        "  subagents: {enabled_tools: [], permissions: [researcher, ghost]}\n"
                        "---\nYou are a build agent.\n");
        fx.Build();
        const auto def = fx.Definition("build");
        CHECK(def.description.find("- `researcher`: Deep research.") != std::string::npos);
        CHECK(def.description.find("`build`") == std::string::npos);
        CHECK(def.input_schema["properties"]["agent_preset"]["enum"] ==
              nlohmann::json::array({"researcher"}));
    }

    SECTION("a rule map denies by target, and its default") {
        fx.config.Write("agents/build.md",
                        "---\nname: build\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                        "  subagents: {enabled_tools: [], permissions: {targets: {researcher: "
                        "deny}}}\n---\nbody\n");
        fx.Build();
        CHECK(fx.Definition("build").input_schema["properties"]["agent_preset"]["enum"] ==
              nlohmann::json::array({"build"}));
    }

    SECTION("every target denied withholds the tool") {
        for (const char* denied : {"[]", "deny", "[ghost]"}) {
            INFO(denied);
            std::string text = "---\nname: build\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                               "  subagents: {enabled_tools: [], permissions: ";
            text.append(denied);
            text.append("}\n---\nbody\n");
            BuilderFixture each;
            each.config.Write("agents/build.md", text);
            each.Build();
            CHECK(each.Definition("build").name.empty());
        }
    }

    SECTION("a malformed list fails the preset's resolve, named") {
        fx.config.Write("agents/build.md",
                        "---\nname: build\nmodel: openai-main/gpt-4o-mini\nplugins:\n"
                        "  subagents: {enabled_tools: [], permissions: [researcher, [x]]}\n---\n"
                        "body\n");
        fx.Build();
        CHECK_THROWS_WITH(fx.registry->Resolve("build"),
                          ContainsSubstring("agent preset 'build'") &&
                              ContainsSubstring("not a preset name"));
    }
}

TEST_CASE("the spawn builder makes a node preset's input schema a form of `task`",
          "[subagents][builder][node]") {
    BuilderFixture fx;
    fx.config.Write("agents/review-node.md",
                    "---\nname: review-node\ndescription: Reviews one file.\n"
                    "model: openai-main/gpt-4.1\nplugins:\n"
                    "  node: {enabled_tools: [], options: {input_schema: {type: object, "
                    "required: [path], properties: {path: {type: string}}}, "
                    "output_schema: {type: object, properties: {ok: {type: boolean}}}}}\n---\n"
                    "body\n");

    SECTION("with the node plugin loaded") {
        fx.Build();
        const auto def = fx.Definition("build");
        // The schema rides the schema, not the description.
        CHECK(def.description.find("\"required\":[\"path\"]") == std::string::npos);
        CHECK_THAT(def.description,
                   ContainsSubstring("- `review-node`: Reviews one file. [JSON task: the `task` "
                                     "schema titled `review-node`] [answers in JSON]"));
        const auto& task = def.input_schema["properties"]["task"];
        CHECK_THAT(task["description"].get<std::string>(),
                   ContainsSubstring("For a preset marked JSON task, the task is JSON instead of a brief"));
        // anyOf ON THE PROPERTY, never at the schema's root.
        CHECK_FALSE(def.input_schema.contains("anyOf"));
        CHECK_FALSE(task.contains("type"));
        REQUIRE(task.contains("anyOf"));
        REQUIRE(task["anyOf"].size() == 2);
        CHECK(task["anyOf"][0] == nlohmann::json{{"type", "string"}});
        CHECK(task["anyOf"][1]["title"] == "review-node");
        CHECK(task["anyOf"][1]["required"] == nlohmann::json::array({"path"}));
        CHECK(task.contains("description"));
        CHECK(def.input_schema["type"] == "object");
    }

    SECTION("without it, no preset is a node: plain listing, plain task") {
        fx.Build(/*with_node=*/false);
        const auto def = fx.Definition("build");
        CHECK(def.description.find("JSON") == std::string::npos);
        CHECK(def.input_schema.dump().find("JSON") == std::string::npos);
        CHECK(def.description.find("- `review-node`: Reviews one file.") != std::string::npos);
        CHECK(def.input_schema["properties"]["task"]["type"] == "string");
    }
}

TEST_CASE("the spawn builder's task forms stop at their budget, and say how to get the rest",
          "[subagents][builder][node]") {
    BuilderFixture fx;
    // One schema far past the listing budget.
    nlohmann::json big = {{"type", "object"}, {"properties", nlohmann::json::object()}};
    for (int i = 0; i < 400; ++i) {
        big["properties"]["field_number_" + std::to_string(i)] = {{"type", "string"}};
    }
    REQUIRE(big.dump().size() > subagents::kSchemaListingBytes);
    fx.config.Write("agents/big-node.md", "---\nname: big-node\nmodel: openai-main/gpt-4.1\n"
                                          "plugins:\n  node:\n    options:\n      input_schema: " +
                                              big.dump() + "\n---\nbody\n");
    fx.Build();
    const auto def = fx.Definition("build");
    CHECK(def.input_schema.dump().find("field_number_399") == std::string::npos);
    CHECK_FALSE(def.input_schema["properties"]["task"].contains("anyOf"));
    CHECK_THAT(def.description,
               ContainsSubstring("- `big-node` [JSON task, as text: a call that does not match is answered "
                                 "with its schema]"));
    // With no form, the schema takes only text: the task says so.
    CHECK_THAT(def.input_schema["properties"]["task"]["description"].get<std::string>(),
               ContainsSubstring("the task is JSON text instead of a brief"));
}

TEST_CASE("the spawn builder inlines only object schemas without references as task forms",
          "[subagents][builder][node]") {
    BuilderFixture fx;
    fx.config.Write("agents/list-node.md", "---\nname: list-node\nmodel: openai-main/gpt-4.1\n"
                                           "plugins:\n  node: {enabled_tools: [], "
                                           "options: {input_schema: {type: array, "
                                           "items: {type: string}}}}\n---\nbody\n");
    fx.config.Write("agents/ref-node.md",
                    "---\nname: ref-node\nmodel: openai-main/gpt-4.1\nplugins:\n"
                    "  node: {enabled_tools: [], options: {input_schema: {type: object, "
                    "properties: {a: {$ref: '#/definitions/A'}}, "
                    "definitions: {A: {type: string}}}}}\n---\nbody\n");
    fx.config.Write("agents/obj-node.md", "---\nname: obj-node\nmodel: openai-main/gpt-4.1\n"
                                          "plugins:\n  node: {enabled_tools: [], "
                                          "options: {input_schema: {type: object, "
                                          "properties: {a: {type: string}}}}}\n---\nbody\n");
    fx.Build();
    const auto def = fx.Definition("build");
    const auto& task = def.input_schema["properties"]["task"];
    REQUIRE(task.contains("anyOf"));
    std::vector<std::string> titles;
    for (const auto& form : task["anyOf"]) {
        if (form.contains("title")) titles.push_back(form["title"].get<std::string>());
    }
    CHECK(titles == std::vector<std::string>{"obj-node"});
    CHECK_THAT(def.description, ContainsSubstring("- `list-node` [JSON task, as text:"));
    CHECK_THAT(def.description, ContainsSubstring("- `ref-node` [JSON task, as text:"));
}

// --- the tool, against a scripted child-session service ---------------------------

TEST_CASE("spawn_subagent validates its input before anything starts", "[subagents][tool]") {
    ToolFixture fx;
    CHECK(fx.Run(nlohmann::json::object()).is_error);
    // The preset is always named: it is the one that runs the task.
    CHECK_THAT(fx.Run({{"task", "x"}}).content_text, ContainsSubstring("requires \"agent_preset\""));
    CHECK(fx.Run({{"agent_preset", "w"}}).is_error);
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", "   \n"}}).is_error);
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", "x"}, {"blocking", "yes"}}).is_error);
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", "x"}, {"max_turns", -1}}).is_error);
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", "x"}, {"max_turns", 1.5}}).is_error);
    // Past int64: refused in the tool's words, not a conversion error.
    CHECK_THAT(fx.Run({{"agent_preset", "w"},
                       {"task", "x"},
                       {"max_turns", std::uint64_t{9223372036854775808ULL}}})
                   .content_text,
               ContainsSubstring("\"max_turns\" must be a non-negative integer"));
    CHECK(fx.Run({{"agent_preset", 3}, {"task", "x"}}).is_error);
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", "x"}, {"model", 3}}).is_error);
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", "x"}, {"model", "no-slash"}}).is_error);
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", "x"}, {"session_id", ""}}).is_error);
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", "x"}, {"session_id", 7}}).is_error);
    CHECK(fx.children.starts == 0);
    CHECK(fx.tree->LiveForTesting() == 0);
    // JSON for a preset that takes a brief: refused once the preset is known.
    CHECK_THAT(fx.Run({{"agent_preset", "w"}, {"task", 42}}).content_text,
               ContainsSubstring("takes a brief as its task"));
    CHECK_THAT(fx.Run({{"agent_preset", "w"}, {"task", nlohmann::json::array()}}).content_text,
               ContainsSubstring("takes a brief as its task"));
    CHECK(fx.Run({{"agent_preset", "w"}, {"task", nullptr}}).is_error);
    CHECK(fx.tree->LiveForTesting() == 0);
}

TEST_CASE("spawn_subagent without core.child_sessions says subagents are unavailable",
          "[subagents][tool]") {
    ToolFixture fx(/*with_children=*/false);
    const auto result = fx.Run({{"agent_preset", "w"}, {"task", "x"}});
    CHECK(result.is_error);
    CHECK_THAT(result.content_text, ContainsSubstring("not available"));
}

TEST_CASE("spawn_subagent's continue line names the tool as the model calls it",
          "[subagents][tool]") {
    // An operator's alias renames the tool: the line must name the alias, or
    // the model is told to call a tool it does not have.
    ToolFixture fx;
    fx.ctx.resolve_tool_references = [](std::string_view text) {
        return tools::RewriteToolReferences(
            text, [](std::string_view, std::string_view name) {
                return name == "spawn_subagent" ? std::string("delegate") : std::string(name);
            });
    };
    const auto result = fx.Run({{"agent_preset", "worker"}, {"task", "do it"}});
    CHECK(result.content_text ==
          "the child's report\n\n"
          "[to continue this child: delegate with session_id \"child-1\" and agent_preset "
          "\"worker\"]");
}

TEST_CASE("spawn_subagent takes an optional sent as null as omitted", "[subagents][tool]") {
    // Regression: an optional sent as null was refused with a type error
    // that never said to leave it out.
    ToolFixture fx;
    const nlohmann::json null;
    CHECK_FALSE(fx.Run({{"agent_preset", "worker"}, {"task", "do it"}, {"session_id", null},
                        {"blocking", null}, {"max_turns", null}, {"model", null}})
                    .is_error);
    CHECK(fx.children.last_preset == "worker");
    CHECK(fx.children.last_max_turns == std::nullopt);
    CHECK(fx.children.last_focus);  // blocking, the default
    CHECK(fx.children.continued.empty());          // a new child, not a continue
    CHECK_FALSE(fx.children.last_model.has_value());  // no model named
}

TEST_CASE("spawn_subagent hands core the child it means, and words the answer",
          "[subagents][tool]") {
    ToolFixture fx;
    fx.choices->Set("parent", common::SplitModelRef("main/chosen"));
    fx.config->Set(subagents::SubagentsConfig{.default_model = common::SplitModelRef("main/def")});

    auto result = fx.Run({{"agent_preset", "worker"}, {"task", "do it"}, {"max_turns", 7}});
    CHECK_FALSE(result.is_error);
    CHECK(AnswerOf(result.content_text) == "the child's report");
    // The answer ends with its own line, after a blank one, saying how to
    // continue the child.
    CHECK(result.content_text ==
          "the child's report\n\n"
          "[to continue this child: spawn_subagent with session_id \"child-1\" and "
          "agent_preset \"worker\"]");
    // The spec core gets: the preset, this session as parent, the bound, the
    // prompt prefix, the task as the tab's title, focus for a blocking call.
    CHECK(fx.children.last_preset == "worker");
    CHECK(fx.children.last_parent == "parent");
    CHECK(fx.children.last_max_turns == std::optional<int>(7));
    CHECK(fx.children.last_prefix == "subagent");
    CHECK(fx.children.last_title == "do it");
    CHECK(fx.children.last_focus);
    // The /subagent-model choice rides as the explicit model, default_model
    // as the fallback core applies only when the preset declares none.
    REQUIRE(fx.children.last_model.has_value());
    CHECK(fx.children.last_model->str() == "main/chosen");
    REQUIRE(fx.children.last_default_model.has_value());
    CHECK(fx.children.last_default_model->str() == "main/def");
    // max_depth 1: the child is never offered the tool.
    CHECK(fx.children.last_withheld == std::vector<std::string>{"spawn_subagent"});
    // Finished: no longer counted.
    CHECK(fx.tree->LiveForTesting() == 0);

    // The call's own model wins over the session's choice.
    (void)fx.Run({{"agent_preset", "worker"}, {"task", "do it"},
                  {"model", "other/llama-3-70b-instruct"}});
    REQUIRE(fx.children.last_model.has_value());
    CHECK(fx.children.last_model->str() == "other/llama-3-70b-instruct");

    // A child that stopped with nothing to say must not read like success.
    fx.children.outcome->final_text.clear();
    CHECK(fx.Run({{"agent_preset", "worker"}, {"task", "do it"}}).is_error);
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
    CHECK_THAT(fx.Run({{"task", "x"}, {"agent_preset", "child"}}).content_text,
               ContainsSubstring("parent session is gone"));

    // A continue's refusals name why, and what the model can do instead.
    fx.children.places["kid"] = agent::LaunchPlace{"parent", 1};
    const auto continue_refusal = [&fx](agent::ChildStartError error) {
        fx.children.refuse = error;
        return fx.Run({{"task", "x"}, {"agent_preset", "child"}, {"session_id", "kid"}})
            .content_text;
    };
    CHECK_THAT(continue_refusal(agent::ChildStartError::kUnknownSession),
               ContainsSubstring("no session kid"));
    CHECK_THAT(continue_refusal(agent::ChildStartError::kNotAChild),
               ContainsSubstring("is not a subagent"));
    CHECK_THAT(continue_refusal(agent::ChildStartError::kNotLaunchedHere),
               ContainsSubstring("was not started by you or by a subagent of yours"));
    CHECK_THAT(continue_refusal(agent::ChildStartError::kBusy),
               ContainsSubstring("still running a task"));
    CHECK_THAT(continue_refusal(agent::ChildStartError::kPruned),
               ContainsSubstring("conversation is gone"));
    CHECK_THAT(continue_refusal(agent::ChildStartError::kUnavailable),
               ContainsSubstring("could not continue a subagent"));
    // An id nothing knows is refused before core is asked.
    const int asked = fx.children.starts;
    CHECK_THAT(fx.Run({{"task", "x"}, {"agent_preset", "child"}, {"session_id", "ghost"}})
                   .content_text,
               ContainsSubstring("no session ghost"));
    CHECK(fx.children.starts == asked);
    // Every refusal gave its admission back.
    CHECK(fx.tree->LiveForTesting() == 0);
}

TEST_CASE("spawn_subagent continues a child: core's continue, a slot, the child's depth",
          "[subagents][tool][continue]") {
    ToolFixture fx;
    fx.children.places["kid"] = agent::LaunchPlace{"parent", 1};
    const auto result =
        fx.Run({{"agent_preset", "worker"}, {"task", "next step"}, {"session_id", "kid"}});
    CHECK_FALSE(result.is_error);
    CHECK(AnswerOf(result.content_text) == "the child's report");
    CHECK(fx.children.continued == std::vector<std::string>{"kid"});
    // At max_depth 1 the child is withheld the tool, as at its start.
    CHECK(fx.children.last_withheld == std::vector<std::string>{"spawn_subagent"});
    CHECK(fx.tree->LiveForTesting() == 0);

    SECTION("a continue takes a slot like a spawn") {
        fx.config->Set(subagents::SubagentsConfig{.max_concurrent = 1});
        fx.children.outcome.reset();  // still running when the call returns
        CHECK_FALSE(fx.Run({{"agent_preset", "worker"}, {"task", "a"}, {"blocking", false}})
                        .is_error);
        const auto full = fx.Run(
            {{"agent_preset", "worker"}, {"task", "b"}, {"session_id", "kid"}, {"blocking", false}});
        CHECK(full.is_error);
        CHECK_THAT(full.content_text, ContainsSubstring("1 concurrent"));
    }
    SECTION("past the depth limit it is refused before core is asked") {
        fx.children.places["deep"] = agent::LaunchPlace{"parent", 2};
        const int asked = fx.children.starts;
        const auto deep =
            fx.Run({{"agent_preset", "worker"}, {"task", "x"}, {"session_id", "deep"}});
        CHECK(deep.is_error);
        CHECK_THAT(deep.content_text, ContainsSubstring("sits deeper than subagents may nest"));
        CHECK(fx.children.starts == asked);
    }
    SECTION("another unit's session is not this one's, whatever its depth") {
        fx.children.places["stranger"] = agent::LaunchPlace{"elsewhere", 5};
        const int asked = fx.children.starts;
        const auto other =
            fx.Run({{"agent_preset", "worker"}, {"task", "x"}, {"session_id", "stranger"}});
        CHECK(other.is_error);
        CHECK_THAT(other.content_text, ContainsSubstring("was not started by you"));
        CHECK(fx.children.starts == asked);
        CHECK(fx.tree->LiveForTesting() == 0);
        // Nor is a session that is no subagent at all, of any unit.
        fx.children.places["top"] = agent::LaunchPlace{"top", 0};
        const auto top =
            fx.Run({{"agent_preset", "worker"}, {"task", "x"}, {"session_id", "top"}});
        CHECK_THAT(top.content_text, ContainsSubstring("is not a subagent"));
        CHECK(fx.children.starts == asked);
    }
    SECTION("a non-blocking continue is a background task of its own") {
        std::vector<tools::BackgroundTaskEvent> events;
        fx.ctx.emit_task_event = [&events](const tools::BackgroundTaskEvent& event) {
            events.push_back(event);
        };
        const auto ack = fx.Run({{"agent_preset", "worker"},
                                 {"task", "x"},
                                 {"session_id", "kid"},
                                 {"blocking", false}});
        CHECK_FALSE(ack.is_error);
        CHECK_THAT(ack.content_text, StartsWith("subagent continued; "));
        // The acknowledgement ends like a blocking answer: how to continue it.
        CHECK_THAT(ack.content_text,
                   EndsWith(".\n\n[to continue this child: spawn_subagent with session_id "
                            "\"kid\" and agent_preset \"worker\"]"));
        REQUIRE(events.size() == 2);  // started, then its end: the outcome is scripted
        // Not the child's own id: the task that started it ended already.
        CHECK(events[0].task_id == "kid@tu-1");
        CHECK_THAT(ack.content_text, ContainsSubstring("waiting on task kid@tu-1"));
    }
}

TEST_CASE("a non-blocking spawn is refused where no result could arrive",
          "[subagents][regression]") {
    // Admitted with no injection channel, the child ran, the acknowledgement
    // promised a <task-result>, and the result was dropped at its end.
    ToolFixture fx;
    fx.ctx.schedule_injection = {};
    const auto refused =
        fx.Run({{"agent_preset", "worker"}, {"task", "a"}, {"blocking", false}});
    CHECK(refused.is_error);
    CHECK(refused.content_text.find("spawn it with blocking=true") != std::string::npos);
    CHECK(fx.children.starts == 0);
    // A blocking spawn needs no channel: its answer is the call's.
    CHECK_FALSE(fx.Run({{"agent_preset", "worker"}, {"task", "b"}}).is_error);
}

TEST_CASE("a child's title and task label are the model's task, on one line and drawable",
          "[subagents][tool][regression]") {
    // The title went to the tab and the row raw; the label blanked only C0
    // bytes, so a C1 CSI (U+009B) passed, and a task opening with a blank
    // line was labelled "...".
    ToolFixture fx;
    std::vector<tools::BackgroundTaskEvent> events;
    fx.ctx.emit_task_event = [&events](const tools::BackgroundTaskEvent& event) {
        events.push_back(event);
    };
    REQUIRE_FALSE(fx.Run({{"agent_preset", "worker"},
                          {"task", "fix\x1b[2J it\xc2\x9b\nthen   more"},
                          {"blocking", false}})
                      .is_error);
    CHECK(fx.children.last_title == "fix [2J it then more");
    REQUIRE_FALSE(events.empty());
    CHECK(events[0].command == "worker: fix [2J it ...");

    events.clear();
    REQUIRE_FALSE(
        fx.Run({{"agent_preset", "worker"}, {"task", "\n\n  survey the callers\n"}, {"blocking", false}})
            .is_error);
    CHECK(fx.children.last_title == "survey the callers");
    REQUIRE_FALSE(events.empty());
    CHECK(events[0].command == "worker: survey the callers");
}

TEST_CASE("spawn_subagent's task: a node preset whose schema is not an object takes its JSON",
          "[subagents][tool][node][regression]") {
    // Listed as "JSON task, as text", such a preset was never spawnable:
    // only an object, or text holding one, was read as its task.
    ToolFixture fx;
    const nlohmann::json node_options = {
        {"input_schema", {{"type", "array"}, {"items", {{"type", "string"}}}}}};
    fx.children.plan_preset.plugin_states["node"] =
        node::MakeNodeBinder(std::make_shared<common::SchemaCache>())(
            agent::PresetStateContext{"list-node", &node_options});
    const auto run = [&fx](nlohmann::json task) {
        return fx.Run({{"agent_preset", "list-node"}, {"task", std::move(task)}});
    };
    const nlohmann::json files = nlohmann::json::array({"a.cpp", "b.cpp"});
    SECTION("as text") {
        const auto result = run("[\"a.cpp\", \"b.cpp\"]");
        CAPTURE(result.content_text);
        CHECK_FALSE(result.is_error);
        CHECK(nlohmann::json::parse(fx.children.seeded_task) == files);
        // A JSON task, as text too, is titled by its preset.
        CHECK(fx.children.last_title == "list-node");
    }
    SECTION("as the value") {
        const auto result = run(files);
        CAPTURE(result.content_text);
        CHECK_FALSE(result.is_error);
        CHECK(nlohmann::json::parse(fx.children.seeded_task) == files);
    }
    SECTION("checked against the schema all the same") {
        const auto result = run(nlohmann::json::array({1, 2}));
        CHECK(result.is_error);
        CHECK_THAT(result.content_text, ContainsSubstring("does not match"));
    }
}

TEST_CASE("spawn_subagent's task: a node preset whose schema takes a string takes the text",
          "[subagents][tool][node][regression]") {
    // Every string task was read as JSON text: "hello" was refused and "42"
    // became a number.
    ToolFixture fx;
    const nlohmann::json node_options = {{"input_schema", {{"type", "string"}}}};
    fx.children.plan_preset.plugin_states["node"] =
        node::MakeNodeBinder(std::make_shared<common::SchemaCache>())(
            agent::PresetStateContext{"text-node", &node_options});
    const auto run = [&fx](const std::string& task) {
        return fx.Run({{"agent_preset", "text-node"}, {"task", task}});
    };
    for (const std::string task : {"hello", "42", "\"quoted\""}) {
        INFO(task);
        const auto result = run(task);
        CAPTURE(result.content_text);
        CHECK_FALSE(result.is_error);
    }
    REQUIRE_FALSE(run("42").is_error);
    CHECK(nlohmann::json::parse(fx.children.seeded_task) == nlohmann::json("42"));
    REQUIRE_FALSE(run("\"quoted\"").is_error);
    CHECK(nlohmann::json::parse(fx.children.seeded_task) == nlohmann::json("quoted"));
}

TEST_CASE("spawn_subagent's task: a node preset's input_template renders the child's seed",
          "[subagents][tool][node][input_template]") {
    // The form-spawned child gets what a `minimal run` of the node gets: its
    // checked input, rendered into its prompt.
    ToolFixture fx;
    const nlohmann::json node_options = {
        {"input_schema",
         {{"type", "object"},
          {"required", {"paths"}},
          {"properties",
           {{"paths", {{"type", "array"}, {"items", {{"type", "string"}}}}},
            {"focus", {{"type", "string"}, {"enum", {"bugs", "style"}}}}}}}},
        {"input_template",
         "Review for {{ default(input.focus, \"bugs\") }}:\n"
         "{% for p in input.paths %}{{ p }}{% if not loop.is_last %}, {% endif %}{% endfor %}"}};
    fx.children.plan_preset.plugin_states["node"] =
        node::MakeNodeBinder(std::make_shared<common::SchemaCache>())(
            agent::PresetStateContext{"review-node", &node_options});
    const auto run = [&fx](nlohmann::json task) {
        return fx.Run({{"agent_preset", "review-node"}, {"task", std::move(task)}});
    };

    SECTION("the value, rendered") {
        const auto result = run({{"paths", {"a.cpp", "b.cpp"}}, {"focus", "style"}});
        CAPTURE(result.content_text);
        CHECK_FALSE(result.is_error);
        CHECK(fx.children.seeded_task == "Review for style:\na.cpp, b.cpp");
    }
    SECTION("text holding it, rendered the same") {
        const auto result = run(R"({"paths": ["a.cpp"]})");
        CAPTURE(result.content_text);
        CHECK_FALSE(result.is_error);
        CHECK(fx.children.seeded_task == "Review for bugs:\na.cpp");
    }
    SECTION("the schema is checked first") {
        const auto result = run({{"paths", {"a.cpp"}}, {"focus", "speed"}});
        CHECK(result.is_error);
        CHECK_THAT(result.content_text, ContainsSubstring("does not match the input schema"));
        CHECK(fx.tree->LiveForTesting() == 0);
    }
}

TEST_CASE("spawn_subagent's task: an input the node's template cannot render is refused",
          "[subagents][tool][node][input_template]") {
    ToolFixture fx;
    const nlohmann::json node_options = {
        {"input_schema", {{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}}}}},
        {"input_template", "Review {{ input.path }}"}};
    fx.children.plan_preset.plugin_states["node"] =
        node::MakeNodeBinder(std::make_shared<common::SchemaCache>())(
            agent::PresetStateContext{"review-node", &node_options});

    const auto result = fx.Run({{"agent_preset", "review-node"}, {"task", nlohmann::json::object()}});

    CHECK(result.is_error);
    CHECK_THAT(result.content_text, ContainsSubstring("does not render"));
    CHECK_THAT(result.content_text, ContainsSubstring("1:"));
    // Model-visible: no config key names.
    CHECK_THAT(result.content_text, !ContainsSubstring("input_template"));
    CHECK(fx.tree->LiveForTesting() == 0);
}

TEST_CASE("spawn_subagent's task: a JSON object for a node preset, checked; a brief otherwise",
          "[subagents][tool][node]") {
    ToolFixture fx;
    // The child preset's contract, as the node plugin binds it at resolve.
    const nlohmann::json node_options = {
        {"input_schema",
         {{"type", "object"},
          {"required", {"path"}},
          {"properties", {{"path", {{"type", "string"}}}}}}}};
    const std::string child_key = "review-node";
    fx.children.plan_preset.plugin_states["node"] =
        node::MakeNodeBinder(std::make_shared<common::SchemaCache>())(
            agent::PresetStateContext{child_key, &node_options});
    const auto run = [&fx](nlohmann::json task) {
        return fx.Run({{"agent_preset", "review-node"}, {"task", std::move(task)}});
    };

    SECTION("an object is the seed, alone") {
        const auto result = run({{"path", "a.cpp"}});
        CHECK_FALSE(result.is_error);
        CHECK(nlohmann::json::parse(fx.children.seeded_task) ==
              nlohmann::json{{"path", "a.cpp"}});
    }
    SECTION("a JSON string is read leniently: blanks, a code fence, comments") {
        CHECK_FALSE(run("  {\"path\": \"a.cpp\"}\n").is_error);
        CHECK(nlohmann::json::parse(fx.children.seeded_task) ==
              nlohmann::json{{"path", "a.cpp"}});
        CHECK_FALSE(run("```json\n{\"path\": \"b.cpp\" // the one\n}\n```").is_error);
        CHECK(nlohmann::json::parse(fx.children.seeded_task) ==
              nlohmann::json{{"path", "b.cpp"}});
        CHECK_FALSE(run("```json{\"path\": \"c.cpp\"}```").is_error);
        CHECK(nlohmann::json::parse(fx.children.seeded_task) ==
              nlohmann::json{{"path", "c.cpp"}});
    }
    SECTION("prose for a node preset: refused, quoting the schema") {
        const auto result = run("review a.cpp please");
        CHECK(result.is_error);
        CHECK_THAT(result.content_text, ContainsSubstring("takes JSON as its task"));
        CHECK_THAT(result.content_text, ContainsSubstring("\"required\":[\"path\"]"));
        CHECK(fx.tree->LiveForTesting() == 0);
    }
    SECTION("an object breaking the schema: refused with the violations") {
        const auto result = run({{"path", 3}});
        CHECK(result.is_error);
        CHECK_THAT(result.content_text, ContainsSubstring("does not match"));
        CHECK_THAT(result.content_text, ContainsSubstring("/path"));
    }
    SECTION("a node's submitted result is the parent's answer, as JSON") {
        agent::ChildOutcome submitted;
        submitted.stop_reason = llm::StopReason::EndTurn;
        submitted.turn_result = nlohmann::json{{"ok", true}};
        fx.children.outcome = submitted;
        const auto result = run({{"path", "a.cpp"}});
        CHECK_FALSE(result.is_error);
        CHECK(nlohmann::json::parse(AnswerOf(result.content_text)) == nlohmann::json{{"ok", true}});
        // The JSON stands alone above the continue line: nothing rides its
        // line, so a parent reading the first line reads the value.
        CHECK(result.content_text ==
              "{\"ok\":true}\n\n"
              "[to continue this child: spawn_subagent with session_id \"child-1\" and "
              "agent_preset \"review-node\"]");
    }
    SECTION("a node's reported failure is an error with its reason") {
        agent::ChildOutcome failed;
        failed.stop_reason = llm::StopReason::EndTurn;
        failed.turn_failure = "the file does not exist";
        fx.children.outcome = failed;
        const auto result = run({{"path", "a.cpp"}});
        CHECK(result.is_error);
        CHECK_THAT(result.content_text, ContainsSubstring("the file does not exist"));
    }
}

TEST_CASE("spawn_subagent refuses a JSON task for a preset that takes a brief, and budgets one",
          "[subagents][tool][node]") {
    ToolFixture fx;
    const auto refused = fx.Run({{"agent_preset", "worker"}, {"task", {{"a", 1}}}});
    CHECK(refused.is_error);
    CHECK_THAT(refused.content_text, ContainsSubstring("takes a brief as its task, not JSON"));

    fx.children.plan_turns = 3;
    CHECK_FALSE(fx.Run({{"agent_preset", "worker"}, {"task", "x"}}).is_error);
    CHECK(fx.children.seeded_task ==
          "x\n\n(Budget: 3 rounds. The last one is for your answer, given as your reply; a tool call there is not run unless it ends your task.)");
}

TEST_CASE("spawn_subagent disclosure carries the task's first line", "[subagents][tool]") {
    ToolFixture fx;
    CHECK(fx.tool->Disclose({{"agent_preset", "lead"}, {"task", "x"}}, fx.ctx).summary ==
          "spawn subagent (lead): x");
    const auto disclosure = fx.tool->Disclose(
        {{"agent_preset", "lead"}, {"task", "first line\nsecond line"}}, fx.ctx);
    CHECK(disclosure.summary == "spawn subagent (lead): first line...");
    CHECK(disclosure.complete);
    // A continue says so, and names the child.
    CHECK(fx.tool->Disclose({{"agent_preset", "build"}, {"task", "fix it"}, {"session_id", "kid"}},
                            fx.ctx)
              .summary == "continue subagent (build) kid: fix it");
}

TEST_CASE("spawn_subagent disclosure names the preset, shows a node's input, and blanks "
          "control characters",
          "[subagents][tool]") {
    ToolFixture fx;
    // A node child runs on its JSON task: the approval is of that.
    CHECK(fx.tool->Disclose({{"agent_preset", "review-node"}, {"task", {{"path", "a.cpp"}}}},
                            fx.ctx)
              .summary == "spawn subagent (review-node) with input {\"path\":\"a.cpp\"}");
    // The prompt is a terminal: an escape sequence in the model's text is
    // shown as blanks, not run.
    const auto escaped =
        fx.tool->Disclose({{"agent_preset", "w"}, {"task", "go\x1b[2Jnow"}}, fx.ctx).summary;
    CHECK(escaped == "spawn subagent (w): go [2Jnow");
    // A C1 control (U+009B, a one-character CSI) as much as a C0 one.
    const auto c1 = fx.tool->Disclose({{"agent_preset", "w\xc2\x9b"}, {"task", "go\xc2\x9bnow"}},
                                      fx.ctx)
                        .summary;
    CHECK(c1 == "spawn subagent (w ): go now");
}

TEST_CASE("spawn_subagent's call reads as its target and task, not as JSON",
          "[subagents][tool]") {
    // The chat's collapsed row and an export's brief tool line showed the
    // raw input: {"agent_preset":"explore","task":"..."}.
    ToolFixture fx;
    CHECK(fx.tool->Summary({{"agent_preset", "explore"}, {"task", "map the parser"}}) ==
          "explore: map the parser");
    CHECK(fx.tool->Summary({{"agent_preset", "explore"}, {"task", "  first\nsecond"}}) ==
          "explore: first...");
    // A node child's JSON input, either form, is labelled by its preset.
    CHECK(fx.tool->Summary({{"agent_preset", "review-node"}, {"task", {{"path", "a.cpp"}}}}) ==
          "review-node");
    CHECK(fx.tool->Summary({{"agent_preset", "review-node"}, {"task", R"({"path": "a.cpp"})"}}) ==
          "review-node");
    // No task to name, or a blank one: the target alone, no dangling ": ".
    CHECK(fx.tool->Summary({{"agent_preset", "explore"}, {"task", 7}}) == "explore");
    CHECK(fx.tool->Summary({{"agent_preset", "explore"}, {"task", " \n "}}) == "explore");
    CHECK(fx.tool->Summary({{"agent_preset", "explore"}}) == "explore");
    // Nothing to name: the client's own summary of the input stands.
    CHECK(fx.tool->Summary({{"task", "x"}}).empty());
    CHECK(fx.tool->Summary({{"agent_preset", ""}, {"task", "x"}}).empty());
    CHECK(fx.tool->Summary({{"agent_preset", 3}, {"task", "x"}}).empty());
    CHECK(fx.tool->Summary(nlohmann::json::array()).empty());
}

TEST_CASE("spawn_subagent disclosure cuts a long task by code points and marks the cut",
          "[subagents][tool]") {
    ToolFixture fx;
    const std::string task(agent::kPermissionPreviewChars + 20, 'x');
    const auto disclosure = fx.tool->Disclose({{"agent_preset", "w"}, {"task", task}}, fx.ctx);
    CHECK(disclosure.summary ==
          std::string("spawn subagent (w): ") + std::string(agent::kPermissionPreviewChars, 'x') +
              "...");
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

TEST_CASE("a deleted session's /subagent-model choice goes with it",
          "[subagents][choices][session_deleted]") {
    testing::TempDir dir;
    plugins::PluginStorage storage(dir.path() / "plugins.db");
    auto choices = std::make_shared<subagents::ModelChoices>(&storage);
    choices->Set("s1", common::SplitModelRef("main/fast"));
    choices->Set("s2", common::SplitModelRef("main/slow"));
    subagents::ModelChoicesObserver observer(choices);
    observer.OnSessionDeleted("s1");
    CHECK_FALSE(choices->Get("s1").has_value());
    REQUIRE(choices->Get("s2").has_value());
    CHECK(choices->Get("s2")->str() == "main/slow");
    observer.OnSessionDeleted("s1");  // twice: a no-op
}
