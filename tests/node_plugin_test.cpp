// The node plugin (plugins/server/node) and the core seams it is the first
// consumer of: ToolResult::turn_result, preset tool_choice, turn gates.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "fakes.hpp"
#include "log_capture.hpp"
#include "session_events.hpp"
#include "temp_dir.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/provider_resolver.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/common/notice_tags.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_model.hpp"

#include "../plugins/server/node/input_gate.hpp"
#include "../plugins/server/node/node_config.hpp"
#include "../plugins/server/node/permission.hpp"
#include "../plugins/server/node/report_failure_tool.hpp"
#include "../plugins/server/node/response_format.hpp"
#include "../plugins/server/node/schema_cache.hpp"
#include "../plugins/server/node/submit_result_tool.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

nlohmann::json OutputSchema() {
    return nlohmann::json::parse(R"({
        "type": "object",
        "required": ["total", "currency"],
        "additionalProperties": false,
        "properties": {
            "total": {"type": "number"},
            "currency": {"type": "string", "enum": ["EUR", "USD"]}
        }
    })");
}

nlohmann::json InputSchema() {
    return nlohmann::json::parse(R"({
        "type": "object",
        "required": ["text"],
        "properties": {"text": {"type": "string"}}
    })");
}

agent::AgentPreset NodePreset(bool with_input = true, bool with_output = true) {
    agent::AgentPreset preset;
    preset.name = "node";
    preset.tools = {"*"};
    // The node plugin's own spec decides its tools, as the preset registry
    // would resolve it with no operator or preset slice.
    preset.permission_mode.tools =
        tools::ResolveSpec(node::MakePermissionSpec(), "node", nullptr, nullptr);
    preset.run_mode = tools::PermissionRunMode::Normal;
    preset.tool_choice = agent::PresetToolChoice::Required;
    nlohmann::json node = nlohmann::json::object();
    if (with_input) node["input_schema"] = InputSchema();
    if (with_output) node["output_schema"] = OutputSchema();
    preset.tool_config["node"] = node;
    return preset;
}

llm::ToolDefinition Build(const agent::AgentPreset& preset, node::SchemaCache& schemas) {
    const std::string key = "node-key";
    const agent::PresetToolEnv env;
    const std::filesystem::path root;
    return node::BuildSubmitResultDefinition(
        agent::PresetToolContext{preset, key, env, root}, schemas);
}

tools::ToolResult Submit(tools::Tool& tool, const agent::AgentPreset& preset,
                         const nlohmann::json& input) {
    tools::ToolContext ctx(common::DefaultLogger());
    if (auto it = preset.tool_config.find("node"); it != preset.tool_config.end()) {
        ctx.tool_config = &it.value();
    }
    return tool.execute(input, ctx);
}

std::optional<std::string> Gate(agent::TurnGate& gate, const agent::AgentPreset& preset,
                                const std::string& prompt) {
    return gate.Check(agent::TurnGateRequest{"s", preset, prompt});
}

}  // namespace

// --- schema cache and strictness -------------------------------------------

TEST_CASE("node: schemas compile once and report every violation with its path", "[node]") {
    node::SchemaCache schemas;
    const auto compiled = schemas.Get(OutputSchema());
    CHECK(schemas.Get(OutputSchema()) == compiled);

    CHECK(compiled->Validate(nlohmann::json{{"total", 12.5}, {"currency", "EUR"}}).empty());
    const auto violations =
        compiled->Validate(nlohmann::json{{"total", "12"}, {"currency", "GBP"}, {"x", 1}});
    CHECK(violations.size() >= 2);
    const std::string text = node::FormatViolations(violations);
    CHECK(text.find("/total") != std::string::npos);
    CHECK(text.find("/currency") != std::string::npos);
}

TEST_CASE("node: an invalid schema does not compile", "[node]") {
    node::SchemaCache schemas;
    CHECK_THROWS_AS(schemas.Get(nlohmann::json{{"type", "no-such-type"}}), std::invalid_argument);
    CHECK_THROWS_AS(schemas.Get(nlohmann::json{{"$ref", "https://example.com/s.json"}}),
                    std::invalid_argument);
}

TEST_CASE("node: strict compatibility needs every object closed and fully required", "[node]") {
    CHECK(node::IsStrictCompatible(OutputSchema()));
    CHECK_FALSE(node::IsStrictCompatible(InputSchema()));  // additionalProperties open

    auto partial = OutputSchema();
    partial["required"] = nlohmann::json::array({"total"});
    CHECK_FALSE(node::IsStrictCompatible(partial));

    auto nested = OutputSchema();
    nested["properties"]["lines"] = nlohmann::json::parse(
        R"({"type": "array", "items": {"type": "object", "properties": {"a": {"type": "string"}}}})");
    nested["required"].push_back("lines");
    CHECK_FALSE(node::IsStrictCompatible(nested));
    nested["properties"]["lines"]["items"]["required"] = nlohmann::json::array({"a"});
    nested["properties"]["lines"]["items"]["additionalProperties"] = false;
    CHECK(node::IsStrictCompatible(nested));
    // A keyword the check does not walk is not known to be strict-safe.
    for (const char* keyword : {"not", "if", "patternProperties", "contains", "additionalItems",
                                "prefixItems", "unevaluatedProperties", "unevaluatedItems"}) {
        CAPTURE(keyword);
        auto unwalked = nested;
        unwalked["properties"]["lines"][keyword] = nlohmann::json::object();
        CHECK_FALSE(node::IsStrictCompatible(unwalked));
    }
    // An open map -- an additionalProperties subschema, no type or
    // properties beside it -- is an object node, and not closed.
    auto open_map = nested;
    open_map["properties"]["lines"]["items"]["properties"]["a"] =
        nlohmann::json::parse(R"({"additionalProperties": {"type": "string"}})");
    CHECK_FALSE(node::IsStrictCompatible(open_map));
}

// --- the node slice ----------------------------------------------------------

TEST_CASE("node: the tool_config slice rejects unknown keys and non-object schemas", "[node]") {
    CHECK_NOTHROW(node::ParseNodeConfig(nlohmann::json::object()));
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json{{"output", OutputSchema()}}),
                    std::invalid_argument);
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json{{"output_schema", "object"}}),
                    std::invalid_argument);
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json::array()), std::invalid_argument);
}

// --- submit_result: the per-preset definition ------------------------------

TEST_CASE("node: submit_result advertises the preset's output schema, strict when it can be",
          "[node]") {
    node::SchemaCache schemas;
    const auto definition = Build(NodePreset(), schemas);
    CHECK(definition.name == "submit_result");
    CHECK(definition.input_schema == OutputSchema());
    CHECK(definition.strict);
}

TEST_CASE("node: submit_result is withheld from presets without an output schema", "[node]") {
    node::SchemaCache schemas;
    agent::AgentPreset plain;
    CHECK(Build(plain, schemas).name.empty());
    CHECK(Build(NodePreset(/*with_input=*/true, /*with_output=*/false), schemas).name.empty());
}

TEST_CASE("node: a broken contract fails the preset's resolution", "[node]") {
    node::SchemaCache schemas;
    auto bad_output = NodePreset();
    bad_output.tool_config["node"]["output_schema"] = nlohmann::json{{"type", 7}};
    CHECK_THROWS_AS(Build(bad_output, schemas), std::invalid_argument);

    auto bad_input = NodePreset();
    bad_input.tool_config["node"]["input_schema"] = nlohmann::json{{"type", "nope"}};
    CHECK_THROWS_AS(Build(bad_input, schemas), std::invalid_argument);

    auto typo = NodePreset();
    typo.tool_config["node"]["ouput_schema"] = OutputSchema();
    CHECK_THROWS_AS(Build(typo, schemas), std::invalid_argument);
}

TEST_CASE("node: report_failure is offered exactly where submit_result is", "[node]") {
    const std::string key = "node-key";
    const agent::PresetToolEnv env;
    const std::filesystem::path root;
    const auto build = [&](const agent::AgentPreset& preset) {
        return node::BuildReportFailureDefinition(
            agent::PresetToolContext{preset, key, env, root});
    };
    const auto offered = build(NodePreset());
    CHECK(offered.name == "report_failure");
    CHECK(offered.strict);
    CHECK(build(agent::AgentPreset{}).name.empty());
    CHECK(build(NodePreset(/*with_input=*/true, /*with_output=*/false)).name.empty());
}

TEST_CASE("node: submit_result's description always names report_failure", "[node]") {
    // Every preset offered submit_result gets report_failure too (implied
    // tools), so the failure exit is named unconditionally -- and no partial
    // result is offered instead: a strict schema rejects one.
    node::SchemaCache schemas;
    for (const std::vector<std::string>& tools :
         {std::vector<std::string>{"*"}, std::vector<std::string>{},
          std::vector<std::string>{"submit_result"}}) {
        auto preset = NodePreset();
        preset.tools = tools;
        const auto description = Build(preset, schemas).description;
        // The definition as declared: core renders the reference per request.
        CHECK(description.find("If the input does not support a valid result, call "
                               "{tool:report_failure} with the reason instead.") !=
              std::string::npos);
        CHECK(description.find("part") == std::string::npos);
    }
}

TEST_CASE("node: submit_result's description separates the call's arguments from the task's input",
          "[node]") {
    // "Input" is the task's input document; the call's payload is its
    // arguments. The schema decides what is required, so the call must
    // validate against it -- and an invalid call is not a partial submission.
    node::SchemaCache schemas;
    const auto description = Build(NodePreset(), schemas).description;
    CHECK(description.find("Your arguments to this call are the result; a text reply is not.") !=
          std::string::npos);
    CHECK(description.find("They must validate against this tool's schema.") != std::string::npos);
    CHECK(description.find("An invalid call submits nothing and returns the schema violations "
                           "to fix.") != std::string::npos);
    CHECK(description.find("match") == std::string::npos);
}

// --- implied tools: resolved through the preset registry --------------------

namespace {

// A config tree and a preset registry wired the way the plugin loader wires
// the node plugin: its tools' permission keys, its spec and its preset
// extensions, all attributed to "node".
struct NodeRegistryFixture {
    NodeRegistryFixture() {
        Write("providers.json",
              R"({"providers": {"p": {"backend": "openai", "url": "http://localhost/v1",
                                      "models": {"m": {}}}}})");
        Write("settings.json", R"({"default_model": "p/m"})");
        models.SetAttribution(node::kPluginName);
        REQUIRE(models.RegisterSpec(node::MakePermissionSpec()));
        models.ClearAttribution();
        extensions.SetAttribution(node::kPluginName);
        extensions.AddDefinitionBuilder(
            node::kSubmitToolName,
            [schemas = schemas](const agent::PresetToolContext& context) {
                return node::BuildSubmitResultDefinition(context, *schemas);
            });
        extensions.AddDefinitionBuilder(node::kFailureToolName,
                                        [](const agent::PresetToolContext& context) {
                                            return node::BuildReportFailureDefinition(context);
                                        });
        extensions.AddImpliedTools([](const agent::PresetToolContext& context) {
            return node::ImpliedTools(context.preset.tool_config);
        });
        extensions.AddPromptAppendix([](const agent::PresetToolContext& context) {
            return node::ResponseBrief(context);
        });
        extensions.AddResponseFormat([schemas = schemas](const agent::PresetToolContext& context) {
            return node::BuildResponseFormat(context, schemas);
        });
        extensions.ClearAttribution();
    }

    void Write(const std::string& relative, const std::string& contents) const {
        const auto path = dir.path() / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    // agents/<name>.md: `frontmatter` lines, plus the node slice when given.
    void WritePreset(const std::string& name, const std::string& frontmatter,
                     const std::string& node_slice) const {
        std::string text = "---\nname: " + name + "\n" + frontmatter;
        if (!node_slice.empty()) text += "tool_config:\n  node: " + node_slice + "\n";
        Write("agents/" + name + ".md", text + "---\nBody.\n");
    }

    agent::AgentPreset Resolve(const std::string& name) const {
        agent::ToolPermissionKeys keys;
        keys.all = {"read", "report_failure", "submit_result"};
        keys.by_plugin = {{"node", {"report_failure", "submit_result"}},
                          {"tools-fs", {"read"}}};
        agent::AgentPresetRegistry registry(
            dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"), keys);
        registry.SetPermissionModels(&models);
        registry.SetExtensions(&extensions);
        return registry.Resolve(name);
    }

    testing::TempDir dir;
    std::shared_ptr<node::SchemaCache> schemas = std::make_shared<node::SchemaCache>();
    tools::PermissionModelRegistry models;
    agent::PresetExtensionRegistry extensions;
};

std::string OutputSlice() { return "{output_schema: " + OutputSchema().dump() + "}"; }

std::string StructuredSlice() {
    return "{output_schema: " + OutputSchema().dump() + ", result: structured_output}";
}

tools::PermissionMode ModeOf(const agent::AgentPreset& preset, const std::string& key) {
    return preset.permission_mode.mode_for(key, {}, false);
}

}  // namespace

TEST_CASE("node: a node preset gets submit_result and report_failure without listing them",
          "[node][agent_preset_registry]") {
    NodeRegistryFixture f;
    f.WritePreset("node-a", "tools: [read]\n", OutputSlice());
    f.WritePreset("plain", "tools: [read]\n", "");
    f.WritePreset("input-only", "tools: [read]\n",
                  "{input_schema: " + InputSchema().dump() + "}");

    const auto node_a = f.Resolve("node-a");
    CHECK(node_a.tools == std::vector<std::string>{"read", "submit_result", "report_failure"});
    CHECK(node_a.tool_definition_overrides.at("submit_result").name == "submit_result");
    CHECK(node_a.tool_definition_overrides.at("report_failure").name == "report_failure");
    // Callable unprompted, a headless (allow-only) run included.
    for (const char* tool : {"submit_result", "report_failure"}) {
        CHECK(ModeOf(node_a, tool) == tools::PermissionMode::AlwaysAllow);
        CHECK(tools::apply_run_mode(ModeOf(node_a, tool), tools::PermissionRunMode::AllowOnly) ==
              tools::PermissionMode::AlwaysAllow);
    }

    // Not a node, or a node with no result to submit: nothing implied.
    for (const char* name : {"plain", "input-only"}) {
        const auto preset = f.Resolve(name);
        CHECK(preset.tools == std::vector<std::string>{"read"});
    }
}

TEST_CASE("node: a preset's deny still refuses an implied tool", "[node][agent_preset_registry]") {
    // Implying offers a tool; the permission rules still decide each call.
    NodeRegistryFixture f;
    f.WritePreset("node-deny", "tools:\n  - report_failure: deny\n", OutputSlice());

    const auto preset = f.Resolve("node-deny");
    CHECK(preset.tools == std::vector<std::string>{"report_failure", "submit_result"});
    CHECK(ModeOf(preset, "report_failure") == tools::PermissionMode::AlwaysDeny);
    CHECK(ModeOf(preset, "submit_result") == tools::PermissionMode::AlwaysAllow);
}

// --- report_failure: execution ------------------------------------------------

TEST_CASE("node: both exits declare that they end the turn", "[node]") {
    // A node's last round runs only calls to the tools that declare it: an
    // undeclared submit_result would be refused there.
    CHECK(node::MakeSubmitResultTool(std::make_shared<node::SchemaCache>())->ends_turn());
    CHECK(node::MakeReportFailureTool()->ends_turn());
}

TEST_CASE("node: report_failure ends the turn as failed with its reason", "[node]") {
    auto tool = node::MakeReportFailureTool();
    tools::ToolContext ctx(common::DefaultLogger());
    const auto result = tool->execute(nlohmann::json{{"reason", "no grand total"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK_FALSE(result.turn_result.has_value());
    REQUIRE(result.turn_failure.has_value());
    CHECK(*result.turn_failure == "no grand total");

    // A failure with no reason tells whoever ran the node nothing.
    for (const auto& bad : {nlohmann::json::object(), nlohmann::json{{"reason", "  "}},
                            nlohmann::json{{"reason", 3}}}) {
        const auto refused = tool->execute(bad, ctx);
        CHECK(refused.is_error);
        CHECK_FALSE(refused.turn_failure.has_value());
    }
}

// --- submit_result: execution -------------------------------------------------

TEST_CASE("node: a valid submission is accepted as the turn result", "[node]") {
    auto tool = node::MakeSubmitResultTool(std::make_shared<node::SchemaCache>());
    const auto input = nlohmann::json{{"total", 12.5}, {"currency", "EUR"}};
    const auto result = Submit(*tool, NodePreset(), input);
    CHECK_FALSE(result.is_error);
    REQUIRE(result.turn_result.has_value());
    CHECK(*result.turn_result == input);
}

TEST_CASE("node: a submission with background work still running is refused, naming it",
          "[node]") {
    // The session ends with the result, killing the work unseen; a long bash
    // command moves to the background on its own, so this is common.
    auto tool = node::MakeSubmitResultTool(std::make_shared<node::SchemaCache>());
    const auto preset = NodePreset();
    tools::ToolContext ctx(common::DefaultLogger());
    ctx.tool_config = &preset.tool_config.at("node");
    std::vector<tools::RunningBackgroundTask> running = {
        {"bg-3", "bash", "make test\nsecond line"}, {"py-1", "python_exec", "train()"}};
    ctx.running_tasks = [&running] { return running; };
    const auto input = nlohmann::json{{"total", 12.5}, {"currency", "EUR"}};

    auto refused = tool->execute(input, ctx);
    CHECK(refused.is_error);
    CHECK_FALSE(refused.turn_result.has_value());
    CHECK(refused.content_text.find("- bg-3 (bash): make test\n") != std::string::npos);
    CHECK(refused.content_text.find("- py-1 (python_exec): train()") != std::string::npos);
    CHECK(refused.content_text.find("wait_task") != std::string::npos);

    // Once nothing runs, the same result is accepted.
    running.clear();
    const auto accepted = tool->execute(input, ctx);
    CHECK_FALSE(accepted.is_error);
    CHECK(accepted.turn_result.has_value());
}

TEST_CASE("node: on the last round a submission is taken, and the work left running is not touched",
          "[node]") {
    // The loop waited for the turn's own work before that round, so what
    // still runs there was started in an earlier turn -- and a refusal would
    // end the turn with no result at all.
    auto tool = node::MakeSubmitResultTool(std::make_shared<node::SchemaCache>());
    const auto preset = NodePreset();
    tools::ToolContext ctx(common::DefaultLogger());
    ctx.tool_config = &preset.tool_config.at("node");
    ctx.final_round = true;
    const std::vector<tools::RunningBackgroundTask> running = {{"bg-3", "bash", "make test"}};
    ctx.running_tasks = [&running] { return running; };

    // An invalid result is still refused.
    const auto invalid = tool->execute(nlohmann::json{{"total", 12.5}}, ctx);
    CHECK(invalid.is_error);

    const auto input = nlohmann::json{{"total", 12.5}, {"currency", "EUR"}};
    const auto accepted = tool->execute(input, ctx);
    CHECK_FALSE(accepted.is_error);
    REQUIRE(accepted.turn_result.has_value());
    CHECK(*accepted.turn_result == input);
    CHECK(accepted.content_text == "Result accepted.");
}

TEST_CASE("node: an invalid submission returns the violations and no result", "[node]") {
    auto tool = node::MakeSubmitResultTool(std::make_shared<node::SchemaCache>());
    const auto result = Submit(*tool, NodePreset(), nlohmann::json{{"total", 12.5}});
    CHECK(result.is_error);
    CHECK_FALSE(result.turn_result.has_value());
    CHECK(result.content_text.find("currency") != std::string::npos);
}

TEST_CASE("node: submit_result refuses when the active preset declares no output schema",
          "[node]") {
    auto tool = node::MakeSubmitResultTool(std::make_shared<node::SchemaCache>());
    testing::LogCapture log;
    // A slice whose output schema does not compile: the third refusal path.
    agent::AgentPreset broken = NodePreset(true, /*with_output=*/false);
    broken.tool_config["node"]["output_schema"] = nlohmann::json{{"type", "no-such-type"}};
    // No node slice at all, a slice without an output schema, a broken one.
    for (const auto& preset : {agent::AgentPreset{}, NodePreset(true, /*with_output=*/false),
                               broken}) {
        const auto result = Submit(*tool, preset, nlohmann::json::object());
        CHECK(result.is_error);
        CHECK_FALSE(result.turn_result.has_value());
        // The model is told it cannot submit and how a node still ends its
        // task -- never which preset key is missing (docs/PLUGINS.md "What a
        // tool tells the model"). A node cannot end in prose, so no "tell
        // the user".
        CHECK(result.content_text ==
              "submit_result cannot take a result in this session, so nothing was submitted, "
              "and calling it again will not change that. If report_failure is among your "
              "tools, call it with the reason \"the result could not be submitted\"; otherwise "
              "stop without a result.");
    }
    // The operator's log names it, once per distinct problem, not per call.
    CHECK(log.Count("tool_config.node.output_schema") == 1);
    CHECK(log.Count("tool_config.node is invalid") == 1);
    (void)Submit(*tool, broken, nlohmann::json::object());
    CHECK(log.Count("tool_config.node is invalid") == 1);
}

// --- the input gate -------------------------------------------------------------

TEST_CASE("node: the input gate checks a node's prompt against its input schema", "[node]") {
    auto gate = node::MakeInputGate(std::make_shared<node::SchemaCache>());
    const auto preset = NodePreset();
    CHECK_FALSE(Gate(*gate, preset, R"({"text": "Total 12.50 EUR"})").has_value());

    const auto not_json = Gate(*gate, preset, "please extract the invoice");
    REQUIRE(not_json.has_value());
    CHECK(not_json->find("not JSON") != std::string::npos);

    const auto wrong = Gate(*gate, preset, R"({"text": 12})");
    REQUIRE(wrong.has_value());
    CHECK(wrong->find("/text") != std::string::npos);
}

TEST_CASE("node: the input gate passes anything for presets without an input schema", "[node]") {
    auto gate = node::MakeInputGate(std::make_shared<node::SchemaCache>());
    CHECK_FALSE(Gate(*gate, agent::AgentPreset{}, "free text").has_value());
    CHECK_FALSE(
        Gate(*gate, NodePreset(/*with_input=*/false), "free text").has_value());
}

TEST_CASE("node: a turn continuing the node's own task is not re-gated", "[node]") {
    // `minimal --resume <id> -p "continue"`: the input was checked when the
    // task started, and a follow-up is not a new input.
    auto gate = node::MakeInputGate(std::make_shared<node::SchemaCache>());
    const auto preset = NodePreset();
    const std::string prompt = "keep going: you stopped at the second page";
    CHECK_FALSE(
        gate->Check(agent::TurnGateRequest{"s", preset, prompt, /*continues_session=*/true})
            .has_value());
    CHECK(gate->Check(agent::TurnGateRequest{"s", preset, prompt, /*continues_session=*/false})
              .has_value());
}

// --- the turn gate registry ---------------------------------------------------

TEST_CASE("turn gates: first rejection wins, and a throwing gate fails closed", "[turn_gate]") {
    struct Scripted : agent::TurnGate {
        std::optional<std::string> verdict;
        bool throws = false;
        int asked = 0;
        std::optional<std::string> Check(const agent::TurnGateRequest&) override {
            ++asked;
            if (throws) throw std::runtime_error("boom");
            return verdict;
        }
    };
    agent::TurnGateRegistry registry(common::DefaultLogger());
    auto pass = std::make_shared<Scripted>();
    auto reject = std::make_shared<Scripted>();
    reject->verdict = "no";
    auto later = std::make_shared<Scripted>();
    registry.SetAttribution("p1");
    registry.Register(pass);
    registry.Register(reject);
    registry.Register(later);
    registry.ClearAttribution();

    const agent::AgentPreset preset;
    const std::string prompt = "x";
    CHECK(registry.Check({"s", preset, prompt}) == std::optional<std::string>("no"));
    CHECK(later->asked == 0);

    agent::TurnGateRegistry throwing(common::DefaultLogger());
    auto broken = std::make_shared<Scripted>();
    broken->throws = true;
    throwing.SetAttribution("broken-plugin");
    throwing.Register(broken);
    throwing.ClearAttribution();
    const auto verdict = throwing.Check({"s", preset, prompt});
    REQUIRE(verdict.has_value());
    CHECK(verdict->find("broken-plugin") != std::string::npos);

    registry.RemoveByAttribution("p1");
    CHECK(registry.CountOwnedBy("p1") == 0);
    CHECK_FALSE(registry.Check({"s", preset, prompt}).has_value());
}

// --- end to end over a session ------------------------------------------------

namespace {

// A session wired the way the registry funnel wires one: the node tool in the
// registry, the node gate in LoopConfig::turn_gates, the preset carrying the
// definition override the builder would have produced.
struct NodeSessionFixture {
    NodeSessionFixture() : observers(common::DefaultLogger()), gates(common::DefaultLogger()) {
        tools_registry.Register(node::MakeSubmitResultTool(schemas));
        tools_registry.Register(node::MakeReportFailureTool());
        gates.Register(node::MakeInputGate(schemas));
        preset = NodePreset();
        preset.tool_definition_overrides["submit_result"] = Build(preset, *schemas);
        preset.tool_definition_overrides["report_failure"] = node::BuildReportFailureDefinition(
            agent::PresetToolContext{preset, preset_key, env, root});
    }

    const std::string preset_key = "node-key";
    const agent::PresetToolEnv env;
    const std::filesystem::path root;
    // What the session's provider says it can do with a response schema.
    llm::ResponseSchemaSupport schema_support = llm::ResponseSchemaSupport::kWithTools;

    // A `result: structured_output` node, resolved through the preset
    // registry the way the plugin loader wires the node plugin: implied
    // tools, definitions, the brief and the response format. It lists
    // submit_result, which the mode withholds.
    void UseStructuredOutput(const std::string& frontmatter = "tools: [read, submit_result]\n") {
        NodeRegistryFixture registry;
        registry.WritePreset("node-so", frontmatter, StructuredSlice());
        preset = registry.Resolve("node-so");
    }

    // A `read` tool the node may call before it replies.
    void AddRead() {
        tools_registry.Register(std::make_unique<testing::FakeTool>("read", "Total 12.50 EUR"));
        preset.permission_mode.tools["read"] =
            testing::Rules({{"read", tools::PermissionMode::AlwaysAllow}}).tools.at("read");
    }

    void Start() {
        auto owned_provider = std::make_unique<testing::FakeLlmProvider>();
        owned_provider->schema_support = schema_support;
        provider = owned_provider.get();
        for (auto& response : scripted) owned_provider->PushResponse(response);
        auto owned_store = std::make_unique<testing::InMemoryHistoryStore>();
        store = owned_store.get();

        agent::SessionParams params;
        params.session_id = "sess-node";
        params.name = "node session";
        params.agent_preset = "node";
        params.project_root = std::filesystem::temp_directory_path();
        loop_config.turn_gates = &gates;
        rpc::FinishSessionWiring(params);

        session = std::make_unique<agent::Session>(
            std::move(params), preset, std::move(owned_provider), std::move(owned_store),
            tools_registry, loop_config, observers, common::DefaultLogger());
        stream = std::make_unique<testing::SessionStream>(*session);
    }

    std::optional<v1::TurnCompletedEvent> RunTurn(const std::string& prompt) {
        REQUIRE(session->SubmitTurn(prompt));
        REQUIRE(session->WaitForIdleForTesting(5s));
        for (const auto& event : stream->Drain()) {
            if (event.has_turn_completed()) return event.turn_completed();
        }
        return std::nullopt;
    }

    ~NodeSessionFixture() {
        stream.reset();
        if (session) session->Terminate();
    }

    std::shared_ptr<node::SchemaCache> schemas = std::make_shared<node::SchemaCache>();
    agent::SessionObserverRegistry observers;
    agent::TurnGateRegistry gates;
    agent::AgentPreset preset;
    agent::LoopConfig loop_config;
    tools::ToolRegistry tools_registry;
    std::vector<llm::ChatResponse> scripted;
    testing::FakeLlmProvider* provider = nullptr;
    testing::InMemoryHistoryStore* store = nullptr;
    std::unique_ptr<agent::Session> session;
    std::unique_ptr<testing::SessionStream> stream;
};

}  // namespace

TEST_CASE("node e2e: an invalid submission is retried, the valid one is the wire result",
          "[node][session]") {
    NodeSessionFixture f;
    f.scripted.push_back(testing::ToolUseResponse("t1", "submit_result", {{"total", "12.50"}}));
    f.scripted.push_back(
        testing::ToolUseResponse("t2", "submit_result", {{"total", 12.5}, {"currency", "EUR"}}));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_END_TURN);
    CHECK(nlohmann::json::parse(completed->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});
    CHECK(f.provider->call_count() == 2);
    // Every request demanded a tool call and offered the contract as the
    // tool's schema.
    for (const auto& request : f.provider->requests()) {
        CHECK(request.tool_choice.kind == llm::ToolChoiceKind::Required);
        const auto it = std::find_if(request.tools.begin(), request.tools.end(),
                                     [](const auto& tool) { return tool.name == "submit_result"; });
        REQUIRE(it != request.tools.end());
        CHECK(it->input_schema == OutputSchema());
    }
}

TEST_CASE("node e2e: under tool_choice final a prose ending is reminded into the result",
          "[node][session]") {
    // Free rounds: the model answered in prose, one reminder request demanded
    // the call, and the submission is the wire result.
    NodeSessionFixture f;
    f.preset.tool_choice = agent::PresetToolChoice::Final;
    f.scripted.push_back(testing::TextResponse("The total is 12.50 EUR."));
    f.scripted.push_back(
        testing::ToolUseResponse("t1", "submit_result", {{"total", 12.5}, {"currency", "EUR"}}));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_END_TURN);
    CHECK(nlohmann::json::parse(completed->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});
    REQUIRE(f.provider->call_count() == 2);
    CHECK(f.provider->requests()[0].tool_choice.kind == llm::ToolChoiceKind::Auto);
    CHECK(f.provider->requests()[1].tool_choice.kind == llm::ToolChoiceKind::Required);
}

TEST_CASE("node e2e: a reported failure is the wire's failure, not a result",
          "[node][session]") {
    NodeSessionFixture f;
    f.scripted.push_back(
        testing::ToolUseResponse("t1", "report_failure", {{"reason", "no grand total"}}));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "2x coffee, 1x cake"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_END_TURN);
    CHECK(completed->result_failure() == "no grand total");
    CHECK(completed->result_json().empty());
    CHECK(f.provider->call_count() == 1);
}

TEST_CASE("node e2e: input violating the contract is rejected before any provider call",
          "[node][session]") {
    NodeSessionFixture f;
    f.Start();

    const auto completed = f.RunTurn(R"({"txt": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_REJECTED);
    CHECK(completed->result_json().empty());
    CHECK(f.provider->call_count() == 0);
    CHECK(f.store->messages.empty());
}

TEST_CASE("node e2e: a follow-up turn on the node's own session is not re-gated",
          "[node][session]") {
    // `minimal --resume <id> -p "continue"`: the task's input passed the gate
    // when it started; the follow-up continues that task.
    NodeSessionFixture f;
    f.scripted.push_back(
        testing::ToolUseResponse("t1", "report_failure", {{"reason", "ran out of pages"}}));
    f.scripted.push_back(
        testing::ToolUseResponse("t2", "submit_result", {{"total", 12.5}, {"currency", "EUR"}}));
    f.Start();

    const auto first = f.RunTurn(R"({"text": "Total 12.50 EUR"})");
    REQUIRE(first.has_value());
    CHECK(first->stop_reason() == v1::STOP_REASON_END_TURN);

    const auto follow_up = f.RunTurn("continue from the second page");

    REQUIRE(follow_up.has_value());
    CHECK(follow_up->stop_reason() == v1::STOP_REASON_END_TURN);
    CHECK(nlohmann::json::parse(follow_up->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});
    CHECK(f.provider->call_count() == 2);
}

TEST_CASE("node e2e: a rejected first turn leaves the next first turn gated",
          "[node][session]") {
    // Nothing was persisted, so there is no task to continue.
    NodeSessionFixture f;
    f.Start();

    CHECK(f.RunTurn("not json")->stop_reason() == v1::STOP_REASON_REJECTED);
    CHECK(f.RunTurn("still not json")->stop_reason() == v1::STOP_REASON_REJECTED);
    CHECK(f.provider->call_count() == 0);
}

namespace {

std::vector<std::string> OfferedNames(const llm::ChatRequest& request) {
    std::vector<std::string> names;
    for (const auto& tool : request.tools) names.push_back(tool.name);
    std::sort(names.begin(), names.end());
    return names;
}

}  // namespace

TEST_CASE("node e2e: a node that lists neither tool is offered both and can call both",
          "[node][session]") {
    NodeRegistryFixture registry;
    registry.WritePreset("node-a", "", OutputSlice());
    NodeSessionFixture f;
    f.preset = registry.Resolve("node-a");
    REQUIRE(f.preset.tools == std::vector<std::string>{"submit_result", "report_failure"});
    f.scripted.push_back(
        testing::ToolUseResponse("t1", "report_failure", {{"reason", "no grand total"}}));
    f.scripted.push_back(
        testing::ToolUseResponse("t2", "submit_result", {{"total", 12.5}, {"currency", "EUR"}}));
    f.Start();

    const auto failed = f.RunTurn("2x coffee");
    REQUIRE(failed.has_value());
    CHECK(failed->result_failure() == "no grand total");

    const auto submitted = f.RunTurn("Total 12.50 EUR");
    REQUIRE(submitted.has_value());
    CHECK(nlohmann::json::parse(submitted->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});

    REQUIRE(f.provider->call_count() == 2);
    for (const auto& request : f.provider->requests()) {
        CHECK(OfferedNames(request) ==
              std::vector<std::string>{"report_failure", "submit_result"});
    }
}

TEST_CASE("node e2e: a denied report_failure is refused, and submit_result still ends the turn",
          "[node][session]") {
    NodeRegistryFixture registry;
    registry.WritePreset("node-deny", "tools:\n  - report_failure: deny\n", OutputSlice());
    NodeSessionFixture f;
    f.preset = registry.Resolve("node-deny");
    f.scripted.push_back(
        testing::ToolUseResponse("t1", "report_failure", {{"reason", "no grand total"}}));
    f.scripted.push_back(
        testing::ToolUseResponse("t2", "submit_result", {{"total", 12.5}, {"currency", "EUR"}}));
    f.Start();

    const auto completed = f.RunTurn("Total 12.50 EUR");

    REQUIRE(completed.has_value());
    CHECK(completed->result_failure().empty());
    CHECK(nlohmann::json::parse(completed->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});
    REQUIRE(f.provider->call_count() == 2);
    // The refusal reached the model as the call's result.
    bool refused = false;
    for (const auto& message : f.provider->requests()[1].messages) {
        for (const auto& content : message.content) {
            const auto* result = std::get_if<llm::ToolResultBlock>(&content);
            if (result == nullptr || result->tool_use_id != "t1") continue;
            CHECK(result->is_error);
            for (const auto& block : result->content) {
                const auto* text = std::get_if<llm::TextBlock>(&block);
                if (text != nullptr &&
                    text->text.find("permission denied for tool: report_failure") !=
                        std::string::npos) {
                    refused = true;
                }
            }
        }
    }
    CHECK(refused);
}

// --- result: structured_output ------------------------------------------------

namespace {

const llm::ToolDefinition* Offered(const llm::ChatRequest& request, const std::string& name) {
    const auto it = std::find_if(request.tools.begin(), request.tools.end(),
                                 [&](const auto& tool) { return tool.name == name; });
    return it == request.tools.end() ? nullptr : &*it;
}

}  // namespace

TEST_CASE("node: result takes tool_call or structured_output, and the latter needs an output schema",
          "[node][structured_output]") {
    CHECK(node::ParseNodeConfig(nlohmann::json::object()).result == node::ResultMode::kToolCall);
    CHECK(node::ParseNodeConfig(nlohmann::json{{"output_schema", OutputSchema()},
                                               {"result", "tool_call"}})
              .result == node::ResultMode::kToolCall);
    CHECK(node::ParseNodeConfig(nlohmann::json{{"output_schema", OutputSchema()},
                                               {"result", "structured_output"}})
              .result == node::ResultMode::kStructuredOutput);
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json{{"output_schema", OutputSchema()},
                                                         {"result", "json_mode"}}),
                    std::invalid_argument);
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json{{"result", "structured_output"}}),
                    std::invalid_argument);
}

TEST_CASE("node: a structured_output preset resolves without submit_result, with the reply's form",
          "[node][structured_output][agent_preset_registry]") {
    NodeRegistryFixture f;
    f.WritePreset("node-so", "tools: [read]\n", StructuredSlice());
    f.WritePreset("node-so-listed", "tools: [read, submit_result]\n", StructuredSlice());
    f.WritePreset("node-tc", "tools: [read]\n", OutputSlice());

    const auto so = f.Resolve("node-so");
    // report_failure alone is implied; submit_result is withheld even where
    // a preset lists it.
    CHECK(so.tools == std::vector<std::string>{"read", "report_failure"});
    CHECK(so.tool_definition_overrides.at("submit_result").name.empty());
    CHECK(f.Resolve("node-so-listed").tool_definition_overrides.at("submit_result").name.empty());
    CHECK(so.tool_definition_overrides.at("report_failure").name == "report_failure");
    REQUIRE(so.response_format.has_value());
    CHECK(so.response_format->schema.name == "result");
    CHECK(so.response_format->schema.schema == OutputSchema());
    CHECK(so.response_format->schema.strict);  // closed and fully required
    // With tools off, the failure exit rides the form: the result or
    // report_failure's arguments under its name. Never strict (a root anyOf).
    REQUIRE(so.response_format->tool_less.has_value());
    const auto& tool_less = so.response_format->tool_less->schema;
    REQUIRE(tool_less.at("anyOf").size() == 2);
    CHECK(tool_less.at("anyOf")[0] == OutputSchema());
    CHECK(tool_less.at("anyOf")[1].at("required") == nlohmann::json::array({"report_failure"}));
    CHECK_FALSE(so.response_format->tool_less->strict);
    // The brief: the final reply is the result, its schema, the failure exit.
    CHECK(so.system_prompt.find("that reply is the task's result") != std::string::npos);
    CHECK(so.system_prompt.find("\"currency\"") != std::string::npos);
    CHECK(so.system_prompt.find("call report_failure with the reason") != std::string::npos);
    CHECK(so.system_prompt.find(R"({"report_failure": {"reason": "..."}})") != std::string::npos);

    // tool_call, the default: today's shape, no response format, no brief.
    const auto tc = f.Resolve("node-tc");
    CHECK_FALSE(tc.response_format.has_value());
    CHECK(tc.tool_definition_overrides.at("submit_result").name == "submit_result");
    CHECK(tc.system_prompt.find("that reply is the task's result") == std::string::npos);
}

TEST_CASE("node: structured_output with a tool_choice that demands a call fails the resolve",
          "[node][structured_output][agent_preset_registry]") {
    NodeRegistryFixture f;
    f.WritePreset("node-final", "tool_choice: final\n", StructuredSlice());
    f.WritePreset("node-required", "tool_choice: required\n", StructuredSlice());
    f.WritePreset("node-no-schema", "", "{result: structured_output}");
    for (const std::string choice : {"final", "required"}) {
        try {
            (void)f.Resolve("node-" + choice);
            FAIL("resolved");
        } catch (const std::exception& error) {
            const std::string what = error.what();
            CHECK(what.find("node-" + choice) != std::string::npos);
            CHECK(what.find("tool_choice " + choice) != std::string::npos);
            CHECK(what.find("plugin 'node'") != std::string::npos);
        }
    }
    CHECK_THROWS(f.Resolve("node-no-schema"));
}

TEST_CASE("node: the final reply's verdict -- a result, or why it is not one",
          "[node][structured_output]") {
    node::SchemaCache schemas;
    const auto& schema = *schemas.Get(OutputSchema());
    const nlohmann::json expected{{"total", 12.5}, {"currency", "EUR"}};

    CHECK(node::JudgeReply(R"({"total": 12.5, "currency": "EUR"})", schema).result == expected);
    CHECK(node::JudgeReply("\n  {\"total\": 12.5, \"currency\": \"EUR\"}\n", schema).result ==
          expected);
    // One fence around the whole reply is no part of the value.
    CHECK(node::JudgeReply("```json\n{\"total\": 12.5, \"currency\": \"EUR\"}\n```", schema)
              .result == expected);

    const auto prose = node::JudgeReply("The total is 12.50 EUR.", schema);
    CHECK_FALSE(prose.result.has_value());
    REQUIRE(prose.failure.has_value());
    CHECK(prose.failure->find("not a JSON value") != std::string::npos);
    CHECK(prose.failure->find("The total is 12.50 EUR.") != std::string::npos);

    const auto invalid = node::JudgeReply(R"({"total": "12.50", "currency": "GBP"})", schema);
    CHECK_FALSE(invalid.result.has_value());
    REQUIRE(invalid.failure.has_value());
    CHECK(invalid.failure->find("does not validate") != std::string::npos);
    CHECK(invalid.failure->find("/total") != std::string::npos);
    CHECK(invalid.failure->find("/currency") != std::string::npos);

    const auto empty = node::JudgeReply("  \n", schema);
    REQUIRE(empty.failure.has_value());
    CHECK(empty.failure->find("empty") != std::string::npos);

    // Two blocks are not one fence around the whole; a fence inside a string
    // value is no block of its own.
    CHECK_FALSE(node::JudgeReply("```\n{}\n```\n```\n{}\n```", schema).result.has_value());
    node::SchemaCache free_schemas;
    const auto& any_note = *free_schemas.Get(nlohmann::json{{"type", "object"}});
    CHECK(node::JudgeReply("```json\n{\"note\": \"use ``` fences\"}\n```", any_note).result ==
          nlohmann::json{{"note", "use ``` fences"}});

    // The failure form: its reason is the turn's failure.
    const auto failed =
        node::JudgeReply(R"({"report_failure": {"reason": "no grand total"}})", schema);
    CHECK_FALSE(failed.result.has_value());
    CHECK(failed.failure == "no grand total");
    CHECK(failed.reported);  // final: never asked for again
    // A blank reason is still the form, reported as one without a reason.
    const auto blank = node::JudgeReply(R"({"report_failure": {"reason": " "}})", schema);
    REQUIRE(blank.failure.has_value());
    CHECK(blank.reported);
    CHECK(blank.failure->find("without a reason") != std::string::npos);
    // Anything beside the reason is not the form: the violations stand.
    const auto extra =
        node::JudgeReply(R"({"report_failure": {"reason": "x", "code": 1}})", schema);
    REQUIRE(extra.failure.has_value());
    CHECK_FALSE(extra.reported);
    CHECK(extra.failure->find("does not validate") != std::string::npos);
    CHECK_FALSE(invalid.reported);
    CHECK_FALSE(prose.reported);

    // The quoted reply shows no control bytes, and is capped.
    const auto noisy = node::JudgeReply("bad\x1b[31m reply\x07", schema);
    REQUIRE(noisy.failure.has_value());
    CHECK(noisy.failure->find('\x1b') == std::string::npos);
    CHECK(noisy.failure->find('\x07') == std::string::npos);
    CHECK(noisy.failure->find("bad?[31m reply?") != std::string::npos);
    const auto long_reply = node::JudgeReply(std::string(500, 'x'), schema);
    REQUIRE(long_reply.failure.has_value());
    CHECK(long_reply.failure->size() < 300);
    CHECK(long_reply.failure->find("...\"") != std::string::npos);
}

TEST_CASE("node: the tool-less form hoists the schema's definitions to its root",
          "[node][structured_output]") {
    NodeRegistryFixture f;
    const nlohmann::json schema = nlohmann::json::parse(R"({
        "type": "object", "required": ["line"], "additionalProperties": false,
        "properties": {"line": {"$ref": "#/definitions/line"}},
        "definitions": {"line": {"type": "string"}}
    })");
    f.WritePreset("node-defs", "",
                  "{output_schema: " + schema.dump() + ", result: structured_output}");
    const auto preset = f.Resolve("node-defs");
    REQUIRE(preset.response_format.has_value());
    const auto& tool_less = preset.response_format->tool_less->schema;
    CHECK(tool_less.at("definitions") == schema.at("definitions"));
    CHECK_FALSE(tool_less.at("anyOf")[0].contains("definitions"));
    // And it still compiles and judges: the reference resolves at the root.
    node::SchemaCache schemas;
    CHECK(schemas.Get(tool_less)->Validate(nlohmann::json{{"line", "x"}}).empty());
    CHECK_FALSE(schemas.Get(tool_less)->Validate(nlohmann::json{{"line", 1}}).empty());
}

TEST_CASE("node: a stray submit_result in structured_output points at the final reply",
          "[node][structured_output]") {
    auto schemas = std::make_shared<node::SchemaCache>();
    auto tool = node::MakeSubmitResultTool(schemas);
    auto preset = NodePreset();
    preset.tool_config["node"]["result"] = "structured_output";
    const auto result = Submit(*tool, preset, {{"total", 12.5}, {"currency", "EUR"}});
    CHECK(result.is_error);
    CHECK_FALSE(result.turn_result.has_value());
    CHECK(result.content_text.find("this task's result is your final reply") != std::string::npos);
    CHECK(result.content_text.find("report_failure") != std::string::npos);
    CHECK(result.content_text.find("tool_config") == std::string::npos);
}

TEST_CASE("node: a provider without structured outputs refuses a structured_output preset",
          "[node][structured_output][provider]") {
    NodeSessionFixture f;
    f.UseStructuredOutput();
    f.preset.key = "node-so";
    f.preset.model_ref = {"local", "m"};
    f.preset.provider_kind = "fake";
    f.preset.provider.dialect = "deepseek";

    testing::FakeLlmProvider none;  // says nothing: kNone
    try {
        agent::CheckResponseFormatSupport(f.preset, none);
        FAIL("accepted");
    } catch (const std::runtime_error& error) {
        const std::string what = error.what();
        CHECK(what.find("node-so") != std::string::npos);
        CHECK(what.find("local/m") != std::string::npos);
        CHECK(what.find("backend 'fake', dialect 'deepseek'") != std::string::npos);
        CHECK(what.find("structured outputs") != std::string::npos);
    }
    testing::FakeLlmProvider some;
    some.schema_support = llm::ResponseSchemaSupport::kWithoutTools;
    CHECK_NOTHROW(agent::CheckResponseFormatSupport(f.preset, some));
    // A preset without a response format runs anywhere.
    CHECK_NOTHROW(agent::CheckResponseFormatSupport(NodePreset(), none));

    // Where a preset meets its provider: Acquire refuses the pair.
    llm::ProviderFactoryRegistry factories;
    REQUIRE(factories.Register("fake", [](const llm::ProviderConfig&) {
        return std::make_unique<testing::FakeLlmProvider>();
    }));
    config::ProvidersConfig catalog;
    agent::ProviderResolver resolver(catalog, factories, common::DefaultLogger());
    CHECK_THROWS_AS(resolver.Acquire(f.preset), std::runtime_error);
    auto plain = f.preset;
    plain.response_format.reset();
    CHECK(resolver.Acquire(plain) != nullptr);
}

TEST_CASE("node e2e: structured_output -- a valid final reply is the wire result",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.UseStructuredOutput();
    f.scripted.push_back(testing::ToolUseResponse("t1", "read", {{"path", "x"}}));
    f.scripted.push_back(testing::TextResponse(R"({"total": 12.5, "currency": "EUR"})"));
    f.AddRead();
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_END_TURN);
    CHECK(nlohmann::json::parse(completed->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});
    CHECK(completed->result_failure().empty());
    REQUIRE(f.provider->call_count() == 2);
    for (const auto& request : f.provider->requests()) {
        // Native structured outputs on every request, beside the tools.
        REQUIRE(request.response_schema.has_value());
        CHECK(request.response_schema->schema == OutputSchema());
        CHECK(request.response_schema->strict);
        CHECK(request.tool_choice.kind == llm::ToolChoiceKind::Auto);
        CHECK(Offered(request, "submit_result") == nullptr);
        CHECK(Offered(request, "report_failure") != nullptr);
    }
}

TEST_CASE("node e2e: structured_output -- an invalid final reply is the turn's failure",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.UseStructuredOutput();
    f.scripted.push_back(testing::TextResponse(R"({"total": "12.50"})"));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_END_TURN);
    CHECK(completed->result_json().empty());
    CHECK(completed->result_failure().find("does not validate") != std::string::npos);
    CHECK(completed->result_failure().find("'currency'") != std::string::npos);
    CHECK(f.provider->call_count() == 1);
}

TEST_CASE("node e2e: structured_output -- report_failure still ends the task as failed",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.UseStructuredOutput();
    f.scripted.push_back(
        testing::ToolUseResponse("t1", "report_failure", {{"reason", "no grand total"}}));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "2x coffee, 1x cake"})");

    REQUIRE(completed.has_value());
    CHECK(completed->result_failure() == "no grand total");
    CHECK(completed->result_json().empty());
    CHECK(f.provider->call_count() == 1);
}

TEST_CASE("node e2e: structured_output -- a reply cut by its output limit is no verdict",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.UseStructuredOutput();
    auto cut = testing::TextResponse(R"({"total": 12.)");
    cut.stop_reason = llm::StopReason::MaxTokens;
    f.scripted.push_back(cut);
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_MAX_TOKENS);
    CHECK(completed->result_json().empty());
    CHECK(completed->result_failure().empty());
}

TEST_CASE("node e2e: structured_output on a backend without the pair -- the schema rides the "
          "yank only, the nudge's request is a normal round's",
          "[node][structured_output][session]") {
    // llama.cpp: a response schema beside callable tools is refused, so the
    // tool rounds go without it. The last round of the `steps` budget (the
    // nudge) is a normal round's request, with the notice asking for the
    // result's form; a call there is refused, and the yank -- tools off --
    // carries the form.
    NodeSessionFixture f;
    f.schema_support = llm::ResponseSchemaSupport::kWithoutTools;
    f.UseStructuredOutput();
    f.preset.steps = 2;
    f.AddRead();
    f.scripted.push_back(testing::ToolUseResponse("t1", "read", {{"path", "x"}}));
    f.scripted.push_back(testing::ToolUseResponse("t2", "read", {{"path", "y"}}));
    f.scripted.push_back(testing::TextResponse(R"({"total": 12.5, "currency": "EUR"})"));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(nlohmann::json::parse(completed->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});
    CHECK(completed->hit_max_turns());  // a result from the last round may be partial
    REQUIRE(f.provider->call_count() == 3);
    const auto& first = f.provider->requests()[0];
    CHECK_FALSE(first.response_schema.has_value());
    const auto& nudge = f.provider->requests()[1];
    CHECK(nudge.tool_choice.kind == first.tool_choice.kind);
    CHECK(nudge.tools.size() == first.tools.size());
    CHECK_FALSE(nudge.response_schema.has_value());
    const auto& last = f.provider->requests()[2];
    CHECK(last.tool_choice.kind == llm::ToolChoiceKind::None);
    CHECK(last.tools.size() == nudge.tools.size());  // tools off, the array kept
    REQUIRE(last.response_schema.has_value());
    CHECK(last.response_schema->schema == f.preset.response_format->tool_less->schema);
    // The nudge's read was refused, not run.
    const auto& refused =
        std::get<llm::ToolResultBlock>(last.messages.back().content.at(0));
    CHECK(refused.is_error);
    CHECK(std::get<llm::TextBlock>(refused.content.at(0)).text ==
          "Not run: this turn's tool-round budget is spent. Answer now from what you have.");
    const auto& notice = nudge.messages.back();
    REQUIRE(notice.role == llm::Role::User);
    const std::string text = llm::TextOf(notice);
    CHECK(text.find(std::string(common::kFinalRoundTag)) != std::string::npos);
    CHECK(text.find("in the form your instructions set for it") != std::string::npos);
    CHECK(text.find("A partial answer is a valid result") == std::string::npos);
}

TEST_CASE("node e2e: structured_output on a backend without the pair -- a valid free reply is "
          "the result",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.schema_support = llm::ResponseSchemaSupport::kWithoutTools;
    f.UseStructuredOutput();
    f.scripted.push_back(
        testing::TextResponse("```json\n{\"total\": 12.5, \"currency\": \"EUR\"}\n```"));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(nlohmann::json::parse(completed->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});
    // No second request: the free reply passed.
    REQUIRE(f.provider->call_count() == 1);
    CHECK_FALSE(f.provider->requests()[0].response_schema.has_value());
}

TEST_CASE("node e2e: structured_output on a backend without the pair -- a free reply that is no "
          "result gets one result round under the form",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.schema_support = llm::ResponseSchemaSupport::kWithoutTools;
    f.UseStructuredOutput();
    f.scripted.push_back(testing::TextResponse("The total is 12.50 EUR."));
    f.scripted.push_back(testing::TextResponse(R"({"total": 12.5, "currency": "EUR"})"));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_END_TURN);
    CHECK(nlohmann::json::parse(completed->result_json()) ==
          nlohmann::json{{"total", 12.5}, {"currency", "EUR"}});
    CHECK(completed->result_failure().empty());
    CHECK_FALSE(completed->hit_max_turns());
    REQUIRE(f.provider->call_count() == 2);
    const auto& first = f.provider->requests()[0];
    CHECK_FALSE(first.response_schema.has_value());
    CHECK(first.tool_choice.kind == llm::ToolChoiceKind::Auto);
    // The result round: tools kept in the array, none callable, the
    // tool-less form (with its failure branch) enforced, after the notice.
    const auto& round = f.provider->requests()[1];
    CHECK(round.tool_choice.kind == llm::ToolChoiceKind::None);
    CHECK(round.tools.size() == first.tools.size());
    REQUIRE(round.response_schema.has_value());
    CHECK(round.response_schema->schema == f.preset.response_format->tool_less->schema);
    const std::string notice = llm::TextOf(round.messages.back());
    CHECK(notice.find(std::string(common::kFinalRoundTag)) != std::string::npos);
    CHECK(notice.find("is not the task's result") != std::string::npos);
    CHECK(notice.find("form your instructions give for a failure") != std::string::npos);
}

TEST_CASE("node e2e: structured_output -- the result round's verdict is final",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.schema_support = llm::ResponseSchemaSupport::kWithoutTools;
    f.UseStructuredOutput();
    f.scripted.push_back(testing::TextResponse("The total is 12.50 EUR."));
    f.scripted.push_back(
        testing::TextResponse(R"({"report_failure": {"reason": "the currency is unclear"}})"));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50"})");

    REQUIRE(completed.has_value());
    // Its failure branch is the turn's failure, as the call would be; no
    // third request follows.
    CHECK(completed->result_json().empty());
    CHECK(completed->result_failure() == "the currency is unclear");
    CHECK(f.provider->call_count() == 2);
}

TEST_CASE("node e2e: structured_output -- a backend that takes the pair never needs a result "
          "round, and its last round's nudge is a normal request",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.UseStructuredOutput();
    f.preset.steps = 1;
    f.scripted.push_back(
        testing::TextResponse(R"({"report_failure": {"reason": "no grand total"}})"));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "2x coffee"})");

    REQUIRE(completed.has_value());
    CHECK(completed->result_failure() == "no grand total");
    REQUIRE(f.provider->call_count() == 1);
    // Tools callable as in any round, so the form is the plain schema; a
    // reply in the failure shape is a failure in any round.
    const auto& last = f.provider->requests()[0];
    CHECK(last.tool_choice.kind == llm::ToolChoiceKind::Auto);
    REQUIRE(last.response_schema.has_value());
    CHECK(last.response_schema->schema == f.preset.response_format->schema.schema);
    const std::string notice = llm::TextOf(last.messages.back());
    CHECK(notice.find("in the form your instructions set for it") != std::string::npos);
    // report_failure runs in this round: the notice names it as the failure.
    CHECK(notice.find("call `report_failure` to say why") != std::string::npos);
    CHECK(notice.find("no tool call runs in it but one to `report_failure`") != std::string::npos);
}

TEST_CASE("node e2e: structured_output on a backend without the pair -- a free reply in the "
          "failure form is final, never asked for again",
          "[node][structured_output][session]") {
    NodeSessionFixture f;
    f.schema_support = llm::ResponseSchemaSupport::kWithoutTools;
    f.UseStructuredOutput();
    f.scripted.push_back(
        testing::TextResponse(R"({"report_failure": {"reason": "no grand total"}})"));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "2x coffee"})");

    REQUIRE(completed.has_value());
    CHECK(completed->result_failure() == "no grand total");
    CHECK(completed->result_json().empty());
    CHECK(f.provider->call_count() == 1);
}

TEST_CASE("node e2e: structured_output -- a call on a tool-less round is no result, and fails "
          "the turn",
          "[node][structured_output][session]") {
    // No tool runs with tools off; a backend that calls one anyway leaves no
    // reply to judge. The turn fails rather than ending as a bare ToolUse,
    // which a headless run would report as success.
    NodeSessionFixture f;
    f.UseStructuredOutput();
    f.AddRead();
    f.preset.steps = 1;
    // The nudge's call is refused; the yank turns tools off, and the
    // backend calls one anyway.
    f.scripted.push_back(testing::ToolUseResponse("t1", "read", {{"path", "x"}}));
    f.scripted.push_back(testing::ToolUseResponse("t2", "read", {{"path", "x"}}));
    f.Start();

    const auto completed = f.RunTurn(R"({"text": "Total 12.50 EUR"})");

    REQUIRE(completed.has_value());
    CHECK(completed->result_json().empty());
    CHECK(completed->result_failure().find("empty") != std::string::npos);
    CHECK(f.provider->call_count() == 2);
    CHECK(f.provider->requests()[1].tool_choice.kind == llm::ToolChoiceKind::None);
}
