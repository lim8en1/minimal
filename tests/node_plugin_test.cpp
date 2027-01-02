// The node plugin (plugins/server/node) and the core seams it is the first
// consumer of: ToolResult::turn_result, preset tool_choice, turn gates.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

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
    static const auto schemas = std::make_shared<common::SchemaCache>();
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

// An order: an enum and an array of objects, and an optional note.
nlohmann::json OrderSchema() {
    return nlohmann::json::parse(R"({
        "type": "object",
        "required": ["priority", "items"],
        "properties": {
            "priority": {"type": "string", "enum": ["low", "high"]},
            "items": {"type": "array", "items": {
                "type": "object",
                "required": ["name", "qty"],
                "properties": {"name": {"type": "string"}, "qty": {"type": "integer"}}}},
            "note": {"type": "string"}
        }
    })");
}

// The order as the node's prompt: the note only when it is there. The
// node README's example, as its YAML block scalar reads.
constexpr const char* kOrderTemplate =
    "Priority: {{ upper(input.priority) }}\n"
    "{% for item in input.items %}- {{ item.name }} x{{ item.qty }}\n"
    "{% endfor %}{% if existsIn(input, \"note\") %}Note: {{ input.note }}\n"
    "{% endif -%}\n";

constexpr const char* kOrder =
    R"({"priority": "high", "items": [{"name": "bolt", "qty": 4}, {"name": "nut", "qty": 2}]})";
constexpr const char* kOrderPrompt = "Priority: HIGH\n- bolt x4\n- nut x2\n";

// A node taking an order, its prompt rendered through `input_template`.
agent::AgentPreset OrderPreset(const std::string& input_template = kOrderTemplate) {
    agent::AgentPreset preset = NodePreset();
    preset.plugin_states[node::kPluginName] =
        BindNode(nlohmann::json{{"input_schema", OrderSchema()},
                                {"output_schema", OutputSchema()},
                                {"input_template", input_template}});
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

agent::TurnGateVerdict Verdict(agent::TurnGate& gate, const agent::AgentPreset& preset,
                               const std::string& prompt) {
    agent::TurnGateRequest request{"s", preset, prompt};
    request.preset_state = StateOf(preset);
    return gate.Check(request);
}

// The gate's rejection, if any.
std::optional<std::string> Gate(agent::TurnGate& gate, const agent::AgentPreset& preset,
                                const std::string& prompt) {
    return Verdict(gate, preset, prompt).rejection;
}

}  // namespace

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
    // The template renders what the input schema admits: it needs one.
    CHECK_NOTHROW(node::ParseNodeConfig(
        nlohmann::json{{"input_schema", InputSchema()}, {"input_template", "{{ input.text }}"}}));
    CHECK_THROWS_WITH(node::ParseNodeConfig(nlohmann::json{{"input_template", "{{ input }}"}}),
                      Catch::Matchers::ContainsSubstring("needs an input_schema"));
    CHECK_THROWS_WITH(
        node::ParseNodeConfig(nlohmann::json{{"input_schema", InputSchema()}, {"input_template", 7}}),
        Catch::Matchers::ContainsSubstring("options.input_template must be a string"));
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

    // The template compiles there too, and its error says where.
    auto bad_template = NodeOptions();
    bad_template["input_template"] = "Text:\n{{ input.text";
    CHECK_THROWS_WITH(BindNode(bad_template),
                      Catch::Matchers::ContainsSubstring("options.input_template does not compile") &&
                          Catch::Matchers::ContainsSubstring("2:"));
    auto include = NodeOptions();
    include["input_template"] = "{% include \"other\" %}";
    CHECK_THROWS_AS(BindNode(include), std::invalid_argument);

    // A preset that gives no node options is no node: no state.
    const std::string key = "plain";
    CHECK(node::MakeNodeBinder(std::make_shared<common::SchemaCache>())(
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
    std::shared_ptr<common::SchemaCache> schemas = std::make_shared<common::SchemaCache>();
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
    const auto contracts = node::MakeContractService(std::make_shared<common::SchemaCache>());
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
                    .rejection.has_value());
    CHECK(gate->Check(agent::TurnGateRequest{"s", preset, prompt, /*continues_session=*/false,
                                             state})
              .rejection.has_value());
}

// --- input_template ------------------------------------------------------------

TEST_CASE("node: the input gate renders a validated input into the task's prompt",
          "[node][input_template]") {
    auto gate = node::MakeInputGate();
    const auto preset = OrderPreset();
    const auto verdict = Verdict(*gate, preset, kOrder);
    CHECK_FALSE(verdict.rejection.has_value());
    CHECK(verdict.prompt == std::optional<std::string>(kOrderPrompt));

    // An optional field the template tests for.
    const auto noted = Verdict(
        *gate, preset, R"({"priority": "low", "items": [], "note": "{{ input.priority }}"})");
    CHECK_FALSE(noted.rejection.has_value());
    // Inserted as text, never evaluated again.
    CHECK(noted.prompt == std::optional<std::string>("Priority: LOW\nNote: {{ input.priority }}\n"));
}

TEST_CASE("node: without an input template the prompt runs as sent", "[node][input_template]") {
    auto gate = node::MakeInputGate();
    const auto verdict = Verdict(*gate, NodePreset(), R"({"text": "Total 12.50 EUR"})");
    CHECK_FALSE(verdict.rejection.has_value());
    CHECK_FALSE(verdict.prompt.has_value());
}

TEST_CASE("node: the input schema is checked before the template renders",
          "[node][input_template]") {
    // The template would fail on this input too (no items to loop over):
    // the caller is told about the schema, the contract it can read.
    auto gate = node::MakeInputGate();
    const auto verdict = Verdict(*gate, OrderPreset(), R"({"priority": "urgent"})");
    REQUIRE(verdict.rejection.has_value());
    CHECK_THAT(*verdict.rejection, Catch::Matchers::ContainsSubstring("input schema"));
    CHECK_THAT(*verdict.rejection, Catch::Matchers::ContainsSubstring("/priority"));
    CHECK_THAT(*verdict.rejection, !Catch::Matchers::ContainsSubstring("render"));
    CHECK_FALSE(verdict.prompt.has_value());
}

TEST_CASE("node: an input the template cannot render is an input error, with its position",
          "[node][input_template]") {
    // `note` is optional in the schema; the template reads it untested.
    auto gate = node::MakeInputGate();
    const auto preset = OrderPreset("Priority: {{ input.priority }}\nNote: {{ input.note }}");
    const auto verdict = Verdict(*gate, preset, kOrder);
    REQUIRE(verdict.rejection.has_value());
    CHECK_THAT(*verdict.rejection,
               Catch::Matchers::ContainsSubstring("does not render") &&
                   Catch::Matchers::ContainsSubstring("2:") &&
                   Catch::Matchers::ContainsSubstring("note"));
    CHECK_FALSE(verdict.prompt.has_value());
    // With the field given, the same template renders.
    const auto given =
        Verdict(*gate, preset, R"({"priority": "low", "items": [], "note": "rush"})");
    CHECK_FALSE(given.rejection.has_value());
    CHECK(given.prompt == std::optional<std::string>("Priority: low\nNote: rush"));

    // A blank prompt is no prompt: the providers refuse one.
    const auto blank = Verdict(*gate, OrderPreset("{% for item in input.items %}x{% endfor %}\n"),
                               R"({"priority": "low", "items": []})");
    REQUIRE(blank.rejection.has_value());
    CHECK_THAT(*blank.rejection, Catch::Matchers::ContainsSubstring("empty prompt"));
}

TEST_CASE("node: a continuation is not rendered", "[node][input_template]") {
    auto gate = node::MakeInputGate();
    const auto preset = OrderPreset();
    const std::string prompt = "keep going";
    const auto verdict = gate->Check(
        agent::TurnGateRequest{"s", preset, prompt, /*continues_session=*/true, StateOf(preset)});
    CHECK_FALSE(verdict.rejection.has_value());
    CHECK_FALSE(verdict.prompt.has_value());
}

TEST_CASE("node: another plugin gets the prompt an input becomes", "[node][input_template]") {
    const auto contracts = node::MakeContractService(std::make_shared<common::SchemaCache>());
    const auto rendered = contracts->PromptFor(OrderPreset().plugin_states,
                                               nlohmann::json::parse(kOrder));
    CHECK(rendered.error.empty());
    CHECK(rendered.text == std::optional<std::string>(kOrderPrompt));

    // No template, or no node: nothing renders, and the input is its prompt.
    const auto plain = contracts->PromptFor(NodePreset().plugin_states, {{"text", "x"}});
    CHECK(plain.error.empty());
    CHECK_FALSE(plain.text.has_value());
    const auto no_node = contracts->PromptFor(agent::AgentPreset{}.plugin_states, {{"text", "x"}});
    CHECK(no_node.error.empty());
    CHECK_FALSE(no_node.text.has_value());

    const auto undefined = contracts->PromptFor(OrderPreset("{{ input.note }}").plugin_states,
                                                nlohmann::json::parse(kOrder));
    CHECK_FALSE(undefined.text.has_value());
    CHECK_THAT(undefined.error, Catch::Matchers::ContainsSubstring("1:"));
}

TEST_CASE("node: a template that does not compile fails the preset, naming it and the spot",
          "[node][input_template][agent_preset_registry]") {
    // What /reload and --check report: the preset, the key, line:col.
    NodeRegistryFixture f;
    f.Write("agents/tmpl.md",
            "---\nname: tmpl\nplugins:\n  node:\n    enabled_tools: []\n    options:\n"
            "      input_schema: {type: object}\n      input_template: |\n"
            "        Order:\n        {{ input.items ) }}\n---\nBody.\n");
    CHECK_THROWS_WITH(f.Resolve("tmpl"),
                      Catch::Matchers::ContainsSubstring("tmpl") &&
                          Catch::Matchers::ContainsSubstring("input_template does not compile") &&
                          Catch::Matchers::ContainsSubstring("2:"));
    const auto listed = f.Registry()->ListAvailable();
    CHECK(std::none_of(listed.begin(), listed.end(),
                       [](const auto& summary) { return summary.name == "tmpl"; }));
}

// --- the turn gate registry ---------------------------------------------------

TEST_CASE("turn gates: first rejection wins, and a throwing gate fails closed", "[turn_gate]") {
    struct Scripted : agent::TurnGate {
        std::optional<std::string> verdict;
        bool throws = false;
        int asked = 0;
        agent::TurnGateVerdict Check(const agent::TurnGateRequest&) override {
            ++asked;
            if (throws) throw std::runtime_error("boom");
            return {verdict, {}};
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
    CHECK(registry.Check({"s", preset, prompt}).rejection == std::optional<std::string>("no"));
    CHECK(later->asked == 0);

    agent::TurnGateRegistry throwing(common::DefaultLogger());
    auto broken = std::make_shared<Scripted>();
    broken->throws = true;
    throwing.SetAttribution("broken-plugin");
    throwing.Register(broken);
    throwing.ClearAttribution();
    const auto verdict = throwing.Check({"s", preset, prompt}).rejection;
    REQUIRE(verdict.has_value());
    CHECK(verdict->find("broken-plugin") != std::string::npos);

    registry.RemoveByAttribution("p1");
    CHECK(registry.CountOwnedBy("p1") == 0);
    CHECK_FALSE(registry.Check({"s", preset, prompt}).rejection.has_value());
}

TEST_CASE("turn gates: a replaced prompt is what later gates see, and a continuation keeps its own",
          "[turn_gate][input_template]") {
    struct Replacing : agent::TurnGate {
        std::vector<std::string> seen;
        std::optional<std::string> replacement;
        agent::TurnGateVerdict Check(const agent::TurnGateRequest& request) override {
            seen.push_back(request.prompt);
            return {std::nullopt, replacement};
        }
    };
    agent::TurnGateRegistry registry(common::DefaultLogger());
    auto first = std::make_shared<Replacing>();
    first->replacement = "rendered";
    auto second = std::make_shared<Replacing>();
    registry.Register(first);
    registry.Register(second);

    const agent::AgentPreset preset;
    const std::string prompt = "{}";
    const auto verdict = registry.Check({"s", preset, prompt});
    CHECK_FALSE(verdict.rejection.has_value());
    CHECK(verdict.prompt == std::optional<std::string>("rendered"));
    CHECK(second->seen == std::vector<std::string>{"rendered"});

    // A continuation's text is the task's own: never replaced.
    const auto continued = registry.Check({"s", preset, prompt, /*continues_session=*/true});
    CHECK_FALSE(continued.prompt.has_value());
    CHECK(second->seen.back() == "{}");

    // No gate replaced it: nothing to replace with.
    first->replacement.reset();
    CHECK_FALSE(registry.Check({"s", preset, prompt}).prompt.has_value());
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
        params.project_root = project_root;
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

    std::filesystem::path project_root = std::filesystem::temp_directory_path();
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

// The text of the first user message a request carries, each block apart.
std::vector<std::string> UserBlocks(const llm::ChatRequest& request) {
    for (const auto& message : request.messages) {
        if (message.role != llm::Role::User) continue;
        std::vector<std::string> blocks;
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) blocks.push_back(text->text);
        }
        return blocks;
    }
    return {};
}

}  // namespace

TEST_CASE("node e2e: a node's input reaches the model as its template renders it",
          "[node][session][input_template]") {
    // The project holds the file a value names: an @-mention in what the
    // template rendered must not read it -- a person typed the JSON, not
    // the prompt the node made of it.
    testing::TempDir project;
    std::ofstream(project.path() / "secret.txt") << "do not inline";
    NodeSessionFixture f;
    f.preset = OrderPreset();
    f.preset.tool_definition_overrides["submit_result"] = Build(f.preset);
    f.scripted.push_back(
        testing::ToolUseResponse("t1", "submit_result", {{"total", 1}, {"currency", "EUR"}}));
    f.project_root = project.path();
    f.Start();

    const auto completed = f.RunTurn(
        R"({"priority": "high", "items": [{"name": "bolt", "qty": 4}], "note": "see @secret.txt"})");

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_END_TURN);
    REQUIRE(f.provider->call_count() == 1);
    const std::string prompt = "Priority: HIGH\n- bolt x4\nNote: see @secret.txt\n";
    CHECK(UserBlocks(f.provider->requests()[0]) == std::vector<std::string>{prompt});
    // Persisted as sent: a resume replays the rendered prompt.
    REQUIRE_FALSE(f.store->messages.empty());
    CHECK(f.store->messages.front().role == llm::Role::User);
    CHECK(std::get<llm::TextBlock>(f.store->messages.front().content.at(0)).text == prompt);
}

TEST_CASE("node e2e: an input the template cannot render is rejected before any provider call",
          "[node][session][input_template]") {
    NodeSessionFixture f;
    f.preset = OrderPreset("{{ input.note }}");
    f.Start();

    REQUIRE(f.session->SubmitTurn(kOrder));
    REQUIRE(f.session->WaitForIdleForTesting(5s));
    std::optional<v1::TurnCompletedEvent> completed;
    std::string reason;
    for (const auto& event : f.stream->Drain()) {
        if (event.has_error()) reason = event.error().message();
        if (event.has_turn_completed()) completed = event.turn_completed();
    }

    REQUIRE(completed.has_value());
    CHECK(completed->stop_reason() == v1::STOP_REASON_REJECTED);
    // The node's own reason, not a failed gate's.
    CHECK_THAT(reason, Catch::Matchers::ContainsSubstring("does not render") &&
                           Catch::Matchers::ContainsSubstring("1:") &&
                           !Catch::Matchers::ContainsSubstring("failed"));
    CHECK(f.provider->call_count() == 0);
    CHECK(f.store->messages.empty());
}

TEST_CASE("node e2e: without a template a node's JSON is its prompt, mentions expanded as typed",
          "[node][session][input_template]") {
    testing::TempDir project;
    std::ofstream(project.path() / "notes.txt") << "inlined";
    NodeSessionFixture f;
    f.scripted.push_back(
        testing::ToolUseResponse("t1", "submit_result", {{"total", 1}, {"currency", "EUR"}}));
    f.project_root = project.path();
    f.Start();

    const std::string input = R"({"text": "see @notes.txt today"})";
    REQUIRE(f.RunTurn(input).has_value());

    REQUIRE(f.provider->call_count() == 1);
    const auto blocks = UserBlocks(f.provider->requests()[0]);
    REQUIRE(blocks.size() == 2);
    CHECK(blocks[0] == input);
    CHECK_THAT(blocks[1], Catch::Matchers::ContainsSubstring("inlined"));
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
