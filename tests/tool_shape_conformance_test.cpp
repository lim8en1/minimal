// The bundled server plugins' tools follow "one tool, one operation"
// (docs/PLUGINS.md, "One tool, one operation"): no argument picks which
// operation runs, and no field is required only in some calls. Checked on
// the definitions the model actually gets, loaded from the built plugins.
// Third-party plugins are not checked: the rule is how the bundled tools are
// built, offered to others as guidance.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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
const std::vector<ToolDefinition>& BundledDefinitions() {
    static const std::vector<ToolDefinition> definitions = [] {
        static minimal::tools::ToolRegistry registry;
        static minimal::plugins::PluginLoader loader{
            minimal::plugins::HostRegistries{.tools = &registry}};
        std::vector<minimal::plugins::PluginCandidate> candidates;
        const std::filesystem::path root(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR);
        std::vector<std::filesystem::path> dirs;
        for (const auto& entry : std::filesystem::directory_iterator(root)) {
            if (entry.is_directory()) dirs.push_back(entry.path());
        }
        std::sort(dirs.begin(), dirs.end());
        for (const auto& dir : dirs) {
            const auto file = dir / (dir.filename().string() + ".so");
            if (!std::filesystem::exists(file)) continue;
            minimal::plugins::PluginCandidate candidate;
            candidate.file = file;
            candidate.provenance = minimal::common::PluginProvenance::Bundled;
            candidate.enabled = true;
            candidates.push_back(std::move(candidate));
        }
        loader.LoadAll(candidates);
        registry.ApplyAliases({});
        auto out = registry.DefinitionsFor({"*"});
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

TEST_CASE("the bundled plugins register their tools", "[tool_conformance]") {
    for (const char* name : {"bash", "grep", "grep_files", "glob", "checklist_set",
                             "checklist_update", "checklist_view", "wait_tasks", "wait_task",
                             "python_exec", "python_tasks", "python_output", "python_interrupt",
                             "python_restart", "python_input", "memory_save", "memory_read",
                             "memory_forget"}) {
        INFO(name);
        CHECK(Find(name) != nullptr);
    }
}

TEST_CASE("no bundled tool selects its operation by an argument", "[tool_conformance]") {
    // A field with one of these names chooses what the call does; a split
    // into one tool per operation replaces it. `command` is bash's command
    // line, so it counts only as an enum.
    const std::set<std::string> selectors = {"mode", "op", "output_mode", "action"};
    for (const auto& definition : BundledDefinitions()) {
        INFO(definition.name);
        const auto properties = definition.input_schema.find("properties");
        if (properties == definition.input_schema.end() || !properties->is_object()) continue;
        for (const auto& [field, schema] : properties->items()) {
            INFO(field);
            CHECK(selectors.count(field) == 0);
            if (field == "command") CHECK_FALSE(schema.contains("enum"));
        }
    }
}

TEST_CASE("no bundled tool has a conditionally required field", "[tool_conformance]") {
    // "Required when ..." and "only with ..." describe a field the schema
    // cannot require: the sign of two operations sharing one schema.
    for (const auto& definition : BundledDefinitions()) {
        INFO(definition.name);
        std::vector<std::string> texts = {definition.description};
        CollectDescriptions(definition.input_schema, texts);
        for (const auto& text : texts) {
            INFO(text);
            const auto lower = Lower(text);
            CHECK(lower.find("required when") == std::string::npos);
            CHECK(lower.find("only with") == std::string::npos);
        }
    }
}

TEST_CASE("the reshaped tools cost about what they did", "[tool_conformance]") {
    // The definitions the tool-shape change split or reworded, before and
    // after. Before: name + description + compact schema of checklist,
    // wait_tasks, python_exec/_output/_interrupt/_input, grep, glob, bash,
    // memory_save/_read/_forget, ask_user, search_sessions and write, as
    // origin/main df59e6fd built them (22320 bytes, ~5580 tokens at bytes/4).
    // A split repeats some context in each new tool; the whole may grow only
    // a few percent.
    constexpr std::size_t kBytesBefore = 22320;
    const std::vector<std::string> after = {
        "checklist_set", "checklist_update", "checklist_view", "wait_tasks", "wait_task",
        "python_exec", "python_tasks", "python_output", "python_interrupt", "python_restart",
        "python_input", "grep", "grep_files", "glob", "bash", "memory_save", "memory_read",
        "memory_forget", "ask_user", "search_sessions", "write"};
    std::size_t total = 0;
    for (const auto& name : after) {
        INFO(name);
        const auto* definition = Find(name);
        REQUIRE(definition != nullptr);
        total += DefinitionBytes(*definition);
    }
    INFO("after: " << total << " bytes, before: " << kBytesBefore);
    CHECK(total * 100 <= kBytesBefore * 105);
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
    std::ofstream(path) << out.dump(2) << "\n";
}
