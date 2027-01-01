#include "minimal/agent/agent_preset_frontmatter.hpp"

#include "minimal/config/retention.hpp"

#include "minimal/config/policy.hpp"
#include "minimal/config/providers_config.hpp"

#include <algorithm>
#include <filesystem>
#include <set>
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
        {"fallback_models", 0},
        {"plugins", 0},
        {"compression_prompt", 0}, {"compaction_strategy", 0},
        {"mode", 0},          {"disable", 0},       {"hidden", 0},
        {"color", 0},         {"steps", 0},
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
                // yaml-cpp keeps both of a repeated key; which one wins is
                // not a rule the operator wrote (two `deny:` lists).
                if (object.contains(key)) {
                    throw std::runtime_error("agent preset: " + where + " has the key '" + key +
                                             "' twice");
                }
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
        {"allowed_tools",
         "list the tools on their plugin's entry: plugins: {<plugin>: {enabled_tools: [...]}} "
         "(run `minimal-server --migrate-config`)"},
        {"tools",
         "list the tools on their plugin's entry: plugins: {<plugin>: {enabled_tools: [...]}}, "
         "a tool's permissions under that entry's permissions (run `minimal-server "
         "--migrate-config`)"},
        {"tool_config",
         "a plugin's settings are its entry's options: plugins: {<plugin>: {options: {...}}} "
         "(run `minimal-server --migrate-config`)"},
        {"tool_sources",
         "a tool source's members are its plugin's options: plugins: {mcp: {options: "
         "{servers: [...]}}}, plugins: {sdk-tools: {options: {toolsets: [...]}}} (run "
         "`minimal-server --migrate-config`)"},
        {"provider", "name the model with its provider: model: <provider>/<model>"},
        {"allowed_subagents",
         "the subagents plugin's permissions list the presets a spawn may name: plugins: "
         "{subagents: {permissions: [...]}} (`minimal-server --migrate-config` rewrites the "
         "operator's presets; edit a project's own by hand)"},
        {"permission_mode",
         "permissions live on the plugin entries: plugins: {tools-bash: {permissions: "
         "{default: deny, allow: [...]}}} (run `minimal-server --migrate-config`)"},
        {"permission",
         "permissions live on the plugin entries: plugins: {tools-fs: {permissions: {write: "
         "deny}}} (run `minimal-server --migrate-config`)"},
        {"plugin_permissions",
         "a plugin's slice is its entry's permissions: plugins: {skills: {permissions: "
         "[...]}} (run `minimal-server --migrate-config`)"},
        {"allowed_mcp_servers", "use plugins: {mcp: {options: {servers: [<server>, ...]}}}"},
        {"mcp_servers", "use plugins: {mcp: {options: {servers: [<server>, ...]}}}"},
        {"mcp_permissions",
         "use plugins: {mcp: {permissions: {servers: {<server>: <mode>}}}}"},
        {"allowed_skills",
         "use plugins: {skills: {permissions: [...] or {<skill>: <mode>}}}"},
        {"skills", "use plugins: {skills: {permissions: [...] or {<skill>: <mode>}}}"},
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
    std::set<std::string> seen;
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (!seen.insert(key).second) {
            problems += problems.empty() ? "" : "; ";
            problems += "'" + key + "' is written twice";
            continue;
        }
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

// fallback_models: [<provider>/<model>, ...]. Present-vs-absent is semantic
// (`[]` turns fallback off; absent leaves the settings list), so a bare key
// is refused rather than read as either. Shapes only: whether an entry
// resolves is asked when a turn falls back (a discovered model may not be
// listed yet).
std::optional<std::vector<std::string>> DecodeFallbackModels(const YAML::Node& node) {
    const YAML::Node list = node["fallback_models"];
    if (!list) return std::nullopt;
    if (!list.IsSequence()) {
        throw std::runtime_error(
            "agent preset: fallback_models must be a list of <provider>/<model> ([] for none)");
    }
    if (list.size() > config::kMaxFallbackModels) {
        throw std::runtime_error("agent preset: fallback_models has " +
                                 std::to_string(list.size()) + " entries; at most " +
                                 std::to_string(config::kMaxFallbackModels));
    }
    std::vector<std::string> models;
    for (const auto& item : list) {
        if (!item.IsScalar() || !config::SplitModelRef(item.as<std::string>())) {
            throw std::runtime_error(
                "agent preset: fallback_models entries must be <provider>/<model>, e.g. "
                "local/qwen4");
        }
        models.push_back(item.as<std::string>());
    }
    return models;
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

// What `core:` would have meant: core registers no tools, each is a
// plugin's. Named in the refusal, for the tools people take for core's.
constexpr const char* kCoreKeyAdvice =
    "core registers no tools -- each belongs to a plugin: ask_user to tool-ask, "
    "checklist_set/checklist_update/checklist_view to checklist, wait_task/wait_tasks to tasks";

// enabled_tools: [<tool>, ...] -- bare names, each once.
std::vector<std::string> DecodeEnabledTools(const YAML::Node& value, const std::string& plugin,
                                            Lowering& lower) {
    const std::string where = "plugins: " + plugin + ": enabled_tools";
    if (!value.IsSequence()) {
        throw std::runtime_error("agent preset: " + where + " must be a list of tool names");
    }
    std::vector<std::string> names;
    for (const auto& item : value) {
        if (!item.IsScalar() || item.as<std::string>().empty()) {
            throw std::runtime_error("agent preset: " + where + " must contain tool names");
        }
        const std::string name = lower.Charge(item.as<std::string>());
        if (name == "*") {
            throw std::runtime_error("agent preset: " + where +
                                     ": '*' is not a tool name -- leave enabled_tools out for "
                                     "all of the plugin's tools");
        }
        if (std::find(names.begin(), names.end(), name) != names.end()) {
            throw std::runtime_error("agent preset: " + where + " lists '" + name + "' twice");
        }
        names.push_back(name);
    }
    return names;
}

// plugins: {<plugin>: null | {enabled_tools, permissions, options}}. The
// permissions and options are lowered verbatim (Lowering): the plugin's
// spec or model validates the first when the preset resolves, the plugin
// itself the second when it reads them.
config::PresetPlugins DecodePlugins(const YAML::Node& node, Lowering& lower) {
    config::PresetPlugins result;
    const YAML::Node value = node["plugins"];
    if (!value) return result;
    if (value.IsSequence()) {
        throw std::runtime_error(
            "agent preset: plugins is a map of <plugin>: {enabled_tools, permissions, options}, "
            "not a list (run `minimal-server --migrate-config`)");
    }
    if (value.IsNull()) return result;
    if (!value.IsMap()) {
        throw std::runtime_error(
            "agent preset: plugins must be a map of <plugin>: {enabled_tools, permissions, "
            "options}");
    }
    for (const auto& item : value) {
        const std::string plugin = lower.Charge(item.first.as<std::string>());
        if (plugin.empty()) {
            throw std::runtime_error("agent preset: plugins has an empty plugin name");
        }
        if (IsJsonCommentKey(plugin)) RefuseJsonCommentKey("plugins", plugin);
        if (plugin == "core") {
            throw std::runtime_error(std::string("agent preset: plugins: core: ") +
                                     kCoreKeyAdvice);
        }
        // yaml-cpp keeps both of a repeated key; which one a lookup finds is
        // not a rule the operator wrote.
        if (result.count(plugin) != 0) {
            throw std::runtime_error("agent preset: plugins lists '" + plugin + "' twice");
        }
        config::PresetPluginEntry entry;
        const YAML::Node& body = item.second;
        if (!body.IsNull()) {
            if (!body.IsMap()) {
                throw std::runtime_error("agent preset: plugins: " + plugin +
                                         " must be a map of enabled_tools, permissions, "
                                         "options (or empty)");
            }
            std::set<std::string> fields;
            for (const auto& field : body) {
                const std::string key = field.first.as<std::string>();
                if (IsJsonCommentKey(key)) RefuseJsonCommentKey("plugins: " + plugin, key);
                if (!fields.insert(key).second) {
                    throw std::runtime_error("agent preset: plugins: " + plugin + " has " + key +
                                             " twice");
                }
                if (key == "enabled_tools") {
                    entry.enabled_tools = DecodeEnabledTools(field.second, plugin, lower);
                } else if (key == "permissions") {
                    entry.permissions =
                        lower(field.second, "plugins: " + plugin + ": permissions");
                } else if (key == "options") {
                    if (!field.second.IsNull() && !field.second.IsMap()) {
                        throw std::runtime_error("agent preset: plugins: " + plugin +
                                                 ": options must be a map");
                    }
                    entry.options = lower(field.second, "plugins: " + plugin + ": options");
                } else {
                    throw std::runtime_error("agent preset: plugins: " + plugin +
                                             ": unknown field '" + key +
                                             "' (enabled_tools, permissions or options)");
                }
            }
        }
        result.emplace(plugin, std::move(entry));
    }
    return result;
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
    result.fallback_models = DecodeFallbackModels(node);
    // One budget for every lowered value in the file (Lowering).
    Lowering lower;
    result.plugins = DecodePlugins(node, lower);
    result.compression_prompt = OptionalString(node, "compression_prompt");
    result.compaction_strategy = OptionalString(node, "compaction_strategy");

    // --- visibility, step ceiling, turn ending, parameters ----------------------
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
