#include "minimal/agent/agent_preset_frontmatter.hpp"

#include "minimal/config/retention.hpp"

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
#include "minimal/agent/preset_policy.hpp"

namespace minimal::agent {

namespace {

// agents/*.md is UNTRUSTED content (a project-local file the current repo
// shipped, walked before the operator's own config_dir -- see
// AgentPresetRegistry::ResolveUncached), and yaml-cpp's recursive-descent
// parser has no size limit (its depth guard is 2000 levels): an oversized file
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

// Booleans accept YAML bools only: a quoted "true" is a mistake worth naming,
// because silently treating it as absent hides that the operator's flag never
// took.
std::optional<bool> OptionalBool(const YAML::Node& node, const std::string& key) {
    const YAML::Node value = node[key];
    if (!value) return std::nullopt;
    // yaml-cpp tags a quoted scalar "!" (a plain one "?"): without the tag
    // check, as<std::string>() reads "true" the same either way.
    if (value.IsScalar() && value.Tag() != "!") {
        const std::string text = value.as<std::string>();
        if (text == "true") return true;
        if (text == "false") return false;
    }
    throw std::runtime_error("agent preset: field '" + key + "' must be a boolean");
}

AgentMode DecodeMode(const YAML::Node& node) {
    const YAML::Node value = node["mode"];
    if (!value) return AgentMode::All;
    // Present but not a word (`mode:` with nothing, `mode: [subagent]`): a
    // mistake to name, not the default -- it decides where the preset shows.
    if (!value.IsScalar()) {
        throw std::runtime_error("agent preset: mode must be one of all|primary|subagent");
    }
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
        {"compression_prompt", 0}, {"compaction_strategy", 0},
        {"mode", 0},          {"disable", 0},       {"hidden", 0},
        {"color", 0},         {"steps", 0},         {"tool_config", 0},
        {"retention", 0},
        {"parameters", 0},    {"tool_choice", 0},
        {"context_contributors", 0},
    };
    return kKnown.count(key) != 0;
}

// A key starting with "//" is a comment in the JSON config files, not in
// this YAML, whose comments start with '#': one here is a comment carried over
// from a JSON file. Refused at every depth, so it is neither dropped silently
// (a plugin's slice reader skips "//" keys) nor sent on as a request field.
bool IsJsonCommentKey(const std::string& key) { return key.rfind("//", 0) == 0; }

constexpr const char* kJsonCommentAdvice =
    "starts with //, which marks a comment in a JSON file, not in YAML frontmatter: write it "
    "as a # comment";

[[noreturn]] void RefuseJsonCommentKey(const std::string& where, const std::string& key) {
    throw std::runtime_error("agent preset: " + where + ": key '" + key + "' " +
                             kJsonCommentAdvice);
}

// Lowering for passthrough parameter values: typed scalars where the YAML type
// survives the trip (bool / int / double), everything else as string. A
// QUOTED scalar always stays a string (`user: "007"` is not 7). A map or
// sequence lowers recursively, within the file's budget: an alias lowers to a
// copy each time it is named, so the count, not the byte cap, bounds the result.
class Lowering {
public:
    // `where` names the field the value sits under, for a refused key.
    nlohmann::json operator()(const YAML::Node& node, const std::string& where) {
        return Lower(node, 0, where);
    }
    // A list item another decoder copies out (a name, a member): the same
    // byte budget, so an alias repeated there is refused too.
    const std::string& Charge(const std::string& text) {
        Spend(text.size());
        return text;
    }

private:
    nlohmann::json Lower(const YAML::Node& node, int depth, const std::string& where) {
        if (remaining_ == 0) {
            throw std::runtime_error("agent preset: more than " +
                                     std::to_string(kMaxPresetLoweredValues) +
                                     " values (an alias repeated?)");
        }
        --remaining_;
        if (depth > kMaxPresetValueDepth) {
            throw std::runtime_error("agent preset: a value nests deeper than " +
                                     std::to_string(kMaxPresetValueDepth) + " levels");
        }
        if (node.IsNull()) return nullptr;
        if (node.IsSequence()) {
            nlohmann::json array = nlohmann::json::array();
            for (const auto& item : node) array.push_back(Lower(item, depth + 1, where));
            return array;
        }
        if (node.IsMap()) {
            nlohmann::json object = nlohmann::json::object();
            for (const auto& entry : node) {
                std::string key = entry.first.as<std::string>();
                if (IsJsonCommentKey(key)) RefuseJsonCommentKey(where, key);
                Spend(key.size());
                object[std::move(key)] = Lower(entry.second, depth + 1, where);
            }
            return object;
        }
        const std::string text = node.as<std::string>();
        Spend(text.size());
        // yaml-cpp tags a quoted scalar "!" and a plain one "?".
        if (node.Tag() == "!") return text;
        // Plain scalar: YAML 1.2 core booleans only (yaml-cpp's as<bool> also
        // takes yes/no/on/off/y/n, which turned `stop: no` into false).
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

    void Spend(std::size_t bytes) {
        if (bytes > bytes_left_) {
            throw std::runtime_error("agent preset: values add up to more than " +
                                     std::to_string(kMaxPresetLoweredBytes) +
                                     " bytes (an alias repeated?)");
        }
        bytes_left_ -= bytes;
    }

    std::size_t remaining_ = kMaxPresetLoweredValues;
    std::size_t bytes_left_ = kMaxPresetLoweredBytes;
};

// Fields earlier formats used, with what replaced them: a file written for
// that format gets the migration in the error, not a hint about parameters:.
const char* ReplacementFor(const std::string& key) {
    static const std::unordered_map<std::string, const char*> kReplaced{
        {"allowed_tools", "list the tools in tools: [...] (run `minimal-server --migrate-config`)"},
        {"provider", "name the model with its provider: model: <provider>/<model>"},
        {"allowed_subagents",
         "the subagents plugin reads its own slice: tool_config: {subagents: {allowed: [...]}} "
         "(`minimal-server --migrate-config` rewrites the operator's presets; edit a "
         "project's own by hand)"},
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
        {"temperature",
         "use parameters: {temperature: ...} (run `minimal-server --migrate-config`)"},
        {"top_p", "use parameters: {top_p: ...} (run `minimal-server --migrate-config`)"},
        {"reasoningEffort",
         "use parameters: {reasoningEffort: ...}, or the backend's own name for it "
         "(reasoning_effort on OpenAI-compatible ones) (run `minimal-server --migrate-config`)"},
    };
    const auto it = kReplaced.find(key);
    return it == kReplaced.end() ? nullptr : it->second;
}

// Every frontmatter key is known, or an error naming the fix -- a typo'd
// structural key (`allowed-tools`) must not ride to the provider as a request
// field. All unknown keys are reported at once.
void RejectUnknownKeys(const YAML::Node& node) {
    if (!node || !node.IsMap()) return;
    std::string problems;
    bool any_plain = false;
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (IsKnownKey(key)) continue;
        problems += problems.empty() ? "" : "; ";
        if (IsJsonCommentKey(key)) {
            problems += "unknown field '" + key + "' (it " + kJsonCommentAdvice + ")";
        } else if (const char* replacement = ReplacementFor(key)) {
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

// The provider parameters this preset sets: its `parameters:` map.
nlohmann::json DecodeExtraParameters(const YAML::Node& node, Lowering& lower) {
    nlohmann::json extras = nlohmann::json::object();
    if (!node || !node.IsMap()) return extras;
    if (const YAML::Node parameters = node["parameters"]) {
        if (!parameters.IsMap()) {
            throw std::runtime_error("agent preset: parameters must be a map of request fields");
        }
        for (const auto& entry : parameters) {
            const std::string key = entry.first.as<std::string>();
            if (IsJsonCommentKey(key)) RefuseJsonCommentKey("parameters", key);
            // Request fields the provider builders own: a parameter spelled
            // like one would fight the structural field it names.
            if (key == "tools" || key == "tool_choice" || key == "messages" || key == "stream" ||
                key == "model") {
                throw std::runtime_error("agent preset: parameters." + key +
                                         " is a request field the harness owns");
            }
            extras[key] = lower(entry.second, "parameters." + key);
        }
    }
    return extras;
}

// context_contributors: {enable: [...]} or {disable: [...]}. Present-vs-absent
// is semantic for `enable` (`enable: []` = no sections at all), so it is an
// optional, not an empty list. Both at once is refused: "exactly these, minus
// some of them" is a shorter `enable`, and accepting it would leave a reader
// guessing which list wins.
config::ContextContributorSelection DecodeContextContributors(const YAML::Node& node,
                                                              Lowering& lower) {
    config::ContextContributorSelection result;
    const YAML::Node block = node["context_contributors"];
    if (!block) return result;
    if (!block.IsMap()) {
        throw std::runtime_error(
            "agent preset: context_contributors must be a map: {enable: [...]} or "
            "{disable: [...]}");
    }
    const auto names = [&lower](const YAML::Node& list, const std::string& key) {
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
            out.push_back(lower.Charge(item.as<std::string>()));
        }
        return out;
    };
    for (const auto& entry : block) {
        const std::string key = entry.first.as<std::string>();
        if (IsJsonCommentKey(key)) RefuseJsonCommentKey("context_contributors", key);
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
// verbatim (Lowering, same as extra_parameters). Structural, so it
// never reaches the provider; the namespace keys are collision-checked at
// startup against what registered tools claim (see sanity_check).
nlohmann::json DecodeToolConfig(const YAML::Node& node, Lowering& lower) {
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
        if (IsJsonCommentKey(ns)) RefuseJsonCommentKey("tool_config", ns);
        result[ns] = lower(entry.second, "tool_config." + ns);
    }
    return result;
}

void AppendUnique(std::vector<std::string>& out, const std::vector<std::string>& items) {
    for (const auto& item : items) {
        if (std::find(out.begin(), out.end(), item) == out.end()) out.push_back(item);
    }
}

// tool_sources: {<source>: [members]}.
std::map<std::string, std::vector<std::string>> DecodeToolSources(const YAML::Node& node,
                                                                  Lowering& lower) {
    std::map<std::string, std::vector<std::string>> result;
    if (const YAML::Node value = node["tool_sources"]) {
        if (!value.IsMap()) {
            throw std::runtime_error(
                "agent preset: tool_sources must be a map of {source: [members]}");
        }
        for (const auto& entry : value) {
            const auto source = entry.first.as<std::string>();
            if (IsJsonCommentKey(source)) RefuseJsonCommentKey("tool_sources", source);
            if (source.empty() || !entry.second.IsSequence()) {
                throw std::runtime_error("agent preset: tool_sources entry '" + source +
                                         "' must be a named list of members");
            }
            std::vector<std::string> members;
            for (const auto& item : entry.second) {
                if (!item.IsScalar() || item.as<std::string>().empty()) {
                    throw std::runtime_error("agent preset: tool_sources." + source +
                                             ": members must be tool names");
                }
                members.push_back(lower.Charge(item.as<std::string>()));
            }
            AppendUnique(result[source], members);
        }
    }
    return result;
}

// `tools:` / `plugins:` -- a list whose items are a name, or a one-key map
// naming the entry and carrying its permission slice: `- tools-bash: {default:
// deny, allow: [...]}`. The slice is lowered verbatim (Lowering); the
// owning plugin's spec or model validates it when the preset resolves.
void DecodeEntries(const YAML::Node& node, const std::string& key,
                   std::vector<std::string>& names, nlohmann::json& slices, Lowering& lower) {
    const YAML::Node value = node[key];
    if (!value) return;
    if (!value.IsSequence()) {
        throw std::runtime_error("agent preset: field '" + key + "' must be a list (e.g. " + key +
                                 ": [a, {b: {default: ask}}])");
    }
    for (const auto& item : value) {
        std::string name;
        if (item.IsScalar()) {
            name = lower.Charge(item.as<std::string>());
        } else if (item.IsMap() && item.size() == 1) {
            name = lower.Charge(item.begin()->first.as<std::string>());
            if (IsJsonCommentKey(name)) RefuseJsonCommentKey(key, name);
            if (!name.empty()) {
                if (slices.contains(name)) {
                    throw std::runtime_error("agent preset: " + key + " lists '" + name +
                                             "' twice with permissions");
                }
                slices[name] = lower(item.begin()->second, key + " entry '" + name + "'");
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
    // One budget for every lowered value in the file (Lowering).
    Lowering lower;
    DecodeEntries(node, "tools", result.tools, result.tool_slices, lower);
    DecodeEntries(node, "plugins", result.plugins, result.plugin_slices, lower);
    result.tool_sources = DecodeToolSources(node, lower);
    result.compression_prompt = OptionalString(node, "compression_prompt");
    result.compaction_strategy = OptionalString(node, "compaction_strategy");

    // --- visibility, step ceiling, turn ending, parameters, tool config ---------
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
        if (!steps.IsScalar() || steps.as<std::string>().empty() ||
            steps.as<std::string>().find_first_not_of("0123456789") != std::string::npos) {
            throw std::runtime_error("agent preset: steps must be a non-negative integer");
        }
        // Digits alone can still overflow an int: yaml-cpp's own refusal
        // names no key.
        try {
            result.steps = steps.as<int>();
        } catch (const YAML::BadConversion&) {
            throw std::runtime_error("agent preset: steps is out of range, got '" +
                                     steps.as<std::string>() + "'");
        }
    }
    result.retention = OptionalString(node, "retention");
    // A duration is refused even though "7d" is slug-shaped: a preset names a
    // class, and a duration here is the mistake of writing one.
    if (!result.retention.empty() &&
        (!config::IsRetentionClassName(result.retention) ||
         config::ParseRetentionDuration(result.retention))) {
        throw std::runtime_error("agent preset: retention must name a retention class (e.g. "
                                 "keep, runs), got '" + result.retention + "'");
    }
    result.extra_parameters = DecodeExtraParameters(node, lower);
    result.tool_config = DecodeToolConfig(node, lower);
    result.context_contributors = DecodeContextContributors(node, lower);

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
