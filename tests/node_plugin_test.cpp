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
#include "minimal/testing/temp_dir.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_model.hpp"

#include "../plugins/server/node/contract_service.hpp"
#include "../plugins/server/node/input_gate.hpp"
#include "../plugins/server/node/node_config.hpp"
#include "../plugins/server/node/permission.hpp"
#include "../plugins/server/node/report_failure_tool.hpp"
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

// A preset's node options.
nlohmann::json NodeOptions(bool with_input = true, bool with_output = true) {
    nlohmann::json node = nlohmann::json::object();
    if (with_input) node["input_schema"] = InputSchema();
    if (with_output) node["output_schema"] = OutputSchema();
    return node;
}

// The state the plugin's binder makes of `options`, as a preset's resolve
// binds it. Throws what the binder throws.
config::PresetState BindNode(const nlohmann::json& options) {
    static const auto schemas = std::make_shared<node::SchemaCache>();
    const std::string key = "node-key";
    return node::MakeNodeBinder(schemas)(agent::PresetStateContext{key, &options});
}

// The node state a preset carries, as core hands it to the plugin's code.
const void* StateOf(const agent::AgentPreset& preset) {
    return config::PresetStateOf(preset.plugin_states, node::kPluginName);
}

agent::AgentPreset NodePreset(bool with_input = true, bool with_output = true) {
    agent::AgentPreset preset;
    preset.name = "node";
    preset.tools = {"submit_result", "report_failure"};
    // The node plugin's own spec decides its tools, as the preset registry
    // would resolve it with no operator or preset slice.
    preset.permission_mode.tools =
        tools::ResolveSpec(node::MakePermissionSpec(), "node", nullptr, nullptr);
    preset.run_mode = tools::PermissionRunMode::Normal;
    preset.tool_choice = agent::PresetToolChoice::Required;
    preset.plugin_states[node::kPluginName] = BindNode(NodeOptions(with_input, with_output));
    return preset;
}

llm::ToolDefinition Build(const agent::AgentPreset& preset) {
    const std::string key = "node-key";
    const agent::PresetToolEnv env;
    const std::filesystem::path root;
    return node::BuildSubmitResultDefinition(
        agent::PresetToolContext{preset, key, env, root, StateOf(preset)});
}

tools::ToolResult Submit(tools::Tool& tool, const agent::AgentPreset& preset,
                         const nlohmann::json& input) {
    tools::ToolContext ctx(common::DefaultLogger());
    ctx.preset_state = StateOf(preset);
    return tool.execute(input, ctx);
}

std::optional<std::string> Gate(agent::TurnGate& gate, const agent::AgentPreset& preset,
                                const std::string& prompt) {
    agent::TurnGateRequest request{"s", preset, prompt};
    request.preset_state = StateOf(preset);
    return gate.Check(request);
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
    // The schema is the tool's parameters: only a closed object root is one
    // strict mode takes.
    CHECK_FALSE(node::IsStrictCompatible(nlohmann::json::object()));
    CHECK_FALSE(node::IsStrictCompatible(nlohmann::json{{"type", "string"}}));
    CHECK_FALSE(node::IsStrictCompatible(true));
    // oneOf/allOf are outside strict mode's subset at any depth; anyOf is in.
    for (const char* combinator : {"oneOf", "allOf"}) {
        CAPTURE(combinator);
        auto combined = nested;
        combined["properties"]["lines"]["items"]["properties"]["a"] =
            nlohmann::json{{combinator, nlohmann::json::array({{{"type", "string"}}})}};
        CHECK_FALSE(node::IsStrictCompatible(combined));
    }
    auto any_of = nested;
    any_of["properties"]["lines"]["items"]["properties"]["a"] = nlohmann::json::parse(
        R"({"anyOf": [{"type": "string"}, {"type": "null"}]})");
    CHECK(node::IsStrictCompatible(any_of));
    // A boolean subschema constrains nothing.
    auto boolean = nested;
    boolean["properties"]["lines"]["items"]["properties"]["a"] = true;
    CHECK_FALSE(node::IsStrictCompatible(boolean));
    // Nor does an empty one, or one with only a description.
    for (const auto& shapeless :
         {nlohmann::json::object(), nlohmann::json{{"description", "anything"}}}) {
        auto open = nested;
        open["properties"]["lines"]["items"]["properties"]["a"] = shapeless;
        CHECK_FALSE(node::IsStrictCompatible(open));
    }
    // An array shaped by its items alone is a shape.
    auto items_only = nested;
    items_only["properties"]["lines"]["items"]["properties"]["a"] =
        nlohmann::json{{"items", {{"type", "string"}}}};
    CHECK(node::IsStrictCompatible(items_only));
}

TEST_CASE("node: the schema cache stays bounded and still answers", "[node]") {
    node::SchemaCache schemas;
    for (std::size_t i = 0; i <= node::kMaxCachedSchemas; ++i) {
        schemas.Get(nlohmann::json{{"type", "object"}, {"title", std::to_string(i)}});
    }
    CHECK(schemas.size() <= node::kMaxCachedSchemas);
    CHECK(schemas.Get(OutputSchema())->Validate(nlohmann::json::object()).size() > 0);
}

// --- the node slice ----------------------------------------------------------

TEST_CASE("node: its options reject unknown keys and non-object schemas", "[node]") {
    CHECK_NOTHROW(node::ParseNodeConfig(nlohmann::json::object()));
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json{{"output", OutputSchema()}}),
                    std::invalid_argument);
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json{{"output_schema", "object"}}),
                    std::invalid_argument);
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json::array()), std::invalid_argument);
    // The output schema becomes a tool's parameters: an object root only.
    CHECK_THROWS_AS(node::ParseNodeConfig(nlohmann::json{{"output_schema", {{"type", "string"}}}}),
                    std::invalid_argument);
    CHECK_THROWS_AS(
        node::ParseNodeConfig(nlohmann::json{{"output_schema", nlohmann::json::object()}}),
        std::invalid_argument);
    CHECK_NOTHROW(node::ParseNodeConfig(nlohmann::json{{"input_schema", {{"type", "string"}}}}));
}

// --- submit_result: the per-preset definition ------------------------------

TEST_CASE("node: submit_result advertises the preset's output schema, strict when it can be",
          "[node]") {
    const auto definition = Build(NodePreset());
    CHECK(definition.name == "submit_result");
    CHECK(definition.input_schema == OutputSchema());
    CHECK(definition.strict);
}

TEST_CASE("node: submit_result is withheld from presets without an output schema", "[node]") {
    agent::AgentPreset plain;
    CHECK(Build(plain).name.empty());
    CHECK(Build(NodePreset(/*with_input=*/true, /*with_output=*/false)).name.empty());
}

TEST_CASE("node: a broken contract fails the preset's binding", "[node]") {
    // Bound once when the preset resolves: both schemas compile there.
    auto bad_output = NodeOptions();
    bad_output["output_schema"] = nlohmann::json{{"type", 7}};
    CHECK_THROWS_AS(BindNode(bad_output), std::invalid_argument);

    auto bad_input = NodeOptions();
    bad_input["input_schema"] = nlohmann::json{{"type", "nope"}};
    CHECK_THROWS_AS(BindNode(bad_input), std::invalid_argument);

    auto typo = NodeOptions();
    typo["ouput_schema"] = OutputSchema();
    CHECK_THROWS_AS(BindNode(typo), std::invalid_argument);

    // A preset that gives no node options is no node: no state.
    const std::string key = "plain";
    CHECK(node::MakeNodeBinder(std::make_shared<node::SchemaCache>())(
              agent::PresetStateContext{key, nullptr}) == nullptr);
}

TEST_CASE("node: report_failure is offered exactly where submit_result is", "[node]") {
    const std::string key = "node-key";
    const agent::PresetToolEnv env;
    const std::filesystem::path root;
    const auto build = [&](const agent::AgentPreset& preset) {
        return node::BuildReportFailureDefinition(
            agent::PresetToolContext{preset, key, env, root, StateOf(preset)});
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
    for (const std::vector<std::string>& tools :
         {std::vector<std::string>{"submit_result", "report_failure"}, std::vector<std::string>{},
          std::vector<std::string>{"submit_result"}}) {
        auto preset = NodePreset();
        preset.tools = tools;
        const auto description = Build(preset).description;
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
    const auto description = Build(NodePreset()).description;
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
        extensions.SetStateBinder(node::MakeNodeBinder(schemas));
        extensions.AddDefinitionBuilder(node::kSubmitToolName,
                                        [](const agent::PresetToolContext& context) {
                                            return node::BuildSubmitResultDefinition(context);
                                        });
        extensions.AddDefinitionBuilder(node::kFailureToolName,
                                        [](const agent::PresetToolContext& context) {
                                            return node::BuildReportFailureDefinition(context);
                                        });
        extensions.AddImpliedTools([](const agent::PresetToolContext& context) {
            return node::ImpliedTools(node::NodeStateOf(context.preset_state));
        });
        extensions.ClearAttribution();
    }

    void Write(const std::string& relative, const std::string& contents) const {
        const auto path = dir.path() / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    // agents/<name>.md: `entries` under plugins:, plus node's entry when it
    // has options: no tools of its own unless `node_tools` lists them.
    void WritePreset(const std::string& name, const std::string& entries,
                     const std::string& node_options,
                     const std::string& node_tools = "enabled_tools: []") const {
        std::string text = "---\nname: " + name + "\nplugins:\n" + entries;
        if (!node_options.empty()) {
            text += "  node: {" + node_tools + ", options: " + node_options + "}\n";
        }
        Write("agents/" + name + ".md", text + "---\nBody.\n");
    }

    std::unique_ptr<agent::AgentPresetRegistry> Registry() const {
        agent::ToolPermissionKeys keys;
        keys.all = {"read", "report_failure", "submit_result"};
        keys.by_plugin = {{"node", {"report_failure", "submit_result"}},
                          {"tools-fs", {"read"}}};
        auto registry = std::make_unique<agent::AgentPresetRegistry>(
            dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"), keys);
        registry->SetPermissionModels(&models);
        registry->SetExtensions(&extensions);
        return registry;
    }

    agent::AgentPreset Resolve(const std::string& name) const { return Registry()->Resolve(name); }

    testing::TempDir dir;
    std::shared_ptr<node::SchemaCache> schemas = std::make_shared<node::SchemaCache>();
    tools::PermissionModelRegistry models;
    agent::PresetExtensionRegistry extensions;
};

std::string OutputSlice() { return "{output_schema: " + OutputSchema().dump() + "}"; }

tools::PermissionMode ModeOf(const agent::AgentPreset& preset, const std::string& key) {
    return preset.permission_mode.mode_for(key, {}, false);
}

}  // namespace

TEST_CASE("node: a node preset gets submit_result and report_failure without listing them",
          "[node][agent_preset_registry]") {
    NodeRegistryFixture f;
    f.WritePreset("node-a", "  tools-fs: {enabled_tools: [read]}\n", OutputSlice());
    f.WritePreset("plain", "  tools-fs: {enabled_tools: [read]}\n", "");
    f.WritePreset("input-only", "  tools-fs: {enabled_tools: [read]}\n",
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
    f.WritePreset("node-deny", "", OutputSlice(),
                  "enabled_tools: [report_failure], permissions: {report_failure: deny}");

    const auto preset = f.Resolve("node-deny");
    CHECK(preset.tools == std::vector<std::string>{"report_failure", "submit_result"});
    CHECK(ModeOf(preset, "report_failure") == tools::PermissionMode::AlwaysDeny);
    CHECK(ModeOf(preset, "submit_result") == tools::PermissionMode::AlwaysAllow);
}

// --- the contract, for another plugin -------------------------------------------

TEST_CASE("node: another plugin reads a preset's contract through its bound state",
          "[node][preset_state]") {
    const auto contracts = node::MakeContractService(std::make_shared<node::SchemaCache>());
    const auto contract = contracts->ContractOf(NodePreset().plugin_states);
    REQUIRE(contract.has_value());
    CHECK(contract->input_schema == InputSchema());
    CHECK(contract->output_schema == OutputSchema());
    // No node state: no node. Another plugin's state is never read as one.
    config::PresetStates others;
    others["memory"] = std::make_shared<const nlohmann::json>(NodeOptions());
    CHECK_FALSE(contracts->ContractOf(others).has_value());
    CHECK_FALSE(contracts->ContractOf(agent::AgentPreset{}.plugin_states).has_value());
}

TEST_CASE("node: a listed preset carries the contract its resolve would bind",
          "[node][agent_preset_registry][preset_state]") {
    // What the subagents plugin lists beside a child preset: the summary's
    // states, bound as a resolve binds them; a preset whose contract does
    // not compile is not listed (it would not resolve).
    NodeRegistryFixture f;
    f.WritePreset("node-a", "", OutputSlice());
    f.WritePreset("plain", "  tools-fs: {enabled_tools: [read]}\n", "");
    f.WritePreset("broken", "", "{output_schema: {type: no-such-type}}");
    const auto contracts = node::MakeContractService(f.schemas);
    const auto listed = f.Registry()->ListAvailable();
    const auto find = [&listed](const std::string& name) {
        const auto it = std::find_if(listed.begin(), listed.end(),
                                     [&name](const auto& summary) { return summary.name == name; });
        return it == listed.end() ? nullptr : &*it;
    };
    REQUIRE(find("node-a") != nullptr);
    const auto contract = contracts->ContractOf(find("node-a")->states);
    REQUIRE(contract.has_value());
    CHECK(contract->output_schema == OutputSchema());
    CHECK_FALSE(contract->input_schema.has_value());
    REQUIRE(find("plain") != nullptr);
    CHECK_FALSE(contracts->ContractOf(find("plain")->states).has_value());
    CHECK(find("broken") == nullptr);
    CHECK_THROWS(f.Resolve("broken"));
}

// --- report_failure: execution ------------------------------------------------

TEST_CASE("node: both exits declare that they end the turn", "[node]") {
    // A node's last round runs only calls to the tools that declare it: an
    // undeclared submit_result would be refused there.
    CHECK(node::MakeSubmitResultTool()->ends_turn());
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
                            nlohmann::json{{"reason", " \f\v"}}, nlohmann::json{{"reason", 3}}}) {
        const auto refused = tool->execute(bad, ctx);
        CHECK(refused.is_error);
        CHECK_FALSE(refused.turn_failure.has_value());
    }
}

// --- submit_result: execution -------------------------------------------------

TEST_CASE("node: a valid submission is accepted as the turn result", "[node]") {
    auto tool = node::MakeSubmitResultTool();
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
    auto tool = node::MakeSubmitResultTool();
    const auto preset = NodePreset();
    tools::ToolContext ctx(common::DefaultLogger());
    ctx.preset_state = StateOf(preset);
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
    auto tool = node::MakeSubmitResultTool();
    const auto preset = NodePreset();
    tools::ToolContext ctx(common::DefaultLogger());
    ctx.preset_state = StateOf(preset);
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
    auto tool = node::MakeSubmitResultTool();
    const auto result = Submit(*tool, NodePreset(), nlohmann::json{{"total", 12.5}});
    CHECK(result.is_error);
    CHECK_FALSE(result.turn_result.has_value());
    CHECK(result.content_text.find("currency") != std::string::npos);
}

TEST_CASE("node: submit_result refuses when the active preset declares no output schema",
          "[node]") {
    auto tool = node::MakeSubmitResultTool();
    testing::LogCapture log;
    // No node state at all, a node without an output schema (a broken one
    // never binds: the preset does not resolve).
    for (const auto& preset : {agent::AgentPreset{}, NodePreset(true, /*with_output=*/false)}) {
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
    CHECK(log.Count("declares no plugins: node: options: output_schema") == 1);
    (void)Submit(*tool, agent::AgentPreset{}, nlohmann::json::object());
    CHECK(log.Count("declares no plugins: node: options: output_schema") == 1);
}

// --- the input gate -------------------------------------------------------------

TEST_CASE("node: the input gate checks a node's prompt against its input schema", "[node]") {
    auto gate = node::MakeInputGate();
    const auto preset = NodePreset();
    CHECK_FALSE(Gate(*gate, preset, R"({"text": "Total 12.50 EUR"})").has_value());

    const auto not_json = Gate(*gate, preset, "please extract the invoice");
    REQUIRE(not_json.has_value());
    CHECK(not_json->find("not JSON") != std::string::npos);
    CHECK(not_json->find("at byte 1") != std::string::npos);
    // A number no double holds is refused by the gate, not thrown past it.
    const auto overflow = Gate(*gate, preset, R"({"text": 1e99999})");
    REQUIRE(overflow.has_value());
    CHECK(overflow->find("out of range") != std::string::npos);

    const auto wrong = Gate(*gate, preset, R"({"text": 12})");
    REQUIRE(wrong.has_value());
    CHECK(wrong->find("/text") != std::string::npos);
}

TEST_CASE("node: the input gate passes anything for presets without an input schema", "[node]") {
    auto gate = node::MakeInputGate();
    CHECK_FALSE(Gate(*gate, agent::AgentPreset{}, "free text").has_value());
    CHECK_FALSE(
        Gate(*gate, NodePreset(/*with_input=*/false), "free text").has_value());
}

TEST_CASE("node: a turn continuing the node's own task is not re-gated", "[node]") {
    // `minimal run --resume <id> "continue"`: the input was checked when the
    // task started, and a follow-up is not a new input.
    auto gate = node::MakeInputGate();
    const auto preset = NodePreset();
    const std::string prompt = "keep going: you stopped at the second page";
    const void* state = StateOf(preset);
    CHECK_FALSE(gate->Check(agent::TurnGateRequest{"s", preset, prompt,
                                                   /*continues_session=*/true, state})
                    .has_value());
    CHECK(gate->Check(agent::TurnGateRequest{"s", preset, prompt, /*continues_session=*/false,
                                             state})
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
        tools_registry.SetAttribution(node::kPluginName);
        tools_registry.Register(node::MakeSubmitResultTool());
        tools_registry.Register(node::MakeReportFailureTool());
        tools_registry.ClearAttribution();
        gates.SetAttribution(node::kPluginName);
        gates.Register(node::MakeInputGate());
        gates.ClearAttribution();
        preset = NodePreset();
        preset.tool_definition_overrides["submit_result"] = Build(preset);
        preset.tool_definition_overrides["report_failure"] = node::BuildReportFailureDefinition(
            agent::PresetToolContext{preset, preset_key, env, root, StateOf(preset)});
    }

    const std::string preset_key = "node-key";
    const agent::PresetToolEnv env;
    const std::filesystem::path root;

    void Start() {
        auto owned_provider = std::make_unique<testing::FakeLlmProvider>();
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
    // `minimal run --resume <id> "continue"`: the task's input passed the gate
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
    registry.WritePreset("node-deny", "", OutputSlice(),
                         "enabled_tools: [report_failure], permissions: {report_failure: deny}");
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
