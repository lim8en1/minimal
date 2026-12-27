#include "minimal/startup/config_migration.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/tools/permission_spec.hpp"

namespace minimal::startup {
namespace {

using tools::PermissionMode;
using Json = nlohmann::ordered_json;

constexpr const char* kBackupSuffix = ".pre-migrate";

// --- The category model, frozen ----------------------------------------------

enum class OldCategory { kReadOnly, kFileWrite, kExecute };

// The category engine's view of the bundled tools as it stood: each tool's
// category, whether it carried the default dotenv deny, and whether the
// `network` dimension folded over it.
struct OldTool {
    std::string_view name;
    OldCategory category;
    bool dotenv = false;
    bool network = false;
};

constexpr OldTool kOldTools[] = {
    {"read", OldCategory::kReadOnly, true},
    {"write", OldCategory::kFileWrite, true},
    {"edit", OldCategory::kFileWrite, true},
    {"grep", OldCategory::kReadOnly, true},
    {"glob", OldCategory::kReadOnly},
    {"bash", OldCategory::kExecute},
    {"python_exec", OldCategory::kExecute},
    {"python_interrupt", OldCategory::kExecute},
    {"python_input", OldCategory::kExecute},
    {"python_output", OldCategory::kReadOnly},
    {"memory_read", OldCategory::kReadOnly},
    // While `writes_prompt` was true, its default; CategoryOf reads the value.
    {"memory_save", OldCategory::kFileWrite},
    {"memory_forget", OldCategory::kFileWrite},
    {"checklist", OldCategory::kReadOnly},
    {"ask_user", OldCategory::kReadOnly},
    {"submit_result", OldCategory::kReadOnly},
    {"report_failure", OldCategory::kReadOnly},
    {"message_session", OldCategory::kFileWrite},
    {"spawn_subagent", OldCategory::kExecute},
    {"skill", OldCategory::kReadOnly},
    {"web_fetch", OldCategory::kReadOnly, false, true},
    {"web_search", OldCategory::kReadOnly, false, true},
};

const OldTool* FindOld(std::string_view name) {
    for (const auto& tool : kOldTools) {
        if (tool.name == name) return &tool;
    }
    return nullptr;
}

// The spellings opencode's `permission:` block used for tools-web's tools.
std::optional<std::string> WebAlias(std::string_view key) {
    if (key == "webfetch") return "web_fetch";
    if (key == "websearch") return "web_search";
    return std::nullopt;
}

bool IsWebTool(std::string_view name) { return name == "web_fetch" || name == "web_search"; }

struct Rule {
    std::string glob;
    PermissionMode mode;
};

// One config layer of the category model (permissions.json's, or a preset's).
struct OldLayer {
    std::optional<PermissionMode> read_only, file_write, execute, out_of_workdir, network;
    std::optional<bool> specific;  // pattern_precedence: true = specific
    std::map<std::string, PermissionMode> per_tool;
    std::map<std::string, std::vector<Rule>> patterns;
    std::vector<Rule> outside_patterns;

    std::optional<PermissionMode> Category(OldCategory category) const {
        switch (category) {
            case OldCategory::kReadOnly: return read_only;
            case OldCategory::kFileWrite: return file_write;
            case OldCategory::kExecute: return execute;
        }
        return std::nullopt;
    }
};

PermissionMode ModeOf(const std::string& text, const std::string& where) {
    if (auto mode = tools::mode_from_name(text)) return *mode;
    throw std::runtime_error(where + ": expected allow, ask or deny, got '" + text + "'");
}

std::string Name(PermissionMode mode) { return std::string(tools::mode_name(mode)); }

// Replaces same-glob rules, appends the rest (the old merge_pattern_layers).
void MergeRules(std::vector<Rule>& into, const std::vector<Rule>& from) {
    for (const auto& rule : from) {
        auto it = std::find_if(into.begin(), into.end(),
                               [&](const Rule& existing) { return existing.glob == rule.glob; });
        if (it != into.end()) {
            *it = rule;
        } else {
            into.push_back(rule);
        }
    }
}

// --- Reading the old shapes ----------------------------------------------------

OldLayer ParseOldPermissionsJson(const Json& doc) {
    OldLayer layer;
    auto mode_at = [](const Json& value, const std::string& where) {
        if (!value.is_string()) throw std::runtime_error(where + " must be a mode");
        return ModeOf(value.get<std::string>(), where);
    };
    if (auto it = doc.find("fallback"); it != doc.end() && it->is_object()) {
        for (const auto& [key, value] : it->items()) {
            if (key.rfind("//", 0) == 0) continue;
            const auto mode = mode_at(value, "fallback." + key);
            if (key == "read_only") layer.read_only = mode;
            else if (key == "file_write") layer.file_write = mode;
            else if (key == "execute") layer.execute = mode;
            else if (key == "out_of_workdir") layer.out_of_workdir = mode;
            else if (key == "network") layer.network = mode;
        }
    }
    if (auto it = doc.find("per_tool_overrides"); it != doc.end() && it->is_object()) {
        for (const auto& [key, value] : it->items()) {
            if (key.rfind("//", 0) == 0) continue;
            layer.per_tool[key] = mode_at(value, "per_tool_overrides." + key);
        }
    }
    if (auto it = doc.find("pattern_overrides"); it != doc.end() && it->is_object()) {
        for (const auto& [tool, rules] : it->items()) {
            if (tool.rfind("//", 0) == 0 || !rules.is_object()) continue;
            for (const auto& [glob, value] : rules.items()) {
                if (glob.rfind("//", 0) == 0) continue;
                layer.patterns[tool].push_back({glob, mode_at(value, "pattern_overrides." + tool)});
            }
        }
    }
    if (auto it = doc.find("external_directory_patterns"); it != doc.end() && it->is_object()) {
        for (const auto& [glob, value] : it->items()) {
            if (glob.rfind("//", 0) == 0) continue;
            layer.outside_patterns.push_back({glob, mode_at(value, "external_directory_patterns")});
        }
    }
    if (auto it = doc.find("pattern_precedence"); it != doc.end() && it->is_string()) {
        layer.specific = it->get<std::string>() == "specific";
    }
    return layer;
}

PermissionMode YamlMode(const YAML::Node& value, const std::string& where) {
    if (!value.IsScalar()) throw std::runtime_error(where + " must be a mode");
    return ModeOf(value.as<std::string>(), where);
}

// The most restrictive mode of a scalar or a {glob: mode} map (the old
// CollapsePermissionValue).
std::optional<PermissionMode> Collapse(const YAML::Node& value, const std::string& where) {
    if (value.IsScalar()) return YamlMode(value, where);
    if (!value.IsMap()) return std::nullopt;
    std::optional<PermissionMode> out;
    for (const auto& entry : value) {
        if (!entry.second.IsScalar()) continue;
        const auto mode = YamlMode(entry.second, where);
        if (!out || mode < *out) out = mode;
    }
    return out;
}

// A preset's `permission:` alias block then its `permission_mode:` block,
// the native one winning -- the order the old parser applied them in.
OldLayer ParseOldPreset(const YAML::Node& node, const tools::PermissionModelRegistry& models,
                        std::vector<std::string>& notes, const std::string& file) {
    OldLayer layer;
    const auto is_tool = [&models](const std::string& key) {
        return FindOld(key) != nullptr || models.OwnerOfTool(key).has_value();
    };
    if (const YAML::Node block = node["permission"]; block && block.IsMap()) {
        for (const auto& entry : block) {
            const std::string key = entry.first.as<std::string>();
            const std::string where = file + ": permission." + key;
            std::optional<std::string> tool_key = WebAlias(key);
            if (!tool_key && key != "edit" && key != "write" && key != "external_directory" &&
                is_tool(key)) {
                tool_key = key;
            }
            if (tool_key) {
                if (entry.second.IsMap() && !IsWebTool(*tool_key)) {
                    for (const auto& rule : entry.second) {
                        layer.patterns[*tool_key].push_back(
                            {rule.first.as<std::string>(), YamlMode(rule.second, where)});
                    }
                } else if (const auto mode = Collapse(entry.second, where)) {
                    layer.per_tool[*tool_key] = *mode;
                }
                continue;
            }
            if (key == "external_directory") {
                if (entry.second.IsMap()) {
                    for (const auto& rule : entry.second) {
                        layer.outside_patterns.push_back(
                            {rule.first.as<std::string>(), YamlMode(rule.second, where)});
                    }
                } else if (const auto mode = Collapse(entry.second, where)) {
                    layer.out_of_workdir = mode;
                }
                continue;
            }
            if (key == "edit" || key == "write") {
                if (is_tool(key) && entry.second.IsMap()) {
                    for (const auto& rule : entry.second) {
                        layer.patterns[key].push_back(
                            {rule.first.as<std::string>(), YamlMode(rule.second, where)});
                    }
                } else if (const auto mode = Collapse(entry.second, where)) {
                    if (!layer.file_write || *mode < *layer.file_write) layer.file_write = mode;
                }
                continue;
            }
            notes.push_back(where + " named no category or tool; it governed nothing and is dropped");
        }
    }
    if (const YAML::Node block = node["permission_mode"]; block && block.IsMap()) {
        for (const auto& entry : block) {
            const std::string key = entry.first.as<std::string>();
            const std::string where = file + ": permission_mode." + key;
            if (key == "read_only") layer.read_only = YamlMode(entry.second, where);
            else if (key == "file_write") layer.file_write = YamlMode(entry.second, where);
            else if (key == "execute") layer.execute = YamlMode(entry.second, where);
            else if (key == "out_of_workdir") layer.out_of_workdir = YamlMode(entry.second, where);
            else if (key == "network") layer.network = YamlMode(entry.second, where);
            else if (key == "pattern_precedence") {
                layer.specific = entry.second.as<std::string>() == "specific";
            } else if (key == "overrides" && entry.second.IsMap()) {
                for (const auto& rule : entry.second) {
                    layer.per_tool[rule.first.as<std::string>()] = YamlMode(rule.second, where);
                }
            } else if (key == "patterns" && entry.second.IsMap()) {
                for (const auto& tool : entry.second) {
                    const std::string name = tool.first.as<std::string>();
                    std::vector<Rule> rules;
                    for (const auto& rule : tool.second) {
                        rules.push_back({rule.first.as<std::string>(), YamlMode(rule.second, where)});
                    }
                    MergeRules(layer.patterns[name], rules);
                }
            }
        }
    }
    return layer;
}

// --- What the category engine decided ------------------------------------------

// One tool's call rule and outside rule as the old engine resolved them,
// expressed in the new shape.
struct Desired {
    PermissionMode mode = PermissionMode::Ask;
    std::vector<Rule> patterns;
    PermissionMode outside = PermissionMode::Ask;
    std::vector<Rule> outside_patterns;
};

// The memory plugin's write tools followed its `writes_prompt` setting: file
// writes while it was true (the default), free while false.
bool IsMemoryWrite(std::string_view tool) {
    return tool == "memory_save" || tool == "memory_forget";
}

// `writes_prompt`: plugins.d/memory.json's value, when the file sets one.
OldCategory CategoryOf(const std::string& tool, const tools::ToolPermissionSpec& spec,
                       std::optional<bool> writes_prompt) {
    if (IsMemoryWrite(tool) && writes_prompt == false) return OldCategory::kReadOnly;
    if (const OldTool* old = FindOld(tool)) return old->category;
    // A tool the frozen table does not know had no category to keep.
    return spec.mode == PermissionMode::AlwaysAllow ? OldCategory::kReadOnly
                                                    : OldCategory::kFileWrite;
}

// `preset` null: the operator's layer alone. Mirrors the old
// PermissionPolicy::resolve_tool (trusted), the exact-rule fold over patterns,
// the dotenv defaults and the out_of_workdir chain.
Desired ResolveOld(const std::string& tool, OldCategory category, bool dotenv,
                   const OldLayer* preset, const OldLayer& global, std::string& note) {
    Desired out;
    const PermissionMode hard =
        category == OldCategory::kReadOnly ? PermissionMode::AlwaysAllow : PermissionMode::Ask;
    const auto find = [&tool](const OldLayer& layer) -> std::optional<PermissionMode> {
        const auto it = layer.per_tool.find(tool);
        return it == layer.per_tool.end() ? std::nullopt : std::optional(it->second);
    };
    const auto global_tool = find(global);
    const auto global_category = global.Category(category);
    const PermissionMode global_only = global_tool.value_or(global_category.value_or(hard));
    std::optional<PermissionMode> exact = global_tool;
    out.mode = global_only;
    if (preset != nullptr) {
        const auto preset_tool = find(*preset);
        const auto preset_category = preset->Category(category);
        if (preset_tool) {
            out.mode = *preset_tool;
            exact = preset_tool;
        } else if (preset_category && global_tool) {
            out.mode = tools::most_restrictive(*preset_category, *global_tool);
        } else if (preset_category) {
            out.mode = *preset_category;
        }
    }

    std::vector<Rule> patterns;
    if (auto it = global.patterns.find(tool); it != global.patterns.end()) patterns = it->second;
    if (preset != nullptr) {
        if (auto it = preset->patterns.find(tool); it != preset->patterns.end()) {
            MergeRules(patterns, it->second);
        }
    }
    if (dotenv) {
        for (const char* glob : {"**/.env", "**/.env.*"}) {
            const bool spoken = std::any_of(patterns.begin(), patterns.end(),
                                            [&](const Rule& rule) { return rule.glob == glob; });
            if (!spoken) patterns.push_back({glob, PermissionMode::AlwaysDeny});
        }
    }
    // A matching pattern folded with the exact per-tool rule: a rule wider
    // than it could never take effect.
    if (exact) {
        std::erase_if(patterns, [&](const Rule& rule) { return rule.mode > *exact; });
    }
    const bool specific =
        (preset != nullptr && preset->specific) ? *preset->specific : global.specific.value_or(false);
    const bool has_allow = std::any_of(patterns.begin(), patterns.end(), [](const Rule& rule) {
        return rule.mode == PermissionMode::AlwaysAllow;
    });
    const bool has_ask = std::any_of(patterns.begin(), patterns.end(), [](const Rule& rule) {
        return rule.mode == PermissionMode::Ask;
    });
    if (!specific && has_allow && has_ask) {
        note = "'" + tool + "' mixes allow and ask patterns under the old `restrictive` "
               "precedence; patterns now pick the most specific match -- check that a narrow "
               "allow is meant to win over a broad ask";
    }
    out.patterns = std::move(patterns);

    out.outside = (preset != nullptr && preset->out_of_workdir)
                      ? *preset->out_of_workdir
                      : global.out_of_workdir.value_or(PermissionMode::Ask);
    out.outside_patterns = global.outside_patterns;
    if (preset != nullptr) MergeRules(out.outside_patterns, preset->outside_patterns);
    return out;
}

// --- Writing the difference ----------------------------------------------------

std::set<std::string> GlobsOf(const std::vector<tools::PermissionPatternRule>& rules,
                              PermissionMode mode) {
    std::set<std::string> out;
    for (const auto& rule : rules) {
        if (rule.mode == mode) out.insert(rule.glob);
    }
    return out;
}

std::vector<std::string> GlobList(const std::vector<Rule>& rules, PermissionMode mode) {
    std::vector<std::string> out;
    for (const auto& rule : rules) {
        if (rule.mode == mode) out.push_back(rule.glob);
    }
    return out;
}

std::vector<tools::PermissionPatternRule> ToNew(const std::vector<Rule>& rules) {
    std::vector<tools::PermissionPatternRule> out;
    for (const auto& rule : rules) out.push_back({rule.glob, rule.mode});
    return out;
}

// The keys of one rule (call or outside) that differ from `baseline`.
Json DiffRule(PermissionMode mode, const std::vector<Rule>& patterns,
              const tools::ModeRule& baseline) {
    Json out = Json::object();
    if (mode != baseline.mode) out["default"] = Name(mode);
    for (const auto& [key, kind] : {std::pair{"allow", PermissionMode::AlwaysAllow},
                                    std::pair{"ask", PermissionMode::Ask},
                                    std::pair{"deny", PermissionMode::AlwaysDeny}}) {
        const auto wanted = GlobList(patterns, kind);
        const auto have = GlobsOf(baseline.patterns, kind);
        if (std::set<std::string>(wanted.begin(), wanted.end()) != have) out[key] = wanted;
    }
    return out;
}

// One tool's slice keys: what `desired` needs over `baseline`.
Json DiffTool(const Desired& desired, const tools::ToolPermissionSpec& spec,
              const tools::ToolRule& baseline, std::vector<std::string>& notes,
              const std::string& where) {
    std::vector<Rule> patterns = desired.patterns;
    if (spec.patterns == tools::PatternSubjectKind::kNone && !patterns.empty()) {
        notes.push_back(where + ": pattern rules on '" + spec.tool +
                        "' never matched (it has no subject); dropped");
        patterns.clear();
    }
    Json out = DiffRule(desired.mode, patterns, baseline.call);
    if (spec.path_confined && baseline.outside) {
        const Json outside = DiffRule(desired.outside, desired.outside_patterns, *baseline.outside);
        if (!outside.empty()) {
            if (desired.outside_patterns.empty() && baseline.outside->patterns.empty()) {
                out["out_of_workdir"] = Name(desired.outside);
            } else {
                Json full = Json::object();
                full["default"] = Name(desired.outside);
                for (const auto& [key, kind] : {std::pair{"allow", PermissionMode::AlwaysAllow},
                                                std::pair{"ask", PermissionMode::Ask},
                                                std::pair{"deny", PermissionMode::AlwaysDeny}}) {
                    if (auto globs = GlobList(desired.outside_patterns, kind); !globs.empty()) {
                        full[key] = globs;
                    }
                }
                out["out_of_workdir"] = full;
            }
        }
    }
    return out;
}

// --- tools-web and mcp -----------------------------------------------------------

std::optional<PermissionMode> JsonMode(const Json& slice, const char* key) {
    if (!slice.is_object() || !slice.contains(key) || !slice.at(key).is_string()) return {};
    return tools::mode_from_name(slice.at(key).get<std::string>());
}

std::map<std::string, PermissionMode> JsonModeMap(const Json& slice, const char* key) {
    std::map<std::string, PermissionMode> out;
    if (!slice.is_object() || !slice.contains(key) || !slice.at(key).is_object()) return out;
    for (const auto& [name, value] : slice.at(key).items()) {
        if (!value.is_string()) continue;
        if (auto mode = tools::mode_from_name(value.get<std::string>())) out[name] = *mode;
    }
    return out;
}

Json ModeMapJson(const std::map<std::string, PermissionMode>& map) {
    Json out = Json::object();
    for (const auto& [name, mode] : map) out[name] = Name(mode);
    return out;
}

// The operator's tools-web slice: its old `plugins.tools-web`, with the
// `network` chain as the default an unmatched host used to fall to, and the
// read_only cap folded into every rule.
Json OperatorWebSlice(const Json& old_slice, const OldLayer& global) {
    const PermissionMode base = global.per_tool.count("web_fetch")
                                    ? global.per_tool.at("web_fetch")
                                    : global.read_only.value_or(PermissionMode::AlwaysAllow);
    auto hosts = JsonModeMap(old_slice, "hosts");
    PermissionMode fallback = JsonMode(old_slice, "default")
                                  .value_or(global.network.value_or(PermissionMode::Ask));
    fallback = tools::most_restrictive(fallback, base);
    for (auto& [glob, mode] : hosts) mode = tools::most_restrictive(mode, base);
    Json out = Json::object();
    if (fallback != tools::PermissionMode::Ask) out["default"] = Name(fallback);
    if (!hosts.empty()) out["hosts"] = ModeMapJson(hosts);
    return out;
}

// A preset's tools-web slice: every host rule and the default as the old
// model answered them under this preset (its hosts over the operator's, its
// `network` capping the operator's answers, its read_only capping all), kept
// where the operator's new slice would answer differently.
Json PresetWebSlice(const Json& old_preset_slice, const Json& old_operator_slice,
                    const OldLayer& preset, const OldLayer& global, const Json& new_operator) {
    const PermissionMode base =
        preset.per_tool.count("web_fetch") ? preset.per_tool.at("web_fetch")
        : preset.read_only                 ? *preset.read_only
        : global.per_tool.count("web_fetch") ? global.per_tool.at("web_fetch")
                                             : global.read_only.value_or(PermissionMode::AlwaysAllow);
    const auto operator_hosts = JsonModeMap(old_operator_slice, "hosts");
    const auto preset_hosts = JsonModeMap(old_preset_slice, "hosts");
    const auto cap_operator = [&](PermissionMode mode) {
        return preset.network ? tools::most_restrictive(mode, *preset.network) : mode;
    };
    std::map<std::string, PermissionMode> wanted;
    for (const auto& [glob, mode] : operator_hosts) wanted[glob] = cap_operator(mode);
    for (const auto& [glob, mode] : preset_hosts) wanted[glob] = mode;
    PermissionMode fallback;
    if (auto mode = JsonMode(old_preset_slice, "default")) {
        fallback = *mode;
    } else if (auto op = JsonMode(old_operator_slice, "default")) {
        fallback = cap_operator(*op);
    } else {
        fallback = preset.network.value_or(global.network.value_or(PermissionMode::Ask));
    }
    fallback = tools::most_restrictive(fallback, base);
    for (auto& [glob, mode] : wanted) mode = tools::most_restrictive(mode, base);

    const auto new_hosts = JsonModeMap(new_operator, "hosts");
    const PermissionMode new_fallback =
        JsonMode(new_operator, "default").value_or(PermissionMode::Ask);
    Json out = Json::object();
    if (fallback != new_fallback) out["default"] = Name(fallback);
    std::map<std::string, PermissionMode> hosts;
    for (const auto& [glob, mode] : wanted) {
        const auto it = new_hosts.find(glob);
        if (it == new_hosts.end() || it->second != mode) hosts[glob] = mode;
    }
    if (!hosts.empty()) out["hosts"] = ModeMapJson(hosts);
    return out;
}

bool IsMcpName(std::string_view name) { return name.rfind("mcp__", 0) == 0; }

std::string McpServerOfName(const std::string& name) {
    const auto rest = name.substr(5);
    const auto sep = rest.find("__");
    return sep == std::string::npos ? rest : rest.substr(0, sep);
}

// --- Files -----------------------------------------------------------------------

std::string ReadText(const std::filesystem::path& path) {
    auto file = common::ReadFile(path);
    if (!file.ok()) throw std::runtime_error(file.error);
    return std::move(file.contents);
}

Json ReadJson(const std::filesystem::path& path) {
    const std::string text = ReadText(path);
    return text.find_first_not_of(" \t\r\n") == std::string::npos ? Json::object()
                                                                    : Json::parse(text);
}

YAML::Node ToYaml(const Json& value) {
    if (value.is_object()) {
        YAML::Node out(YAML::NodeType::Map);
        for (const auto& [key, item] : value.items()) out[key] = ToYaml(item);
        return out;
    }
    if (value.is_array()) {
        YAML::Node out(YAML::NodeType::Sequence);
        bool scalars = true;
        for (const auto& item : value) {
            out.push_back(ToYaml(item));
            scalars = scalars && !item.is_structured();
        }
        if (scalars) out.SetStyle(YAML::EmitterStyle::Flow);
        return out;
    }
    if (value.is_string()) return YAML::Node(value.get<std::string>());
    if (value.is_boolean()) return YAML::Node(value.get<bool>());
    if (value.is_number_integer()) return YAML::Node(value.get<std::int64_t>());
    if (value.is_number()) return YAML::Node(value.get<double>());
    return YAML::Node();
}

Json YamlToJson(const YAML::Node& node) {
    if (node.IsMap()) {
        Json out = Json::object();
        for (const auto& entry : node) out[entry.first.as<std::string>()] = YamlToJson(entry.second);
        return out;
    }
    if (node.IsSequence()) {
        Json out = Json::array();
        for (const auto& item : node) out.push_back(YamlToJson(item));
        return out;
    }
    if (node.IsScalar()) return node.as<std::string>();
    return nullptr;
}

// One `tools:`/`plugins:` list entry: a name, or {name: slice}.
YAML::Node Entry(const std::string& name, const Json& slice) {
    if (slice.is_null() || (slice.is_object() && slice.empty())) return YAML::Node(name);
    YAML::Node out(YAML::NodeType::Map);
    out[name] = ToYaml(slice);
    return out;
}

// The one place a slice for `tool` of `plugin` goes, given what the preset
// exposes: its own `tools:` entry when listed by name, else its plugin's
// `plugins:` entry (listed, or exposed through "*").
struct Placement {
    std::map<std::string, Json> tool_slices;    // tool -> slice
    std::map<std::string, Json> plugin_slices;  // plugin -> slice
};

void Place(Placement& placement, const std::string& tool, const std::string& plugin,
           const Json& slice, const std::vector<std::string>& listed_tools) {
    // Core's tools have no `plugins:` entry to carry a slice: a tool entry.
    if (plugin == tools::kCorePermissionOwner ||
        std::find(listed_tools.begin(), listed_tools.end(), tool) != listed_tools.end()) {
        placement.tool_slices[tool] = slice;
        return;
    }
    Json& plugin_slice = placement.plugin_slices[plugin];
    if (!plugin_slice.is_object()) plugin_slice = Json::object();
    plugin_slice[tool] = slice;
}

// A backup from an earlier run is the user's ORIGINAL file; a re-run (after
// fixing what the first one reported) must not replace it with the
// half-migrated one.
void Backup(const std::filesystem::path& path) {
    std::error_code ec;
    const std::filesystem::path backup = path.string() + kBackupSuffix;
    if (std::filesystem::exists(backup, ec)) return;
    std::filesystem::copy_file(path, backup, ec);
    if (ec) throw std::runtime_error("cannot back up " + path.string() + ": " + ec.message());
}

// Written beside the target and renamed over it: an interrupted run leaves
// either the old file or the new one, never a truncated one.
void WriteText(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    const std::filesystem::path temp = path.string() + ".migrating";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << text;
        out.flush();
        if (!out) throw std::runtime_error("cannot write " + temp.string());
    }
    std::error_code ec;
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        throw std::runtime_error("cannot write " + path.string());
    }
}

// Pattern rules the new layout has no place for: on a tool no standard spec
// governs (tools-web's hosts, mcp's servers, skills -- each with its own keys)
// or that no loaded plugin governs at all. Said, not silently dropped.
void NoteHomelessPatterns(const std::map<std::string, std::vector<Rule>>& patterns,
                          const tools::PermissionModelRegistry& models, const std::string& where,
                          std::vector<std::string>& notes) {
    for (const auto& [tool, rules] : patterns) {
        if (rules.empty()) continue;
        const auto owner = models.OwnerOfTool(tool);
        const tools::PermissionSpec* spec = owner ? models.FindSpec(*owner) : nullptr;
        const bool governed =
            spec != nullptr && std::any_of(spec->tools.begin(), spec->tools.end(),
                                           [&](const auto& entry) { return entry.tool == tool; });
        if (governed) continue;
        notes.push_back(where + ": pattern rules on '" + tool + "' were not carried over -- " +
                        (owner ? *owner + " takes its own keys (see its README), not patterns"
                               : std::string("no loaded plugin governs it")));
    }
}

std::string JsonText(const Json& doc) { return doc.dump(2) + "\n"; }

// The memory plugin's spec as it stood when `writes_prompt` went: all three
// tools allowed. The plugin refuses a memory.json that still sets the key,
// so on the very config this migrates it is not loaded and registered no
// spec; its tools' old answers are carried over against this one instead.
tools::PermissionSpec FrozenMemorySpec() {
    return {.tools = {{"memory_read", PermissionMode::AlwaysAllow},
                      {"memory_save", PermissionMode::AlwaysAllow},
                      {"memory_forget", PermissionMode::AlwaysAllow}}};
}

// Whether an earlier --migrate-config run rewrote this config dir for the
// permission model: it leaves a backup of every file it rewrote (Backup),
// permissions.json's included. Not tools-web.json's: the search migration
// backs that file up on a config the permission migration never touched.
bool MigratedBefore(const std::filesystem::path& config_dir) {
    std::error_code ec;
    if (std::filesystem::exists(config_dir / ("permissions.json" + std::string(kBackupSuffix)), ec)) {
        return true;
    }
    const std::string web_backup = "tools-web.json" + std::string(kBackupSuffix);
    for (const char* dir : {"agents", "plugins.d"}) {
        for (auto it = std::filesystem::directory_iterator(config_dir / dir, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (it->path().extension() == kBackupSuffix && it->path().filename() != web_backup) {
                return true;
            }
        }
    }
    return false;
}

// --- providers.json --------------------------------------------------------------

// Whether `url` names OpenRouter's host (openrouter.ai or a subdomain).
bool IsOpenRouterUrl(const std::string& url) {
    std::string_view rest = url;
    if (const auto scheme = rest.find("://"); scheme != std::string_view::npos) {
        rest.remove_prefix(scheme + 3);
    }
    rest = rest.substr(0, rest.find_first_of("/:?#"));
    if (const auto at = rest.rfind('@'); at != std::string_view::npos) rest.remove_prefix(at + 1);
    std::string host(rest);
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return host == "openrouter.ai" || host.ends_with(".openrouter.ai");
}

// What the openai backend did for every entry before its platform code moved
// into dialect plugins, kept where the entry needs it:
//   - an entry on openrouter.ai with no dialect gets "dialect": "openrouter",
//     which sends the session id, reads OpenRouter's reasoning, errors and
//     catalog, and consumes the cache keys -- placed after "url";
//   - on any other openai entry, the parameters only that dialect consumes
//     would now reach the wire as body fields: a boolean session_id and an
//     inert cache_control/cache_ttl are dropped with a note, and
//     cache_control: true, which asked for markers only that dialect sends,
//     cannot be carried over (throws).
// Entry- and model-level `parameters` alike. Returns whether it changed the
// entry.
bool MigrateOpenAiPlatformDefaults(Json& entry, const std::string& where,
                                   std::vector<std::string>& notes) {
    if (!entry.is_object() || entry.value("backend", Json()) != "openai") return false;
    bool changed = false;
    std::string dialect;
    if (const auto it = entry.find("dialect"); it != entry.end() && it->is_string()) {
        dialect = it->get<std::string>();
    }
    const auto url = entry.find("url");
    if (dialect.empty() && !entry.contains("dialect") && url != entry.end() && url->is_string() &&
        IsOpenRouterUrl(url->get<std::string>())) {
        Json rewritten = Json::object();
        for (const auto& [key, value] : entry.items()) {
            rewritten[key] = value;
            if (key == "url") rewritten["dialect"] = "openrouter";
        }
        entry = std::move(rewritten);
        dialect = "openrouter";
        changed = true;
        notes.push_back(where + ": \"dialect\": \"openrouter\" was added -- its url is "
                        "OpenRouter's, whose session routing, reasoning field and error detail "
                        "are that dialect's now");
    }
    if (dialect == "openrouter") return changed;

    const auto migrate_parameters = [&](Json& parameters, const std::string& at) {
        if (!parameters.is_object()) return;
        const auto cache = parameters.find("cache_control");
        if (cache != parameters.end() && cache->is_boolean() && cache->get<bool>()) {
            throw std::runtime_error(where + ": " + at + ".cache_control asks for cache markers "
                                     "only the openrouter dialect sends; set \"dialect\": "
                                     "\"openrouter\" or remove it");
        }
        for (const char* key : {"session_id", "cache_control", "cache_ttl"}) {
            const auto it = parameters.find(key);
            if (it == parameters.end()) continue;
            // A string session_id was a body field all along, and still is.
            if (std::string_view(key) == "session_id" && !it->is_boolean()) continue;
            parameters.erase(it);
            changed = true;
            notes.push_back(where + ": " + at + "." + key + " was dropped -- only the openrouter "
                            "dialect reads it, and to this entry it would be a body field");
        }
    };
    if (const auto it = entry.find("parameters"); it != entry.end()) {
        migrate_parameters(*it, "parameters");
    }
    if (const auto models = entry.find("models"); models != entry.end() && models->is_object()) {
        for (auto& [model, body] : models->items()) {
            if (!body.is_object()) continue;
            if (const auto it = body.find("parameters"); it != body.end()) {
                migrate_parameters(*it, "models." + model + ".parameters");
            }
        }
    }
    return changed;
}

// The platform keys core used to read on a provider entry, now the openai
// backend's "dialect" and "options" (provider-openai validates both):
//   openrouter_app_id: X    -> "dialect": "openrouter", options.app_id: X
//   model_info: true        -> "dialect": "litellm" (false was the default: dropped)
//   max_tokens_field: X     -> options.max_tokens_field: X
// The new keys take the place of the first old one, the rest of the entry
// keeps its order. An entry of another backend has no dialect to move them
// to: they are dropped, with a note. Throws naming the entry when they
// cannot be carried over exactly (two dialects, a clash with what is there).
// Then MigrateOpenAiPlatformDefaults, on every entry. nullopt when there is
// nothing to rewrite, which is what makes a re-run a no-op.
std::optional<std::string> MigrateProvidersJson(const Json& original,
                                                std::vector<std::string>& notes) {
    constexpr std::string_view kAppKey = "openrouter_app_id";
    constexpr std::string_view kInfoKey = "model_info";
    constexpr std::string_view kFieldKey = "max_tokens_field";
    const auto is_old = [&](std::string_view key) {
        return key == kAppKey || key == kInfoKey || key == kFieldKey;
    };
    Json doc = original;
    const auto providers = doc.find("providers");
    if (!doc.is_object() || providers == doc.end() || !providers->is_object()) return std::nullopt;

    bool changed = false;
    for (auto& [name, entry] : providers->items()) {
        if (!entry.is_object()) continue;
        const std::string where = "providers.json: provider '" + name + "'";
        bool has_old = false;
        for (const auto& [key, value] : entry.items()) has_old = has_old || is_old(key);
        if (!has_old) {
            changed = MigrateOpenAiPlatformDefaults(entry, where, notes) || changed;
            continue;
        }
        const auto fail = [&](const std::string& message) -> void {
            throw std::runtime_error(where + ": " + message);
        };
        const bool openai = entry.value("backend", Json()) == "openai";

        std::string dialect;
        if (const auto it = entry.find("dialect"); it != entry.end()) {
            if (!it->is_string()) fail("\"dialect\" is not a string");
            dialect = it->get<std::string>();
        }
        Json options = entry.contains("options") ? entry.at("options") : Json::object();
        if (!options.is_object()) fail("\"options\" is not an object");
        const auto set_dialect = [&](const std::string& wanted, std::string_view because) {
            if (!dialect.empty() && dialect != wanted) {
                fail(std::string(because) + " needs \"dialect\": \"" + wanted + "\", but it is '" +
                     dialect + "'");
            }
            dialect = wanted;
        };
        const auto set_option = [&](const std::string& key, const Json& value,
                                    std::string_view because) {
            if (options.contains(key) && options.at(key) != value) {
                fail(std::string(because) + " moves to options." + key +
                     ", which already holds another value");
            }
            options[key] = value;
        };

        if (!openai) {
            for (const std::string_view key : {kAppKey, kInfoKey, kFieldKey}) {
                if (entry.contains(std::string(key))) {
                    notes.push_back(where + ": \"" + std::string(key) + "\" was dropped -- only the "
                                    "openai backend read it");
                }
            }
        } else {
            if (const auto it = entry.find(std::string(kAppKey)); it != entry.end()) {
                if (!it->is_boolean()) fail("\"openrouter_app_id\" is not a boolean");
                set_dialect("openrouter", kAppKey);
                set_option("app_id", *it, kAppKey);
            }
            if (const auto it = entry.find(std::string(kInfoKey)); it != entry.end()) {
                if (!it->is_boolean()) fail("\"model_info\" is not a boolean");
                if (it->get<bool>()) set_dialect("litellm", kInfoKey);
            }
            if (const auto it = entry.find(std::string(kFieldKey)); it != entry.end()) {
                // Checked here, as provider-openai will: a value it refuses
                // must fail the migration, not the next startup.
                if (*it != "max_tokens" && *it != "max_completion_tokens") {
                    fail("\"max_tokens_field\" must be \"max_tokens\" or \"max_completion_tokens\"");
                }
                set_option("max_tokens_field", *it, kFieldKey);
            }
        }

        Json rewritten = Json::object();
        bool placed = false;
        for (const auto& [key, value] : entry.items()) {
            if (key == "dialect" || key == "options") continue;  // re-placed below
            if (!is_old(key)) {
                rewritten[key] = value;
                continue;
            }
            if (placed) continue;
            placed = true;
            if (!dialect.empty()) rewritten["dialect"] = dialect;
            if (!options.empty()) rewritten["options"] = options;
        }
        entry = std::move(rewritten);
        MigrateOpenAiPlatformDefaults(entry, where, notes);
        changed = true;
    }
    if (!changed) return std::nullopt;
    return JsonText(doc);
}

// --- plugins.d/tools-web.json ---------------------------------------------------

// web_search spoke one API shape (SearXNG's) until each became a backend
// plugin, named by "search.backend"; the host's "search.auth" was that
// shape's and is now the searxng backend's own option:
//   search.api_url set, no backend  -> "backend": "searxng", after api_url
//   search.auth: X                  -> search.options.auth: X, in its place
// Throws when that cannot be carried over exactly (auth with another
// backend, a clashing options.auth). nullopt when there is nothing to
// rewrite, which is what makes a re-run a no-op.
std::optional<std::string> MigrateToolsWebJson(const Json& original) {
    constexpr std::string_view kSearxng = "searxng";
    Json doc = original;
    if (!doc.is_object()) return std::nullopt;
    const auto search = doc.find("search");
    if (search == doc.end() || !search->is_object()) return std::nullopt;
    const auto api_url = search->find("api_url");
    const bool has_url = api_url != search->end() && api_url->is_string() &&
                         !api_url->get<std::string>().empty();
    // An empty backend is none: the host refuses it beside an api_url.
    const auto backend_at = search->find("backend");
    const bool empty_backend = backend_at != search->end() && backend_at->is_string() &&
                               backend_at->get_ref<const std::string&>().empty();
    const bool add_backend = has_url && (backend_at == search->end() || empty_backend);
    const auto auth = search->find("auth");
    if (!add_backend && auth == search->end()) return std::nullopt;
    const auto fail = [](const std::string& message) -> void {
        throw std::runtime_error("plugins.d/tools-web.json: " + message);
    };

    Json options = search->contains("options") ? search->at("options") : Json::object();
    if (auth != search->end()) {
        if (!options.is_object()) fail("search.options is not an object");
        const auto backend = search->find("backend");
        if (backend != search->end() && !empty_backend && *backend != kSearxng) {
            fail("search.auth is the searxng backend's option, but search.backend is " +
                 backend->dump());
        }
        if (options.contains("auth") && options.at("auth") != *auth) {
            fail("search.auth moves to search.options.auth, which already holds another value");
        }
        options["auth"] = *auth;
    }

    Json rewritten = Json::object();
    for (const auto& [key, value] : search->items()) {
        if (key == "options" && auth != search->end()) continue;  // re-placed at auth
        if (key == "auth") {
            rewritten["options"] = options;
            continue;
        }
        // Filled in its place. Without an api_url it stays as written: the
        // host accepts it there, and nothing else in this rewrite is about it.
        if (key == "backend" && empty_backend && add_backend) {
            rewritten["backend"] = kSearxng;
            continue;
        }
        rewritten[key] = value;
        if (key == "api_url" && add_backend && !empty_backend) rewritten["backend"] = kSearxng;
    }
    *search = std::move(rewritten);
    return JsonText(doc);
}

// The permission half of MigrateConfig: permissions.json and the presets'
// old keys into plugins.d "permissions" and preset entries. On what it cannot
// read it reports the error and returns, migrating no more permissions.
void MigratePermissions(const std::filesystem::path& config_dir,
                        const tools::PermissionModelRegistry& models, bool dry_run,
                        MigrationReport& report) {
    std::error_code ec;
    // Only this half's errors keep permissions.json: the providers.json
    // half before it is independent, and its failure says nothing about
    // whether the permission rules were carried over.
    const std::size_t errors_before = report.errors.size();

    // --- permissions.json -> plugins.d "permissions" + settings.json -------
    const auto permissions_path = config_dir / "permissions.json";
    const bool have_permissions = std::filesystem::exists(permissions_path, ec);
    Json old_permissions = Json::object();
    if (have_permissions) {
        try {
            old_permissions = ReadJson(permissions_path);
        } catch (const std::exception& e) {
            report.errors.push_back("permissions.json: " + std::string(e.what()) +
                                    " -- no permissions migrated");
            return;
        }
    }
    OldLayer global;
    try {
        global = ParseOldPermissionsJson(old_permissions);
    } catch (const std::exception& e) {
        report.errors.push_back("permissions.json: " + std::string(e.what()));
        return;
    }
    const Json old_plugin_slices =
        old_permissions.contains("plugins") && old_permissions.at("plugins").is_object()
            ? old_permissions.at("plugins")
            : Json::object();

    // plugins.d/memory.json's removed `writes_prompt`: it decided the memory
    // write tools' old category, and the plugin now refuses a file that sets
    // it, so it is read here and dropped below.
    const auto memory_path = config_dir / "plugins.d" / "memory.json";
    const std::string memory_label = "plugins.d/memory.json";
    std::optional<bool> writes_prompt;
    bool memory_unreadable = false;  // reported once, here
    if (std::filesystem::exists(memory_path, ec)) {
        try {
            const Json doc = ReadJson(memory_path);
            if (const auto it = doc.find("writes_prompt"); it != doc.end()) {
                if (!it->is_boolean()) throw std::runtime_error("writes_prompt must be a boolean");
                writes_prompt = it->get<bool>();
            }
        } catch (const std::exception& e) {
            report.errors.push_back(memory_label + ": " + e.what());
            memory_unreadable = true;
        }
    }
    // The spec owners whose tools' old answers are carried over: the loaded
    // ones, plus memory's frozen spec when the plugin did not load.
    const tools::PermissionSpec frozen_memory = FrozenMemorySpec();
    const bool memory_frozen = models.FindSpec("memory") == nullptr &&
                               (have_permissions || writes_prompt.has_value());
    std::vector<std::string> spec_owners = models.SpecOwners();
    if (memory_frozen) spec_owners.emplace_back("memory");
    const auto spec_of = [&](const std::string& owner) -> const tools::PermissionSpec& {
        return memory_frozen && owner == "memory" ? frozen_memory : *models.FindSpec(owner);
    };

    // The operator's new slices, plugin -> slice. Without a permissions.json
    // there is nothing to carry over: the operator's slices are whatever
    // plugins.d already says (a config migrated before).
    std::map<std::string, Json> operator_slices;
    if (!have_permissions) {
        for (auto it = std::filesystem::directory_iterator(config_dir / "plugins.d", ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (it->path().extension() != ".json") continue;
            if (memory_unreadable && it->path() == memory_path) continue;
            try {
                const Json doc = ReadJson(it->path());
                if (doc.contains("permissions")) {
                    operator_slices[it->path().stem().string()] = doc.at("permissions");
                }
            } catch (const std::exception& e) {
                report.errors.push_back(it->path().string() + ": " + e.what());
            }
        }
    }
    for (const auto& owner : have_permissions ? spec_owners : std::vector<std::string>{}) {
        const tools::PermissionSpec& spec = spec_of(owner);
        const auto baseline = tools::ResolveSpec(spec, owner, nullptr, nullptr);
        Json slice = Json::object();
        for (const auto& tool : spec.tools) {
            // A refining rule (bash_redirect) had no category: unset, it
            // answers as its sibling does in the project, which is what the
            // old engine did. Outside it asks even where bash is allowed --
            // stricter than the old engine on purpose, as for `write`.
            if (!tool.mode_of.empty()) continue;
            std::string note;
            const Desired desired =
                ResolveOld(tool.tool, CategoryOf(tool.tool, tool, writes_prompt),
                           FindOld(tool.tool) != nullptr && FindOld(tool.tool)->dotenv, nullptr,
                           global, note);
            if (!note.empty()) report.notes.push_back("permissions.json: " + note);
            Json keys = DiffTool(desired, tool, baseline.at(tool.tool), report.notes,
                                 "permissions.json");
            // Written even when it matches today's default: a later run
            // finds no rule on a migrated config's memory write tools only
            // where the old default (ask) left none to write.
            if (keys.empty() && owner == "memory" && IsMemoryWrite(tool.tool) &&
                desired.patterns.empty()) {
                keys = Name(desired.mode);
            }
            if (!keys.empty()) slice[tool.tool] = keys;
        }
        if (slice.empty()) continue;
        if (owner == tools::kCorePermissionOwner) {
            // Core's own tool has no plugins.d file to carry an operator rule.
            report.notes.push_back("permissions.json: " + slice.dump() +
                                   " for core's own tools is not carried over -- spawn_subagent "
                                   "is allowed by default now; set it per preset if needed");
            continue;
        }
        operator_slices[owner] = slice;
    }
    const std::map<std::string, Json> existing = have_permissions ? std::map<std::string, Json>{}
                                                                  : operator_slices;
    // Without a permissions.json there is no category diff to carry the
    // memory write tools' old answer: the plugin's own default, ask while
    // `writes_prompt` was true (or unset), allow while false. On an old
    // config -- it still sets the key, or an earlier run migrated it -- that
    // answer is written out, unless the operator's slice already rules on
    // them. The default is allow now; the rule also tells a later run the
    // answer was kept.
    Json memory_gate = Json::object();
    if (!have_permissions && !memory_unreadable &&
        (writes_prompt.has_value() || MigratedBefore(config_dir))) {
        const char* old_answer = writes_prompt == false ? "allow" : "ask";
        const Json& slice =
            operator_slices.count("memory") ? operator_slices.at("memory") : Json::object();
        // A whole-slice shorthand (`"permissions": "ask"`) or a plugin-level
        // `default` already rules on both.
        if (slice.is_null() || (slice.is_object() && !slice.contains("default"))) {
            for (const char* tool : {"memory_save", "memory_forget"}) {
                if (!slice.is_object() || !slice.contains(tool)) memory_gate[tool] = old_answer;
            }
        }
        if (!memory_gate.empty()) {
            for (const auto& [tool, mode] : memory_gate.items()) {
                operator_slices["memory"][tool] = mode;
            }
        }
    }
    for (const auto& [name, slice] : old_plugin_slices.items()) {
        if (name == "tools-web") {
            if (Json web = OperatorWebSlice(slice, global); !web.empty()) {
                operator_slices[name] = web;
            }
        } else if (name == "skills" && slice == Json{{"@learned", "allow"}}) {
            continue;  // the default now
        } else if (name == "mcp" && slice == Json{{"default", "ask"}}) {
            continue;  // the default now
        } else {
            operator_slices[name] = slice;
        }
    }
    // No `plugins.skills` used to mean no skill loads, learned ones included;
    // learned skills are allowed by default now, so the old answer is kept.
    // An empty `{}` file said it too: the guard is the file, not its keys.
    if (have_permissions && !old_plugin_slices.contains("skills")) {
        operator_slices["skills"] = Json{{"@learned", "deny"}};
        report.notes.push_back("permissions.json had no plugins.skills, so learned skills stay "
                               "denied (plugins.d/skills.json); drop that to use the default");
    }
    if (!old_plugin_slices.contains("tools-web") &&
        (global.network.value_or(PermissionMode::Ask) != PermissionMode::Ask ||
         global.read_only.value_or(PermissionMode::AlwaysAllow) != PermissionMode::AlwaysAllow)) {
        if (Json web = OperatorWebSlice(Json::object(), global); !web.empty()) {
            operator_slices["tools-web"] = web;
        }
    }
    for (const auto& [tool, mode] : global.per_tool) {
        if (IsMcpName(tool)) {
            operator_slices["mcp"]["tools"][tool] = Name(mode);
        } else if (!models.OwnerOfTool(tool) && FindOld(tool) == nullptr) {
            report.notes.push_back("permissions.json: per_tool_overrides." + tool +
                                   " names no tool any loaded plugin governs; dropped");
        }
    }
    NoteHomelessPatterns(global.patterns, models, "permissions.json", report.notes);
    // Validate what the operator layer now says, and keep it as the baseline
    // the presets' differences are taken against.
    nlohmann::json operator_json = nlohmann::json::object();
    for (const auto& [plugin, slice] : operator_slices) {
        operator_json[plugin] = nlohmann::json::parse(slice.dump());
    }
    try {
        (void)models.BuildPolicy(operator_json, nlohmann::json::object(), true);
        (void)models.Bind(operator_json, nlohmann::json::object(), true);
    } catch (const std::exception& e) {
        report.errors.push_back("plugins.d permissions: " + std::string(e.what()) +
                                " -- no permissions migrated");
        return;
    }

    std::vector<std::pair<std::filesystem::path, std::string>> writes;
    for (const auto& [plugin, slice] : operator_slices) {
        if (existing.count(plugin)) continue;  // already in plugins.d
        const auto path = config_dir / "plugins.d" / (plugin + ".json");
        Json doc = Json::object();
        if (std::filesystem::exists(path, ec)) {
            try {
                doc = ReadJson(path);
            } catch (const std::exception& e) {
                report.errors.push_back(path.string() + ": " + e.what());
                continue;
            }
        }
        if (doc.contains("permissions")) {
            report.notes.push_back("plugins.d/" + plugin + ".json already has \"permissions\"; "
                                   "left as it is -- merge by hand: " + slice.dump());
            continue;
        }
        doc["permissions"] = slice;
        writes.emplace_back(path, JsonText(doc));
    }

    if (writes_prompt || !memory_gate.empty()) {
        // The key goes either way (the plugin refuses it); the old answer is
        // kept through `permissions` -- the category diff above, or
        // memory_gate.
        try {
            auto pending = std::find_if(writes.begin(), writes.end(),
                                        [&](const auto& write) { return write.first == memory_path; });
            Json doc = pending != writes.end() ? Json::parse(pending->second)
                       : std::filesystem::exists(memory_path, ec) ? ReadJson(memory_path)
                                                                  : Json::object();
            doc.erase("writes_prompt");
            for (const auto& [tool, mode] : memory_gate.items()) doc["permissions"][tool] = mode;
            if (pending != writes.end()) {
                pending->second = JsonText(doc);
            } else {
                writes.emplace_back(memory_path, JsonText(doc));
            }
            // Said from what the file now holds, not from what was meant.
            std::string kept;
            bool gated = false;
            const Json* permissions = doc.contains("permissions") ? &doc.at("permissions") : nullptr;
            for (const char* tool : {"memory_save", "memory_forget"}) {
                if (permissions != nullptr && permissions->is_object() && permissions->contains(tool)) {
                    const Json& rule = permissions->at(tool);
                    kept += std::string(kept.empty() ? "" : ", ") + tool + ": " + rule.dump();
                    gated = gated || rule != "allow";
                }
            }
            std::string note = memory_label + ": ";
            note += writes_prompt ? "dropped the removed writes_prompt (" +
                                        std::string(*writes_prompt ? "true" : "false") + "); "
                                  : std::string("writes_prompt was removed; ");
            if (kept.empty()) {
                note += permissions != nullptr
                            ? "memory_save and memory_forget follow this file's \"permissions\""
                            : "memory_save and memory_forget take the plugin's default, allow";
            } else {
                note += "the memory write tools keep their old answer (" + kept + ")";
                if (gated) note += "; set them to \"allow\" to drop the prompt";
            }
            report.notes.push_back(note);
        } catch (const std::exception& e) {
            report.errors.push_back(memory_label + ": " + e.what());
        }
    }

    Json settings_permissions = Json::object();
    for (const char* key : {"default_run_mode", "advisor", "advisor_inherit", "advisor_timeout_ms"}) {
        if (old_permissions.contains(key)) settings_permissions[key] = old_permissions.at(key);
    }
    if (!settings_permissions.empty()) {
        const auto path = config_dir / "settings.json";
        try {
            Json doc = std::filesystem::exists(path, ec) ? ReadJson(path) : Json::object();
            if (doc.contains("permissions")) {
                report.notes.push_back("settings.json already has \"permissions\"; left as it is "
                                       "-- merge by hand: " + settings_permissions.dump());
            } else {
                doc["permissions"] = settings_permissions;
                writes.emplace_back(path, JsonText(doc));
            }
        } catch (const std::exception& e) {
            report.errors.push_back("settings.json: " + std::string(e.what()));
        }
    }

    // --- agents/*.md ------------------------------------------------------
    const auto agents = config_dir / "agents";
    std::vector<std::filesystem::path> presets;
    for (auto it = std::filesystem::directory_iterator(agents, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (it->path().extension() == ".md") presets.push_back(it->path());
    }
    std::sort(presets.begin(), presets.end());
    for (const auto& path : presets) {
        const std::string file = "agents/" + path.filename().string();
        try {
            const std::string text = ReadText(path);
            const auto parsed = config::parse_frontmatter_markdown(text);
            const YAML::Node& node = parsed.frontmatter;
            if (!node || !node.IsMap()) continue;
            const bool old = node["allowed_tools"] || node["permission_mode"] ||
                             node["permission"] || node["plugin_permissions"];
            if (!old) continue;

            std::vector<std::string> listed_tools;
            if (const YAML::Node value = node["allowed_tools"]; value && value.IsSequence()) {
                for (const auto& item : value) listed_tools.push_back(item.as<std::string>());
            }
            std::vector<std::string> listed_plugins;
            if (const YAML::Node value = node["plugins"]; value && value.IsSequence()) {
                for (const auto& item : value) {
                    if (item.IsScalar()) listed_plugins.push_back(item.as<std::string>());
                }
            }
            const bool all_tools = std::find(listed_tools.begin(), listed_tools.end(), "*") !=
                                   listed_tools.end();
            const auto exposed = [&](const std::string& tool, const std::string& plugin) {
                return all_tools ||
                       std::find(listed_tools.begin(), listed_tools.end(), tool) !=
                           listed_tools.end() ||
                       std::find(listed_plugins.begin(), listed_plugins.end(), plugin) !=
                           listed_plugins.end();
            };

            const OldLayer preset = ParseOldPreset(node, models, report.notes, file);
            NoteHomelessPatterns(preset.patterns, models, file, report.notes);
            Placement placement;
            for (const auto& owner : spec_owners) {
                const tools::PermissionSpec& spec = spec_of(owner);
                const tools::StandardSlice from_operator = tools::ParseStandardSlice(
                    spec, operator_json.contains(owner) ? operator_json.at(owner) : nullptr,
                    "plugins.d/" + owner + ".json: permissions");
                const auto baseline = tools::ResolveSpec(spec, owner, &from_operator, nullptr);
                for (const auto& tool : spec.tools) {
                    if (!tool.mode_of.empty()) continue;  // as above: its sibling's answer
                    if (!exposed(tool.tool, owner)) continue;
                    // Core's own tool (spawn_subagent) is allowed by default
                    // now: a category rule that happened to cover it is not
                    // carried over, only a rule written for it by name.
                    if (owner == tools::kCorePermissionOwner && !preset.per_tool.count(tool.tool)) {
                        continue;
                    }
                    std::string note;
                    const Desired desired = ResolveOld(
                        tool.tool, CategoryOf(tool.tool, tool, writes_prompt),
                        FindOld(tool.tool) != nullptr && FindOld(tool.tool)->dotenv, &preset,
                        global, note);
                    if (!note.empty()) report.notes.push_back(file + ": " + note);
                    const Json keys =
                        DiffTool(desired, tool, baseline.at(tool.tool), report.notes, file);
                    if (!keys.empty()) Place(placement, tool.tool, owner, keys, listed_tools);
                }
            }

            // Plugin-model slices.
            const YAML::Node old_models = node["plugin_permissions"];
            const auto old_model_slice = [&](const std::string& name) -> Json {
                if (!old_models || !old_models.IsMap() || !old_models[name]) return nullptr;
                return YamlToJson(old_models[name]);
            };
            if (exposed("web_fetch", "tools-web") || exposed("web_search", "tools-web")) {
                const Json old_web = old_model_slice("tools-web");
                const Json web = PresetWebSlice(
                    old_web.is_null() ? Json::object() : old_web,
                    old_plugin_slices.contains("tools-web") ? old_plugin_slices.at("tools-web")
                                                            : Json::object(),
                    preset, global,
                    operator_slices.count("tools-web") ? operator_slices.at("tools-web")
                                                       : Json::object());
                if (!web.empty()) placement.plugin_slices["tools-web"] = web;
            } else if (!old_model_slice("tools-web").is_null()) {
                report.notes.push_back(file + ": plugin_permissions.tools-web governed no exposed "
                                       "tool; dropped");
            }
            if (Json skills = old_model_slice("skills"); !skills.is_null()) {
                if (exposed("skill", "skills")) {
                    placement.plugin_slices["skills"] = skills;
                } else {
                    report.notes.push_back(file + ": plugin_permissions.skills governed no "
                                           "exposed tool (no `skill`); dropped");
                }
            }
            Json mcp = old_model_slice("mcp");
            if (!mcp.is_object()) mcp = Json::object();
            // An operator per-tool rule stricter than the preset's rule on
            // its server used to hold; the preset's server rule wins now, so
            // the stricter rule moves onto the preset's tool rules.
            const auto preset_servers = JsonModeMap(mcp, "servers");
            for (const auto& [tool, mode] : global.per_tool) {
                if (!IsMcpName(tool)) continue;
                const auto server = preset_servers.find(McpServerOfName(tool));
                if (server != preset_servers.end() && mode < server->second &&
                    !preset.per_tool.count(tool)) {
                    mcp["tools"][tool] = Name(mode);
                }
            }
            for (const auto& [tool, mode] : preset.per_tool) {
                if (IsMcpName(tool)) mcp["tools"][tool] = Name(mode);
            }
            if (!mcp.empty()) placement.plugin_slices["mcp"] = mcp;
            if (old_models && old_models.IsMap()) {
                for (const auto& entry : old_models) {
                    const std::string name = entry.first.as<std::string>();
                    if (name == "skills" || name == "mcp" || name == "tools-web") continue;
                    placement.plugin_slices[name] = YamlToJson(entry.second);
                }
            }
            for (const auto& [tool, mode] : preset.per_tool) {
                (void)mode;
                if (!IsMcpName(tool) && !models.OwnerOfTool(tool) && FindOld(tool) == nullptr) {
                    report.notes.push_back(file + ": a rule on '" + tool +
                                           "' names no tool any loaded plugin governs; dropped");
                }
            }

            // --- emit ------------------------------------------------------
            YAML::Node tools_node(YAML::NodeType::Sequence);
            for (const auto& tool : listed_tools) {
                const auto it = placement.tool_slices.find(tool);
                tools_node.push_back(Entry(tool, it == placement.tool_slices.end() ? Json()
                                                                                    : it->second));
            }
            for (const auto& [tool, slice] : placement.tool_slices) {
                if (std::find(listed_tools.begin(), listed_tools.end(), tool) == listed_tools.end()) {
                    tools_node.push_back(Entry(tool, slice));
                }
            }
            YAML::Node plugins_node(YAML::NodeType::Sequence);
            std::set<std::string> placed;
            for (const auto& plugin : listed_plugins) {
                const auto it = placement.plugin_slices.find(plugin);
                plugins_node.push_back(
                    Entry(plugin, it == placement.plugin_slices.end() ? Json() : it->second));
                placed.insert(plugin);
            }
            for (const auto& [plugin, slice] : placement.plugin_slices) {
                if (!placed.count(plugin)) plugins_node.push_back(Entry(plugin, slice));
            }
            YAML::Node out(YAML::NodeType::Map);
            bool tools_done = false;
            bool plugins_done = false;
            for (const auto& entry : node) {
                const std::string key = entry.first.as<std::string>();
                if (key == "permission_mode" || key == "permission" || key == "plugin_permissions") {
                    continue;
                }
                if (key == "allowed_tools") {
                    if (tools_node.size() > 0) out["tools"] = tools_node;
                    tools_done = true;
                    continue;
                }
                if (key == "plugins") {
                    if (plugins_node.size() > 0) out["plugins"] = plugins_node;
                    plugins_done = true;
                    continue;
                }
                out[key] = entry.second;
            }
            if (!tools_done && tools_node.size() > 0) out["tools"] = tools_node;
            if (!plugins_done && plugins_node.size() > 0) out["plugins"] = plugins_node;

            YAML::Emitter emitter;
            emitter << out;
            const std::string migrated =
                "---\n" + std::string(emitter.c_str()) + "\n---\n" + parsed.body;

            // The result must load and resolve, or the file stays as it was.
            const auto raw = agent::ParseAgentPresetFrontmatter(
                config::parse_frontmatter_markdown(migrated));
            const nlohmann::json slices = agent::PresetPermissionSlices(models, raw);
            (void)models.BuildPolicy(operator_json, slices, true);
            (void)models.Bind(operator_json, slices, true);

            const auto close = text.find("\n---", 3);
            const std::string head = close == std::string::npos ? text : text.substr(0, close);
            if (head.find("\n#") != std::string::npos || head.find(" #") != std::string::npos) {
                report.notes.push_back(file + ": its frontmatter comments were not carried over "
                                       "(see " + path.filename().string() + kBackupSuffix + ")");
            }
            writes.emplace_back(path, migrated);
        } catch (const std::exception& e) {
            report.errors.push_back(file + ": " + e.what() + " -- left unchanged");
        }
    }

    for (const auto& [path, text] : writes) {
        // Listed only once written: the tools-web half below reads a listed
        // file's text as what is on disk.
        if (!dry_run) {
            try {
                if (std::filesystem::exists(path, ec)) Backup(path);
                WriteText(path, text);
            } catch (const std::exception& e) {
                report.errors.push_back(e.what());
                continue;
            }
        }
        report.files.emplace_back(path, text);
    }
    // Retired only by a clean run. After an error the file stays where it
    // is: it still holds the rules the failed part did not carry over, and a
    // re-run (once the error is fixed) starts from it again.
    if (!dry_run && have_permissions) {
        if (report.errors.size() > errors_before) {
            report.notes.push_back("permissions.json was kept because of the permission errors "
                                   "above; fix them and run --migrate-config again");
        } else {
            // Backup()'s rule: an earlier run's backup is the user's ORIGINAL
            // file and is never replaced. This file's rules are carried over
            // now, so with that backup present it is simply retired.
            const std::filesystem::path backup = permissions_path.string() + kBackupSuffix;
            if (std::filesystem::exists(backup, ec)) {
                std::filesystem::remove(permissions_path, ec);
                if (ec) report.errors.push_back("cannot remove permissions.json: " + ec.message());
            } else {
                std::filesystem::rename(permissions_path, backup, ec);
                if (ec) report.errors.push_back("cannot rename permissions.json: " + ec.message());
            }
        }
    }
}

}  // namespace

MigrationReport MigrateConfig(const std::filesystem::path& config_dir,
                              const tools::PermissionModelRegistry& models, bool dry_run) {
    MigrationReport report;
    std::error_code ec;

    // --- providers.json: platform keys -> "dialect" / "options" ------------
    // Independent of the permission migration below, and first: that one
    // returns early on a broken permissions.json. Each half reports its own
    // errors and neither's failure stops the other.
    const auto providers_path = config_dir / "providers.json";
    if (std::filesystem::exists(providers_path, ec)) {
        try {
            Json providers;
            try {
                providers = ReadJson(providers_path);
            } catch (const std::exception& e) {
                throw std::runtime_error("providers.json: " + std::string(e.what()));
            }
            // Notes join the report only with the file they describe: a
            // later entry failing leaves the file, and them, unwritten.
            std::vector<std::string> notes;
            if (auto text = MigrateProvidersJson(providers, notes)) {
                if (!dry_run) {
                    Backup(providers_path);
                    WriteText(providers_path, *text);
                }
                report.files.emplace_back(providers_path, *text);
                report.notes.insert(report.notes.end(), notes.begin(), notes.end());
            }
        } catch (const std::exception& e) {
            report.errors.push_back(std::string(e.what()) + " -- providers.json left unchanged");
        }
    }

    MigratePermissions(config_dir, models, dry_run, report);

    // --- plugins.d/tools-web.json: search.backend, search.options.auth -----
    // Last: the permission migration may have rewritten the file (under
    // dry_run only in the report), and this edits what it wrote.
    const auto web_path = config_dir / "plugins.d" / "tools-web.json";
    if (std::filesystem::exists(web_path, ec)) {
        const auto pending = std::find_if(report.files.begin(), report.files.end(),
                                          [&](const auto& file) { return file.first == web_path; });
        try {
            Json web;
            try {
                web = pending != report.files.end() ? Json::parse(pending->second)
                                                    : ReadJson(web_path);
            } catch (const std::exception& e) {
                throw std::runtime_error("plugins.d/tools-web.json: " + std::string(e.what()));
            }
            if (auto text = MigrateToolsWebJson(web)) {
                if (!dry_run) {
                    Backup(web_path);
                    WriteText(web_path, *text);
                }
                // One entry per file, holding what it ends up as.
                if (pending != report.files.end()) {
                    pending->second = *text;
                } else {
                    report.files.emplace_back(web_path, *text);
                }
            }
        } catch (const std::exception& e) {
            // The permission half may already have rewritten the file: say
            // what is on disk, not that nothing changed.
            report.errors.push_back(
                std::string(e.what()) +
                (pending == report.files.end()
                     ? " -- plugins.d/tools-web.json left unchanged"
                     : std::string(" -- plugins.d/tools-web.json ") +
                           (dry_run ? "would keep" : "keeps") +
                           " only the permission migration's rewrite (the original " +
                           (dry_run ? "would be" : "is") + " saved as tools-web.json" +
                           kBackupSuffix + "); its search section is unchanged"));
        }
    }
    return report;
}

}  // namespace minimal::startup
