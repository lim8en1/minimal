// The bundled server plugins' tools follow "one tool, one operation"
// (docs/PLUGINS.md, "One tool, one operation"): no argument picks which
// operation runs, and no field is required only in some calls. Checked on
// the definitions the model actually gets, loaded from the built plugins.
// Third-party plugins are not checked: the rule is how the bundled tools are
// built, offered to others as guidance.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <utility>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/host_registries.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/tools/tool_registry.hpp"

namespace {

using minimal::llm::ToolDefinition;

// Every bundled server plugin, loaded once with only the tool registry
// offered: the tools a default configuration registers, references resolved.
// Every record of that load: a plugin that failed would contribute nothing,
// and the checks below would pass over its tools unseen.
std::vector<minimal::plugins::PluginRecord>& LoadRecords() {
    static std::vector<minimal::plugins::PluginRecord> records;
    return records;
}

// Plugin build directories holding no module of their name: never loaded,
// so their tools would be missing from every check unseen.
std::vector<std::string>& MissingModules() {
    static std::vector<std::string> missing;
    return missing;
}

// Every tool registration of the load, duplicates included: the registry
// keeps only the first of a name live, so its definitions cannot show one.
std::vector<std::string>& RegisteredNames() {
    static std::vector<std::string> names;
    return names;
}

const std::vector<ToolDefinition>& BundledDefinitions() {
    static const std::vector<ToolDefinition> definitions = [] {
        static minimal::tools::ToolRegistry registry;
        static minimal::plugins::PluginLoader loader{
            minimal::plugins::HostRegistries{.tools = &registry}};
        std::vector<minimal::plugins::PluginCandidate> candidates;
        const std::filesystem::path root(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR);
        std::vector<std::filesystem::path> dirs;
        for (const auto& entry : std::filesystem::directory_iterator(root)) {
            // CMakeFiles is the build system's, not a plugin's.
            if (entry.is_directory() && entry.path().filename() != "CMakeFiles") {
                dirs.push_back(entry.path());
            }
        }
        std::sort(dirs.begin(), dirs.end());
        for (const auto& dir : dirs) {
            const auto file = dir / (dir.filename().string() + ".so");
            if (!std::filesystem::exists(file)) {
                MissingModules().push_back(dir.filename().string());
                continue;
            }
            minimal::plugins::PluginCandidate candidate;
            candidate.file = file;
            candidate.provenance = minimal::common::PluginProvenance::Bundled;
            candidate.enabled = true;
            candidates.push_back(std::move(candidate));
        }
        LoadRecords() = loader.LoadAll(candidates);
        for (const auto& attribution : registry.attributions()) {
            RegisteredNames().push_back(attribution.tool_name);
        }
        registry.ApplyAliases({});
        auto out = registry.DefinitionsFor(registry.PermissionKeys());
        registry.ResolveToolReferences(out);
        return out;
    }();
    return definitions;
}

const ToolDefinition* Find(std::string_view name) {
    for (const auto& definition : BundledDefinitions()) {
        if (definition.name == name) return &definition;
    }
    return nullptr;
}

std::string Lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// What the model reads of one tool, in bytes: its name, its description and
// its schema as compact JSON -- the bytes/4 token estimate's input.
std::size_t DefinitionBytes(const ToolDefinition& definition) {
    return definition.name.size() + definition.description.size() +
           definition.input_schema.dump().size();
}

// Every object property of a schema, nested ones and those under a
// combinator (allOf/anyOf/oneOf, items) included: name -> its schema.
void CollectProperties(const nlohmann::json& node,
                       std::vector<std::pair<std::string, nlohmann::json>>& out) {
    if (node.is_array()) {
        for (const auto& value : node) CollectProperties(value, out);
        return;
    }
    if (!node.is_object()) return;
    for (const auto& [key, value] : node.items()) {
        if (key == "properties" && value.is_object()) {
            for (const auto& [name, schema] : value.items()) {
                out.emplace_back(name, schema);
                CollectProperties(schema, out);
            }
        } else if (value.is_object() || value.is_array()) {
            CollectProperties(value, out);
        }
    }
}

// Whether a schema anywhere makes a field required only in some calls.
bool HasConditionalKeyword(const nlohmann::json& node) {
    if (node.is_array()) {
        for (const auto& value : node) {
            if (HasConditionalKeyword(value)) return true;
        }
        return false;
    }
    if (!node.is_object()) return false;
    for (const auto& [key, value] : node.items()) {
        if (key == "if" || key == "then" || key == "dependentRequired" ||
            key == "dependentSchemas" || key == "dependencies") {
            return true;
        }
        // A combinator whose branches require different fields is two
        // operations under one name.
        if ((key == "oneOf" || key == "anyOf") && value.is_array()) {
            for (const auto& branch : value) {
                if (branch.is_object() && branch.contains("required")) return true;
            }
        }
        if (HasConditionalKeyword(value)) return true;
    }
    return false;
}

// Every "description" string in a schema, nested ones included.
void CollectDescriptions(const nlohmann::json& node, std::vector<std::string>& out) {
    if (node.is_object()) {
        for (const auto& [key, value] : node.items()) {
            if (key == "description" && value.is_string()) {
                out.push_back(value.get<std::string>());
            } else {
                CollectDescriptions(value, out);
            }
        }
    } else if (node.is_array()) {
        for (const auto& value : node) CollectDescriptions(value, out);
    }
}

}  // namespace

TEST_CASE("every bundled plugin loads for the conformance checks", "[tool_conformance]") {
    (void)BundledDefinitions();
    REQUIRE_FALSE(LoadRecords().empty());
    CHECK(MissingModules().empty());
    for (const auto& record : LoadRecords()) {
        INFO(record.file.string() << ": " << record.error);
        CHECK(record.ok());
    }
}

TEST_CASE("the bundled plugins register exactly these tools", "[tool_conformance]") {
    // Closed-world: a new bundled tool is added here deliberately, after it
    // passes the checks below and the token budget. web_search is absent: it
    // registers only with a search API configured, and none is here.
    const std::set<std::string> expected = {
        "ask_user",        "bash",           "cancel_schedule", "checklist_set",
        "checklist_update", "checklist_view", "edit",           "glob",
        "grep",            "grep_files",     "list_schedules",  "memory_forget",
        "memory_read",     "memory_save",    "message_session", "python_exec",
        "python_input",    "python_interrupt", "python_output", "python_restart",
        "python_tasks",    "read",           "report_failure",  "schedule_prompt_after",
        "schedule_prompt_at", "schedule_recurring_prompt", "search_sessions", "skill",
        "spawn_subagent",  "submit_result",  "wait_task",       "wait_tasks",
        "web_fetch",       "write"};
    (void)BundledDefinitions();
    std::set<std::string> registered;
    for (const auto& name : RegisteredNames()) {
        INFO(name);
        CHECK(registered.insert(name).second);  // no name registered twice
    }
    CHECK(registered == expected);
}

TEST_CASE("no bundled tool selects its operation by an argument", "[tool_conformance]") {
    // A field with one of these names chooses what the call does; a split
    // into one tool per operation replaces it. `command` is bash's command
    // line, so it counts only as an enum.
    const std::set<std::string> selectors = {"mode", "op", "output_mode", "action"};
    for (const auto& definition : BundledDefinitions()) {
        INFO(definition.name);
        std::vector<std::pair<std::string, nlohmann::json>> properties;
        CollectProperties(definition.input_schema, properties);
        for (const auto& [field, schema] : properties) {
            INFO(field);
            CHECK(selectors.count(field) == 0);
            if (field == "command") CHECK_FALSE(schema.dump().find("\"enum\"") != std::string::npos);
        }
    }
}

TEST_CASE("every bundled tool's schema is closed", "[tool_conformance]") {
    // The executor refuses a field a closed schema does not declare; an open
    // one let a removed or misspelled field through, silently ignored.
    // submit_result's schema is each node preset's output schema, which its
    // own validator checks; the registered one is a placeholder.
    for (const auto& definition : BundledDefinitions()) {
        if (definition.name == "submit_result") continue;
        INFO(definition.name);
        const auto closed = definition.input_schema.find("additionalProperties");
        CHECK((closed != definition.input_schema.end() && *closed == false));
    }
}

TEST_CASE("no bundled tool has a conditionally required field", "[tool_conformance]") {
    // "Required when ..." and "only with ..." describe a field the schema
    // cannot require: the sign of two operations sharing one schema. So do
    // the schema keywords that require a field only in some calls.
    for (const auto& definition : BundledDefinitions()) {
        INFO(definition.name);
        CHECK_FALSE(HasConditionalKeyword(definition.input_schema));
        std::vector<std::string> texts = {definition.description};
        CollectDescriptions(definition.input_schema, texts);
        for (const auto& text : texts) {
            INFO(text);
            const auto lower = Lower(text);
            CHECK(lower.find("required when") == std::string::npos);
            CHECK(lower.find("required if") == std::string::npos);
            CHECK(lower.find("only with") == std::string::npos);
        }
    }
}

TEST_CASE("the reshaped tools cost no more than they do", "[tool_conformance]") {
    // The definitions the tool-shape change split or reworded: name +
    // description + compact schema. That change kept their total near the
    // 22320 bytes origin/main df59e6fd built (~5580 tokens at bytes/4); the
    // review of all model-visible text (after 79f09111) cut repetition,
    // self-evident and "for completeness" wording from 23624 bytes to 20563.
    // The cap is that total: new wording earns its bytes by cutting others.
    constexpr std::size_t kMaxBytes = 20563;
    const std::vector<std::string> reshaped = {
        "checklist_set", "checklist_update", "checklist_view", "wait_tasks", "wait_task",
        "python_exec", "python_tasks", "python_output", "python_interrupt", "python_restart",
        "python_input", "grep", "grep_files", "glob", "bash", "memory_save", "memory_read",
        "memory_forget", "ask_user", "search_sessions", "write"};
    std::size_t total = 0;
    for (const auto& name : reshaped) {
        INFO(name);
        const auto* definition = Find(name);
        REQUIRE(definition != nullptr);
        total += DefinitionBytes(*definition);
    }
    INFO("total: " << total << " bytes, cap: " << kMaxBytes);
    CHECK(total <= kMaxBytes);
}

TEST_CASE("the bundled tools cost no more than they do", "[tool_conformance]") {
    // Every bundled definition this load registers (web_search needs a
    // search API, so it is not among them), capped at its total after the
    // review of all model-visible text (34450 bytes before, ~8600 tokens).
    constexpr std::size_t kMaxBytes = 30506;
    std::size_t total = 0;
    for (const auto& definition : BundledDefinitions()) total += DefinitionBytes(definition);
    INFO("total: " << total << " bytes, cap: " << kMaxBytes);
    CHECK(total <= kMaxBytes);
}

TEST_CASE("dump the bundled tool definitions", "[.tool_dump]") {
    // Not run by default: writes every definition and its byte size to
    // $MINIMAL_TOOL_DUMP, for measuring a change to the tool text.
    const char* path = std::getenv("MINIMAL_TOOL_DUMP");
    REQUIRE(path != nullptr);
    nlohmann::json out = nlohmann::json::array();
    for (const auto& definition : BundledDefinitions()) {
        out.push_back({{"name", definition.name},
                       {"bytes", DefinitionBytes(definition)},
                       {"description", definition.description},
                       {"input_schema", definition.input_schema}});
    }
    std::ofstream file(path);
    REQUIRE(file.good());
    file << out.dump(2) << "\n";
    file.close();  // a write error can surface only at the flush
    REQUIRE_FALSE(file.fail());
}
