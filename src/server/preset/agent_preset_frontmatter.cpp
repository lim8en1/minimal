#include "minimal/agent/agent_preset_frontmatter.hpp"

#include "minimal/config/providers_config.hpp"

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <unordered_map>

#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/policy.hpp"

namespace minimal::agent {

namespace {

// agents/*.md is UNTRUSTED content (a project-local file the current repo
// shipped, walked before the operator's own config_dir -- see
// AgentPresetRegistry::ResolveUncached), and yaml-cpp's recursive-descent
// parser has no built-in depth or size limit: an oversized file
// (common::kMaxConfigFileBytes) is refused after reading at most one byte past
// the cap, before any parse, on every ListAvailable() scan and Resolve().

std::string RequireString(const YAML::Node& node, const std::string& key) {
    const YAML::Node value = node[key];
    if (!value || !value.IsScalar()) {
        throw std::runtime_error("agent preset: missing required field '" + key + "'");
    }
    return value.as<std::string>();
}

std::string OptionalString(const YAML::Node& node, const std::string& key, std::string fallback = "") {
    const YAML::Node value = node[key];
    if (!value) return fallback;
    if (!value.IsScalar()) {
        throw std::runtime_error("agent preset: field '" + key + "' must be a single value");
    }
    return value.as<std::string>();
}

// A present non-list is an error, not "no entries": `tools: "*"` or
// `tools: read, grep` would read as an empty list -- a preset that silently
// served zero tools.
std::vector<std::string> OptionalStringList(const YAML::Node& node, const std::string& key) {
    std::vector<std::string> result;
    const YAML::Node value = node[key];
    if (!value) return result;
    if (!value.IsSequence()) {
        throw std::runtime_error("agent preset: field '" + key +
                                 "' must be a list (e.g. " + key + ": [a, b])");
    }
    for (const auto& item : value) {
        if (!item.IsScalar() || item.as<std::string>().empty()) {
            throw std::runtime_error("agent preset: field '" + key +
                                     "' must contain non-empty names");
        }
        result.push_back(item.as<std::string>());
    }
    return result;
}

// Booleans accept YAML bools only: a quoted "true" is a mistake worth naming,
// because silently treating it as absent hides that the operator's flag never
// took.
std::optional<bool> OptionalBool(const YAML::Node& node, const std::string& key) {
    const YAML::Node value = node[key];
    if (!value) return std::nullopt;
    if (value.IsScalar()) {
        const std::string text = value.as<std::string>();
        if (text == "true") return true;
        if (text == "false") return false;
    }
    throw std::runtime_error("agent preset: field '" + key + "' must be a boolean");
}

AgentMode DecodeMode(const YAML::Node& node) {
    const YAML::Node value = node["mode"];
    if (!value || !value.IsScalar()) return AgentMode::All;
    const std::string text = value.as<std::string>();
    if (text == "all") return AgentMode::All;
    if (text == "primary") return AgentMode::Primary;
    if (text == "subagent") return AgentMode::Subagent;
    throw std::runtime_error("agent preset: mode must be one of all|primary|subagent, got '" +
                             text + "'");
}

// Structural keys this parser consumes itself.
bool IsKnownKey(const std::string& key) {
    static const std::unordered_map<std::string, char> kKnown{
        {"name", 0},          {"description", 0},   {"model", 0},
        {"tools", 0},         {"tool_sources", 0},  {"plugins", 0},
        {"allowed_subagents", 0},
        {"compression_prompt", 0}, {"compaction_strategy", 0},
        {"mode", 0},          {"disable", 0},       {"hidden", 0},
        {"color", 0},         {"steps", 0},         {"tool_config", 0},
        {"parameters", 0},    {"tool_choice", 0},
        {"context_contributors", 0},
    };
    return kKnown.count(key) != 0;
}

// Provider parameters an opencode agent file writes at the top level. Kept so
// those files load unchanged; every other provider parameter goes under
// `parameters:`, and any other key is an error -- a typo'd structural key
// (`allowed-tools`) must not ride to the provider as a request field.
bool IsTopLevelParameter(const std::string& key) {
    return key == "temperature" || key == "top_p" || key == "reasoningEffort";
}

// Lowering for passthrough parameter values: typed scalars where the YAML type
// survives the trip (bool / int / double), everything else as string. A
// QUOTED scalar always stays a string (`user: "007"` is not 7). A map or
// sequence lowers recursively.
nlohmann::json YamlToJson(const YAML::Node& node) {
    if (node.IsNull()) return nullptr;
    if (node.IsSequence()) {
        nlohmann::json array = nlohmann::json::array();
        for (const auto& item : node) array.push_back(YamlToJson(item));
        return array;
    }
    if (node.IsMap()) {
        nlohmann::json object = nlohmann::json::object();
        for (const auto& entry : node) {
            object[entry.first.as<std::string>()] = YamlToJson(entry.second);
        }
        return object;
    }
    // yaml-cpp tags a quoted scalar "!" and a plain one "?".
    if (node.Tag() == "!") return node.as<std::string>();
    // Plain scalar: YAML 1.2 core booleans only (yaml-cpp's as<bool> also
    // takes yes/no/on/off/y/n, which turned `stop: no` into false).
    const std::string text = node.as<std::string>();
    if (text == "true") return true;
    if (text == "false") return false;
    try {
        return static_cast<std::int64_t>(node.as<std::int64_t>());
    } catch (const YAML::BadConversion&) {
    }
    try {
        return node.as<double>();
    } catch (const YAML::BadConversion&) {
    }
    return text;
}

// Fields earlier formats used, with what replaced them: a file written for
// that format gets the migration in the error, not a hint about parameters:.
const char* ReplacementFor(const std::string& key) {
    static const std::unordered_map<std::string, const char*> kReplaced{
        {"allowed_tools", "list the tools in tools: [...] (run `minimal-server --migrate-config`)"},
        {"permission_mode",
         "permissions live on the plugin entries: plugins: [{tools-bash: {default: deny, allow: "
         "[...]}}] (run `minimal-server --migrate-config`)"},
        {"permission",
         "permissions live on the plugin entries: plugins: [{tools-fs: {write: deny}}] (run "
         "`minimal-server --migrate-config`)"},
        {"plugin_permissions",
         "a plugin's slice is its entry: plugins: [{skills: [...]}] (run `minimal-server "
         "--migrate-config`)"},
        {"allowed_mcp_servers", "use tool_sources: {mcp: [<server>, ...]}"},
        {"mcp_servers", "use tool_sources: {mcp: [<server>, ...]}"},
        {"mcp_permissions", "use plugins: [{mcp: {servers: {<server>: <mode>}}}]"},
        {"allowed_skills", "use plugins: [{skills: [...] or {<skill>: <mode>}}]"},
        {"skills", "use plugins: [{skills: [...] or {<skill>: <mode>}}]"},
    };
    const auto it = kReplaced.find(key);
    return it == kReplaced.end() ? nullptr : it->second;
}

// Every frontmatter key is known, an allowlisted top-level parameter, or an
// error naming the fix. All unknown keys are reported at once.
void RejectUnknownKeys(const YAML::Node& node) {
    if (!node || !node.IsMap()) return;
    std::string problems;
    bool any_plain = false;
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (IsKnownKey(key) || IsTopLevelParameter(key) || key.rfind("//", 0) == 0) continue;
        problems += problems.empty() ? "" : "; ";
        if (const char* replacement = ReplacementFor(key)) {
            problems += "'" + key + "' was removed -- " + replacement;
        } else {
            problems += "unknown field '" + key + "'";
            any_plain = true;
        }
    }
    if (problems.empty()) return;
    if (any_plain) problems += " (provider request parameters go under parameters:)";
    throw std::runtime_error("agent preset: " + problems);
}

// The provider parameters this preset sets: the allowlisted top-level keys,
// then the `parameters:` map over them.
nlohmann::json DecodeExtraParameters(const YAML::Node& node) {
    nlohmann::json extras = nlohmann::json::object();
    if (!node || !node.IsMap()) return extras;
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (IsTopLevelParameter(key)) extras[key] = YamlToJson(entry.second);
    }
    if (const YAML::Node parameters = node["parameters"]) {
        if (!parameters.IsMap()) {
            throw std::runtime_error("agent preset: parameters must be a map of request fields");
        }
        for (const auto& entry : parameters) {
            const std::string key = entry.first.as<std::string>();
            // Request fields the provider builders own: a parameter spelled
            // like one would fight the structural field it names.
            if (key == "tools" || key == "tool_choice" || key == "messages" || key == "stream" ||
                key == "model") {
                throw std::runtime_error("agent preset: parameters." + key +
                                         " is a request field the harness owns");
            }
            extras[key] = YamlToJson(entry.second);
        }
    }
    return extras;
}

// context_contributors: {enable: [...]} or {disable: [...]}. Present-vs-absent
// is semantic for `enable` (`enable: []` = no sections at all), so it is an
// optional, not an empty list. Both at once is refused: "exactly these, minus
// some of them" is a shorter `enable`, and accepting it would leave a reader
// guessing which list wins.
config::ContextContributorSelection DecodeContextContributors(const YAML::Node& node) {
    config::ContextContributorSelection result;
    const YAML::Node block = node["context_contributors"];
    if (!block) return result;
    if (!block.IsMap()) {
        throw std::runtime_error(
            "agent preset: context_contributors must be a map: {enable: [...]} or "
            "{disable: [...]}");
    }
    const auto names = [](const YAML::Node& list, const std::string& key) {
        if (!list.IsSequence()) {
            throw std::runtime_error("agent preset: context_contributors." + key +
                                     " must be a list of plugin names");
        }
        std::vector<std::string> out;
        for (const auto& item : list) {
            if (!item.IsScalar() || item.as<std::string>().empty()) {
                throw std::runtime_error("agent preset: context_contributors." + key +
                                         " must contain non-empty plugin names");
            }
            out.push_back(item.as<std::string>());
        }
        return out;
    };
    for (const auto& entry : block) {
        const std::string key = entry.first.as<std::string>();
        if (key == "enable") {
            result.enable = names(entry.second, key);
        } else if (key == "disable") {
            result.disable = names(entry.second, key);
        } else {
            throw std::runtime_error("agent preset: unknown context_contributors field '" + key +
                                     "' (enable or disable)");
        }
    }
    if (result.enable && block["disable"]) {
        throw std::runtime_error(
            "agent preset: context_contributors takes enable OR disable, not both");
    }
    return result;
}

// tool_config: {<namespace>: {...}} -- per-tool plugin configuration, carried
// verbatim (YamlToJson lowering, same as extra_parameters). Structural, so it
// never reaches the provider; the namespace keys are collision-checked at
// startup against what registered tools claim (see sanity_check).
nlohmann::json DecodeToolConfig(const YAML::Node& node) {
    const YAML::Node value = node["tool_config"];
    if (!value) return nlohmann::json::object();
    if (!value.IsMap()) {
        throw std::runtime_error(
            "agent preset: tool_config must be a map of {namespace: {...}}");
    }
    nlohmann::json result = nlohmann::json::object();
    for (const auto& entry : value) {
        const std::string ns = entry.first.as<std::string>();
        if (ns.empty()) {
            throw std::runtime_error(
                "agent preset: tool_config has an empty-string namespace key");
        }
        result[ns] = YamlToJson(entry.second);
    }
    return result;
}

void AppendUnique(std::vector<std::string>& out, const std::vector<std::string>& items) {
    for (const auto& item : items) {
        if (std::find(out.begin(), out.end(), item) == out.end()) out.push_back(item);
    }
}

// tool_sources: {<source>: [members]}.
std::map<std::string, std::vector<std::string>> DecodeToolSources(const YAML::Node& node) {
    std::map<std::string, std::vector<std::string>> result;
    if (const YAML::Node value = node["tool_sources"]) {
        if (!value.IsMap()) {
            throw std::runtime_error(
                "agent preset: tool_sources must be a map of {source: [members]}");
        }
        for (const auto& entry : value) {
            const auto source = entry.first.as<std::string>();
            if (source.empty() || !entry.second.IsSequence()) {
                throw std::runtime_error("agent preset: tool_sources entry '" + source +
                                         "' must be a named list of members");
            }
            std::vector<std::string> members;
            for (const auto& item : entry.second) members.push_back(item.as<std::string>());
            AppendUnique(result[source], members);
        }
    }
    return result;
}

// `tools:` / `plugins:` -- a list whose items are a name, or a one-key map
// naming the entry and carrying its permission slice: `- tools-bash: {default:
// deny, allow: [...]}`. The slice is lowered verbatim (YamlToJson); the
// owning plugin's spec or model validates it when the preset resolves.
void DecodeEntries(const YAML::Node& node, const std::string& key,
                   std::vector<std::string>& names, nlohmann::json& slices) {
    const YAML::Node value = node[key];
    if (!value) return;
    if (!value.IsSequence()) {
        throw std::runtime_error("agent preset: field '" + key + "' must be a list (e.g. " + key +
                                 ": [a, {b: {default: ask}}])");
    }
    for (const auto& item : value) {
        std::string name;
        if (item.IsScalar()) {
            name = item.as<std::string>();
        } else if (item.IsMap() && item.size() == 1) {
            name = item.begin()->first.as<std::string>();
            if (!name.empty()) {
                if (slices.contains(name)) {
                    throw std::runtime_error("agent preset: " + key + " lists '" + name +
                                             "' twice with permissions");
                }
                slices[name] = YamlToJson(item.begin()->second);
            }
        } else {
            throw std::runtime_error("agent preset: each " + key +
                                     " entry is a name or {name: permissions}");
        }
        if (name.empty()) {
            throw std::runtime_error("agent preset: field '" + key + "' must contain non-empty names");
        }
        if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
    }
}

}  // namespace

AgentPresetFrontmatter ParseAgentPresetFrontmatter(const config::ParsedFrontmatter& parsed) {
    const YAML::Node& node = parsed.frontmatter;

    AgentPresetFrontmatter result;
    RejectUnknownKeys(node);
    result.name = RequireString(node, "name");
    result.description = OptionalString(node, "description");
    result.model = OptionalString(node, "model");
    // Shape-checked here, existence-checked by AgentPresetRegistry: this file
    // deliberately makes no cross-file lookups, but "local/qwen4" vs "qwen4" is
    // decidable without one, and catching it at load names the preset.
    if (!result.model.empty() && !config::SplitModelRef(result.model)) {
        throw std::runtime_error("agent preset '" + result.name + "': model '" + result.model +
                                 "' must be <provider>/<model>, e.g. local/qwen4");
    }
    DecodeEntries(node, "tools", result.tools, result.tool_slices);
    DecodeEntries(node, "plugins", result.plugins, result.plugin_slices);
    result.tool_sources = DecodeToolSources(node);
    // Present-vs-absent is semantic here (absent = no restriction, present =
    // the exact allowlist), so this cannot go through OptionalStringList,
    // whose empty result is ambiguous. An empty entry would silently match
    // nothing-or-everything depending on downstream comparison, so it is
    // named instead.
    if (const YAML::Node value = node["allowed_subagents"]) {
        if (!value.IsSequence()) {
            throw std::runtime_error(
                "agent preset: allowed_subagents must be a list of preset names");
        }
        std::vector<std::string> list;
        for (const auto& item : value) {
            const std::string name = item.as<std::string>();
            if (name.empty()) {
                throw std::runtime_error(
                    "agent preset: allowed_subagents has an empty entry");
            }
            list.push_back(name);
        }
        result.allowed_subagents = std::move(list);
    }
    result.compression_prompt = OptionalString(node, "compression_prompt");
    result.compaction_strategy = OptionalString(node, "compaction_strategy");

    // --- opencode-compat surface ----------------------------------------------
    result.mode = DecodeMode(node);
    if (const auto disable = OptionalBool(node, "disable")) result.disable = *disable;
    if (const auto hidden = OptionalBool(node, "hidden")) result.hidden = *hidden;
    result.color = OptionalString(node, "color");
    if (const std::string choice = OptionalString(node, "tool_choice"); !choice.empty()) {
        if (choice == "required") {
            result.tool_choice = PresetToolChoice::Required;
        } else if (choice == "final") {
            result.tool_choice = PresetToolChoice::Final;
        } else if (choice != "auto") {
            throw std::runtime_error(
                "agent preset: tool_choice must be one of auto|required|final, got '" + choice +
                "'");
        }
    }
    const YAML::Node steps = node["steps"];
    if (steps) {
        if (!steps.IsScalar() || steps.as<std::string>().find_first_not_of("0123456789") !=
                                     std::string::npos) {
            throw std::runtime_error("agent preset: steps must be a non-negative integer");
        }
        result.steps = steps.as<int>();
    }
    result.extra_parameters = DecodeExtraParameters(node);
    result.tool_config = DecodeToolConfig(node);
    result.context_contributors = DecodeContextContributors(node);

    result.body = parsed.body;
    return result;
}

AgentPresetFrontmatter LoadAgentPresetFrontmatter(const std::filesystem::path& path) {
    common::ReadFileResult file = common::ReadFile(path, common::kMaxConfigFileBytes);
    if (file.status == common::ReadFileResult::Status::kNotFound) {
        throw std::runtime_error("agent preset not found: " + path.string());
    }
    if (!file.ok()) throw std::runtime_error("agent preset: " + file.error);
    return ParseAgentPresetFrontmatter(config::parse_frontmatter_markdown(file.contents));
}

}  // namespace minimal::agent
